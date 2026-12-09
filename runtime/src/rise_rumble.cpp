// Monster Hunter Rise-style Dual-Motor HD Haptics Engine for Project Moga (MH3 Recomp).
//
// Synthesizes crisp, layered dual-frequency rumble (low-frequency bass motor + high-frequency
// tactile detail motor + optional Impulse Triggers) from live MH3 gameplay events:
//   - Weapon hitstop impacts scaled by dealt damage & weapon weight (light poke -> heavy GS/Hammer crunch)
//   - Bowgun recoil kicks & metallic reload clicks (with subtle right-trigger impulse)
//   - Greatsword / Hammer charge buildup & level-up tactile pulses
//   - Damage taken (chip -> knockback -> heavy/cart shockwave) & gentle potion heal wave
//   - Monster roars, footsteps, tremors, explosions & earthquakes (via camera shake + Em::Rumble)
//   - Evade/roll thumps, cliff landings, underwater dives, sharpening/gathering/carving ticks
//   - Native Wii rumble bridge (fishing rod tugs, pin struggles, event cues)
#include "rise_rumble.h"

#include "guest_call.h"
#include "memory.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <mutex>

namespace {

using Clock = std::chrono::steady_clock;

constexpr float kTwoPi = 6.28318530717958647692f;

// Guest constants & addresses (RMHP08)
enum : uint32_t {
    kMasterCheck     = 0x8026FE38u, // Pl_master_ck(PLW*) -> 1 for local player
    kGetMotionNo     = 0x8026A36Cu, // Get_motion_no(PLW*) -> u16
    kInEventDemo     = 0x8027BCACu, // (1) -> 1 during cutscenes
    kHammerChargeLvl = 0x802844D8u, // (PLW*) -> u8 live Hammer charge stage (0..3+, Focus-aware)
    kLocalPlwPtrAddr = 0x806C0148u, // global local PLW* (used by HUD & camera)
    kMonsterRumble   = 0x8066D178u, // Em::Rumble request block (+0x54 len, +0x58 em, +0x5C active, +0x60 kind)
};

// PLW offsets (verified from cheat_hunter.cpp, func_8028138C, func_80284430, func_802F1470, func_802F1724)
enum : uint32_t {
    kPlwWeaponType   = 0x002u, // u8: 0=GS, 1=SnS, 2=Hammer, 3=Lance, 4=LBG, 5=MBG, 6=HBG, 7=LS, 8=SA
    kPlwMode         = 0x009u, // u8: 3=underwater
    kPlwState        = 0x00Au, // u8: 0=idle/misc, 1=move, 2=evade, 4=weapon action, 5..7=hit/knockback, 8=down/cart
    kPlwSubState     = 0x00Cu, // u16
    kPlwWeaponOut    = 0x018u, // u8
    kPlwPosition     = 0x03Cu, // VEC3 (x, y, z)
    kPlwChargeTime   = 0x310u, // s16 live GS / Hammer charge timer (increments every tick while charging)
    kPlwChargeStage  = 0x312u, // u8 live GS charge stage (0..3, Focus-aware)
    kPlwSaPhialGauge = 0x36Cu, // s16 Switch Axe phial gauge (0..100)
    kPlwLsSpirit     = 0x384u, // s16 Long Sword spirit gauge (0..100)
    kPlwLsAuraLevel  = 0x386u, // u16 Long Sword spirit aura level (0..3: None/White/Yellow/Red)
    kPlwLsFullTime   = 0x468u, // s16 Long Sword full-gauge glow timer
};

// Camera work shake offsets (field_camera.cpp)
enum : uint32_t {
    kCamShakeEye    = 0xC4u, // VEC3
    kCamShakeTarget = 0xDCu, // VEC3
};

// Enemy work position
constexpr uint32_t kEnemyPosition = 0x188u;

inline bool InRam(uint32_t addr) noexcept {
    return (addr >= 0x80000000u && addr < 0x81800000u) ||
           (addr >= 0x90000000u && addr < 0x94000000u);
}

inline bool IsBowgun(uint8_t wt) noexcept {
    return wt >= 4u && wt <= 6u;
}

inline bool IsBowgunReloadSub(uint16_t sub) noexcept {
    return sub == 1u || sub == 2u || sub == 3u || sub == 14u || sub == 16u || sub == 17u;
}

inline bool IsBowgunShootSub(uint16_t sub) noexcept {
    if (sub >= 5u && sub <= 13u)
        return true;
    return sub == 20u || (sub >= 22u && sub <= 41u) || sub == 43u || sub == 45u || sub == 47u || sub == 49u;
}

inline float LevelScale(int level) noexcept {
    switch (level) {
    case 0: return 0.0f;
    case 1: return 0.78f;  // Suave (clearly felt, crisp)
    case 2: return 1.25f;  // Normal (strong MH Rise feel)
    case 3: return 1.85f;  // Fuerte (heavy full-power rumble)
    default: return 1.25f;
    }
}

inline float LevelDurationScale(int level) noexcept {
    switch (level) {
    case 1: return 1.00f;
    case 2: return 1.12f;
    case 3: return 1.28f;
    default: return 1.12f;
    }
}

inline float LevelMotorFloor(int level) noexcept {
    switch (level) {
    case 1: return 0.24f;
    case 2: return 0.36f;
    case 3: return 0.50f;
    default: return 0.36f;
    }
}

inline float ApplyMotorCurve(float raw, float master, float floorVal) noexcept {
    if (raw <= 0.03f || master <= 0.001f)
        return 0.0f;
    // Smoothly ramp out of 0 for low decaying tails (0.03..0.18) so motors never linger at
    // 50% floor strength after an attack finishes, while keeping mid/strong hits punchy.
    const float shaped = std::clamp(std::pow(std::clamp(raw, 0.0f, 1.0f), 0.72f) * master, 0.0f, 1.0f);
    const float fade = std::clamp((raw - 0.03f) / 0.15f, 0.0f, 1.0f);
    const float effFloor = floorVal * fade;
    return std::clamp(effFloor + (1.0f - effFloor) * shaped, 0.0f, 1.0f);
}

struct Voice {
    bool active = false;
    bool allowInMenu = false;
    Clock::time_point start{};
    float durationSec = 0.0f;
    float attackSec = 0.01f;
    float lowPeak = 0.0f;
    float highPeak = 0.0f;
    float trigLPeak = 0.0f;
    float trigRPeak = 0.0f;
    float modHz = 0.0f;       // >0 adds organic LFO rattle (roars / purrs)
    float modDepth = 0.0f;    // 0..1 modulation depth
    float decayPow = 1.6f;    // envelope curve sharpness (Rise feel = punchy attack + clean exponential tail)
};

constexpr size_t kMaxVoices = 16;

struct EngineState {
    std::mutex mtx;
    std::array<Voice, kMaxVoices> voices{};

