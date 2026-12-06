// Customizable In-Game HUD Layout (position & scale for every MH3 HUD element)
// for Project Moga (RMHP08).
//
// Applies smooth normalized translation (offsetX, offsetY) and scaling around each
// element's pivot directly inside NativeUI's ScreenOrtho projection (for native MH3
// sprites & fonts) as well as inside WildsHud / TargetCamera GL overlays.
#pragma once

#include <cstdint>

// Implemented in native_ui.cpp to push updated ScreenOrtho when ScopedElement switches.
void NativeUI_RefreshScreenOrtho();

namespace HudLayout {

enum Element : int {
    Clock         = 0, // Quest Clock (PartA 0x802E7228)
    HealthStamina = 1, // Health + Stamina (+ Sharpness in WildsHud / PartB 0x802E8004)
    Oxygen        = 2, // Vertical Oxygen bar (WildsHud; follows HealthStamina in vanilla PartB)
    Weapon        = 3, // Weapon / Sharpness / Bowgun / LS / SA gauge (Clock 0x802EC764)
    Party         = 4, // Party members / Cha-Cha (PartC 0x802ED4E4)
    Minimap       = 5, // Area Minimap (Map 0x802EE890)
    Items         = 6, // Item Pouch & Ammo Selector (Items 0x802EA3A0 + AltD)
    Notices       = 7, // Notifications / Player status / Target badges (Player/Late/Finish)
    Count         = 8
};

struct Transform {
    float offsetX = 0.0f; // Normalized screen X offset [-0.85 .. +0.85]
    float offsetY = 0.0f; // Normalized screen Y offset [-0.85 .. +0.85]
    float scale   = 1.0f; // Uniform scale [0.40 .. 1.80]
};

struct DefaultBox {
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.1f;
    float h = 0.1f;
    float pivotX = 0.0f;
    float pivotY = 0.0f;
};

struct Rect {
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;
};

void LoadConfig();
void SaveConfig();

Transform GetTransform(int elem);
void SetTransform(int elem, float offsetX, float offsetY, float scale);
void ResetElement(int elem);
void ResetAll();

DefaultBox GetDefaultBox(int elem);
Rect GetCurrentRect(int elem);
const char* GetElementName(int elem, int lang);

// Transform a normalized point (nx, ny) using the specified HUD element's offset & scale.
void ApplyToNormalizedPoint(int elem, float& nx, float& ny);

// Called from native_ui.cpp::ScreenOrtho to get modified ortho bounds for the active element.
// Returns true if an active non-identity transform was applied.
bool GetActiveOrthoBounds(float screenW, float screenH,
                          float& outLeft, float& outRight,
                          float& outTop, float& outBottom);

// Game-thread scoped guard used in hud_draw.cpp around each HUD section.
class ScopedElement {
public:
    explicit ScopedElement(Element elem);
    ~ScopedElement();
    ScopedElement(const ScopedElement&) = delete;
    ScopedElement& operator=(const ScopedElement&) = delete;
private:
    int prevElem_;
    bool changed_;
};

} // namespace HudLayout
