#include "games/sa/Controller.h"

#include <CPad.h>
#include <CMenuManager.h>
#include <CTimer.h>
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <iterator>

#include "core/Input.h"
#include "core/Log.h"
#include "games/sa/Panorama.h"
#include "games/sa/SettingsScreen.h"
#include "games/sa/map/MapScreen.h"

namespace parallax::sa::controller
{
    namespace
    {
        // GInput 1.11 public binary interface. Keep virtual order and ABI identical to the
        // published API (GetGInputInterface, optionally ordinal 1). No dependency on a specific
        // GInput installation path, no LoadLibrary, and no hooked/synthesized game input.
        enum class Event : int { FetchGeneralSettings = 6, FetchPadSettings = 7 };
        struct GeneralSettings
        {
            DWORD cbSize;
            bool DisableOnFocusLost : 1;
            bool Vibration : 1;
            bool CheatsFromPad : 1;
            bool GuideLaunchesOverlay : 1;
            bool ApplyMissionSpecificFixes : 1;
            bool ApplyGXTFixes : 1;
            bool PlayStationButtons : 1;
            bool MapPadOneToPadTwo : 1;
            bool FreeAim : 1;
        };
        static_assert(sizeof(GeneralSettings) == 8);
struct PadSettings
{
	DWORD		cbSize;		// Fill with sizeof(PadSettings)

	BYTE		ControlsSet	: 4;
	bool		Southpaw : 1;
	bool		SAStyleSniperZoom : 1;
	bool		SwapSticksDuringAiming : 1;
	bool		DrivebyWithAnalog : 1;
	bool		HotkeyToDriveby : 1;
	bool		InvertLook : 1;

	bool		InvertLeftXAxis : 1;
	bool		InvertLeftYAxis : 1;
	bool		SwapLeftAxes : 1;
	float		LeftStickDeadzone;
	float		LeftStickSensitivity;

	bool		InvertRightXAxis : 1;
	bool		InvertRightYAxis : 1;
	bool		SwapRightAxes : 1;
	float		RightStickDeadzone;
	float		RightStickSensitivity;

	float		FaceButtonsSensitivity;
	float		SixaxisSensitivity;
	bool		SixaxisReloading : 1;
	bool		SixaxisCarSteering : 1;
	bool		SixaxisBikeSteering : 1;
	bool		SixaxisBoatSteering : 1;
	bool		SixaxisHeliSteering : 1;
	bool		SixaxisPlaneSteering : 1;
	bool		SixaxisHydraulics : 1;
};


        class IGInputPad
        {
        protected:
            virtual ~IGInputPad() = default;
        public:
            virtual bool IsPadConnected() const = 0;
            virtual bool HasPadInHands() const = 0;
            virtual int GetVersion() const = 0;
            virtual void* SendEvent(Event event, void* param) = 0;
            virtual void* SendConstEvent(Event event, void* param) const = 0;
        };
        using GetInterface = IGInputPad* (__cdecl*)();