    // Continuous signals (refreshed every game step, auto-expire if game pauses)
    float shakeLow = 0.0f;
    float shakeHigh = 0.0f;
    Clock::time_point shakeStamp{};

    // Continuous weapon charge / elemental discharge buildup hum (GS, Hammer, Switch Axe)
    float chargeLow = 0.0f;
    float chargeHigh = 0.0f;
    float chargeTrigR = 0.0f;
    Clock::time_point chargeStamp{};

    bool nativeMotor = false;
    Clock::time_point nativeStamp{};

    // Player edge-detection state (owned by game thread)
    uint32_t localPlw = 0;
    uint8_t prevMode = 0;
    uint8_t prevState = 0;
    uint16_t prevSub = 0;
    uint16_t prevMotion = 0;
    float prevPosX = 0.0f;
    float prevPosY = 0.0f;
    float prevPosZ = 0.0f;
    float prevVelY = 0.0f;

    // Exact MH3 weapon charge & gauge tracking
    int16_t prevChargeTime = 0;
    int chargeStage = 0;
    int peakChargeStage = 0;
    bool chargingActive = false;
    Clock::time_point lastChargeAdvance{};

    int16_t prevSaPhial = 100;
    int saDrainStreak = 0;
    int16_t prevLsSpirit = 0;
    uint16_t prevLsAuraTier = 0;
    int16_t prevLsFullTime = 0;
    Clock::time_point lastLsSlashStamp{};
    int lanceDashTick = 0;

    // Monster Em::Rumble edge detection
    uint8_t prevEmRumbleActive = 0;
    uint32_t prevEmRumbleWork = 0;
    uint8_t prevEmRumbleKind = 0;

