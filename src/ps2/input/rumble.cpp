/* ================================================================================================
 * File: rumble.cpp
 * Brief: Force feedback - the IN_Rumble* hooks the client calls, the effect each gameplay
 *        event plays, and the mixer that overlaps effects onto the two motors.
 *        See rumble.h for the overview.
 *
 * This source code is released under the GNU GPL v2 license.
 * ================================================================================================ */

#include "ps2/common.h"
#include "ps2/hash.h"
#include "ps2/input/pad.h"
#include "ps2/input/rumble.h"

// Client code like the rest of the input backend: events are read off the local
// player's state in cl.frame, and whether to rumble at all depends on cls. The
// legacy headers redeclare a few q_common.h functions, hence the pragma.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wredundant-decls"
extern "C" {
    #include "client/client.h"
}
#pragma GCC diagnostic pop

#include <algorithm>
#include <cmath>
#include <cstring>

extern "C" {
// Referenced by the options menu (menu.c).
cvar_t * in_rumble = nullptr;
cvar_t * in_rumble2 = nullptr;
cvar_t * in_rumble_intensity = nullptr;
cvar_t * in_rumble2_intensity = nullptr;
} // extern "C"

namespace {

// ------------------------------------------------------------------------------------------------
// Effects
// ------------------------------------------------------------------------------------------------

// One burst of vibration. The pad has two motors: a small one that is either on or
// off - a light, high-pitched buzz - and a large one with a variable speed for the
// heavy rumble. An effect can use either or both; a zero duration leaves one out.
struct RumbleEffect
{
    const char * name; // what in_rumbledebug prints
    u8  largeSpeed;
    u16 largeMs;
    u16 smallMs;
};

// The local player's shots, keyed by the muzzle flash the server sends for each one
// (MZ_*, silenced bit stripped). The rapid-fire weapons flash every server frame,
// 100 ms apart: the machinegun's pulses are shorter than that so each shot stands
// out, while the chaingun's and hyperblaster's run longer and blend into a steady
// rumble - one that grows as the chaingun spins up to 2 and 3 shots per frame.
// Muzzle flashes not listed here aren't shots (MZ_LOGIN, MZ_RESPAWN, ...) or belong
// to the mission packs' weapons, and play nothing.
struct WeaponRumble
{
    int weapon;
    RumbleEffect effect;
};

constexpr WeaponRumble kWeaponRumbles[] = {
    //                                      large  large  small
    //                                      speed     ms     ms
    { MZ_BLASTER,      { "blaster",          0x80,    90,    80 } },
    { MZ_HYPERBLASTER, { "hyperblaster",     0x60,   120,   120 } },
    { MZ_MACHINEGUN,   { "machinegun",       0xE1,    80,    70 } },
    { MZ_CHAINGUN1,    { "chaingun x1",      0x90,   120,   120 } },
    { MZ_CHAINGUN2,    { "chaingun x2",      0xB0,   120,   120 } },
    { MZ_CHAINGUN3,    { "chaingun x3",      0xD0,   120,   120 } },
    { MZ_SHOTGUN,      { "shotgun",          0xD0,   180,   120 } },
    { MZ_SSHOTGUN,     { "super shotgun",    0xFF,   280,   180 } },
    { MZ_GRENADE,      { "grenade launcher", 0xA0,   150,    80 } },
    { MZ_ROCKET,       { "rocket launcher",  0xD0,   200,   120 } },
    { MZ_RAILGUN,      { "railgun",          0xFF,   250,   200 } },
    { MZ_BFG,          { "bfg",              0xE0,   900,   300 } }, // Flashes as the charge-up starts.
};

// Hand grenades send no muzzle flash; see CheckGrenadeThrow.
constexpr RumbleEffect kGrenadeThrowRumble = { "hand grenade", 0x90, 120, 60 };

// Sounds on the local player's item channel, which is where Touch_Item plays the
// pickup sound (g_items.c), from everyday pickups to rare finds. The channel also
// carries powerup warnings and quad damage shots, which aren't listed and play nothing.
// Keyed by the name's hash alone, with no name check on a match: the channel only
// carries the game's own couple dozen sounds.
struct ItemSoundRumble
{
    u64 soundHash; // ps2::HashStr64 of the sound's name
    RumbleEffect effect;
};

constexpr ItemSoundRumble kItemSoundRumbles[] = {
    //                                                       large large small
    //                                                       speed    ms    ms
    { ps2::HashStr64("misc/am_pkup.wav"),   { "ammo",         0x60, 100, 100 } },
    { ps2::HashStr64("misc/ar2_pkup.wav"),  { "armor shard",  0x60, 100, 100 } },
    { ps2::HashStr64("items/s_health.wav"), { "small health", 0x60, 100, 100 } },
    { ps2::HashStr64("items/n_health.wav"), { "health",       0x70, 120, 120 } },
    { ps2::HashStr64("items/l_health.wav"), { "large health", 0x80, 150, 120 } },
    { ps2::HashStr64("misc/ar1_pkup.wav"),  { "armor",        0x90, 150, 120 } },
    { ps2::HashStr64("misc/ar3_pkup.wav"),  { "power armor",  0x90, 150, 120 } },
    { ps2::HashStr64("misc/w_pkup.wav"),    { "weapon",       0xA0, 180, 120 } },
    { ps2::HashStr64("items/m_health.wav"), { "mega health",  0xC0, 300, 200 } },
    // Powerups, keys, adrenaline, the bandolier, the ammo pack and the ancient head.
    { ps2::HashStr64("items/pkup.wav"),     { "special item", 0xC0, 300, 200 } },
};

// A timed powerup coming on: quad damage, invulnerability, the environment suit or
// the rebreather. See CheckPowerups.
constexpr RumbleEffect kPowerupRumble = { "powerup on", 0xFF, 500, 400 };

// Damage taken scales from the weakest rumble at 0 up to the strongest at
// kHeavyDamage and beyond: a direct rocket hit, a railgun slug.
constexpr int kHeavyDamage = 50;
constexpr int kDamageMinSpeed = 0x70;

RumbleEffect DamageEffect(int damage)
{
    const int severity = std::min(damage, kHeavyDamage);
    RumbleEffect effect = { "damage", 0, 0, 120 };
    effect.largeSpeed = static_cast<u8>(kDamageMinSpeed + (0xFF - kDamageMinSpeed) * severity / kHeavyDamage);
    effect.largeMs = static_cast<u16>(150 + 250 * severity / kHeavyDamage);
    return effect;
}

// ------------------------------------------------------------------------------------------------
// RumbleMixer
// ------------------------------------------------------------------------------------------------

// Overlaps the effects playing onto the two motors: the small one runs while any
// effect still wants it, the large one at the highest speed any running effect asks
// for. Effects are flat pulses, so the motor values only change as a pulse starts or
// ends - which keeps the IOP calls behind GamePad::SetMotors down to a few.
class RumbleMixer final
{
public:
    void Play(const RumbleEffect & effect, u32 nowMs);
    void Stop() { *this = RumbleMixer{}; }

