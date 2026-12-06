// Walk While Drinking (Monster Hunter World/Rise style) for Project Moga (MH3 Recomp).
//
// In MH3, every beverage (Potion, Mega Potion, Antidote, Cool Drink, Hot Drink,
// Dash Juice, Mega Dash Juice, Demondrug, Armorskin, Immunizer, Psychoserum,
// Energy Drink, Nutrients, Max Potion, Ancient Potion, Cleanser, Deodorant, etc.)
// plays motion 306 on land (func_8024CB2C kind=0) or motion 353 underwater
// (func_8024CB2C kind=2), followed by the effect/flex action func_8024EEEC
// (motion 307/308 on land, 354/355 underwater).
//
// Hooked from PlayerTurnPort (0x80260304), which runs once per logic step right
// after PlActionStep and right before yaw turning, MHchar::move, and native
// wall/ground collision resolution:
//  - Steers wanted yaw (+0xA8) from the left stick via PlSteerByStick (0x8026A40C)
//  - Advances horizontal position (+0x3C) along facing yaw (+0x58) scaled by
//    GameStep::Scale() so native collision & slope snapping stay 100% intact
//  - Loads the walk/swim cycle (motion 64 upright walk on land, motion 101
//    underwater) into MHchar channel 1 with MHchar weight 0.0 (so channel 1
//    advances & loops automatically without adding double root motion), and
//    tells AnmObjChrBlend::GetResult (anm_chr_blend.cpp) to blend the lower
//    body onto channel 1 while the upper body keeps drinking:
//      * On land: COG + WST-00 + LL-*/LR-* (COG & WST-00 are siblings of BD-00,
//        so the legs and hips untwist from the 45-deg drink stance and keep
//        proper walking height without affecting BD-00's upper-body pose).
//      * Underwater: LL-*/LR-* only (keeps WST-00 upright while legs kick).
#include "drink_walk.h"

#include "game_step.h"
#include "guest_call.h"
#include "memory.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace {

// Guest function addresses (RMHP08)
enum : uint32_t {
    kRotVecY          = 0x800510C8u, // (VEC3*, u32 yawAngle)
    kSetChannelMotion = 0x8026A294u, // (plw, channel, motion, 0, s16 startFrame)
    kSetChannelWeight = 0x8026A2A0u, // (plw, channel; f1 weight)
    kGetMotionNo      = 0x8026A36Cu, // (plw) -> u16
    kSteerByStick     = 0x8026A40Cu, // (plw): sets wanted yaw (+0xA8) from stick + camera
    kStickLevel       = 0x8026F96Cu, // (plw, 0) -> u8 (0=neutral, 1=walk, 2=full)
    kMasterCheck      = 0x8026FE38u, // (plw) -> 1 for local player
    kInEventDemo      = 0x8027BCACu, // (1) -> 1 during cutscenes/event demos
};

// PLW offsets
enum : uint32_t {
    kPlwFlag14   = 0x0Eu,  // u8: nonzero when transitioning to next/end action
    kPlwSteps    = 0x20u,  // u32: per-step counter
    kPlwPosition = 0x3Cu,  // VEC3 (x, y, z)
    kPlwYaw      = 0x58u,  // u32 (u16 facing yaw)
    kPlwChar     = 0x13Cu, // MHchar wrapper ptr (MHchar itself sits at +4)
};

// MHchar offsets (relative to charHolder + 4)
enum : uint32_t {
    kMhcharRate       = 0x5Cu,  // f32[6]
    kMhcharFrame      = 0x74u,  // f32[6]
    kMhcharEndFrame   = 0xA4u,  // f32[6]
    kMhcharLoopFrame  = 0xBCu,  // f32[6]
    kMhcharRootNode   = 0xECu,  // u32
    kMhcharModel      = 0x118u, // ScnMdlSimple*
    kMhcharChannelSet = 0x160u, // AnmObjChrBlend*
};

// AnmObj virtual slots
enum : uint32_t {
    kAnmSetRate = 0x28u,
};

// Motion IDs
enum : uint16_t {
    // co_0064: upright symmetric 66-frame looping walk (loopFrame=0, 180.5 units/cycle = 5.47 units/step at rate 2.0)
    kMotionLandWalk       = 64u,
    kMotionSwimWalk       = 101u,
    kMotionLandDrink      = 306u,
    kMotionLandFlex       = 307u,
    kMotionLandBadTaste   = 308u,
    kMotionWaterDrink     = 353u,
    kMotionWaterFlex      = 354u,
    kMotionWaterBadTaste  = 355u,
};