    // Hit cooldown to avoid stacking 10 identical impulses on same frame (e.g. Pellet)
    Clock::time_point lastHitStamp{};
};

std::atomic<int> g_level{0}; // Default: 0 = Off (original Wii behavior)
EngineState g_eng;

void AddVoiceLocked(float low, float high, float durMs, float attackMs = 8.0f,
                    float decayPow = 1.7f, float modHz = 0.0f, float modDepth = 0.0f,
                    float trigL = 0.0f, float trigR = 0.0f, bool allowInMenu = false) noexcept {
    const auto now = Clock::now();
    size_t slot = 0;
    float oldestRem = 1e9f;

    for (size_t i = 0; i < kMaxVoices; ++i) {
        if (!g_eng.voices[i].active) {
            slot = i;
            break;
        }
        const float elapsed = std::chrono::duration<float>(now - g_eng.voices[i].start).count();
        const float rem = g_eng.voices[i].durationSec - elapsed;
        if (rem <= 0.0f) {
            slot = i;
            break;
        }
        if (rem < oldestRem) {
            oldestRem = rem;
            slot = i;
        }
    }

    Voice& v = g_eng.voices[slot];
    const float durScale = LevelDurationScale(g_level.load(std::memory_order_relaxed));
    v.active = true;
    v.allowInMenu = allowInMenu;
    v.start = now;
    v.durationSec = std::max(0.055f, durMs * durScale * 0.001f);
    v.attackSec = std::clamp(attackMs * 0.001f, 0.002f, v.durationSec * 0.25f);
    v.lowPeak = std::clamp(low, 0.0f, 1.0f);
    v.highPeak = std::clamp(high, 0.0f, 1.0f);
    v.trigLPeak = std::clamp(trigL, 0.0f, 1.0f);
    v.trigRPeak = std::clamp(trigR, 0.0f, 1.0f);
    v.modHz = modHz;
    v.modDepth = std::clamp(modDepth, 0.0f, 1.0f);
    v.decayPow = std::min(decayPow, 1.25f);
}

void PushPulse(float low, float high, float durMs, float attackMs = 6.0f,
               float decayPow = 1.8f, float modHz = 0.0f, float modDepth = 0.0f,
               float trigL = 0.0f, float trigR = 0.0f, bool allowInMenu = false) noexcept {
    if (g_level.load(std::memory_order_relaxed) <= 0)
        return;
    std::lock_guard<std::mutex> lock(g_eng.mtx);
    AddVoiceLocked(low, high, durMs, attackMs, decayPow, modHz, modDepth, trigL, trigR, allowInMenu);
}

void PollMonsterRoarRumble(uint32_t plw) noexcept {
    if (!Memory::Contains(kMonsterRumble + 0x64u, 4))
        return;

    const uint8_t active = Memory::Read8(kMonsterRumble + 0x5Cu);
    const uint32_t em = Memory::Read32(kMonsterRumble + 0x58u);
    const uint8_t kind = Memory::Read8(kMonsterRumble + 0x60u);
    const uint32_t length = Memory::Read32(kMonsterRumble + 0x54u);

    const bool rising = (active != 0u) &&
        (g_eng.prevEmRumbleActive == 0u || em != g_eng.prevEmRumbleWork || kind != g_eng.prevEmRumbleKind);
    g_eng.prevEmRumbleActive = active;
    g_eng.prevEmRumbleWork = em;
    g_eng.prevEmRumbleKind = kind;

    if (!rising || !InRam(plw))
        return;

    // Attenuate by distance between monster and local hunter
    float atten = 1.0f;
    if (InRam(em) && Memory::Contains(em + kEnemyPosition, 12)) {
        const float dx = Memory::ReadFloat32(em + kEnemyPosition + 0) - Memory::ReadFloat32(plw + kPlwPosition + 0);
        const float dy = Memory::ReadFloat32(em + kEnemyPosition + 4) - Memory::ReadFloat32(plw + kPlwPosition + 4);
        const float dz = Memory::ReadFloat32(em + kEnemyPosition + 8) - Memory::ReadFloat32(plw + kPlwPosition + 8);
        const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
        atten = std::clamp(1.18f - dist / 2800.0f, 0.20f, 1.0f);
    }

    // Roars / seismic slams: MH Rise signature swelling bass + high-freq vocal rattle
    const float durMs = std::clamp(float(length) * 38.0f, 360.0f, 1100.0f);
    PushPulse(1.00f * atten, 0.84f * atten, durMs, 45.0f, 1.15f, 18.0f, 0.25f, 0.55f * atten, 0.55f * atten);
}

} // namespace