    bool SmallOn(u32 nowMs) const { return Running(m_small, nowMs); }
    u8 LargeSpeed(u32 nowMs) const;

private:
    struct Pulse
    {
        u32 endMs = 0;
        u8  speed = 0; // 0 = slot unused. The small motor's pulse only uses 1.
    };

    // Plenty: effects last under a second, and a server frame starts a few at most.
    static constexpr int kMaxLargePulses = 8;

    // Wrap-safe ordering of two times on the millisecond clock.
    static bool Before(u32 a, u32 b) { return static_cast<s32>(a - b) < 0; }
    static bool Running(const Pulse & pulse, u32 nowMs) { return pulse.speed != 0 && Before(nowMs, pulse.endMs); }

    Pulse m_small;
    Pulse m_large[kMaxLargePulses];
};

void RumbleMixer::Play(const RumbleEffect & effect, u32 nowMs)
{
    if (effect.smallMs != 0)
    {
        const u32 endMs = nowMs + effect.smallMs;
        if (!Running(m_small, nowMs) || Before(m_small.endMs, endMs))
        {
            m_small = { endMs, 1 };
        }
    }

    if (effect.largeSpeed != 0 && effect.largeMs != 0)
    {
        // A free slot, or else the pulse closest to its end.
        Pulse * slot = &m_large[0];
        for (Pulse & pulse : m_large)
        {
            if (!Running(pulse, nowMs))
            {
                slot = &pulse;
                break;
            }
            if (Before(pulse.endMs, slot->endMs))
            {
                slot = &pulse;
            }
        }
        *slot = { nowMs + effect.largeMs, effect.largeSpeed };
    }
}

u8 RumbleMixer::LargeSpeed(u32 nowMs) const
{
    u8 speed = 0;
    for (const Pulse & pulse : m_large)
    {
        if (Running(pulse, nowMs) && pulse.speed > speed)
        {
            speed = pulse.speed;
        }
    }
    return speed;
}

// ------------------------------------------------------------------------------------------------
// State + helpers
// ------------------------------------------------------------------------------------------------

static const cvar_t * s_rumbleDebug = nullptr;
struct PlayerRumble
{
    ps2::input::GamePad * pad = nullptr;
    RumbleMixer mixer;
    const cvar_t * enabled = nullptr;
    const cvar_t * intensity = nullptr;
    bool padPresent = false;
};
static PlayerRumble s_players[2];

// P2 has no client frame over the wire. Compare the authoritative state
// exactly once per parsed server frame for hand grenades and powerup timers.
// Damage arrives separately from the real P2 server-side damage feedback.
static player_state_t s_secondLastState{};
static int s_secondLastServerFrame = -1;
static int s_secondLastServerCount = -1;
static bool s_secondPrimed = false;


Q_ALWAYS_INLINE u32 NowMs()
{
    return static_cast<u32>(Sys_Milliseconds());
}

float Gain(const PlayerRumble & player)
{
    const float value = player.intensity ? player.intensity->value : 1.0f;
    return std::isfinite(value) ? std::clamp(value, 0.0f, 1.0f) : 1.0f;
}

RumbleEffect ScaleEffect(const RumbleEffect & effect, float gain)
{
    RumbleEffect scaled = effect;
    // The large motor is variable-speed; the small motor is binary, so
    // intensity changes its pulse duration instead of sending invalid values.
    scaled.largeSpeed = static_cast<u8>(static_cast<float>(effect.largeSpeed) * gain + 0.5f);
    scaled.smallMs = static_cast<u16>(static_cast<float>(effect.smallMs) * gain + 0.5f);
    return scaled;
}

// A menu/load/paused game stops both independent mixers. A disabled P1
// controller must never suppress P2 feedback (or the other way round).
bool RumbleWanted(int player)
{
    const PlayerRumble & state = s_players[player];
    return state.pad != nullptr && state.enabled != nullptr &&
           state.enabled->value != 0.0f && Gain(state) > 0.0f &&
           cls.state == ca_active &&
           cls.key_dest == key_game &&
           cls.disable_screen == 0.0f &&
           cl_paused->value == 0.0f &&
           !cl.attractloop &&
           (player == 0 || SV_LocalCoopActive());
}

void ResetSecondHistory()
{
    s_secondPrimed = false;
    s_secondLastServerFrame = -1;
    s_secondLastServerCount = -1;
}

void StopPlayer(int player)
{
    PlayerRumble & state = s_players[player];
    state.mixer.Stop();
    // In solo mode the logical P1 is allowed to use connector 2. Never let
    // the inactive logical P2 stop a motor that presently belongs to P1.
    if (state.pad != nullptr &&
        (player == 0 || state.pad != s_players[0].pad))
        state.pad->SetMotors(false, 0);
    if (player == 1) ResetSecondHistory();
}

void Play(int player, const RumbleEffect & effect)
{
    PlayerRumble & state = s_players[player];
    const RumbleEffect scaled = ScaleEffect(effect, Gain(state));
    if (scaled.largeSpeed == 0 && scaled.smallMs == 0) return;
    if (s_rumbleDebug->value != 0.0f)
    {
        Com_Printf("Rumble P%d: %s - large motor %d for %d ms, small motor %d ms\n",
                   player + 1, scaled.name, scaled.largeSpeed, scaled.largeMs, scaled.smallMs);
    }
    state.mixer.Play(scaled, NowMs());
}

// Damage taken. STAT_FLASHES is only set on the frames the player got hurt (1 = in
// health, 2 = armor absorbed some), which a health drop alone can't tell apart from
// the mega health wearing off; the drops then give the amount.
void CheckDamage(const short * stats, const short * oldStats)
{
    const int flashes = stats[STAT_FLASHES];
    if (flashes == 0)
    {
        return;
    }

    int damage = std::max(oldStats[STAT_HEALTH] - stats[STAT_HEALTH], 0);
    if ((flashes & 2) != 0)
    {
        damage += std::max(oldStats[STAT_ARMOR] - stats[STAT_ARMOR], 0);
    }
    Play(0, DamageEffect(damage));
}

// A timed powerup coming on. The HUD timer only shows the powerup with the highest
// priority (G_SetStats, p_hud.c), so this sees its icon appear, or its timer jump
// back up when another of the same kind stacks onto it. The icon also changes when
// that powerup runs out and uncovers one still running, but only after the timer
// counted down to 0. One switched on beneath a higher-priority powerup doesn't show
// on the timer at all, and plays nothing.
void CheckPowerups(int player, const short * stats, const short * oldStats)
{
    const int icon = stats[STAT_TIMER_ICON];
    const int oldIcon = oldStats[STAT_TIMER_ICON];
    if (icon == 0)
    {
        return;
    }

    const bool cameOn = (icon != oldIcon) ? (oldIcon == 0 || oldStats[STAT_TIMER] > 0)
                                          : (stats[STAT_TIMER] > oldStats[STAT_TIMER]);
    if (cameOn)
    {
        Play(player, kPowerupRumble);
    }
}

// Hand grenades send no muzzle flash, so a throw is read off the view weapon: it
// steps off kGrenadeThrowFrame on the frame the grenade leaves the hand
// (Weapon_Grenade, p_weapon.c). A grenade held until it blows up skips that frame -
// and hurts, which rumbles as damage.
constexpr int kGrenadeThrowFrame = 12;

void CheckGrenadeThrow(int player, const player_state_t & state, const player_state_t & oldState)
{
    if (oldState.gunframe == kGrenadeThrowFrame &&
        state.gunframe == kGrenadeThrowFrame + 1 &&
        state.gunindex == oldState.gunindex &&
        std::strcmp(cl.configstrings[CS_MODELS + state.gunindex], "models/weapons/v_handgr/tris.md2") == 0)
    {
        Play(player, kGrenadeThrowRumble);
    }
}

} // namespace

