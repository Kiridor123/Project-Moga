// Monster Hunter Wilds-style HUD state capture and animation engine (RMHP08).
#include "wilds_hud.h"

#include "memory.h"
#include "target_camera.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <mutex>

namespace {

// Verified RMHP08 PLW offsets (from hud_draw.cpp, func_802E8004, func_802F1308,
// func_802785F4, func_802786D8, func_80276880, cheat_data.cpp).
constexpr uint32_t kPlwWeaponType    = 0x002u; // u8: 0=GS,1=SnS,2=Ham,3=Lan,4..6=BG,7=LS,8=SA
constexpr uint32_t kPlwFieldState    = 0x009u; // u8: 3 = underwater
constexpr uint32_t kPlwWeaponDrawn   = 0x018u; // u8: nonzero when weapon drawn
constexpr uint32_t kPlwHealth        = 0x370u; // s16
constexpr uint32_t kPlwMaxHealth     = 0x372u; // s16
constexpr uint32_t kPlwRedHealth     = 0x376u; // s16 recoverable red gauge
constexpr uint32_t kPlwStamina       = 0x378u; // s16 (0..900)
constexpr uint32_t kPlwMaxStamina    = 0x37Au; // s16 (0..900)
constexpr uint32_t kPlwOxygen        = 0x37Eu; // u16 current air
constexpr uint32_t kPlwMaxOxygen     = 0x380u; // u16 max air
constexpr uint32_t kPlwLifeDrain     = 0x3ACu; // u16
constexpr uint32_t kPlwConditionMask = 0x3DCu; // u32 (0x300 = sharpness glow/buff)
constexpr uint32_t kPlwPoison        = 0x3EAu; // u16
constexpr uint32_t kPlwDashJuice     = 0x412u; // s16 > 0 = infinite stamina
constexpr uint32_t kPlwSharpPattern  = 0x56Au; // u8 sharpness pattern row index
constexpr uint32_t kPlwSharpTier     = 0x56Bu; // u8 0=Red..6=Purple
constexpr uint32_t kPlwSharpCur      = 0x56Cu; // s16 current sharpness points
constexpr uint32_t kPlwSharpMax      = 0x56Eu; // s16 max sharpness points

// Pointer table to per-weapon sharpness threshold rows (7 x s16 = 14 bytes/row),
// verified from func_802785F4 (0x805C0000 + 1896 = 0x805C0768).
constexpr uint32_t kSharpnessTablePtrs = 0x805C0768u;

bool InRam(uint32_t addr) {
    return (addr >= 0x80000000u && addr < 0x81800000u) ||
           (addr >= 0x90000000u && addr < 0x94000000u);
}

std::atomic<bool> g_enabled{false};
std::mutex g_mutex;

using Clock = std::chrono::steady_clock;

struct InternalState {
    WildsHud::Snapshot snap{};
    bool hasPrevSample = false;
    int prevHp = 100;
    int prevSharpCur = 0;
    int prevSharpTier = 3;
    float recentCombatTimer = 0.0f;
    Clock::time_point lastGameUpdate{};
    Clock::time_point lastAnimStep{};
    Clock::time_point startTime = Clock::now();
};

InternalState g_state;

float ComputeSharpnessFill(uint8_t weaponType, uint8_t patternId, int tier, int curPts, int maxPts) {
    if (weaponType >= 9u) return 1.0f;
    tier = std::clamp(tier, 0, 6);

    const uint32_t tablePtr = Memory::Read32(kSharpnessTablePtrs + uint32_t(weaponType) * 4u);
    if (InRam(tablePtr)) {
        const uint32_t rowAddr = tablePtr + uint32_t(patternId) * 14u;
        if (InRam(rowAddr) && InRam(rowAddr + 12u)) {
            int thresholds[7];
            for (int i = 0; i < 7; ++i) {
                thresholds[i] = int(int16_t(Memory::Read16(rowAddr + uint32_t(i) * 2u)));
            }
            const int lo = (tier == 0) ? 0 : std::max(0, thresholds[tier - 1]);
            int hi = thresholds[tier];
            if (maxPts > lo && maxPts < hi) {
                hi = maxPts;
            }
            if (curPts > hi) {
                hi = curPts;
            }
            const int span = hi - lo;
            if (span > 0) {
                return std::clamp(float(curPts - lo) / float(span), 0.0f, 1.0f);
            }
        }
    }

    // Fallback ratio if sharpness table isn't populated yet
    if (maxPts > 0) {
        return std::clamp(float(curPts) / float(maxPts), 0.0f, 1.0f);
    }
    return 1.0f;
}

} // namespace

