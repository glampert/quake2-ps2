/* ================================================================================================
 * File: input.cpp
 * Brief: Gamepad + keyboard input backend, replacing null/in_null.c. Drives a single
 *        GamePad (see pad.h) and maps its state onto the engine: buttons become key
 *        events routed by input focus (menu/console navigation vs. rebindable game
 *        action keys), the right stick rotates the camera and the left stick moves
 *        the player (in_swapsticks trades them) - following the axis handling of the
 *        original win32/in_win.c, with wider dead zones, past which the response ramps
 *        up from zero.
 *        The pad's vibration motors play the force feedback from rumble.cpp.
 *
 *        A USB keyboard (see keyboard.h) is optional and gated by the in_keyboard
 *        cvar: when present its keys are forwarded verbatim, so the stock default.cfg
 *        binds work as they do on the PC. The gamepad is unaffected either way, and
 *        both devices can be used at the same time.
 *
 * This source code is released under the GNU GPL v2 license.
 * ================================================================================================ */

#include "ps2/common.h"
#include "ps2/input/keyboard.h"
#include "ps2/input/pad.h"
#include "ps2/input/rumble.h"
#include "ps2/renderer/profile.h"

// The input backend is client code (the engine's own win32/in_win.c is the same):
// sticks write straight into cl.viewangles and the outgoing usercmd_t, and button
// routing depends on cls.key_dest, so it reaches into the client internals. The
// legacy headers redeclare a few q_common.h functions, hence the pragma.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wredundant-decls"
extern "C" {
    #include "client/client.h"
}
#pragma GCC diagnostic pop

#include <algorithm>
#include <cmath>
#include <cstdio>

extern "C" {
// Timestamp of the current input frame, maintained by Sys_SendKeyEvents (sys.cpp);
// the engine has no declaration for it (cl_input.c declares its own extern).
extern unsigned sys_frame_time;

// Referenced by the options menu (menu.c). Gates stick movement only - buttons
// keep working regardless, or the menus would become unnavigable.
cvar_t * in_joystick = nullptr;

// Referenced by the options menu (menu.c, "swap sticks"). Nonzero puts movement on the right
// stick and the camera on the left, for players who learned the other way round. The joy_*
// cvars follow the job, not the stick: joy_yawthreshold is the camera stick's dead zone either way.
cvar_t * in_swapsticks = nullptr;

// menu.c: whether the controls menu is waiting for a button to bind. No engine header
// declares it (menu.c keeps its own prototypes).
qboolean M_IsGrabbingKey(void);
} // extern "C"

