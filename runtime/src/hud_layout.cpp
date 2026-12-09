// Customizable In-Game HUD Layout (position & scale for every MH3 HUD element)
// for Project Moga (RMHP08).
#include "hud_layout.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <string>

namespace {

std::mutex g_mutex;
bool g_loaded = false;
HudLayout::Transform g_transforms[HudLayout::Count]{};

// Thread-local active element on the game thread (no lock needed inside ScreenOrtho hot path).
thread_local int tl_activeElem = -1;
// Lock-free atomic mirrors for fast game-thread reads in ScreenOrtho.
std::atomic<float> g_fastOffX[HudLayout::Count]{};
std::atomic<float> g_fastOffY[HudLayout::Count]{};
std::atomic<float> g_fastScale[HudLayout::Count]{};
std::atomic<bool>  g_fastInit{false};

void InitFastAtomicsLocked() {
    for (int i = 0; i < HudLayout::Count; ++i) {
        g_fastOffX[i].store(g_transforms[i].offsetX, std::memory_order_relaxed);
        g_fastOffY[i].store(g_transforms[i].offsetY, std::memory_order_relaxed);
        g_fastScale[i].store(g_transforms[i].scale, std::memory_order_relaxed);
    }
    g_fastInit.store(true, std::memory_order_release);
}

std::string ConfigPath() {
    const char* user = std::getenv("MH3_USER_DIR");
    std::string dir = (user && *user) ? user : "/storage/emulated/0/MH3";
    return dir + "/hud_layout.cfg";
}

// Default normalized anchor boxes & pivots matching MH3's real on-screen HUD geometry
constexpr HudLayout::DefaultBox kDefaultBoxes[HudLayout::Count] = {
    // 0: Clock (top-left Quest Clock)
    { 0.030f, 0.014f, 0.105f, 0.165f, 0.082f, 0.096f },
    // 1: HealthStamina (HP & Stamina bars right of Clock)
    { 0.132f, 0.032f, 0.305f, 0.062f, 0.132f, 0.044f },
    // 2: Oxygen (original vertical left oxygen bar below Clock)
    { 0.050f, 0.190f, 0.032f, 0.265f, 0.066f, 0.190f },
    // 3: Weapon (Sharpness blade / Bowgun ammo / LS Spirit / SA Phial right below Stamina)
    { 0.132f, 0.095f, 0.150f, 0.045f, 0.132f, 0.115f },
    // 4: Party (Hunter name, Cha-Cha & online teammates directly below Clock)
    { 0.080f, 0.172f, 0.155f, 0.145f, 0.080f, 0.172f },
    // 5: Minimap (Area map top-right)
    { 0.695f, 0.085f, 0.265f, 0.460f, 0.828f, 0.315f },
    // 6: Items (Item pouch / ammo bar & item name bottom-right)
    { 0.720f, 0.755f, 0.220f, 0.220f, 0.830f, 0.865f },
};

bool IsIdentity(float ox, float oy, float sc) {
    return std::fabs(ox) < 0.0005f && std::fabs(oy) < 0.0005f && std::fabs(sc - 1.0f) < 0.0005f;
}

} // namespace

namespace HudLayout {

void LoadConfig() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_loaded) return;
    g_loaded = true;

    for (int i = 0; i < Count; ++i) {
        g_transforms[i] = { 0.0f, 0.0f, 1.0f };
    }

    std::ifstream in(ConfigPath());
    if (in) {
        int idx = 0;
        float ox = 0.0f, oy = 0.0f, sc = 1.0f;
        while (in >> idx >> ox >> oy >> sc) {
            if (idx >= 0 && idx < Count) {
                g_transforms[idx].offsetX = std::clamp(ox, -0.85f, 0.85f);
                g_transforms[idx].offsetY = std::clamp(oy, -0.85f, 0.85f);
                g_transforms[idx].scale   = std::clamp(sc, 0.40f, 1.80f);
            }
        }
    }
    InitFastAtomicsLocked();
}

void SaveConfig() {
    std::lock_guard<std::mutex> lock(g_mutex);
    std::ofstream out(ConfigPath(), std::ios::trunc);
    if (!out) return;
    for (int i = 0; i < Count; ++i) {
        out << i << ' '
            << g_transforms[i].offsetX << ' '
            << g_transforms[i].offsetY << ' '
            << g_transforms[i].scale << '\n';
    }
}

Transform GetTransform(int elem) {
    if (!g_fastInit.load(std::memory_order_acquire)) {
        LoadConfig();
    }
    if (elem < 0 || elem >= Count) return { 0.0f, 0.0f, 1.0f };
    Transform t{};
    t.offsetX = g_fastOffX[elem].load(std::memory_order_relaxed);
    t.offsetY = g_fastOffY[elem].load(std::memory_order_relaxed);
    t.scale   = g_fastScale[elem].load(std::memory_order_relaxed);
    if (t.scale < 0.40f || t.scale > 1.80f) t.scale = 1.0f;
    return t;
}