inline bool InRam(uint32_t addr) noexcept {
    return (addr >= 0x80000000u && addr < 0x81800000u) ||
           (addr >= 0x90000000u && addr < 0x94000000u);
}

inline bool IsDrinkMotion(uint16_t m) noexcept {
    return m == kMotionLandDrink || m == kMotionWaterDrink;
}

inline bool IsPostDrinkMotion(uint16_t m) noexcept {
    return m == kMotionLandFlex || m == kMotionLandBadTaste ||
           m == kMotionWaterFlex || m == kMotionWaterBadTaste;
}

inline bool IsAnyDrinkSequenceMotion(uint16_t m) noexcept {
    return IsDrinkMotion(m) || IsPostDrinkMotion(m);
}

struct LowerBodyMasks {
    uint64_t landMask = 0;  // COG + WST-* + LL-* + LR-*
    uint64_t waterMask = 0; // LL-* + LR-* only
};

LowerBodyMasks BuildLowerBodyMasks(uint32_t mdl0, uint32_t rootNode) noexcept {
    LowerBodyMasks out{};
    if (!InRam(mdl0) || !Memory::Contains(mdl0, 0x50) || Memory::Read32(mdl0) != 0x4D444C30u)
        return out;

    const uint32_t dicOff = Memory::Read32(mdl0 + 0x14);
    if (dicOff == 0 || dicOff > 0x800000u)
        return out;

    const uint32_t dic = mdl0 + dicOff;
    if (!InRam(dic) || !Memory::Contains(dic, 24))
        return out;

    const uint32_t count = Memory::Read32(dic + 4);
    if (count == 0 || count > 64)
        return out;

    for (uint32_t i = 0; i < count; ++i) {
        if (i == rootNode)
            continue;

        const uint32_t entry = dic + 24u + i * 16u;
        if (!Memory::Contains(entry, 16))
            break;

        const int32_t dataOff = int32_t(Memory::Read32(entry + 12));
        const uint32_t node = dic + uint32_t(dataOff);
        if (!InRam(node) || !Memory::Contains(node, 0x14))
            continue;

        const int32_t nameOff = int32_t(Memory::Read32(node + 0x08));
        if (nameOff == 0)
            continue;

        const uint32_t nameAddr = node + uint32_t(nameOff);
        if (!InRam(nameAddr) || !Memory::Contains(nameAddr, 4))
            continue;

        const uint8_t c0 = Memory::Read8(nameAddr + 0);
        const uint8_t c1 = Memory::Read8(nameAddr + 1);
        const uint8_t c2 = Memory::Read8(nameAddr + 2);
        const uint8_t c3 = Memory::Read8(nameAddr + 3);
        const bool isLeg = (c0 == 'L' && (c1 == 'L' || c1 == 'R') && c2 == '-');
        const bool isWaist = (c0 == 'W' && c1 == 'S' && c2 == 'T' && c3 == '-');
        const bool isCog = (c0 == 'C' && c1 == 'O' && c2 == 'G' && c3 == 0);

        // Hunter skeleton hierarchy: NULL -> COG -> { BD-00 (upper body), WST-00 (hips -> LL-*/LR-*) }.
        // On land, drink/flex (306/307) twist WST-00 ~45 deg sideways and drop COG 20 cm during the
        // pre-flex crouch, so including COG + WST-* with LL-*/LR-* keeps the walk upright, aligned
        // forward, and grounded without disturbing BD-00's drinking/flexing upper body.
        // Underwater, co_0101 tilts WST-00 ~65 deg horizontal, so we blend LL-*/LR-* only.
        if (isLeg) {
            out.landMask |= (1ULL << i);
            out.waterMask |= (1ULL << i);
        } else if (isWaist || isCog) {
            out.landMask |= (1ULL << i);
        }
    }
    return out;
}

uint32_t ReadChannelAnim(uint32_t channelSet, uint32_t ch) noexcept {
    if (!InRam(channelSet) || !Memory::Contains(channelSet, 0x24))
        return 0;
    const uint32_t count = Memory::Read32(channelSet + 0x18);
    if (ch >= count)
        return 0;
    const uint32_t anms = Memory::Read32(channelSet + 0x1C);
    if (!InRam(anms) || !Memory::Contains(anms + 4u * ch, 4))
        return 0;
    return Memory::Read32(anms + 4u * ch);
}

struct State {
    uint32_t plw = 0;
    uint32_t charHolder = 0;
    uint32_t channelSet = 0;
    uint32_t activeStep = 0;
    uint32_t cachedMdl0 = 0;
    LowerBodyMasks cachedMasks{};
    uint64_t activeMask = 0;
    uint16_t ch1Motion = 0;
    float legBlend = 0.0f;
    float savedWalkFrame = 0.0f;
    bool lastWasDrink = false;
    bool active = false;
};