namespace WildsHud {

bool IsEnabled() {
    return g_enabled.load(std::memory_order_relaxed);
}

void SetEnabled(bool enabled) {
    g_enabled.store(enabled, std::memory_order_relaxed);
    if (!enabled) {
        HideNow();
    }
}

void HideNow() {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_state.snap.visible = false;
}

void UpdateFromGameHud(uint32_t plw,
                       float hudScaleX,
                       float screenW, float screenH,
                       int16_t hpX, int16_t hpY,
                       int16_t stamX, int16_t stamY,
                       int16_t sharpX, int16_t sharpY,
                       int16_t oxyX, int16_t oxyY) {
    if (!IsEnabled() || !InRam(plw)) {
        HideNow();
        return;
    }

    const uint8_t weaponType = Memory::Read8(plw + kPlwWeaponType);
    const bool isBowgun = (weaponType >= 4u && weaponType <= 6u);
    const bool underwater = (Memory::Read8(plw + kPlwFieldState) == 3u);
    const bool weaponDrawn = (Memory::Read8(plw + kPlwWeaponDrawn) != 0u);

    const int rawHp    = int(int16_t(Memory::Read16(plw + kPlwHealth)));
    const int rawMaxHp = int(int16_t(Memory::Read16(plw + kPlwMaxHealth)));
    const int rawRedHp = int(int16_t(Memory::Read16(plw + kPlwRedHealth)));

    const int maxHp = std::clamp(rawMaxHp > 0 ? rawMaxHp : 100, 1, 200);
    const int hp    = std::clamp(rawHp, 0, maxHp);
    const int redHp = std::clamp(rawRedHp, 0, maxHp);

    const int rawStam    = int(int16_t(Memory::Read16(plw + kPlwStamina)));
    const int rawMaxStam = int(int16_t(Memory::Read16(plw + kPlwMaxStamina)));
    const int maxStam    = std::clamp(rawMaxStam > 0 ? rawMaxStam : 600, 60, 900);
    const int stam       = std::clamp(rawStam, 0, maxStam);
    const bool dashJuice = (int16_t(Memory::Read16(plw + kPlwDashJuice)) > 0);

    const int rawOxy    = int(Memory::Read16(plw + kPlwOxygen));
    const int rawMaxOxy = int(Memory::Read16(plw + kPlwMaxOxygen));
    const int maxOxy    = std::clamp(rawMaxOxy > 0 ? rawMaxOxy : 100, 1, 500);
    const int oxy       = std::clamp(rawOxy, 0, maxOxy);

    const uint8_t sharpPattern = Memory::Read8(plw + kPlwSharpPattern);
    const int sharpTier        = std::clamp(int(Memory::Read8(plw + kPlwSharpTier)), 0, 6);
    const int sharpCur         = std::max(0, int(int16_t(Memory::Read16(plw + kPlwSharpCur))));
    const int sharpMax         = std::max(sharpCur, int(int16_t(Memory::Read16(plw + kPlwSharpMax))));
    const bool sharpBuff       = ((Memory::Read32(plw + kPlwConditionMask) & 0x300u) != 0u);
    const float sharpFill      = isBowgun ? 1.0f : ComputeSharpnessFill(weaponType, sharpPattern, sharpTier, sharpCur, sharpMax);

    const bool poisoned  = (Memory::Read16(plw + kPlwPoison) > 0u);
    const bool lifeDrain = (Memory::Read16(plw + kPlwLifeDrain) > 0u);

    // Large monster presence in the current area drives combat ECG energy (like MH Wilds)
    const bool monsterPresent = !TargetCamera::GetActiveTargets().empty();

    const float safeScaleX = (hudScaleX >= 0.75f && hudScaleX <= 2.5f) ? hudScaleX : (4.0f / 3.0f);
    const float denomX = (screenW >= 320.0f && screenW <= 2048.0f) ? screenW : (640.0f * safeScaleX);
    const float denomY = (screenH >= 240.0f && screenH <= 1440.0f) ? screenH : 480.0f;

    auto toNormX = [&](int16_t px, float fallback) -> float {
        const float n = float(px) / denomX;
        return (n >= 0.0f && n < 0.85f) ? n : fallback;
    };
    auto toNormY = [&](int16_t py, float fallback) -> float {
        const float n = float(py) / denomY;
        return (n >= 0.0f && n < 0.85f) ? n : fallback;
    };

    const auto now = Clock::now();
    std::lock_guard<std::mutex> lock(g_mutex);

    auto& s = g_state.snap;

    if (!g_state.hasPrevSample || !s.visible) {
        s.hpTrail = float(hp);
        s.staminaTrail = float(stam);
        s.hitFlash = 0.0f;
        s.healFlash = 0.0f;
        s.sharpenSweep = 0.0f;
        s.tierDropFlash = 0.0f;
        g_state.prevHp = hp;
        g_state.prevSharpCur = sharpCur;
        g_state.prevSharpTier = sharpTier;
        g_state.hasPrevSample = true;
        g_state.lastAnimStep = now;
    } else {
        // Detect damage vs healing events
        const int hpDelta = hp - g_state.prevHp;
        if (hpDelta <= -2) {
            const float severity = std::clamp(float(-hpDelta) / 35.0f, 0.35f, 1.0f);
            s.hitFlash = std::max(s.hitFlash, severity);
            g_state.recentCombatTimer = 8.0f;
            // Ensure ghost trail starts from previous higher HP
            s.hpTrail = std::max(s.hpTrail, float(g_state.prevHp));
        } else if (hpDelta >= 8) {
            s.healFlash = 1.0f;
        }

        // Detect whetstone sharpening vs sharpness tier drop
        if (!isBowgun) {
            if (sharpCur > g_state.prevSharpCur + 15 || sharpTier > g_state.prevSharpTier) {
                s.sharpenSweep = 1.0f;
            } else if (sharpTier < g_state.prevSharpTier) {
                s.tierDropFlash = 1.0f;
            }
        }

        g_state.prevHp = hp;
        g_state.prevSharpCur = sharpCur;
        g_state.prevSharpTier = sharpTier;
    }

    s.visible = true;
    s.hp = hp;
    s.maxHp = maxHp;
    s.redHp = redHp;
    s.stamina = stam;
    s.maxStamina = maxStam;
    s.dashJuiceActive = dashJuice;
    s.isBowgun = isBowgun;
    s.weaponDrawn = weaponDrawn;
    s.sharpnessTier = sharpTier;
    s.sharpnessFill = sharpFill;
    s.curSharpness = sharpCur;
    s.maxSharpness = sharpMax;
    s.sharpnessBuff = sharpBuff;
    s.underwater = underwater;
    s.oxygen = oxy;
    s.maxOxygen = maxOxy;
    s.poisoned = poisoned;
    s.lifeDrain = lifeDrain;
    s.inCombat = monsterPresent || weaponDrawn || (g_state.recentCombatTimer > 0.0f);

    s.hasAnchors = true;
    s.hudScaleX  = safeScaleX;
    s.screenW    = denomX;
    s.screenH    = denomY;
    s.hpNormX    = toNormX(hpX, 0.145f);
    s.hpNormY    = toNormY(hpY, 0.044f);
    s.stamNormX  = toNormX(stamX, s.hpNormX);
    s.stamNormY  = toNormY(stamY, s.hpNormY + 0.032f);
    s.sharpNormX = toNormX(sharpX, s.hpNormX);
    s.sharpNormY = toNormY(sharpY, s.stamNormY + 0.036f);
    s.oxyNormX   = toNormX(oxyX, 0.032f);
    s.oxyNormY   = toNormY(oxyY, 0.225f);

    g_state.lastGameUpdate = now;
}

Snapshot GetSnapshot() {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto& s = g_state.snap;

    if (!IsEnabled() || !s.visible) {
        Snapshot hidden{};
        hidden.visible = false;
        return hidden;
    }

    const auto now = Clock::now();
    // Auto-hide cleanly if FieldHudDraw stopped running (loading screen / title / transition)
    const double staleSec = std::chrono::duration<double>(now - g_state.lastGameUpdate).count();
    if (staleSec > 0.18) {
        s.visible = false;
        Snapshot hidden{};
        hidden.visible = false;
        return hidden;
    }

    double dt = std::chrono::duration<double>(now - g_state.lastAnimStep).count();
    g_state.lastAnimStep = now;
    dt = std::clamp(dt, 0.0, 0.05);
    const float fdt = float(dt);

    // Smooth damage-drain trail (MH Wilds responsive lag behind sudden HP loss)
    const float hpTarget = float(s.hp);
    if (s.hpTrail > hpTarget) {
        const float rate = std::max(22.0f, (s.hpTrail - hpTarget) * 3.8f);
        s.hpTrail = std::max(hpTarget, s.hpTrail - rate * fdt);
    } else {
        s.hpTrail = hpTarget;
    }

    // Smooth stamina-drain trail
    const float stamTarget = float(s.stamina);
    if (s.staminaTrail > stamTarget) {
        const float rate = std::max(140.0f, (s.staminaTrail - stamTarget) * 5.2f);
        s.staminaTrail = std::max(stamTarget, s.staminaTrail - rate * fdt);
    } else {
        s.staminaTrail = stamTarget;
    }

    // Decay transient visual effects
    s.hitFlash      = std::max(0.0f, s.hitFlash - fdt * 2.2f);
    s.healFlash     = std::max(0.0f, s.healFlash - fdt * 2.0f);
    s.sharpenSweep  = std::max(0.0f, s.sharpenSweep - fdt * 1.45f);
    s.tierDropFlash = std::max(0.0f, s.tierDropFlash - fdt * 1.8f);
    g_state.recentCombatTimer = std::max(0.0f, g_state.recentCombatTimer - fdt);

    // Advance MH Wilds dynamic ECG heartbeat frequency (cycles/sec):
    // Calm ~0.95 Hz -> Combat ~1.55 Hz -> Low HP / Danger ~2.45..3.05 Hz!
    const float hpFrac = (s.maxHp > 0) ? (float(s.hp) / float(s.maxHp)) : 1.0f;
    float ecgHz = 0.95f;
    if (hpFrac < 0.25f) {
        ecgHz = 2.85f;
    } else if (hpFrac < 0.40f) {
        ecgHz = 2.15f;
    } else if (s.inCombat) {
        ecgHz = 1.55f;
    }
    if (s.hitFlash > 0.1f) {
        ecgHz += s.hitFlash * 0.90f;
    }

    s.ecgPhase += dt * double(ecgHz);
    if (s.ecgPhase > 10000.0) {
        s.ecgPhase = std::fmod(s.ecgPhase, 1.0);
    }
    s.timeSec = std::chrono::duration<double>(now - g_state.startTime).count();

    return s;
}

} // namespace WildsHud