        struct State
        {
            Snapshot buttons;
            SchemeSwitchGate schemeGate;
            DeferredScheme deferredScheme;
            IGInputPad* api = nullptr;
            HMODULE module = nullptr;
            Clock::time_point nextProbe{}, nextSettings{};
            bool focused = false;
            bool connected = false;
            bool pad = false;
            bool ps = false;
            int scheme = 0;
            int requestedScheme = 0;
            SchemeChange schemeStatus = SchemeChange::Idle;
            Clock::time_point schemeDeadline{}, schemeUiUntil{};
            bool southpaw = false;
            bool swapAim = false;
            float lx = 0, ly = 0, rx = 0, ry = 0;
        };
        State& All()
        {
            static State state;
            return state;
        }
        void FindGInput(State& state, Clock::time_point now)
        {
            if (state.api || now < state.nextProbe)
                return;
            state.nextProbe = now + std::chrono::seconds(1);
            const HMODULE module = GetModuleHandleW(L"GInputSA.asi");
            if (!module)
                return;
            auto get = reinterpret_cast<GetInterface>(GetProcAddress(module, "GetGInputInterface"));
            if (!get)
                get = reinterpret_cast<GetInterface>(GetProcAddress(module, MAKEINTRESOURCEA(1)));
            if (!get)
                return;
            // Pin the provider for the lifetime of this game process; call only from the game
            // thread, not during DLL initialization. GInput owns the interface object.
            HMODULE pinned = nullptr;
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                                   reinterpret_cast<LPCWSTR>(get), &pinned))
                return;
            if (auto* pad = get())
            {
                state.module = pinned;
                state.api = pad;
                log::Info("GInput API attached (version 0x{:X})", pad->GetVersion());
            }
        }
        std::filesystem::path GInputIni(HMODULE module)
        {
            // GInputSA 1.11 derives its INI name from its own DLL filename,
            // including when loaded from a subfolder by an ASI loader.
            wchar_t name[32768]{};
            const DWORD length = GetModuleFileNameW(module, name, static_cast<DWORD>(std::size(name)));
            if (!length || length >= std::size(name))
                return {};
            return std::filesystem::path(name).replace_extension(L".ini");
        }

        bool FetchPadSettings(State& state)
        {
            PadSettings settings{};
            settings.cbSize = sizeof(settings);
            SetLastError(ERROR_SUCCESS);
            state.api->SendConstEvent(Event::FetchPadSettings, &settings);
            if (GetLastError() != ERROR_SUCCESS || (settings.ControlsSet != 1 && settings.ControlsSet != 2))
                return false;
            state.scheme = settings.ControlsSet;
            state.southpaw = settings.Southpaw;
            state.swapAim = settings.SwapSticksDuringAiming;
            if (state.requestedScheme && state.scheme == state.requestedScheme)
            {
                state.requestedScheme = 0;
                state.schemeStatus = SchemeChange::Idle;
                state.schemeUiUntil = Clock::now() + std::chrono::seconds(2);
                log::Info("GInput: live control scheme confirmed as {}", state.scheme);
            }
            return true;
        }

        float Axis(short raw)
        {
            // Additional small deadzone protects the menu from drift even if the game's
            // GInput deadzone is configured very low.
            const float x = std::clamp(static_cast<float>(raw) / 128.0f, -1.0f, 1.0f);
            constexpr float dead = 0.16f;
            if (std::abs(x) <= dead)
                return 0.0f;
            return std::copysign((std::abs(x) - dead) / (1.0f - dead), x);
        }
        bool KeyboardOrMouseUsed()
        {
            if (input::Wheel() != 0.0f)
                return true;
            for (int k = 1; k < 256; ++k)
                if (input::Pressed(k))
                    return true;
            const auto& mouse = CPad::NewMouseControllerState;
            return std::abs(mouse.x) > 1.0f || std::abs(mouse.y) > 1.0f;
        }
    }

    // This is deliberately checked from the gameplay update, never from a menu
    // callback. The custom map can mask m_bMenuActive during presentation.
    static bool GameplayReady()
    {
        return !FrontEndMenuManager.m_bMenuActive && !FrontEndMenuManager.m_bGameNotLoaded &&
               !FrontEndMenuManager.m_bSaveMenuActive && !FrontEndMenuManager.m_bStartUpFrontEndRequested &&
               !FrontEndMenuManager.m_bShutDownFrontEndRequested &&
               !CTimer::m_UserPause && !CTimer::m_CodePause &&
               !panorama::HoldsGame() && !settings_screen::IsOpen() && !map_screen::IsOpen();
    }

    static bool ApplyScheme(int scheme);

    void Update()
    {
        auto& s = All();
        const auto time = Clock::now();
        FindGInput(s, time);
        if (s.api && time >= s.nextSettings)
        {
            s.nextSettings = time + (s.requestedScheme ? std::chrono::milliseconds(150)
                                                       : std::chrono::milliseconds(1000));
            GeneralSettings settings{};
            settings.cbSize = sizeof(settings);
            SetLastError(ERROR_SUCCESS);
            s.api->SendConstEvent(Event::FetchGeneralSettings, &settings);
            if (GetLastError() == ERROR_SUCCESS)
                s.ps = settings.PlayStationButtons;
            FetchPadSettings(s);
            if (s.requestedScheme && s.schemeStatus == SchemeChange::Applying && time >= s.schemeDeadline)
            {
                s.schemeStatus = SchemeChange::NeedsFocus;
                log::Warning("GInput: scheme saved, waiting for the next genuine focus reload");
            }
        }

        const bool focused = input::WindowFocused();
        const bool connected = s.api ? s.api->IsPadConnected() : true;
        // Native fallback is restricted to the front end. In the world, NewState can contain
        // keyboard-generated gameplay buttons; only GInput can reliably identify that source.
        const bool physical = s.api ? connected && s.api->HasPadInHands() : FrontEndMenuManager.m_bMenuActive;
        const auto* pad = CPad::GetPad(0);
        const CControllerState empty{};
        const auto& v = pad && physical ? pad->NewState : empty;
        s.lx = Axis(v.LeftStickX);
        s.ly = Axis(v.LeftStickY);
        s.rx = Axis(v.RightStickX);
        s.ry = Axis(v.RightStickY);
        Buttons next{};
        auto set = [&](Button b, bool held) { next[Index(b)] = held; };
        set(Button::A, v.ButtonCross != 0);
        set(Button::B, v.ButtonCircle != 0);
        set(Button::X, v.ButtonSquare != 0);
        set(Button::Y, v.ButtonTriangle != 0);
        set(Button::LB, v.LeftShoulder1 != 0);
        set(Button::RB, v.RightShoulder1 != 0);
        set(Button::LT, v.LeftShoulder2 > 30);
        set(Button::RT, v.RightShoulder2 > 30);
        set(Button::LS, v.ShockButtonL != 0);
        set(Button::RS, v.ShockButtonR != 0);
        set(Button::Start, v.Start != 0);
        set(Button::Back, v.Select != 0);
        set(Button::Up, v.DPadUp != 0);
        set(Button::Down, v.DPadDown != 0);
        set(Button::Left, v.DPadLeft != 0);
        set(Button::Right, v.DPadRight != 0);
        // Hysteresis: a stick needs more deflection to start than to maintain a repeat.
        const auto limit = [&](Button b) { return s.buttons.Down(b) ? 0.32f : 0.48f; };
        set(Button::NavUp, v.DPadUp || s.ly < -limit(Button::NavUp));
        set(Button::NavDown, v.DPadDown || s.ly > limit(Button::NavDown));
        set(Button::NavLeft, v.DPadLeft || s.lx < -limit(Button::NavLeft));
        set(Button::NavRight, v.DPadRight || s.lx > limit(Button::NavRight));

        if (focused)
        {
            if (s.api)
            {
                // The focus reload can temporarily clear GInput's last-input flag.
                // Keep the controller artwork visible while applying a pad change,
                // unless the user actually switches to mouse/keyboard.
                const bool keepPad = s.pad && connected && time < s.schemeUiUntil && !KeyboardOrMouseUsed();
                s.pad = physical || keepPad;
            }
            else if (KeyboardOrMouseUsed())
                s.pad = false;
            else if (std::ranges::any_of(next, [](bool down) { return down; }) || s.rx != 0 || s.ry != 0)
                s.pad = physical;
        }
        // Focus regain and reconnect must not turn already-held buttons into new presses.
        if (focused && (!s.focused || !s.connected))
            s.buttons.SuppressHeld(next);
        s.buttons.Update(next, focused && physical && s.pad, time);
        // Observe the raw navigation state, not only its press edges. GInput's
        // reload can clear CPad or its device-in-hands flag for a few frames.
        const bool schemeHeld = next[Index(Button::NavLeft)] || next[Index(Button::NavRight)] ||
                                next[Index(Button::A)] || input::IsDown(VK_LEFT) ||
                                input::IsDown(VK_RIGHT) || input::IsDown(VK_RETURN);
        s.schemeGate.Observe(focused && connected && physical && pad != nullptr, schemeHeld,
                             s.requestedScheme != 0, time);
        s.focused = focused;
        s.connected = connected;
        if (!focused || !physical || !s.pad)
            s.lx = s.ly = s.rx = s.ry = 0;

        // Wait until native pause has actually ended, no other menu overlays are
        // active, and the resume/selection buttons are quiet. This also covers
        // choices made in startup settings (apply only in the real game).
        const bool resumeHeld = input::IsDown(VK_ESCAPE) || input::IsDown(VK_BACK) ||
                                (pad && (pad->NewState.Start || pad->OldState.Start ||
                                         pad->NewState.ButtonCircle || pad->OldState.ButtonCircle));
        const int apply = s.deferredScheme.TakeWhenReady(s.scheme,
            focused && s.api && s.module && !s.requestedScheme &&
            !resumeHeld && !schemeHeld && GameplayReady(), time);
        if (apply)
            ApplyScheme(apply);
    }

    void Consume() { All().buttons.Consume(); }
    bool UsingPad() { return All().pad; }
    bool PlayStationButtons() { return All().ps; }
    bool Down(Button b) { return All().buttons.Down(b); }
    bool Pressed(Button b) { return All().buttons.Pressed(b); }
    bool Repeat(Button b) { return All().buttons.Repeat(b); }
    float LeftX() { return All().lx; }
    float LeftY() { return All().ly; }
    float RightX() { return All().rx; }
    float RightY() { return All().ry; }

    int Scheme() { return All().scheme; }
    int SelectedScheme()
    {
        const auto& s = All();
        return s.deferredScheme.Selected(s.requestedScheme ? s.requestedScheme : s.scheme);
    }
    int RequestedScheme() { return All().requestedScheme; }
    SchemeChange SchemeStatus()
    {
        const auto& s = All();
        return s.deferredScheme.Pending() ? SchemeChange::Queued : s.schemeStatus;
    }

    bool QueueScheme(int scheme)
    {
        auto& s = All();
        if (!s.api || !s.module || !s.scheme ||
            !s.schemeGate.TryBegin(SelectedScheme(), scheme, s.requestedScheme != 0))
            return false;
        // Only change the preview. No disk writes, window messages or reloads.
        // Cycling back to the original live scheme removes the pending selection.
        s.deferredScheme.Select(s.scheme, scheme);
        s.schemeStatus = SchemeChange::Idle;
        return true;
    }

    static bool ApplyScheme(int scheme)
    {
        auto& s = All();
        if (!s.api || !s.module || !s.scheme || scheme == s.scheme || s.requestedScheme)
            return false;
        // Recheck the actual menu/timer state before any INI write. If a
        // transition began, keep the latest selection for the next safe frame.
        if (!GameplayReady() || !input::WindowFocused())
        {
            s.deferredScheme.Select(s.scheme, scheme);
            return false;
        }

        // The public GInput interface has no write event. Set only the Pad1 INI key,
        // then use its documented WM_SETFOCUS reload path. Never patch GInput's
        // runtime memory or lie about the live bindings while waiting for a reload.
        const auto path = GInputIni(s.module);
        const auto fail = [&]()
        {
            s.schemeStatus = SchemeChange::Failed;
            log::Warning("GInput: could not save control scheme to its existing INI");
            return false;
        };
        if (path.empty())
            return fail();
        const DWORD attrs = GetFileAttributesW(path.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY))
            return fail();
        if (GetPrivateProfileIntW(L"GInput", L"MapPadOneToPadTwo", 0, path.c_str()) != 0)
        {
            // Split-player remapping is intentionally not edited by the single-player UI.
            log::Warning("GInput: scheme switching unavailable with MapPadOneToPadTwo enabled");
            s.schemeStatus = SchemeChange::Failed;
            return false;
        }
        // Preserve a one-time original backup; don't overwrite the user's backup.
        auto backup = path;
        backup += L".parallaxhud.bak";
        if (!CopyFileW(path.c_str(), backup.c_str(), TRUE))
        {
            const DWORD error = GetLastError();
            if (error != ERROR_FILE_EXISTS && error != ERROR_ALREADY_EXISTS)
                return fail();
        }
        if (!WritePrivateProfileStringW(L"Pad1", L"ControlsSet", scheme == 1 ? L"1" : L"2", path.c_str()))
            return fail();

        s.requestedScheme = scheme;
        s.schemeStatus = SchemeChange::Applying;
        s.schemeDeadline = Clock::now() + std::chrono::seconds(2);
        s.schemeUiUntil = s.schemeDeadline;
        s.nextSettings = {};
        log::Info("GInput: saved ControlsSet={} to {} after resume; awaiting live confirmation", scheme, log::ToUtf8(path));
        // This is called only from the game update, not a menu callback. On SA,
        // WM_SETFOCUS also requests a native pause when the game is unpaused.
        // Deliver ONLY on the game window thread so we can distinguish and
        // remove that synthetic request before the next menu-processing tick.
        HWND window = GetForegroundWindow();
        DWORD pid = 0;
        const DWORD thread = window ? GetWindowThreadProcessId(window, &pid) : 0;
        if (!window || pid != GetCurrentProcessId() || thread != GetCurrentThreadId() ||
            !GameplayReady())
        {
            s.schemeStatus = SchemeChange::NeedsFocus;
        }
        else
        {
            const bool before = FrontEndMenuManager.m_bStartUpFrontEndRequested;
            SendMessageW(window, WM_SETFOCUS, 0, 0);
            // Do not clear an existing request or suppress a genuine focus loss.
            // The window procedure ran synchronously on this thread.
            if (!before && GetForegroundWindow() == window &&
                !FrontEndMenuManager.m_bMenuActive &&
                FrontEndMenuManager.m_bStartUpFrontEndRequested)
                FrontEndMenuManager.m_bStartUpFrontEndRequested = false;
            FetchPadSettings(s); // confirms the live scheme if GInput reloaded immediately
        }
        return true;
    }
    bool Southpaw() { return All().southpaw; }
    bool SwapAim() { return All().swapAim; }
    Button MenuButton(int key)
    {
        switch (key)
        {
        case VK_RETURN: return Button::A;
        case VK_ESCAPE: case VK_BACK: return Button::B;
        case VK_DELETE: return Button::X;
        case 'R': return Button::Y;
        case 'Z': return Button::Y;
        case 'L': return Button::X;
        case 'N': return Button::Y;
        case 'Q': return Button::LB;
        case 'E': return Button::RB;
        case VK_UP: return Button::NavUp;
        case VK_DOWN: return Button::NavDown;
        case VK_LEFT: return Button::NavLeft;
        case VK_RIGHT: return Button::NavRight;
        default: return Button::None;
        }
    }
    bool MenuPressed(int key) { return input::Pressed(key) || Pressed(MenuButton(key)); }
    bool MenuRepeat(int key) { return input::PressedOrRepeated(key) || Repeat(MenuButton(key)); }
}