namespace ps2::input {

// ------------------------------------------------------------------------------------------------
// InitRumble / UpdateRumble
// ------------------------------------------------------------------------------------------------

void InitRumble(GamePad & pad, GamePad & secondPad)
{
    in_rumble            = Cvar_Get("in_rumble",            "1", CVAR_ARCHIVE);
    in_rumble2           = Cvar_Get("in_rumble2",           "1", CVAR_ARCHIVE);
    in_rumble_intensity  = Cvar_Get("in_rumble_intensity",  "1", CVAR_ARCHIVE);
    in_rumble2_intensity = Cvar_Get("in_rumble2_intensity", "1", CVAR_ARCHIVE);
    s_rumbleDebug        = Cvar_Get("in_rumbledebug",       "0", 0);
    s_players[0].pad = &pad;
    s_players[0].enabled = in_rumble;
    s_players[0].intensity = in_rumble_intensity;
    s_players[1].pad = &secondPad;
    s_players[1].enabled = in_rumble2;
    s_players[1].intensity = in_rumble2_intensity;
}

void SelectRumblePad(GamePad & pad)
{
    if (s_players[0].pad == &pad) return;
    StopPlayer(0);
    if (s_players[1].pad == &pad) StopPlayer(1);
    s_players[0].pad = &pad;
    s_players[0].padPresent = pad.HasPad();
}

void UpdateRumble()
{
    const u32 nowMs = NowMs();
    for (int player = 0; player < 2; ++player)
    {
        PlayerRumble & state = s_players[player];
        const bool present = state.pad && state.pad->HasPad();
        // Clear any in-flight pulse on disconnect/reconnect, so a returning
        // physical controller never inherits another player's old effects.
        if (present != state.padPresent)
        {
            StopPlayer(player);
            state.padPresent = present;
        }

        bool small = false;
        u8 large = 0;
        if (RumbleWanted(player))
        {
            small = state.mixer.SmallOn(nowMs);
            large = state.mixer.LargeSpeed(nowMs);
        }
        else
        {
            StopPlayer(player);
        }
        if (state.pad && (player == 0 || state.pad != s_players[0].pad))
            state.pad->SetMotors(small, large);
    }
}

} // namespace ps2::input