void SetTransform(int elem, float offsetX, float offsetY, float scale) {
    if (elem < 0 || elem >= Count) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_loaded) {
        g_loaded = true;
        for (int i = 0; i < Count; ++i) g_transforms[i] = { 0.0f, 0.0f, 1.0f };
    }
    offsetX = std::clamp(offsetX, -0.85f, 0.85f);
    offsetY = std::clamp(offsetY, -0.85f, 0.85f);
    scale   = std::clamp(scale, 0.40f, 1.80f);
    g_transforms[elem] = { offsetX, offsetY, scale };
    g_fastOffX[elem].store(offsetX, std::memory_order_relaxed);
    g_fastOffY[elem].store(offsetY, std::memory_order_relaxed);
    g_fastScale[elem].store(scale, std::memory_order_relaxed);
    g_fastInit.store(true, std::memory_order_release);
}

void ResetElement(int elem) {
    SetTransform(elem, 0.0f, 0.0f, 1.0f);
}

void ResetAll() {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_loaded = true;
    for (int i = 0; i < Count; ++i) {
        g_transforms[i] = { 0.0f, 0.0f, 1.0f };
    }
    InitFastAtomicsLocked();
}

DefaultBox GetDefaultBox(int elem) {
    if (elem < 0 || elem >= Count) return kDefaultBoxes[0];
    return kDefaultBoxes[elem];
}

Rect GetCurrentRect(int elem) {
    const DefaultBox d = GetDefaultBox(elem);
    const Transform t = GetTransform(elem);
    Rect r{};
    r.x = (d.pivotX + t.offsetX) + (d.x - d.pivotX) * t.scale;
    r.y = (d.pivotY + t.offsetY) + (d.y - d.pivotY) * t.scale;
    r.w = d.w * t.scale;
    r.h = d.h * t.scale;
    return r;
}

const char* GetElementName(int elem, int lang) {
    // 0=ES, 1=EN, 2=FR, 3=DE, 4=IT
    static constexpr const char* kNames[5][Count] = {
        { "Reloj", "Vida y Stamina", "Oxígeno", "Arma / Filo", "Equipo", "Mapa", "Objetos" },
        { "Clock", "Health & Stamina", "Oxygen", "Weapon / Sharp", "Party", "Minimap", "Items" },
        { "Horloge", "Vie & Endurance", "Oxygène", "Arme / Tranch.", "Équipe", "Carte", "Objets" },
        { "Uhr", "Leben & Ausdauer", "Sauerstoff", "Waffe / Schärfe", "Team", "Karte", "Objekte" },
        { "Orologio", "Salute & Vigore", "Ossigeno", "Arma / Acutezza", "Squadra", "Mappa", "Oggetti" }
    };
    const int L = std::clamp(lang, 0, 4);
    if (elem < 0 || elem >= Count) return "?";
    return kNames[L][elem];
}

void ApplyToNormalizedPoint(int elem, float& nx, float& ny) {
    if (elem < 0 || elem >= Count) return;
    const DefaultBox d = kDefaultBoxes[elem];
    const Transform t = GetTransform(elem);
    if (IsIdentity(t.offsetX, t.offsetY, t.scale)) return;
    nx = (d.pivotX + t.offsetX) + (nx - d.pivotX) * t.scale;
    ny = (d.pivotY + t.offsetY) + (ny - d.pivotY) * t.scale;
}

bool GetActiveOrthoBounds(float screenW, float screenH,
                          float& outLeft, float& outRight,
                          float& outTop, float& outBottom) {
    const int elem = tl_activeElem;
    if (elem < 0 || elem >= Count || screenW <= 1.0f || screenH <= 1.0f) {
        return false;
    }
    const Transform t = GetTransform(elem);
    if (IsIdentity(t.offsetX, t.offsetY, t.scale)) {
        return false;
    }
    const DefaultBox& d = kDefaultBoxes[elem];
    const float invS = 1.0f / t.scale;
    outLeft   = screenW * (d.pivotX - (d.pivotX + t.offsetX) * invS);
    outRight  = outLeft + screenW * invS;
    outTop    = screenH * (d.pivotY - (d.pivotY + t.offsetY) * invS);
    outBottom = outTop + screenH * invS;
    return true;
}

ScopedElement::ScopedElement(Element elem)
    : prevElem_(tl_activeElem), changed_(false) {
    if (!g_fastInit.load(std::memory_order_acquire)) {
        LoadConfig();
    }
    const int next = int(elem);
    if (next != prevElem_) {
        tl_activeElem = next;
        changed_ = true;
        NativeUI_RefreshScreenOrtho();
    }
}

ScopedElement::~ScopedElement() {
    if (changed_) {
        tl_activeElem = prevElem_;
        NativeUI_RefreshScreenOrtho();
    }
}

} // namespace HudLayout
