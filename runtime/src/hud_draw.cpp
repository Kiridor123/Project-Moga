// The field HUD's draw, RMHP08: 0x802E55C0, a 2D layer entry (frame_draw.cpp)
// that takes about 2 ms/frame on the devkit in the Alatreon fight, decompiled
// with Ghidra. Outside an area (get_now_areano 0xFF) it draws nothing.
// Otherwise, with the HUD work at 0x806C0148 (its first word the field HUD
// state): no depth test, then the HUD's parts in a fixed order; three of them
// only while 0x802E550C(state) is 1, one only while the player's +0xEF is
// set, and, unless 0x802A0368(state) says otherwise, one of four alternatives
// chosen by the state's +0x5BC, +0x5BE and +0x5BD. Calls the original makes
// without arguments get none here either (r3 keeps the previous result).
// MH3_PROFILE=split times each part (the MH3 hud split line);
// MH3_PORT_CHECK=FieldHudDraw checks the port.
#include "abi_bridge.h"
#include "frame_split.h"
#include "guest_call.h"
#include "hud_layout.h"
#include "memory.h"
#include "port_check.h"
#include "wilds_hud.h"
#ifdef MH3_DEVELOPMENT
#include <cstdio>
#include <string>
#endif

namespace {

constexpr uint32_t kHud = 0x806C0148; // HUD work; its first word is the state
enum : uint32_t {
    kZeroed = 0xCD,      // u8, cleared before the parts draw
    kMeterArgument = 0x16F,
    kItemArgument = 0x16B,
};

enum : uint32_t {
    kPlayerShown = 0xEF, // player work, u8
    kVariantA = 0x5BC,   // state, u8: the four alternatives
    kVariantB = 0x5BE,
    kVariantC = 0x5BD,
};

enum : uint32_t {
    GetMoveWorkAddress = 0x800CFAF4, // (index): the player work
    GetNowAreaNumber = 0x802AFCE8,
    SetZMode = 0x800E46EC, // (compare, function, update)
    SetBlendMode = 0x800E45D8,
    PartsShown = 0x802E550C, // (state): 1 when the gauges show
    Overlaid = 0x802A0368,   // (state): nonzero skips the alternatives
    MenuOpen = 0x800CF2E4,
    FontFlush = 0x8005CA08,
    HudScaleX = 0x802D9FD4,
    HudLayoutPos = 0x802E05B4, // (spriteId, s16 outXY[2])
};

// The timed parts, in the order they draw.
enum Part : unsigned {
    Prepare,  // 0x802E5718(hud)
    Gauges,   // 0x802DFF20
    Clock,    // 0x802EC764
    PartA,    // 0x802E7228
    PartB,    // 0x802E8004
    PartC,    // 0x802ED4E4
    Map,      // 0x802EE890(hud)
    Player,   // 0x802EF160(hud)
    AltA,     // 0x802E5EF4
    AltB,     // 0x802E64D0
    AltC,     // 0x802E6B10
    AltD,     // 0x802E8EC8, 0x802EE6C0, 0x802EDD48
    Items,    // 0x802EA3A0(hud)
    Late,     // 0x802E6F18
    Last,     // 0x80383B48
    Menu,     // 0x802EF488
    Finish,   // 0x802EF794
    Parts
};

constexpr const char* kPartNames[Parts] = {"802E5718", "802DFF20", "802EC764", "802E7228", "802E8004", "802ED4E4", "802EE890", "802EF160", "802E5EF4",
                                           "802E64D0", "802E6B10", "802E8EC8+", "802EA3A0", "802E6F18", "80383B48", "802EF488", "802EF794"};
#ifdef MH3_DEVELOPMENT
double partMs[Parts];
#endif

uint32_t Timed(GuestCall& call, Part part, uint32_t function, std::initializer_list<uint32_t> arguments = {}) {
#ifdef MH3_DEVELOPMENT
    const bool timed = mh3SplitDetail;
    const auto start = timed ? MH3SplitClock::now() : MH3SplitClock::time_point{};
#endif
    const uint32_t result = arguments.size() ? call(function, arguments) : call(function);
#ifdef MH3_DEVELOPMENT
    if (timed)
        partMs[part] += std::chrono::duration<double, std::milli>(MH3SplitClock::now() - start).count();
#endif
    return result;
}

void FieldHudDraw(CpuContext* cpu) {
    GuestFrame frame(cpu, 0x40);
    GuestCall call{cpu};
    const uint32_t player = call(GetMoveWorkAddress, {0});
    const uint32_t state = Memory::Read32(kHud);

    if (uint8_t(call(GetNowAreaNumber)) == 0xFF) {
        WildsHud::HideNow();
        return;
    }

    call(SetZMode, {0, 0, 0});
    Memory::Write8(kHud + kZeroed, 0);
    Timed(call, Prepare, 0x802E5718, {kHud});
    Timed(call, Gauges, 0x802DFF20);

    const bool wildsEnabled = WildsHud::IsEnabled() && state != 0u;
    const bool partsShown = (call(PartsShown, {state}) == 1);

    // Helper: flush queued bitmap text before entering AND before leaving a HUD element's
    // transform scope so text (item names like "Poción", ammo names, party names, map labels)
    // ALWAYS moves & scales 100% locked to its own HUD box and never leaks to other UI!
    auto flushHudFonts = [&]() {
        call(FontFlush);
        call(SetZMode, {0, 0, 0});
    };

    if (wildsEnabled && partsShown) {
        // Capture live player HP/Stamina/Sharpness/Oxygen and EXACT native child sprite anchors
        // (parent + child desc rx/ry) plus MH3's live ScreenOrtho width/height so alignment is
        // pixel-identical across 4:3, 16:9, and Native ultrawide!
        const uint32_t posBuf = frame[0x10];
        auto queryParentChild = [&](uint32_t parentId, uint32_t childId, int16_t& outX, int16_t& outY) {
            Memory::Write32(posBuf, 0);
            call(HudLayoutPos, {parentId, posBuf});
            int32_t px = int16_t(Memory::Read16(posBuf));
            int32_t py = int16_t(Memory::Read16(posBuf + 2));
            if (childId != 0u) {
                const uint32_t desc = call(HudLayoutPos, {childId, 0u});
                if (desc >= 0x80000000u && desc < 0x81800000u) {
                    px += int16_t(Memory::Read16(desc));
                    py += int16_t(Memory::Read16(desc + 2));
                }
            }
            outX = int16_t(px);
            outY = int16_t(py);
        };
        call(HudScaleX);
        const float hudScaleX = float(call.F1());
        const float screenW = Memory::ReadFloat32(0x8065B4C0u);
        const float screenH = Memory::ReadFloat32(0x8065B4C4u);

        int16_t hpParentX = 0, hpY = 0, stamX = 0, stamY = 0, sharpX = 0, sharpY = 0, oxyX = 0, oxyY = 0;
        queryParentChild(2969u, 0u,    hpParentX, hpY); // Health bar Y anchor
        queryParentChild(2974u, 2975u, stamX, stamY);   // Exact gauge bar left-edge X & Stamina Y (right of Clock)
        queryParentChild(2982u, 0u,    sharpX, sharpY); // Sharpness anchor
        queryParentChild(2988u, 2993u, oxyX, oxyY);     // Exact original vertical left Oxygen bar (2988 + 2993)

        // Health & Stamina share the exact same left-edge X right next to the Quest Clock (2974+2975).
        // Parent 2969 often has Y=0, while child 2975 gives the true Stamina Y (~36/480); place Health
        // cleanly right above Stamina (~20/480 = 0.042) matching vanilla MH3 and clearing the top edge.
        const int16_t hpX = (stamX > 0) ? stamX : hpParentX;
        int16_t effHpY = (stamY >= 32) ? int16_t(stamY - 16) : (hpY >= 16 ? hpY : int16_t(20));
        if (effHpY < 19) effHpY = 19;
        WildsHud::UpdateFromGameHud(state, hudScaleX, screenW, screenH,
                                    hpX, effHpY, stamX, stamY, sharpX, sharpY, oxyX, oxyY);

        // Weapon HUD (0x802EC764): keep Bowgun HUD, Cannon/Ballista, Long Sword Spirit
        // Gauge (0x802F1470), and Switch Axe Phial Gauge (0x802F1724) 100% intact,
        // suppressing ONLY the vanilla Sharpness sword icon (0x802F1308).
        flushHudFonts();
        {
            HudLayout::ScopedElement hudElem(HudLayout::Weapon);
            const uint8_t weap = Memory::Read8(state + 2);
            const bool isBowgun = (weap >= 4u && weap <= 6u);
            if (isBowgun) {
                Timed(call, Clock, 0x802EC764);
            } else {
                call(SetBlendMode, {4, 5, 1});
                if (call(0x802BE400) == 1)
                    call(0x802EC910);
                if (call(0x802BE450) == 0 && call(0x8027A304, {state, 1}) == 1)
                    call(0x802EF104, {state});
                if (weap == 7u) {
                    call(0x802F1470, {kHud, 0, 0}); // Long Sword Spirit Gauge
                } else if (weap == 8u) {
                    call(HudLayoutPos, {3091u, posBuf});
                    call(0x802F1724, {kHud, posBuf, 0}); // Switch Axe Phial Gauge
                }
            }
            flushHudFonts();
        }

        // Keep Quest Clock (PartA) and Party HP (PartC), skip vanilla HP/Stamina/Oxygen (PartB)
        {
            HudLayout::ScopedElement hudElem(HudLayout::Clock);
            Timed(call, PartA, 0x802E7228);
            flushHudFonts();
        }
        {
            HudLayout::ScopedElement hudElem(HudLayout::Party);
            Timed(call, PartC, 0x802ED4E4);
            flushHudFonts();
        }
    } else {
        WildsHud::HideNow();
        flushHudFonts();
        {
            HudLayout::ScopedElement hudElem(HudLayout::Weapon);
            Timed(call, Clock, 0x802EC764);
            flushHudFonts();
        }

        if (partsShown) {
            {
                HudLayout::ScopedElement hudElem(HudLayout::Clock);
                Timed(call, PartA, 0x802E7228);
                flushHudFonts();
            }
            {
                HudLayout::ScopedElement hudElem(HudLayout::HealthStamina);
                Timed(call, PartB, 0x802E8004);
                flushHudFonts();
            }
            {
                HudLayout::ScopedElement hudElem(HudLayout::Party);
                Timed(call, PartC, 0x802ED4E4);
                flushHudFonts();
            }
        }
    }

    // Floating world prompts / player status — keep untouched at native screen projection
    Timed(call, Map, 0x802EE890, {kHud});

    if (Memory::Read8(player + kPlayerShown) != 0)
        Timed(call, Player, 0x802EF160, {kHud});

    bool minimapDrawn = false;
    if (call(Overlaid, {state}) == 0) {
        if (Memory::Read8(state + kVariantA) != 0) {
            // Supply Box / Field Chest overlay — NEVER transform with Minimap!
            Timed(call, AltA, 0x802E5EF4);
        } else if (Memory::Read8(state + kVariantB) != 0) {
            // Delivery / Item Box overlay — NEVER transform with Minimap!
            Timed(call, AltB, 0x802E64D0);
        } else if (Memory::Read8(state + kVariantC) != 0) {
            // Special box / field menu overlay — NEVER transform with Minimap!
            Timed(call, AltC, 0x802E6B10);
        } else {
            // 0x802E8EC8 draws ONLY the Area Minimap (sprite 3043 + map geometry + markers)
            flushHudFonts();
            {
                HudLayout::ScopedElement hudElem(HudLayout::Minimap);
                Timed(call, AltD, 0x802E8EC8);
                flushHudFonts();
            }
            minimapDrawn = true;

            // 0x802EE6C0 (ammo/coating bar, sprite 3193) and 0x802EDD48 (item pouch, sprite 3104)
            // + flushHudFonts() inside the scope so "Poción" / ammo text moves WITH the item box!
            if (call(PartsShown, {state}) == 1) {
                flushHudFonts();
                {
                    HudLayout::ScopedElement hudElem(HudLayout::Items);
                    Timed(call, AltD, 0x802EE6C0, {state, kHud + kMeterArgument});
                    Timed(call, AltD, 0x802EDD48, {state, kHud + kItemArgument});
                    flushHudFonts();
                }
            }
        }
    }

    // 0x802EA3A0 flushes deferred Minimap icon markers ONLY when the Minimap actually drew this frame!
    if (minimapDrawn) {
        flushHudFonts();
        HudLayout::ScopedElement hudElem(HudLayout::Minimap);
        Timed(call, Items, 0x802EA3A0, {kHud});
        flushHudFonts();
    } else {
        Timed(call, Items, 0x802EA3A0, {kHud});
    }

    // Remaining HUD/menu overlays (Late, Last, Menu, Finish) remain at untouched native projection
    Timed(call, Late, 0x802E6F18);
    Timed(call, Last, 0x80383B48);

    if (call(MenuOpen) != 0)
        Timed(call, Menu, 0x802EF488);

    Timed(call, Finish, 0x802EF794);
}

} // namespace

extern "C" void func_802E55C0(CpuContext* cpu);
extern "C" void MH3_FieldHudDraw(CpuContext* cpu) {
    PortCheck::Call(cpu, "FieldHudDraw", func_802E55C0, FieldHudDraw);
}
REGISTER_NATIVE_FUNCTION_AS(0x802E55C0, MH3_FieldHudDraw, "FieldHudDraw");

#ifdef MH3_DEVELOPMENT
void MH3PrintHudSplit(unsigned frames) {
    std::string line = "MH3 hud split (ms/frame):";
    char part[48];

    for (unsigned i = 0; i < Parts; ++i) {
        std::snprintf(part, sizeof part, " %s %.2f", kPartNames[i], frames ? partMs[i] / frames : 0.0);
        line += part;
        partMs[i] = 0;
    }

    std::printf("%s\n", line.c_str());
}
#endif