std::atomic<bool> g_enabled{false};
State g_state;

void ClearActiveState(bool clearDrinkHistory) noexcept {
    g_state.active = false;
    g_state.channelSet = 0;
    g_state.activeMask = 0;
    g_state.legBlend = 0.0f;
    g_state.ch1Motion = 0;
    if (clearDrinkHistory) {
        g_state.lastWasDrink = false;
        g_state.savedWalkFrame = 0.0f;
    }
}

} // namespace

namespace DrinkWalk {

bool IsEnabled() noexcept {
    return g_enabled.load(std::memory_order_relaxed);
}

void SetEnabled(bool enabled) noexcept {
    g_enabled.store(enabled, std::memory_order_relaxed);
    if (!enabled) {
        ClearActiveState(true);
    }
}

void Step(CpuContext* ctx, uint32_t plw) {
    if (!InRam(plw))
        return;

    GuestFrame frame(ctx, 0x40);
    GuestCall game{ctx};

    // Only ever affect the local player.
    if (game.Call<kMasterCheck>({plw}) != 1)
        return;

    if (!IsEnabled()) {
        if (g_state.plw == plw)
            ClearActiveState(true);
        return;
    }

    if (game.Call<kInEventDemo>({1}) == 1) {
        if (g_state.plw == plw)
            ClearActiveState(true);
        return;
    }

    const uint16_t motion = uint16_t(game.Call<kGetMotionNo>({plw}) & 0xFFFFu);

    // Track whether the current consume sequence originated from a drink (306/353)
    // as opposed to eating food (316 -> 307/302).
    if (IsDrinkMotion(motion)) {
        if (g_state.plw != plw || !g_state.lastWasDrink) {
            g_state.savedWalkFrame = 0.0f;
            g_state.legBlend = 0.0f;
            g_state.ch1Motion = 0;
        }
        g_state.plw = plw;
        g_state.lastWasDrink = true;
    } else if (IsPostDrinkMotion(motion)) {
        if (g_state.plw != plw || !g_state.lastWasDrink) {
            // Post-eat flex (e.g. Ration/Meat after motion 316) — do not walk.
            ClearActiveState(false);
            return;
        }
    } else {
        if (g_state.plw == plw)
            ClearActiveState(true);
        return;
    }

    // Do not disturb outgoing transition frames (e.g. EndAction queued).
    if (Memory::Read8(plw + kPlwFlag14) != 0) {
        g_state.active = false;
        g_state.channelSet = 0;
        return;
    }

    const uint32_t charHolder = Memory::Read32(plw + kPlwChar);
    if (!InRam(charHolder))
        return;
    const uint32_t mhchar = charHolder + 4u;
    const uint32_t channelSet = Memory::Read32(mhchar + kMhcharChannelSet);
    const uint32_t bodyScnMdl = Memory::Read32(mhchar + kMhcharModel);
    if (!InRam(channelSet) || !InRam(bodyScnMdl))
        return;

    const uint32_t mdl0 = Memory::Read32(bodyScnMdl + 0xE8u);
    if (mdl0 != g_state.cachedMdl0) {
        g_state.cachedMdl0 = mdl0;
        g_state.cachedMasks = BuildLowerBodyMasks(mdl0, Memory::Read32(mhchar + kMhcharRootNode));
    }

    const bool underwater = (motion == kMotionWaterDrink ||
                             motion == kMotionWaterFlex ||
                             motion == kMotionWaterBadTaste);
    const uint16_t walkMotion = underwater ? kMotionSwimWalk : kMotionLandWalk;
    const uint64_t activeMask = underwater ? g_state.cachedMasks.waterMask : g_state.cachedMasks.landMask;

    const uint32_t stickLevel = game.Call<kStickLevel>({plw, 0}) & 0xFFu;
    const bool moving = (stickLevel >= 1u);

    // Smoothly ramp lower-body walk blend in/out (~0.15s)
    const float blendStep = float(GameStep::Scale()) * 0.22f;
    if (moving) {
        g_state.legBlend = std::min(1.0f, g_state.legBlend + blendStep);
    } else {
        g_state.legBlend = std::max(0.0f, g_state.legBlend - blendStep);
    }

    // Steer and move when the stick is tilted
    float speed = 0.0f;
    if (moving) {
        game.Call<kSteerByStick>({plw});

        if (underwater) {
            speed = (stickLevel >= 2u) ? 4.8f : 3.2f;
        } else {
            speed = (stickLevel >= 2u) ? 5.5f : 3.6f;
        }

        const uint32_t stepVec = frame[8];
        Memory::WriteFloat32(stepVec + 0, 0.0f);
        Memory::WriteFloat32(stepVec + 4, 0.0f);
        Memory::WriteFloat32(stepVec + 8, float(speed * GameStep::Scale()));
        game.Call<kRotVecY>({stepVec, Memory::Read32(plw + kPlwYaw)});

        Memory::WriteFloat32(plw + kPlwPosition + 0,
                             Memory::ReadFloat32(plw + kPlwPosition + 0) + Memory::ReadFloat32(stepVec + 0));
        Memory::WriteFloat32(plw + kPlwPosition + 8,
                             Memory::ReadFloat32(plw + kPlwPosition + 8) + Memory::ReadFloat32(stepVec + 8));
    }

    // Keep the looping walk/swim leg animation loaded on channel 1 with MHchar weight 0.0
    // so it advances smoothly without producing root motion, and is blended onto the lower
    // body inside AnmObjChrBlend::GetResult.
    uint32_t ch1Anim = ReadChannelAnim(channelSet, 1u);
    if (g_state.legBlend > 0.001f) {
        if (ch1Anim == 0 || g_state.ch1Motion != walkMotion) {
            const int32_t maxStart = underwater ? 45 : 65;
            const int32_t startFrame = std::clamp(int32_t(std::lround(g_state.savedWalkFrame)), 0, maxStart);
            game.Call<kSetChannelMotion>({plw, 1u, walkMotion, 0u, uint32_t(startFrame)});
            game.Call<kSetChannelWeight>({plw, 0u}, {1.0});
            game.Call<kSetChannelWeight>({plw, 1u}, {0.0});
            // Ensure channel 1 loops and advances cleanly.
            if (Memory::ReadFloat32(mhchar + kMhcharLoopFrame + 4u) < 0.0f) {
                Memory::WriteFloat32(mhchar + kMhcharLoopFrame + 4u, 0.0f);
            }
            if (Memory::ReadFloat32(mhchar + kMhcharRate + 4u) <= 0.01f) {
                Memory::WriteFloat32(mhchar + kMhcharRate + 4u, 2.0f);
            }
            g_state.ch1Motion = walkMotion;
            ch1Anim = ReadChannelAnim(channelSet, 1u);
        } else {
            // Preserve frame continuously across drink (306/353) -> flex (307/354) transition
            g_state.savedWalkFrame = Memory::ReadFloat32(mhchar + kMhcharFrame + 4u);
            // Keep MHchar's stored weights pinned to ch0=1, ch1=0
            game.Call<kSetChannelWeight>({plw, 0u}, {1.0});
            game.Call<kSetChannelWeight>({plw, 1u}, {0.0});
        }

        // On land, lock co_0064 playback rate to ground speed (co_0064 covers 180.5 units
        // over 66 frames = 5.47 units/step at rate 2.0) to eliminate foot-sliding.
        if (!underwater && ch1Anim != 0) {
            const float desiredRate = moving ? std::clamp(2.0f * (speed / 5.47f), 1.1f, 2.1f) : 1.0f;
            Memory::WriteFloat32(mhchar + kMhcharRate + 4u, desiredRate);
            game.Virtual<kAnmSetRate>(ch1Anim, {}, {desiredRate});
        }
    }

    g_state.charHolder = charHolder;
    g_state.channelSet = channelSet;
    g_state.activeStep = Memory::Read32(plw + kPlwSteps);
    g_state.activeMask = activeMask;
    g_state.active = (activeMask != 0 && g_state.legBlend > 0.001f);
}

bool QueryLowerBodyBlend(uint32_t channelSet, uint32_t node, float& legBlend) noexcept {
    if (!g_state.active || channelSet == 0 || channelSet != g_state.channelSet)
        return false;
    if (node >= 64u || ((g_state.activeMask >> node) & 1ULL) == 0ULL)
        return false;
    if (g_state.legBlend <= 0.001f)
        return false;

    // Live safety guard: immediately disengage if the player was interrupted by a hit,
    // roar, zone transition, or action switch on this frame.
    if (!InRam(g_state.plw) || !InRam(g_state.charHolder))
        return false;
    const uint16_t curMotion = Memory::Read16(g_state.charHolder + 0x54u);
    if (!IsAnyDrinkSequenceMotion(curMotion))
        return false;
    const uint32_t curStep = Memory::Read32(g_state.plw + kPlwSteps);
    if (curStep - g_state.activeStep > 2u)
        return false;

    legBlend = g_state.legBlend;
    return true;
}

} // namespace DrinkWalk