namespace RiseRumble {

int GetLevel() noexcept {
    return g_level.load(std::memory_order_relaxed);
}

void SetLevel(int level) noexcept {
    const int clamped = std::clamp(level, 0, 3);
    g_level.store(clamped, std::memory_order_relaxed);
    if (clamped == 0) {
        std::lock_guard<std::mutex> lock(g_eng.mtx);
        for (auto& v : g_eng.voices)
            v.active = false;
        g_eng.shakeLow = 0.0f;
        g_eng.shakeHigh = 0.0f;
        g_eng.chargeLow = 0.0f;
        g_eng.chargeHigh = 0.0f;
        g_eng.chargeTrigR = 0.0f;
        g_eng.nativeMotor = false;
    }
}

void PlayPreviewPulse() noexcept {
    if (GetLevel() <= 0)
        return;
    // Punchy confirmation pulse scaled by current level (works inside Settings menu)
    PushPulse(0.86f, 0.92f, 220.0f, 6.0f, 1.15f, 0.0f, 0.0f, 0.65f, 0.65f, /*allowInMenu=*/true);
}

void OnWeaponHitMonster(uint32_t monster, int32_t dealtDamage) noexcept {
    if (GetLevel() <= 0 || dealtDamage <= 0 || !InRam(monster))
        return;

    // Only trigger weapon hitstop rumble if the local player is active and reasonably close
    // (or wielding a bowgun in the same area), preventing unrelated remote/small-monster hits.
    uint32_t plw = g_eng.localPlw;
    if (!InRam(plw) && Memory::Contains(kLocalPlwPtrAddr, 4))
        plw = Memory::Read32(kLocalPlwPtrAddr);
    if (!InRam(plw))
        return;

    const uint8_t wt = Memory::Read8(plw + kPlwWeaponType);
    const bool bowgun = IsBowgun(wt);
    const uint8_t weaponOut = Memory::Read8(plw + kPlwWeaponOut);

    if (Memory::Contains(monster + kEnemyPosition, 12) && Memory::Contains(plw + kPlwPosition, 12)) {
        const float dx = Memory::ReadFloat32(monster + kEnemyPosition + 0) - Memory::ReadFloat32(plw + kPlwPosition + 0);
        const float dy = Memory::ReadFloat32(monster + kEnemyPosition + 4) - Memory::ReadFloat32(plw + kPlwPosition + 4);
        const float dz = Memory::ReadFloat32(monster + kEnemyPosition + 8) - Memory::ReadFloat32(plw + kPlwPosition + 8);
        const float distSq = dx * dx + dy * dy + dz * dz;
        const float maxDist = bowgun ? 3400.0f : (weaponOut ? 1150.0f : 1800.0f);
        if (distSq > maxDist * maxDist)
            return;
    }

    const auto now = Clock::now();
    {
        std::lock_guard<std::mutex> lock(g_eng.mtx);
        // Prevent pellet/pierce multi-hit same-frame spam from clipping both motors
        const float dtMs = std::chrono::duration<float, std::milli>(now - g_eng.lastHitStamp).count();
        if (dtMs < 24.0f)
            return;
        g_eng.lastHitStamp = now;
    }

    // MH Rise weapon hitstop signature: heavier weapons add low-end weight,
    // higher damage scales duration & dual-motor punch smoothly.
    const bool heavyWeapon = (wt == 0u || wt == 2u || wt == 8u); // GS, Hammer, Switch Axe
    const float weightBoost = heavyWeapon ? 1.15f : (bowgun ? 0.78f : 1.0f);

    if (dealtDamage >= 110) {
        // Massive hitstop slam (GS Lv3, Hammer Golfswing, Barrel Bomb, Wyvernfire)
        PushPulse(1.00f, 1.00f, 260.0f, 4.0f, 1.15f, 0.0f, 0.0f, 0.75f, 0.85f);
    } else if (dealtDamage >= 50) {
        // Strong weak-spot crunch
        const float t = std::clamp((float(dealtDamage) - 50.0f) / 60.0f, 0.0f, 1.0f);
        PushPulse(std::min(1.0f, (0.86f + 0.14f * t) * weightBoost),
                  std::min(1.0f, 0.88f + 0.12f * t),
                  175.0f + 55.0f * t, 4.0f, 1.15f, 0.0f, 0.0f, 0.45f, 0.55f);
    } else if (dealtDamage >= 18) {
        // Medium crisp slash / thrust / heavy shot
        const float t = std::clamp((float(dealtDamage) - 18.0f) / 32.0f, 0.0f, 1.0f);
        PushPulse(std::min(1.0f, (0.64f + 0.24f * t) * weightBoost),
                  std::min(1.0f, 0.72f + 0.20f * t),
                  130.0f + 40.0f * t, 4.0f, 1.20f);
    } else {
        // Light crisp poke / rapid shot
        PushPulse(std::min(1.0f, 0.44f * weightBoost), 0.62f, 105.0f, 4.0f, 1.25f);
    }
}

void OnPlayerHealthChange(uint32_t plw, int16_t deltaHp, int16_t newHp) noexcept {
    if (GetLevel() <= 0 || !InRam(plw))
        return;

    if (deltaHp < 0) {
        const int32_t dmg = -int32_t(deltaHp);
        // Ignore 1 HP climate / poison ticks so controller doesn't buzz annoyingly in Volcano
        if (dmg <= 2 && newHp > 0)
            return;

        if (newHp <= 0) {
            // Cart / faint shockwave
            PushPulse(1.00f, 1.00f, 460.0f, 8.0f, 1.10f, 14.0f, 0.20f, 0.90f, 0.90f);
        } else if (dmg >= 40) {
            // Heavy launch / big monster hit
            PushPulse(1.00f, 0.96f, 320.0f, 5.0f, 1.15f, 0.0f, 0.0f, 0.80f, 0.80f);
        } else if (dmg >= 15) {
            // Medium hit / knockback
            const float t = std::clamp((float(dmg) - 15.0f) / 25.0f, 0.0f, 1.0f);
            PushPulse(0.82f + 0.18f * t, 0.78f + 0.18f * t, 200.0f + 75.0f * t, 5.0f, 1.20f, 0.0f, 0.0f, 0.50f, 0.50f);
        } else {
            // Chip damage / guard chip / small monster nibble
            PushPulse(0.58f, 0.70f, 135.0f, 4.0f, 1.25f);
        }
    } else if (deltaHp >= 15) {
        // Potion / Mega Potion / Lifepowder heal: subtle warm rising shimmer
        PushPulse(0.28f, 0.46f, 150.0f, 30.0f, 1.25f);
    }
}

void StepPlayer(CpuContext* ctx, uint32_t plw) {
    if (!InRam(plw))
        return;

    GuestFrame frame(ctx, 0x20);
    GuestCall game{ctx};

    if (game.Call<kMasterCheck>({plw}) != 1)
        return;

    g_eng.localPlw = plw;

    if (GetLevel() <= 0 || game.Call<kInEventDemo>({1}) == 1) {
        g_eng.chargingActive = false;
        g_eng.chargeStage = 0;
        g_eng.peakChargeStage = 0;
        g_eng.saDrainStreak = 0;
        g_eng.lanceDashTick = 0;
        std::lock_guard<std::mutex> lock(g_eng.mtx);
        g_eng.chargeLow = 0.0f;
        g_eng.chargeHigh = 0.0f;
        g_eng.chargeTrigR = 0.0f;
        return;
    }

    PollMonsterRoarRumble(plw);

    const uint8_t wt = Memory::Read8(plw + kPlwWeaponType);
    const uint8_t mode = Memory::Read8(plw + kPlwMode);
    const uint8_t state = Memory::Read8(plw + kPlwState);
    const uint16_t sub = Memory::Read16(plw + kPlwSubState);
    const uint16_t motion = uint16_t(game.Call<kGetMotionNo>({plw}) & 0xFFFFu);
    const float posX = Memory::ReadFloat32(plw + kPlwPosition + 0u);
    const float posY = Memory::ReadFloat32(plw + kPlwPosition + 4u);
    const float posZ = Memory::ReadFloat32(plw + kPlwPosition + 8u);
    const float velY = posY - g_eng.prevPosY;
    const float horizSpeed = std::sqrt((posX - g_eng.prevPosX) * (posX - g_eng.prevPosX) +
                                       (posZ - g_eng.prevPosZ) * (posZ - g_eng.prevPosZ));

    const bool stateChanged = (state != g_eng.prevState || sub != g_eng.prevSub);
    const bool motionChanged = (motion != g_eng.prevMotion);

    // 1. Evade / Roll / Sidestep / Swim-dodge start: grounded MH Rise thump
    if (state == 2u && g_eng.prevState != 2u) {
        PushPulse(0.38f, 0.28f, 95.0f, 4.0f, 1.25f);
    }

    // 2. Underwater dive transition
    if (mode == 3u && g_eng.prevMode != 3u) {
        PushPulse(0.55f, 0.36f, 170.0f, 14.0f, 1.20f);
    }

    // 3. Cliff / jump landing thump (fast downward velocity suddenly halts on land)
    if (mode != 3u && g_eng.prevVelY < -14.0f && velY > -2.0f) {
        const float fallForce = std::clamp((-g_eng.prevVelY - 14.0f) / 22.0f, 0.0f, 1.0f);
        PushPulse(0.48f + 0.38f * fallForce, 0.32f + 0.28f * fallForce, 115.0f + 55.0f * fallForce, 4.0f, 1.25f);
    }

    // 4. Guard block impact / knockback (state 5..7 while guarding or flinched)
    if ((state == 5u || state == 6u) && g_eng.prevState != state) {
        if (Memory::Read8(plw + kPlwWeaponOut) == 1u && (wt == 0u || wt == 1u || wt == 3u || wt == 6u)) {
            // Crisp shield clang + bass absorb
            PushPulse(0.86f, 1.00f, 175.0f, 4.0f, 1.20f, 0.0f, 0.0f, 0.70f, 0.45f);
        }
    }

    // 5. Bowgun shooting & reload tactile feedback (MH Rise gunner feel!)
    if (IsBowgun(wt) && state == 4u && stateChanged) {
        if (IsBowgunShootSub(sub)) {
            const bool heavyShot = (wt == 6u || sub == 7u || sub == 10u || sub == 13u || sub == 25u || sub >= 43u);
            if (heavyShot) {
                PushPulse(0.88f, 0.96f, 165.0f, 4.0f, 1.20f, 0.0f, 0.0f, 0.35f, 1.00f);
            } else {
                PushPulse(0.56f, 0.74f, 115.0f, 4.0f, 1.25f, 0.0f, 0.0f, 0.20f, 0.72f);
            }
        } else if (IsBowgunReloadSub(sub)) {
            // Crisp metallic chamber/reload click
            PushPulse(0.30f, 0.54f, 88.0f, 4.0f, 1.25f, 0.0f, 0.0f, 0.0f, 0.35f);
        } else if (sub == 4u || sub == 15u) {
            // Dry-fire empty click
            PushPulse(0.18f, 0.44f, 70.0f, 3.0f, 1.25f);
        }
    }

    // 6. Great Sword (wt=0) & Hammer (wt=2) EXACT charge buildup & level-up flash rumble!
    // Uses MH3's real PLW charge counter (+0x310) & Focus-aware stage (+0x312 / 0x802844D8),
    // covering Normal Charge, Strong Charge, Draw Charge, Walking Charge & Underwater Charge.
    const auto now = Clock::now();
    float curChargeLow = 0.0f;
    float curChargeHigh = 0.0f;
    float curChargeTrigR = 0.0f;

    if (wt == 0u || wt == 2u) {
        const int16_t chargeTime = int16_t(Memory::Read16(plw + kPlwChargeTime));
        const bool advanced = (chargeTime > g_eng.prevChargeTime && chargeTime > 0 && chargeTime < 1000);
        const bool hammerHeldAtCap = (wt == 2u && chargeTime >= 999 && g_eng.chargingActive);

        if (advanced || hammerHeldAtCap) {
            g_eng.lastChargeAdvance = now;
            if (!g_eng.chargingActive) {
                // Initial tactile latch when beginning to hold charge
                g_eng.chargingActive = true;
                g_eng.chargeStage = 0;
                g_eng.peakChargeStage = 0;
                PushPulse(0.32f, 0.42f, 80.0f, 4.0f, 1.25f, 0.0f, 0.0f, 0.0f, 0.25f);
            }

            int liveStage = 0;
            if (wt == 0u) {
                liveStage = int(Memory::Read8(plw + kPlwChargeStage));
            } else {
                liveStage = std::min(3, int(game.Call<kHammerChargeLvl>({plw}) & 0xFFu));
            }

            // Continuous rising MH Rise tension rumble while holding charge!
            const float progress = std::clamp(float(chargeTime) / 72.0f, 0.0f, 1.0f);
            const float stageBoost = std::clamp(float(std::min(liveStage, 3)) / 3.0f, 0.0f, 1.0f);
            const float intensity = std::max(progress, stageBoost);
            curChargeLow   = 0.28f + 0.56f * intensity;
            curChargeHigh  = 0.32f + 0.56f * intensity;
            curChargeTrigR = 0.22f + 0.60f * intensity;

            // Exact charge level-up flash pulse (Lv1, Lv2, Lv3 — and GS overcharge warning at stage 4)
            if (liveStage > g_eng.chargeStage) {
                g_eng.chargeStage = liveStage;
                g_eng.peakChargeStage = std::max(g_eng.peakChargeStage, liveStage);
                if (liveStage == 1) {
                    PushPulse(0.64f, 0.78f, 130.0f, 4.0f, 1.20f, 0.0f, 0.0f, 0.25f, 0.55f);
                } else if (liveStage == 2) {
                    PushPulse(0.84f, 0.92f, 165.0f, 4.0f, 1.15f, 0.0f, 0.0f, 0.45f, 0.75f);
                } else if (liveStage == 3) {
                    // Peak Lv3 Max Charge resonant shockwave!
                    PushPulse(1.00f, 1.00f, 225.0f, 4.0f, 1.10f, 0.0f, 0.0f, 0.70f, 0.95f);
                } else {
                    // Overcharge release warning shudder
                    PushPulse(0.75f, 0.60f, 150.0f, 4.0f, 1.20f);
                }
            }
        } else if (g_eng.chargingActive) {
            const float idleMs = std::chrono::duration<float, std::milli>(now - g_eng.lastChargeAdvance).count();
            const bool resetNow = (chargeTime == 0 || chargeTime < g_eng.prevChargeTime);
            if (!resetNow && idleMs < 105.0f) {
                // Bridge 60 FPS intermediate frames cleanly between 30 Hz charge ticks
                const float progress = std::clamp(float(chargeTime) / 72.0f, 0.0f, 1.0f);
                const float stageBoost = std::clamp(float(std::min(g_eng.chargeStage, 3)) / 3.0f, 0.0f, 1.0f);
                const float intensity = std::max(progress, stageBoost);
                curChargeLow   = 0.28f + 0.56f * intensity;
                curChargeHigh  = 0.32f + 0.56f * intensity;
                curChargeTrigR = 0.22f + 0.60f * intensity;
            } else {
                // Charge released (swing!) or cancelled
                if (g_eng.peakChargeStage >= 1 && state == 4u) {
                    const float p = std::clamp(float(std::min(g_eng.peakChargeStage, 3)) / 3.0f, 0.33f, 1.0f);
                    PushPulse(0.45f + 0.45f * p, 0.40f + 0.45f * p, 110.0f + 55.0f * p, 4.0f, 1.20f);
                }
                g_eng.chargingActive = false;
                g_eng.chargeStage = 0;
                g_eng.peakChargeStage = 0;
            }
        }
        g_eng.prevChargeTime = chargeTime;
    } else {
        g_eng.chargingActive = false;
        g_eng.chargeStage = 0;
        g_eng.peakChargeStage = 0;
        g_eng.prevChargeTime = 0;
    }

    // 7. Switch Axe (wt=8) Elemental Discharge overload rattle, Finisher Explosion & Manual Reload
    if (wt == 8u) {
        const int16_t phial = int16_t(Memory::Read16(plw + kPlwSaPhialGauge));
        const int32_t dPhial = int32_t(phial) - int32_t(g_eng.prevSaPhial);
        if (state == 4u && dPhial < 0) {
            if (dPhial <= -14) {
                // Elemental Discharge Finisher Explosion!
                PushPulse(1.00f, 1.00f, 290.0f, 4.0f, 1.10f, 18.0f, 0.20f, 0.80f, 0.90f);
                g_eng.saDrainStreak = 0;
            } else {
                g_eng.saDrainStreak = std::min(g_eng.saDrainStreak + 2, 24);
                if (dPhial <= -4) {
                    // Sword mode phial surge / discharge burst tick
                    PushPulse(0.50f, 0.74f, 100.0f, 4.0f, 1.25f, 0.0f, 0.0f, 0.25f, 0.45f);
                }
            }
        } else if (dPhial >= 24) {
            // Manual Phial Reload mechanical clunk
            PushPulse(0.56f, 0.82f, 140.0f, 5.0f, 1.20f, 0.0f, 0.0f, 0.30f, 0.50f);
            g_eng.saDrainStreak = 0;
        } else if (g_eng.saDrainStreak > 0) {
            --g_eng.saDrainStreak;
        }
        if (state == 4u && g_eng.saDrainStreak >= 3) {
            const float build = std::clamp(float(g_eng.saDrainStreak) / 14.0f, 0.35f, 1.0f);
            curChargeLow   = std::max(curChargeLow,   0.45f * build);
            curChargeHigh  = std::max(curChargeHigh,  0.88f * build);
            curChargeTrigR = std::max(curChargeTrigR, 0.70f * build);
        }
        g_eng.prevSaPhial = phial;
    } else {
        g_eng.saDrainStreak = 0;
    }

    // 8. Long Sword (wt=7) Spirit Aura Level-Up (White/Yellow/Red) & Spirit Blade slashes
    // Verified from func_8027492C & func_8027CAAC: plw+0x386 is 0..100 (0=None, 1..40=White,
    // 41..80=Yellow, 81..100=Red), and Spirit Roundslash adds +40 & sets fullTime (+0x468) = 900.
    if (wt == 7u) {
        const int16_t spirit = int16_t(Memory::Read16(plw + kPlwLsSpirit));
        const int16_t auraRaw = int16_t(Memory::Read16(plw + kPlwLsAuraLevel));
        const uint16_t auraTier = (auraRaw > 80) ? 3u : ((auraRaw > 40) ? 2u : ((auraRaw > 0) ? 1u : 0u));
        const int16_t fullTime = int16_t(Memory::Read16(plw + kPlwLsFullTime));
        const float lsSlashGapMs = std::chrono::duration<float, std::milli>(now - g_eng.lastLsSlashStamp).count();

        if (auraTier > g_eng.prevLsAuraTier) {
            const float lvl = float(auraTier) / 3.0f;
            PushPulse(0.70f + 0.28f * lvl, 0.85f + 0.15f * lvl, 180.0f, 5.0f, 1.20f, 0.0f, 0.0f, 0.40f, 0.60f);
            g_eng.lastLsSlashStamp = now;
        } else if (fullTime > 850 && g_eng.prevLsFullTime <= 0 && lsSlashGapMs > 120.0f) {
            PushPulse(0.50f, 0.74f, 130.0f, 5.0f, 1.25f);
            g_eng.lastLsSlashStamp = now;
        } else if (state == 4u && (int32_t(spirit) - int32_t(g_eng.prevLsSpirit)) <= -8 && lsSlashGapMs > 120.0f) {
            PushPulse(0.44f, 0.68f, 90.0f, 4.0f, 1.25f);
            g_eng.lastLsSlashStamp = now;
        }
        g_eng.prevLsSpirit = spirit;
        g_eng.prevLsAuraTier = auraTier;
        g_eng.prevLsFullTime = fullTime;
    }

    // 9. Lance (wt=3) Dash Charge rhythmic galloping ground rumble
    if (wt == 3u && state == 4u && horizSpeed > 15.0f && horizSpeed < 120.0f) {
        g_eng.lanceDashTick += 1;
        curChargeLow  = std::max(curChargeLow,  0.34f);
        curChargeHigh = std::max(curChargeHigh, 0.22f);
        if ((g_eng.lanceDashTick % 7) == 1) {
            PushPulse(0.56f, 0.40f, 88.0f, 4.0f, 1.25f);
        }
    } else {
        g_eng.lanceDashTick = 0;
    }

    // Publish continuous weapon charge/buildup hum (thread-safe for controller_host.cpp)
    {
        std::lock_guard<std::mutex> lock(g_eng.mtx);
        g_eng.chargeLow   = curChargeLow;
        g_eng.chargeHigh  = curChargeHigh;
        g_eng.chargeTrigR = curChargeTrigR;
        if (curChargeLow > 0.01f || curChargeHigh > 0.01f) {
            g_eng.chargeStamp = now;
        }
    }

    // 10. Gathering, Mining, Bug-netting, Carving & Sharpening (tactile clicks)
    if (motionChanged && state == 0u) {
        // Common MH3 whetstone/gather/carve/mine motions (land & water)
        if (motion == 314u || motion == 315u || motion == 320u || motion == 321u ||
            motion == 322u || motion == 323u || motion == 324u || motion == 325u) {
            PushPulse(0.34f, 0.56f, 92.0f, 4.0f, 1.25f);
        }
    }

    g_eng.prevMode = mode;
    g_eng.prevState = state;
    g_eng.prevSub = sub;
    g_eng.prevMotion = motion;
    g_eng.prevPosX = posX;
    g_eng.prevPosY = posY;
    g_eng.prevPosZ = posZ;
    g_eng.prevVelY = velY;
}

void StepCameraShake(uint32_t cam) noexcept {
    if (GetLevel() <= 0 || !InRam(cam) || !Memory::Contains(cam + kCamShakeTarget + 8u, 4))
        return;

    const float ex = Memory::ReadFloat32(cam + kCamShakeEye + 0u);
    const float ey = Memory::ReadFloat32(cam + kCamShakeEye + 4u);
    const float ez = Memory::ReadFloat32(cam + kCamShakeEye + 8u);
    const float tx = Memory::ReadFloat32(cam + kCamShakeTarget + 0u);
    const float ty = Memory::ReadFloat32(cam + kCamShakeTarget + 4u);
    const float tz = Memory::ReadFloat32(cam + kCamShakeTarget + 8u);

    const float magE = std::sqrt(ex * ex + ey * ey + ez * ez);
    const float magT = std::sqrt(tx * tx + ty * ty + tz * tz);
    const float mag = std::max(magE, magT);

    // Threshold ~0.8 cm captures monster footsteps, tremors, roars, and bombs with solid punch.
    float norm = 0.0f;
    if (mag > 0.8f) {
        norm = std::clamp((mag - 0.8f) / 15.0f, 0.0f, 1.0f);
    }

    std::lock_guard<std::mutex> lock(g_eng.mtx);
    // Smooth attack / crisp release so camera shake rumble stops cleanly right after the shake ends
    const float targetLow = norm * 1.00f;
    const float targetHigh = norm * 0.82f;
    g_eng.shakeLow = (targetLow > g_eng.shakeLow) ? targetLow : (g_eng.shakeLow * 0.70f + targetLow * 0.30f);
    g_eng.shakeHigh = (targetHigh > g_eng.shakeHigh) ? targetHigh : (g_eng.shakeHigh * 0.68f + targetHigh * 0.32f);
    if (g_eng.shakeLow < 0.04f) g_eng.shakeLow = 0.0f;
    if (g_eng.shakeHigh < 0.04f) g_eng.shakeHigh = 0.0f;
    g_eng.shakeStamp = Clock::now();
}

void StepNativeRumble(bool motorActive, int8_t stepsLeft) noexcept {
    if (GetLevel() <= 0)
        return;
    std::lock_guard<std::mutex> lock(g_eng.mtx);
    g_eng.nativeMotor = motorActive && (stepsLeft > 0);
    g_eng.nativeStamp = Clock::now();
}

MotorSample SampleMotors(bool menuOpen) noexcept {
    MotorSample out{};
    const int level = GetLevel();
    const float master = LevelScale(level);
    if (master <= 0.001f)
        return out;
    const float floorVal = LevelMotorFloor(level);

    const auto now = Clock::now();
    float low = 0.0f;
    float high = 0.0f;
    float trigL = 0.0f;
    float trigR = 0.0f;

    {
        std::lock_guard<std::mutex> lock(g_eng.mtx);

        // 1. Mix active layered tactile voices (attack -> full-power sustain hold -> release)
        for (auto& v : g_eng.voices) {
            if (!v.active)
                continue;
            const float elapsed = std::chrono::duration<float>(now - v.start).count();
            if (elapsed >= v.durationSec) {
                v.active = false;
                continue;
            }
            if (menuOpen && !v.allowInMenu)
                continue;

            const float holdEnd = std::max(v.attackSec, v.durationSec * 0.48f);
            float env = 1.0f;
            if (elapsed < v.attackSec) {
                env = elapsed / v.attackSec;
            } else if (elapsed <= holdEnd) {
                env = 1.0f; // Full-power sustain plateau so physical ERM motors spin up completely
            } else {
                const float remNorm = std::clamp(1.0f - (elapsed - holdEnd) / std::max(0.001f, v.durationSec - holdEnd), 0.0f, 1.0f);
                env = std::pow(remNorm, v.decayPow);
            }

            if (v.modHz > 0.0f && v.modDepth > 0.0f) {
                const float wave = 0.5f + 0.5f * std::sin(kTwoPi * v.modHz * elapsed);
                env *= (1.0f - v.modDepth) + v.modDepth * wave;
            }

            // Soft additive blend so layered pulses hit harder without harsh clipping
            low = std::min(1.0f, std::max(low, v.lowPeak * env) + 0.30f * std::min(low, v.lowPeak * env));
            high = std::min(1.0f, std::max(high, v.highPeak * env) + 0.30f * std::min(high, v.highPeak * env));
            trigL = std::max(trigL, v.trigLPeak * env);
            trigR = std::max(trigR, v.trigRPeak * env);
        }

        // 2. Mix continuous camera shake, weapon charge buildup, and native Wii rumble in gameplay
        if (!menuOpen) {
            const float shakeAge = std::chrono::duration<float>(now - g_eng.shakeStamp).count();
            if (shakeAge < 0.11f && (g_eng.shakeLow > 0.01f || g_eng.shakeHigh > 0.01f)) {
                low = std::max(low, g_eng.shakeLow);
                high = std::max(high, g_eng.shakeHigh);
            }

            // Continuous rising charge hum (GS, Hammer, Switch Axe Elemental Discharge, Lance Dash)
            const float chargeAge = std::chrono::duration<float>(now - g_eng.chargeStamp).count();
            if (chargeAge < 0.12f && (g_eng.chargeLow > 0.01f || g_eng.chargeHigh > 0.01f)) {
                const float tSec = std::chrono::duration<float>(now.time_since_epoch()).count();
                const float throb = 0.86f + 0.14f * std::sin(kTwoPi * 18.0f * tSec);
                low   = std::max(low,   g_eng.chargeLow * throb);
                high  = std::max(high,  g_eng.chargeHigh * throb);
                trigR = std::max(trigR, g_eng.chargeTrigR * throb);
            }

            // 3. Bridge native Wii motor pulses (fishing rod bite tug, pin struggle, etc.)
            const float natAge = std::chrono::duration<float>(now - g_eng.nativeStamp).count();
            if (g_eng.nativeMotor && natAge < 0.14f) {
                low = std::max(low, 0.58f);
                high = std::max(high, 0.80f);
            }
        }
    }

    out.lowFreq      = uint16_t(std::lround(ApplyMotorCurve(low,   master, floorVal) * 65535.0f));
    out.highFreq     = uint16_t(std::lround(ApplyMotorCurve(high,  master, floorVal) * 65535.0f));
    out.triggerLeft  = uint16_t(std::lround(ApplyMotorCurve(trigL, master, floorVal * 0.7f) * 65535.0f));
    out.triggerRight = uint16_t(std::lround(ApplyMotorCurve(trigR, master, floorVal * 0.7f) * 65535.0f));
    return out;
}

} // namespace RiseRumble