namespace {

// ------------------------------------------------------------------------------------------------
// Button -> key mapping
// ------------------------------------------------------------------------------------------------

// Each pad button sends one of two keys depending on where input is focused when
// it goes down: menus/console/message mode get UI navigation keys, gameplay gets
// JOY/AUX keys driven by the default binds below (rebindable once configs exist).
// START and SELECT behave the same in both contexts: ESCAPE toggles the menu and
// '`' is the hardcoded console toggle in keys.c. While the controls menu waits for
// a button to bind (M_IsGrabbingKey), every button sends its game key, so the bind
// lands on the key the button sends in play; START still cancels and SELECT still
// opens the console, as their keys are the same both ways.
//
// The name is what the controls menu shows for the game key, in place of keys.c's
// JOY1/AUX1, and marks the keys that menu lists and clears (IN_GamepadKeyName).
struct ButtonMapping
{
    u16 padButton;           // PAD_* bit
    int uiKey;               // key sent while a menu/the console has focus
    int gameKey;             // key sent while playing
    const char * gameBind;   // default binding for gameKey (nullptr = leave unbound)
    const char * name;       // the button, as the controls menu names it (nullptr = not rebindable)
};

constexpr ButtonMapping kButtonMap[] = {
    { PAD_UP,       K_UPARROW,    K_AUX5,   "invuse",     "d-pad up"    },
    { PAD_DOWN,     K_DOWNARROW,  K_AUX6,   "inven",      "d-pad down"  },
    { PAD_LEFT,     K_LEFTARROW,  K_AUX7,   "invprev",    "d-pad left"  },
    { PAD_RIGHT,    K_RIGHTARROW, K_AUX8,   "invnext",    "d-pad right" },
    { PAD_CROSS,    K_ENTER,      K_JOY1,   "+moveup",    "cross"       }, // jump
    { PAD_CIRCLE,   K_ESCAPE,     K_JOY2,   "+movedown",  "circle"      }, // crouch
    { PAD_SQUARE,   K_ENTER,      K_JOY3,   "+use",       "square"      },
    { PAD_TRIANGLE, K_BACKSPACE,  K_JOY4,   "cmd help",   "triangle"    }, // backspace: clears a bind in the controls menu
    { PAD_L2,       K_PGUP,       K_AUX2,   "+speed",     "L2"          },
    { PAD_R2,       K_PGDN,       K_AUX1,   "+attack",    "R2"          },
    { PAD_R1,       K_AUX4,       K_AUX4,   "weapprev",   "R1"          },
    { PAD_L1,       K_AUX3,       K_AUX3,   "weapnext",   "L1"          },
    { PAD_L3,       K_AUX9,       K_AUX9,   nullptr,      "L3"          },
    { PAD_R3,       K_AUX10,      K_AUX10,  "centerview", "R3"          },
    { PAD_START,    K_ESCAPE,     K_ESCAPE, nullptr,      nullptr       },
    { PAD_SELECT,   '`',          '`',      nullptr,      nullptr       }
};

constexpr int kNumButtons = static_cast<int>(sizeof(kButtonMap) / sizeof(kButtonMap[0]));

// ------------------------------------------------------------------------------------------------
// Backend state
// ------------------------------------------------------------------------------------------------

// One DMA/connection state per physical port. Solo mode keeps the first
// working controller until it disconnects; co-op reserves each connector.
static ps2::input::GamePad s_pads[2];
static int s_primaryPort = 0;
static bool s_wasCoop = false;
static u16 s_secondOldButtons = 0;
static u16 s_secondPressed = 0;
static u16 s_secondSuppressedButtons = 0;
static bool s_secondSuppressFirstCmd = false;
static bool s_primaryStickBlocked = false;
static bool s_secondStickBlocked = false;
static bool s_coopFocusKnown = false;
static bool s_coopFocusBlocked = false;
static bool s_startHeld[2] = {};

ps2::input::GamePad & PrimaryPad() { return s_pads[s_primaryPort]; }

// Edge-detection state for turning the button mask into key up/down events.
static u16 s_oldButtons = 0;

// Key delivered when each button was pressed, so the release sends the same key
// even if input focus changed while the button was held.
static int s_heldKeys[kNumButtons] = {};

// The optional USB keyboard, polled alongside the pad in IN_Frame.
static ps2::input::Keyboard s_keyboard;

// Mirrors in_keyboard, and whether we have already tried to bring the driver up
// (a one-shot: the IOP modules must not be loaded twice, and a failed attempt is
// not worth repeating every frame).
static bool s_keyboardEnabled = false;
static bool s_keyboardInitTried = false;

// Quake keys currently held down via the keyboard, so they can be released if the
// keyboard is switched off mid-press - otherwise a held +attack would stick.
static bool s_keyboardHeld[256] = {};

// Stick tuning (cvar names follow the original win32 joystick code; negate a sensitivity
// to invert that axis). The thresholds are the dead zones, see ApplyDeadZone. They are
// archived because how far off centre a stick rests differs from pad to pad.
static const cvar_t * s_yawSensitivity;
static const cvar_t * s_pitchSensitivity;
static const cvar_t * s_forwardSensitivity;
static const cvar_t * s_sideSensitivity;
static const cvar_t * s_yawThreshold;
static const cvar_t * s_pitchThreshold;
static const cvar_t * s_forwardThreshold;
static const cvar_t * s_sideThreshold;

// cl_main.c's default for sensitivity, which the options menu's "camera rotation speed" sets
// (1 to 11). The right stick's speeds, cl_yawspeed and cl_pitchspeed, are scaled by sensitivity
// over it, so they hold at the default.
constexpr float kDefaultSensitivity = 3.0f;

// Gates the keyboard only; the gamepad keeps working either way. On by default in debug builds
// only: the keyboard is a development tool here, and a build that never brings the driver up
// loads none of its IOP modules and never polls it. Archived, so a value in config.cfg holds
// in either build.
static const cvar_t * s_inKeyboard;

// ------------------------------------------------------------------------------------------------
// Helpers
// ------------------------------------------------------------------------------------------------

void InstallDefaultBinds()
{
    for (const ButtonMapping & mapping : kButtonMap)
    {
        // An empty binding is an unbound key too: unbind and unbindall leave "" behind, not null.
        const char * const current = keybindings[mapping.gameKey];
        if (mapping.gameBind == nullptr || (current != nullptr && current[0] != '\0'))
        {
            continue; // Nothing to bind, or the user's config already bound this key.
        }
        // Key_SetBinding has a legacy non-const signature but copies the string;
        // go through a local buffer to keep -Wwrite-strings happy.
        char bind[64];
        std::snprintf(bind, sizeof(bind), "%s", mapping.gameBind);
        Key_SetBinding(mapping.gameKey, bind);
    }
}

// Zeroes a stick axis inside its dead zone and rescales the travel past it to [0, 1].
// Worn DualShock 2 sticks can rest well off centre, sometimes past win32's 0.15, which
// turns the camera with the stick released, so the dead zones are wider here. The
// rescale is what makes that tolerable: win32 jumped from nothing to the threshold value
// at the edge, so a wide dead zone would start every turn with a lurch and allow no slow
// ones.
float ApplyDeadZone(float axis, const cvar_t * threshold)
{
    const float deadZone = std::max(threshold->value, 0.0f);
    const float magnitude = std::fabs(axis);
    if (magnitude <= deadZone)
    {
        return 0.0f; // The axis is within [-1, 1], so a dead zone of 1 or more never divides.
    }
    const float scaled = (magnitude - deadZone) / (1.0f - deadZone);
    return (axis < 0.0f) ? -scaled : scaled;
}

// Releases every key the keyboard still has down. Called when the keyboard is
// switched off, since no up event will ever arrive for those presses.
void ReleaseHeldKeyboardKeys()
{
    for (int key = 0; key < ps2::ArrayLength(s_keyboardHeld); ++key)
    {
        if (s_keyboardHeld[key])
        {
            s_keyboardHeld[key] = false;
            Key_Event(key, false, sys_frame_time);
        }
    }
}

bool CoopGameplayBlocked()
{
    return cls.key_dest != key_game || cls.disable_screen != 0.0f ||
           cl_paused->value != 0.0f;
}

void SyncCoopInputFocus()
{
    if (!SV_LocalCoopEnabled())
    {
        s_coopFocusKnown = false;
        s_coopFocusBlocked = false;
        s_secondSuppressedButtons = 0;
        s_secondSuppressFirstCmd = false;
        s_primaryStickBlocked = false;
        s_secondStickBlocked = false;
        return;
    }
    const bool blocked = CoopGameplayBlocked();
    if (!s_coopFocusKnown && !blocked)
    {
        s_coopFocusKnown = true;
        s_coopFocusBlocked = false;
        return; // a fresh co-op game is not a resumed menu
    }
    if (s_coopFocusKnown && blocked == s_coopFocusBlocked) return;
    s_coopFocusKnown = true;
    s_coopFocusBlocked = blocked;

    // Since menu input and gameplay use the same physical P1 buttons, clear
    // old key actions on either transition. Keep the actual physical mask so a
    // button already down does not generate another press on resuming.
    for (int & key : s_heldKeys)
    {
        if (key != 0) Key_Event(key, false, sys_frame_time);
        key = 0;
    }
    s_oldButtons = PrimaryPad().Buttons();
    ReleaseHeldKeyboardKeys();
    s_secondOldButtons = s_pads[1].Buttons();
    s_secondPressed = 0;
    s_secondSuppressedButtons = static_cast<u16>(s_secondSuppressedButtons | s_secondOldButtons);
    s_secondSuppressFirstCmd = !blocked;
    s_primaryStickBlocked = true;
    s_secondStickBlocked = true;
}

bool SticksNeutral(float lx, float ly, float rx, float ry)
{
    const bool swapped = in_swapsticks->value != 0.0f;
    return ApplyDeadZone(swapped ? lx : rx, s_yawThreshold) == 0.0f &&
           ApplyDeadZone(swapped ? ly : ry, s_pitchThreshold) == 0.0f &&
           ApplyDeadZone(swapped ? rx : lx, s_sideThreshold) == 0.0f &&
           ApplyDeadZone(swapped ? ry : ly, s_forwardThreshold) == 0.0f;
}

// Applies the current in_keyboard setting. Switching it on the first time brings
// the driver up - the IOP modules load on demand, so a user who never wants a
// keyboard never pays for one - and switching it off drops any held keys.
void SyncKeyboardEnabled()
{
    const bool enabled = (s_inKeyboard->value != 0.0f);
    if (enabled == s_keyboardEnabled)
    {
        return;
    }
    s_keyboardEnabled = enabled;

    if (!enabled)
    {
        ReleaseHeldKeyboardKeys();
        return;
    }

    if (!s_keyboardInitTried)
    {
        s_keyboardInitTried = true;
        if (s_keyboard.Init())
        {
            Com_Printf("USB keyboard input initialised.\n");
        }
    }
}

} // namespace

