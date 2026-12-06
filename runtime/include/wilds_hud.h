// Monster Hunter Wilds-style HUD (Health, Stamina, Sharpness & Underwater Oxygen)
// for Project Moga (OceanTriRecomp, RMHP08).
//
// Captures live player gauge telemetry and native MH3 HUD layout anchors from
// FieldHudDraw (0x802E55C0) on the game thread, and exposes a thread-safe
// Snapshot for high-DPI vector rendering in the GL overlay (touch_controls.cpp).
#pragma once

#include <cstdint>

namespace WildsHud {

struct Snapshot {
    bool visible = false;

    // Health (MH3: 0..150)
    int hp = 100;
    int maxHp = 100;
    int redHp = 0;
    float hpTrail = 100.0f;       // Smooth Wilds damage-drain ghost trail (HP units)
    float hitFlash = 0.0f;        // 0..1 brief red/white impact flash on taking damage
    float healFlash = 0.0f;       // 0..1 brief emerald gleam on healing

    // Stamina (MH3: 0..900, where 600 = 100 base and 900 = 150 max)
    int stamina = 600;
    int maxStamina = 600;
    float staminaTrail = 600.0f;  // Smooth drain ghost trail (stamina units)
    bool dashJuiceActive = false; // PLW + 0x412 > 0 (infinite stamina shimmer)

    // Weapon Sharpness (melee only)
    bool isBowgun = false;
    bool weaponDrawn = false;
    int sharpnessTier = 3;        // 0=Red, 1=Orange, 2=Yellow, 3=Green, 4=Blue, 5=White, 6=Purple
    float sharpnessFill = 1.0f;   // 0..1 exact fill within current sharpness tier
    int curSharpness = 0;
    int maxSharpness = 0;
    bool sharpnessBuff = false;   // PLW + 0x3DC & 0x300
    float sharpenSweep = 0.0f;    // 0..1 white-gold glint sweep after sharpening
    float tierDropFlash = 0.0f;   // 0..1 warning flash on sharpness tier drop

    // Underwater Oxygen (shown only when swimming, PLW + 0x09 == 3)
    bool underwater = false;
    int oxygen = 100;
    int maxOxygen = 100;

    // Combat & Status indicators (drive the MH Wilds dynamic ECG heartbeat)
    bool inCombat = false;
    bool poisoned = false;
    bool lifeDrain = false;

    // Live animation clock (seconds) and ECG phase (cycles) stepped smoothly at render FPS
    double timeSec = 0.0;
    double ecgPhase = 0.0;

    // Native MH3 HUD layout anchors normalized to [0..1] of the rendered game viewport
    bool hasAnchors = false;
    float hpNormX = 0.145f;
    float hpNormY = 0.046f;
    float stamNormX = 0.145f;
    float stamNormY = 0.076f;
    float sharpNormX = 0.145f;
    float sharpNormY = 0.112f;
    float oxyNormX = 0.032f;
    float oxyNormY = 0.225f;
    float hudScaleX = 1.3333f;
    float screenW = 853.3333f;
    float screenH = 480.0f;
};

// Enable/disable MH Wilds HUD replacement (persisted in touch_layout.cfg).
bool IsEnabled();
void SetEnabled(bool enabled);

// Called from FieldHudDraw (0x802E55C0) when the field HUD gauges are active.
void UpdateFromGameHud(uint32_t plw,
                       float hudScaleX,
                       float screenW, float screenH,
                       int16_t hpX, int16_t hpY,
                       int16_t stamX, int16_t stamY,
                       int16_t sharpX, int16_t sharpY,
                       int16_t oxyX, int16_t oxyY);

// Called from FieldHudDraw when outside an area or when PartsShown != 1.
void HideNow();

// Thread-safe snapshot for the GL overlay renderer (steps smooth render-rate animations).
Snapshot GetSnapshot();

} // namespace WildsHud