extern "C" {

// ------------------------------------------------------------------------------------------------
// IN_Rumble* - the client's force feedback hooks (client/input.h)
// ------------------------------------------------------------------------------------------------

static void PlayWeapon(int player, int weapon)
{
    if (!RumbleWanted(player)) return;
    for (const WeaponRumble & entry : kWeaponRumbles)
    {
        if (entry.weapon == weapon)
        {
            Play(player, entry.effect);
            return;
        }
    }
}

void IN_RumbleMuzzleFlash(int weapon) { PlayWeapon(0, weapon); }
void IN_RumbleSecondMuzzleFlash(int weapon) { PlayWeapon(1, weapon); }

static void PlayItem(int player, const char * sound)
{
    if (!RumbleWanted(player)) return;
    const u64 soundHash = ps2::HashStr64(sound);
    for (const ItemSoundRumble & entry : kItemSoundRumbles)
    {
        if (entry.soundHash == soundHash)
        {
            Play(player, entry.effect);
            return;
        }
    }
}

void IN_RumbleItemSound(const char * sound) { PlayItem(0, sound); }
void IN_RumbleSecondItemSound(const char * sound) { PlayItem(1, sound); }

// Called directly from the actual second player's P_DamageFeedback before the
// authoritative per-frame damage accumulators are cleared.
void IN_RumbleSecondDamage(int damage)
{
    if (RumbleWanted(1) && damage > 0)
        Play(1, DamageEffect(damage));
}

void IN_RumbleFrame()
{
    if (RumbleWanted(0))
    {
        // Preserve the original P1 feedback exactly: only compare a valid
        // previous network frame (not level start, save/load, or dropped frames).
        const frame_t & oldFrame = cl.frames[(cl.frame.serverframe - 1) & UPDATE_MASK];
        if (oldFrame.valid && oldFrame.serverframe == cl.frame.serverframe - 1)
        {
            const player_state_t & state = cl.frame.playerstate;
            const player_state_t & oldState = oldFrame.playerstate;
            CheckDamage(state.stats, oldState.stats);
            CheckPowerups(0, state.stats, oldState.stats);
            CheckGrenadeThrow(0, state, oldState);
        }
    }

    // P2's feedback is independent even if P1 rumble was switched off.
    player_state_t second;
    if (!RumbleWanted(1) || !SV_LocalCoopState(&second, NULL))
    {
        ResetSecondHistory();
        return;
    }
    const int frame = cl.frame.serverframe;
    const int serverCount = cl.servercount;
    if (s_secondPrimed && s_secondLastServerCount == serverCount)
    {
        if (frame == s_secondLastServerFrame) return;
        if (frame == s_secondLastServerFrame + 1)
        {
            CheckPowerups(1, second.stats, s_secondLastState.stats);
            CheckGrenadeThrow(1, second, s_secondLastState);
        }
    }
    s_secondLastState = second;
    s_secondLastServerFrame = frame;
    s_secondLastServerCount = serverCount;
    s_secondPrimed = true;
}

void IN_RumbleStop()
{
    StopPlayer(0);
    StopPlayer(1);
}


} // extern "C"