extern "C" {

// ------------------------------------------------------------------------------------------------
// IN_Init / IN_Shutdown
// ------------------------------------------------------------------------------------------------

void IN_Init()
{
    in_joystick          = Cvar_Get("in_joystick",            "1",    CVAR_ARCHIVE);
    in_swapsticks        = Cvar_Get("in_swapsticks",          "0",    CVAR_ARCHIVE);
    s_yawSensitivity     = Cvar_Get("joy_yawsensitivity",     "1",    0);
    s_pitchSensitivity   = Cvar_Get("joy_pitchsensitivity",   "1",    0);
    s_forwardSensitivity = Cvar_Get("joy_forwardsensitivity", "1",    0);
    s_sideSensitivity    = Cvar_Get("joy_sidesensitivity",    "1",    0);
    s_yawThreshold       = Cvar_Get("joy_yawthreshold",       "0.25", CVAR_ARCHIVE);
    s_pitchThreshold     = Cvar_Get("joy_pitchthreshold",     "0.25", CVAR_ARCHIVE);
    s_forwardThreshold   = Cvar_Get("joy_forwardthreshold",   "0.25", CVAR_ARCHIVE);
    s_sideThreshold      = Cvar_Get("joy_sidethreshold",      "0.25", CVAR_ARCHIVE);
    s_inKeyboard         = Cvar_Get("in_keyboard",            PS2_QUAKE_DEBUG ? "1" : "0", CVAR_ARCHIVE);

    ps2::input::InitRumble(s_pads[0], s_pads[1]);

    const bool port1 = s_pads[0].Init(0);
    const bool port2 = s_pads[1].Init(1);
    if (port1 || port2)
    {
        InstallDefaultBinds();
        Com_Printf("Gamepad input initialised.\n");
    }

    // Quiet when no keyboard driver comes up: it is optional hardware, and the
    // pad binds installed above are what the console actually ships with.
    SyncKeyboardEnabled();
}

void IN_Shutdown()
{
    s_pads[0].Shutdown();
    s_pads[1].Shutdown();
    s_keyboard.Shutdown();
}

// The pad's default binds on every pad key left unbound. IN_Init runs it after config.cfg, and
// the Options menu's "reset defaults" after default.cfg, whose unbindall clears them along with
// the keyboard's binds and which binds only the keyboard's again.
void IN_InstallDefaultBinds()
{
    InstallDefaultBinds();
}

// ------------------------------------------------------------------------------------------------
// IN_Frame - once per client frame: advance the device state machines and poll them
// ------------------------------------------------------------------------------------------------

void IN_Frame()
{
    PS2_PROFILE_SCOPED_EVENT(ps2::prof_evt::Input);

    const bool coop = SV_LocalCoopEnabled() != 0;
    int primary = s_primaryPort;
    if (coop)
    {
        s_pads[0].Update();
        s_pads[1].Update();
        primary = 0;
    }
    else
    {
        // Preserve the solo port selection: do not poll a second pad continuously
        // while the first connected one can still serve the player.
        s_pads[primary].Update();
        if (!s_pads[primary].HasPad())
        {
            const int other = 1 - primary;
            s_pads[other].Update();
            if (s_pads[other].HasPad()) primary = other;
        }
    }

    if (primary != s_primaryPort)
    {
        // Release all keys belonging to the former controller. The keyboard's
        // held-key state and its original input path are independent.
        for (int & key : s_heldKeys)
        {
            if (key != 0) Key_Event(key, false, sys_frame_time);
            key = 0;
        }
        s_oldButtons = 0;
        s_primaryPort = primary;
        ps2::input::SelectRumblePad(PrimaryPad());
    }

    if (coop)
    {
        const u16 buttons = s_pads[1].Buttons();
        const u16 pressed = s_wasCoop ? static_cast<u16>(buttons & ~s_secondOldButtons) : 0;
        s_secondOldButtons = buttons;
            s_secondSuppressedButtons = static_cast<u16>(s_secondSuppressedButtons & buttons);

        // Start on either pad enters/leaves the same global menu; simultaneously
        // pressing both is one transition. Unlike Escape, this bypasses the
        // inventory/help toggle and really pauses the local world.
        bool start1 = (PrimaryPad().Buttons() & PAD_START) != 0;
        bool start2 = (buttons & PAD_START) != 0;
        const bool startEdge = s_wasCoop &&
            ((start1 && !s_startHeld[0]) || (start2 && !s_startHeld[1]));
        s_startHeld[0] = start1;
        s_startHeld[1] = start2;
        if (SV_LocalCoopActive() && startEdge)
            M_LocalCoopMenuToggle();

        SyncCoopInputFocus();
        if (SV_LocalCoopActive() && s_pads[1].HasPad() && !CoopGameplayBlocked())
            s_secondPressed = static_cast<u16>(s_secondPressed |
                               (pressed & ~s_secondSuppressedButtons & ~PAD_START));
        else
            s_secondPressed = 0;
    }
    else
    {
        s_secondOldButtons = 0;
        s_secondPressed = 0;
        s_startHeld[0] = s_startHeld[1] = false;
        SyncCoopInputFocus();
    }
    s_wasCoop = coop;

    ps2::input::UpdateRumble();

    SyncKeyboardEnabled();
    if (s_keyboardEnabled)
    {
        s_keyboard.Update();
    }
}

// ------------------------------------------------------------------------------------------------
// IN_Commands - emit key events for button state changes and keystrokes
// ------------------------------------------------------------------------------------------------

// The controls menu's name for a key the gamepad sends in play, or null for any other key
// (a keyboard's, or START's and SELECT's, which can't be rebound).
const char * IN_GamepadKeyName(const int key)
{
    for (const ButtonMapping & mapping : kButtonMap)
    {
        if (mapping.gameKey == key && mapping.name != nullptr)
        {
            return mapping.name;
        }
    }
    return nullptr;
}

void IN_Commands()
{
    const u16 buttons = PrimaryPad().Buttons();
    const u16 changed = static_cast<u16>(buttons ^ s_oldButtons);
    if (changed != 0)
    {
        s_oldButtons = buttons;

        // The controls menu's grab wants the key the button sends in play, not the menu's.
        const bool uiFocus = (cls.key_dest != key_game) && !M_IsGrabbingKey();

        for (int i = 0; i < kNumButtons; ++i)
        {
            const ButtonMapping & mapping = kButtonMap[i];
            // Local co-op Start is handled once in IN_Frame, not forwarded
            // as Escape (which would close only inventory or pop one menu).
            if (mapping.padButton == PAD_START && SV_LocalCoopActive()) continue;
            if ((changed & mapping.padButton) == 0)
            {
                continue;
            }

            if ((buttons & mapping.padButton) != 0)
            {
                const int key = uiFocus ? mapping.uiKey : mapping.gameKey;
                s_heldKeys[i] = key;
                Key_Event(key, true, sys_frame_time);
            }
            else if (s_heldKeys[i] != 0)
            {
                Key_Event(s_heldKeys[i], false, sys_frame_time);
                s_heldKeys[i] = 0;
            }
        }
    }

    // Keystrokes go straight through: unlike the pad there is no input focus
    // routing to do, since the keys the engine binds are the keys we send.
    if (s_keyboardEnabled)
    {
        const int numEvents = s_keyboard.NumEvents();
        for (int i = 0; i < numEvents; ++i)
        {
            const ps2::input::Keyboard::Event & event = s_keyboard.GetEvent(i);
            s_keyboardHeld[event.key] = event.down;
            Key_Event(event.key, event.down, sys_frame_time);
        }
    }
    // A P1 menu button or keyboard event may have changed focus after IN_Frame.
    SyncCoopInputFocus();
}

// ------------------------------------------------------------------------------------------------
// IN_Move - sticks: right rotates the camera, left moves the player (swapped by in_swapsticks)
// ------------------------------------------------------------------------------------------------

void IN_Move(usercmd_t * cmd)
{
    if (!PrimaryPad().AnalogValid() || in_joystick->value == 0.0f)
    {
        return;
    }
    if (cls.key_dest != key_game)
    {
        return; // Sticks shouldn't drive the player while a menu/the console has focus.
    }
    if (SV_LocalCoopEnabled())
    {
        if (CoopGameplayBlocked()) return;
        if (s_primaryStickBlocked)
        {
            s_primaryStickBlocked = !SticksNeutral(PrimaryPad().LeftStickX(), PrimaryPad().LeftStickY(),
                                                    PrimaryPad().RightStickX(), PrimaryPad().RightStickY());
            if (s_primaryStickBlocked) return;
        }
    }

    const bool running = (((in_speed.state & 1) ^ static_cast<int>(cl_run->value)) != 0);
    const float speed = running ? 2.0f : 1.0f;
    const float angleSpeed = speed * cls.frametime;

    // The look stick (right by default) rotates the camera. Stick right = turn right (yaw decreases),
    // stick up = look up (pitch decreases); flip a sensitivity cvar to invert.
    // The options menu's mouse rows act on it, as there is no mouse: "camera rotation
    // speed" is sensitivity, and "invert look Y axis" a negative m_pitch, which in_win.c's
    // joystick code read the same way ("if mouse invert is on, invert the joystick pitch
    // value").
    const float lookSpeed = angleSpeed * (sensitivity->value / kDefaultSensitivity);
    const float invertPitch = (m_pitch->value < 0.0f) ? -1.0f : 1.0f;

    // in_swapsticks trades the two sticks' jobs; everything past this reads them by job.
    const bool swapped = (in_swapsticks->value != 0.0f);
    const float lookX = swapped ? PrimaryPad().LeftStickX() : PrimaryPad().RightStickX();
    const float lookY = swapped ? PrimaryPad().LeftStickY() : PrimaryPad().RightStickY();
    const float moveX = swapped ? PrimaryPad().RightStickX() : PrimaryPad().LeftStickX();
    const float moveY = swapped ? PrimaryPad().RightStickY() : PrimaryPad().LeftStickY();

    const float yaw = ApplyDeadZone(lookX, s_yawThreshold);
    cl.viewangles[YAW] -= yaw * s_yawSensitivity->value * lookSpeed * cl_yawspeed->value;

    const float pitch = ApplyDeadZone(lookY, s_pitchThreshold) * invertPitch;
    cl.viewangles[PITCH] += pitch * s_pitchSensitivity->value * lookSpeed * cl_pitchspeed->value;

    // The move stick (left by default) moves the player. CL_FinishMove clamps the pitch and packs the
    // final angles/moves after IN_Move returns.
    const float forward = ApplyDeadZone(moveY, s_forwardThreshold);
    cmd->forwardmove = static_cast<short>(static_cast<float>(cmd->forwardmove) -
        (forward * s_forwardSensitivity->value * speed * cl_forwardspeed->value));

    const float side = ApplyDeadZone(moveX, s_sideThreshold);
    cmd->sidemove = static_cast<short>(static_cast<float>(cmd->sidemove) +
        (side * s_sideSensitivity->value * speed * cl_sidespeed->value));
}

// The second player never sends global JOY/AUX keys. Feed their server client
// an ordinary usercmd and edge-triggered inventory/weapon commands instead.
// Match the current port's shipped pad defaults, including previous weapon.
unsigned PS2_CoopSecondMove(usercmd_t * cmd, float * angles, int elapsed)
{
    const auto & pad = s_pads[1];
    u16 buttons = pad.Buttons();
    u16 pressed = s_secondPressed;
    s_secondPressed = 0;
    bool analog = pad.AnalogValid();
    float lx = pad.LeftStickX(), ly = pad.LeftStickY();
    float rx = pad.RightStickX(), ry = pad.RightStickY();
    cmd->msec = static_cast<byte>(std::clamp(elapsed, 0, 250));
    cmd->lightlevel = static_cast<byte>(std::clamp(PS2_GetSplitPlayerLightLevel(), 0, 255));
    if (CoopGameplayBlocked())
    {
        s_secondPressed = 0;
        s_secondSuppressedButtons = static_cast<u16>(s_secondSuppressedButtons | buttons);
        return 0;
    }
    if (s_secondSuppressFirstCmd)
    {
        // The server may not have called us during pause at all. Consume the
        // first resumed command's held mask (including simulated controller
        // input) until those buttons physically release.
        s_secondSuppressedButtons = static_cast<u16>(s_secondSuppressedButtons | buttons);
        s_secondSuppressFirstCmd = false;
    }
    s_secondSuppressedButtons = static_cast<u16>(s_secondSuppressedButtons & buttons);
    buttons = static_cast<u16>(buttons & ~s_secondSuppressedButtons & ~PAD_START);
    pressed = static_cast<u16>(pressed & ~s_secondSuppressedButtons & ~PAD_START);
    if (s_secondStickBlocked && analog)
    {
        s_secondStickBlocked = !SticksNeutral(lx, ly, rx, ry);
        if (s_secondStickBlocked) analog = false;
    }

    const bool running = ((buttons & PAD_L2) != 0) ^ (cl_run->value != 0.0f);
    const float speed = running ? 2.0f : 1.0f;
    if (analog && in_joystick->value != 0.0f)
    {
        const bool swapped = in_swapsticks->value != 0.0f;
        const float lookX = swapped ? lx : rx;
        const float lookY = swapped ? ly : ry;
        const float moveX = swapped ? rx : lx;
        const float moveY = swapped ? ry : ly;
        const float lookSpeed = speed * static_cast<float>(cmd->msec) * 0.001f *
                                (sensitivity->value / kDefaultSensitivity);
        const float invertPitch = (m_pitch->value < 0.0f) ? -1.0f : 1.0f;

        angles[YAW] -= ApplyDeadZone(lookX, s_yawThreshold) * s_yawSensitivity->value *
                       lookSpeed * cl_yawspeed->value;
        angles[PITCH] += ApplyDeadZone(lookY, s_pitchThreshold) * invertPitch *
                         s_pitchSensitivity->value * lookSpeed * cl_pitchspeed->value;
        cmd->forwardmove = static_cast<short>(-ApplyDeadZone(moveY, s_forwardThreshold) *
                              s_forwardSensitivity->value * speed * cl_forwardspeed->value);
        cmd->sidemove = static_cast<short>(ApplyDeadZone(moveX, s_sideThreshold) *
                           s_sideSensitivity->value * speed * cl_sidespeed->value);
    }
    // A very short press between server ticks must not disappear, even on a
    // digital pad. Subsequent ticks see only the actual held-button state.
    const u16 effective = static_cast<u16>(buttons | pressed);
    const int vertical = ((effective & PAD_CROSS) != 0) - ((effective & PAD_CIRCLE) != 0);
    cmd->upmove = static_cast<short>(static_cast<float>(vertical) * speed * cl_upspeed->value);
    if (effective & PAD_R2) cmd->buttons |= BUTTON_ATTACK;
    if (effective & PAD_SQUARE) cmd->buttons |= BUTTON_USE;
    if (effective) cmd->buttons |= BUTTON_ANY;
    if (pressed & PAD_R3) angles[PITCH] = 0.0f;
    return ((pressed & PAD_L1) ? 1u : 0u) | ((pressed & PAD_R1) ? 2u : 0u) |
           ((pressed & PAD_UP) ? 4u : 0u) | ((pressed & PAD_LEFT) ? 8u : 0u) |
           ((pressed & PAD_RIGHT) ? 16u : 0u) | ((pressed & PAD_DOWN) ? 32u : 0u);
}


// ------------------------------------------------------------------------------------------------
// IN_Activate
// ------------------------------------------------------------------------------------------------

void IN_Activate(qboolean active)
{
    (void)active; // No window focus on the PS2.
}

} // extern "C"
