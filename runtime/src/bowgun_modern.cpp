// Modern Bowgun Aiming & Movement (Monster Hunter World / Rise style) for Project Moga (MH3 Recomp).
//
// Preserves MH3's two distinct bowgun aiming modes:
//   1. Tap R (press & release): First-person sniper scope (PLW + 0x5E6 kScoped != 0).
//      Left 100% untouched (vanilla scope camera, controls, and HUD).
//   2. Hold R (Quick Aim / 3rd-person aim): Modernized to over-the-shoulder mini-zoom:
//      - Centered crosshair reticle (vanilla floating reticle suppressed via 0x8079CE58)
//      - Right stick & mouse smoothly rotate camera + reticle + hunter aim together
//        (360 deg yaw, +-45 deg pitch on land, +-68 deg pitch underwater)
//      - Parallax-compensated gun yaw & pitch so shots converge dead-center at 1000 cm
//      - Left stick strafes 360 deg camera-relative while aiming, shooting, and reloading
//      - Split-body walk (co_0064 on land) / swim (co_0101 underwater) on MHchar Channel 2
//        so Channel 1 stays 100% free for native vertical aim pitch (1030/1031, 1080/1081)
//   3. Hip-fire (R not held): Also allows moving while shooting and reloading (land & water).
#include "bowgun_modern.h"

#include "controller_host.h"
#include "game_step.h"
#include "guest_call.h"
#include "memory.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>

namespace {

// Guest function addresses (RMHP08)
enum : uint32_t {
    kRotVecY          = 0x800510C8u, // (VEC3*, u32 yawAngle)
    kSetChannelMotion = 0x8026A294u, // (plw, channel, motion, 0, s16 startFrame)
    kSetChannelWeight = 0x8026A2A0u, // (plw, channel; f1 weight)
    kGetMotionNo      = 0x8026A36Cu, // (plw) -> u16
    kSteerByStick     = 0x8026A40Cu, // (plw): sets wanted yaw (+0xA8) from stick + camera
    kCommandBitE0     = 0x8026A6A8u, // (plw, bit): +0xE0 bit array (bit 29 = R held)
    kStickLevel       = 0x8026F96Cu, // (plw, 0) -> u8
    kMasterCheck      = 0x8026FE38u, // (plw) -> 1 for local player
    kAimMotion        = 0x80279F20u, // (plw, upMotion, downMotion): blends ch1 aim tilt
    kTurnLocked       = 0x8027A3A4u, // (plw) -> 1 when Hold-R / quick-aim is valid
    kInEventDemo      = 0x8027BCACu, // (1) -> 1 during cutscenes/event demos
    kMuzzlePos        = 0x8027CCA8u, // (plw, VEC3* out, u32 idx)
    kCameraGround     = 0x802916A0u, // (VEC3* pos, s32 offset, u8 areaId)
    kCameraWallRay    = 0x80293AECu, // (VEC3* from, VEC3* to, VEC3* out, u32, u32, u8 areaId, u32; f1 radius) -> >0 hit
    kCameraSet        = 0x802BE158u, // (kind, eye, target; f1 fovy, f2 twist)
    kCameraUsable     = 0x802BE2F0u, // (plw) -> 1 when stick may move camera
};

// PLW offsets
enum : uint32_t {
    kPlwWeaponType = 0x02u,  // u8: 4=LBG, 5=MBG, 6=HBG
    kPlwMode       = 0x09u,  // u8: 3=swimming
    kPlwState      = 0x0Au,  // u8: 0=idle/misc, 1=move, 2=evade, 4=weapon action
    kPlwSubState   = 0x0Cu,  // u16
    kPlwFlag14     = 0x0Eu,  // u8: nonzero on outgoing transition
    kPlwWeaponOut  = 0x18u,  // u8: 1=weapon drawn
    kPlwSteps      = 0x20u,  // u32: per-step counter
    kPlwPosition   = 0x3Cu,  // VEC3 (x, y, z)
    kPlwPitch      = 0x54u,  // u32 (u16 angle)
    kPlwYaw        = 0x58u,  // u32 (u16 angle)
    kPlwWantedYaw  = 0xA8u,  // u32 (u16 angle)
    kPlwWantedPitch = 0xACu, // u32 (u16 angle)
    kPlwLean       = 0xB0u,  // u16
    kPlwCommands   = 0xDCu,  // u32 camera command bits
    kPlwChar       = 0x13Cu, // MHchar wrapper ptr (MHchar sits at +4)
    kPlwWalkSpeed  = 0x354u, // f32 walk speed factor written by func_8025228C
    kPlwAiming     = 0x5E5u, // u8
    kPlwScoped     = 0x5E6u, // u8: 1 = Tap-R first-person sniper scope
    kPlwAimPitch   = 0x64Fu, // s8: -100..+100 (+100 = -45 deg up, -100 = +45 deg down)
};

// Camera work offsets
enum : uint32_t {
    kCamEye         = 0x00u,
    kCamTarget      = 0x0Cu,
    kCamOldEye      = 0x18u,
    kCamOldTarget   = 0x24u,
    kCamTwist       = 0x30u,
    kCamFov         = 0x34u,
    kCamPitchTarget = 0x64u,
    kCamYawTarget   = 0x68u,
    kCamPitch       = 0x6Cu,
    kCamYaw         = 0x70u,
    kCamFollowing   = 0x9Eu,
    kCamSnapped     = 0x9Fu,
    kCamManualPitch = 0xAAu,
    kCamPitchHold   = 0xABu,
    kCamTurned      = 0x91u,
    kCamAimOn       = 0x232u,
    kCamAimOffset   = 0x23Eu,
    kCamPlayerWork  = 0x494u,
    kCamFlags       = 0x49Cu, // bit 0 inverts yaw, bit 1 inverts pitch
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

// Guest constants / globals
constexpr uint32_t kSystemWork     = 0x8065AA60u;
constexpr uint32_t kCameraFrozen   = 0x2Au;
constexpr uint32_t kAreaIdAddr     = 0x806BB806u; // leaf 0x802AFCE8
constexpr uint32_t kReticleDistAddr = 0x8079CE58u; // r2 - 12552 (vanilla 1000.0f)
constexpr uint32_t kCamRayRadAddr  = 0x8079CA18u; // r2 - 13640 (camera wall raycast radius)
constexpr uint32_t kAnmSetRate     = 0x28u;       // AnmObj virtual SetRate

// Motion IDs
enum : uint16_t {
    kMotionLandWalk      = 64u,   // co_0064 upright 66-frame looping walk
    kMotionSwimWalk      = 101u,  // co_0101 underwater leg kick
    kMotionGunLandIdle   = 1001u, // bowgun drawn idle on land (0 root motion)
    kMotionGunLandWalk   = 1004u, // bowgun drawn walk on land
    kMotionGunLandUp     = 1030u, // aim up tilt on land
    kMotionGunLandDown   = 1031u, // aim down tilt on land
    kMotionGunWaterIdle  = 1050u, // bowgun drawn idle underwater (0 root motion)
    kMotionGunWaterSwim  = 1053u, // bowgun drawn swim underwater
    kMotionGunWaterUp    = 1080u, // aim up tilt underwater
    kMotionGunWaterDown  = 1081u, // aim down tilt underwater
};

constexpr float kPi = 3.14159265358979323846f;
constexpr float kTwoPi = 2.0f * kPi;
constexpr float kDegToRad = kPi / 180.0f;
constexpr float kRadToDeg = 180.0f / kPi;
constexpr float kAngleToRad = kTwoPi / 65536.0f;
constexpr float kRadToAngle = 65536.0f / kTwoPi;

// Convergence distance (matches MH3's native 1000 cm aiming plane)
constexpr float kConvergeDist = 1000.0f;

// Over-the-shoulder mini-zoom camera tuning
constexpr float kAimFovDeg       = 44.0f;
constexpr float kLandShoulderR   = 36.0f;
constexpr float kLandBackDist    = 168.0f;
constexpr float kLandEyeHeight   = 146.0f;
constexpr float kWaterShoulderR  = 38.0f;
constexpr float kWaterBackDist   = 185.0f;
constexpr float kWaterEyeHeight  = 96.0f;

constexpr float kLandMaxPitchRad  = 45.0f * kDegToRad;
constexpr float kWaterMaxPitchRad = 66.0f * kDegToRad;

inline bool InRam(uint32_t addr) noexcept {
    return (addr >= 0x80000000u && addr < 0x81800000u) ||
           (addr >= 0x90000000u && addr < 0x94000000u);
}

inline bool IsBowgun(uint32_t plw) noexcept {
    const uint8_t wt = Memory::Read8(plw + kPlwWeaponType);
    return wt >= 4u && wt <= 6u;
}

inline bool IsReloadSubAction(uint16_t sub) noexcept {
    return sub == 1u || sub == 2u || sub == 3u || sub == 14u || sub == 16u || sub == 17u;
}

inline bool IsShootOrRecoilSubAction(uint16_t sub) noexcept {
    if (sub == 4u || sub == 15u) // dry fire
        return true;
    if (sub >= 5u && sub <= 13u) // land shoot/recoil
        return true;
    if (sub == 20u || (sub >= 22u && sub <= 41u) || sub == 43u || sub == 45u || sub == 47u || sub == 49u)
        return true;
    return false;
}

inline bool IsChargeAimSubAction(uint16_t sub) noexcept {
    return sub == 19u || sub == 21u || sub == 42u || sub == 44u || sub == 46u || sub == 48u;
}

inline bool IsMovableBowgunAction(uint8_t state, uint16_t sub) noexcept {
    if (state != 4u)
        return false;
    // All bowgun weapon sub-actions 1..49 EXCEPT underwater melee bash (18); 0 is land bash.
    return sub >= 1u && sub <= 49u && sub != 18u;
}

inline bool CamCommand(uint32_t plw, uint32_t bit) noexcept {
    return ((Memory::Read32(plw + kPlwCommands) >> bit) & 1u) != 0u;
}

inline float WrapAngleRad(float rad) noexcept {
    rad = std::fmod(rad, kTwoPi);
    if (rad < 0.0f)
        rad += kTwoPi;
    return rad;
}

inline uint32_t RadToMh3Angle(float rad) noexcept {
    const float wrapped = WrapAngleRad(rad);
    return uint32_t(int32_t(std::lround(wrapped * kRadToAngle))) & 0xFFFFu;
}

inline float Mh3AngleToRad(uint32_t u16Angle) noexcept {
    return float(u16Angle & 0xFFFFu) * kAngleToRad;
}

inline float Mh3SignedAngleToRad(uint32_t u16Angle) noexcept {
    return float(int16_t(uint16_t(u16Angle))) * kAngleToRad;
}

inline float SmoothStep(float t) noexcept {
    t = std::clamp(t, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

inline float ShapeAnalogStick(int16_t raw, float deadzone = 52.0f) noexcept {
    const float v = float(raw);
    const float av = std::fabs(v);
    if (av <= deadzone)
        return 0.0f;
    const float norm = std::clamp((av - deadzone) / (511.0f - deadzone), 0.0f, 1.0f);
    // Smooth curve: fine precision near center, brisk turn at full deflection.
    const float curved = norm * (0.45f + 0.55f * norm);
    return v < 0.0f ? -curved : curved;
}

// Layered skeletal bone groups (Monster Hunter Rise-style spine transition):
//   Legs (LL/LR 100%) -> Pelvis (WST 100%) -> COG (75% reload / 95% aim)
//   -> Lower Spine (BD-00 48% reload / 20% aim) -> Upper Chest (BD-01 20% reload / 0% aim)
//   -> Head / Arms / Bowgun (0% walk, 100% weapon action)
struct LowerBodyMasks {
    uint64_t legMask        = 0; // LL-*, LR-*
    uint64_t waistMask      = 0; // WST-*
    uint64_t cogMask        = 0; // COG
    uint64_t lowerSpineMask = 0; // BD-00 (smooth waist-to-torso bridge)
    uint64_t upperChestMask = 0; // BD-01 (subtle walking sway on reload so trunk stays alive)
    uint64_t anyMask        = 0;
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
        if (!InRam(nameAddr) || !Memory::Contains(nameAddr, 5))
            continue;

        const uint8_t c0 = Memory::Read8(nameAddr + 0);
        const uint8_t c1 = Memory::Read8(nameAddr + 1);
        const uint8_t c2 = Memory::Read8(nameAddr + 2);
        const uint8_t c3 = Memory::Read8(nameAddr + 3);
        const uint8_t c4 = Memory::Read8(nameAddr + 4);

        const uint64_t bit = (1ULL << i);
        if (c0 == 'L' && (c1 == 'L' || c1 == 'R') && c2 == '-') {
            out.legMask |= bit;
        } else if (c0 == 'W' && c1 == 'S' && c2 == 'T' && c3 == '-') {
            out.waistMask |= bit;
        } else if (c0 == 'C' && c1 == 'O' && c2 == 'G' && c3 == 0) {
            out.cogMask |= bit;
        } else if (c0 == 'B' && c1 == 'D' && c2 == '-' && c3 == '0' && c4 == '0') {
            out.lowerSpineMask |= bit;
        } else if (c0 == 'B' && c1 == 'D' && c2 == '-' && c3 == '0' && c4 == '1') {
            out.upperChestMask |= bit;
        }
    }
    out.anyMask = out.legMask | out.waistMask | out.cogMask | out.lowerSpineMask | out.upperChestMask;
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
    uint32_t cam = 0;
    uint32_t charHolder = 0;
    uint32_t channelSet = 0;
    uint32_t activeStep = 0;

    // Lower-body skeleton cache
    uint32_t cachedMdl0 = 0;
    LowerBodyMasks cachedMasks{};
    uint16_t ch2Motion = 0;
    float ch2BaseRate = 1.0f;
    float ch2EndFrame = 40.0f;
    float legBlend = 0.0f;
    float savedWalkFrame = 0.0f;
    bool legBlendActive = false;

    // Hold-R over-the-shoulder aim state
    bool holdAim = false;
    bool wasHoldAim = false;
    bool underwater = false;
    bool reloading = false;
    bool replacedWalkMotion = false;
    uint16_t lastSubAction = 0;
    float aimYawRad = 0.0f;    // forward world yaw in MH3 convention (0 = +Z, +pi/2 = +X)
    float aimPitchRad = 0.0f;  // +up, -down
    float aimZoom = 0.0f;      // 0..1 smooth zoom transition
    float recoilPulse = 0.0f;  // 0..1 visual crosshair kick
    float savedFov = 55.0f;

    // Last camera world target point (1000 cm along center screen ray) for parallax convergence
    bool hasCameraTarget = false;
    float camTarget[3] = {0.0f, 0.0f, 0.0f};

    // Tracks whether we hid MH3's native floating reticle at 0x8079CE58
    bool vanillaReticleHidden = false;
};

std::atomic<bool> g_enabled{false};
State g_state;

void SetVanillaReticleHidden(bool hide) noexcept {
    if (!Memory::Contains(kReticleDistAddr, 4))
        return;
    if (hide) {
        if (!g_state.vanillaReticleHidden) {
            Memory::WriteFloat32(kReticleDistAddr, -10000.0f);
            g_state.vanillaReticleHidden = true;
        }
    } else if (g_state.vanillaReticleHidden) {
        Memory::WriteFloat32(kReticleDistAddr, 1000.0f);
        g_state.vanillaReticleHidden = false;
    }
}

void ClearLegState() noexcept {
    g_state.legBlendActive = false;
    g_state.channelSet = 0;
    g_state.legBlend = 0.0f;
    g_state.ch2Motion = 0;
}

void ResetAll() noexcept {
    SetVanillaReticleHidden(false);
    ClearLegState();
    g_state.holdAim = false;
    g_state.wasHoldAim = false;
    g_state.reloading = false;
    g_state.replacedWalkMotion = false;
    g_state.aimZoom = 0.0f;
    g_state.recoilPulse = 0.0f;
    g_state.hasCameraTarget = false;
}

// Compute unit forward & right vectors from (aimYawRad, aimPitchRad) in MH3 coordinates:
//   RotY((0, 0, +1), yaw) = (+sin(yaw), 0, +cos(yaw))
//   right = forward_xz x up = (-cos(yaw), 0, +sin(yaw))
void ComputeAimBasis(float yawRad, float pitchRad, float fwd[3], float right[3]) noexcept {
    const float sy = std::sin(yawRad);
    const float cy = std::cos(yawRad);
    const float sp = std::sin(pitchRad);
    const float cp = std::cos(pitchRad);
    fwd[0] = sy * cp;
    fwd[1] = sp;
    fwd[2] = cy * cp;
    right[0] = -cy;
    right[1] = 0.0f;
    right[2] = sy;
}

float BaseWalkSpeedForBowgun(uint32_t plw, bool underwater, bool shootingOrReloading) noexcept {
    const uint8_t wt = Memory::Read8(plw + kPlwWeaponType);
    float speed = 4.8f;
    if (underwater) {
        speed = (wt == 4u) ? 4.5f : (wt == 5u) ? 4.0f : 3.4f;
    } else {
        speed = (wt == 4u) ? 5.6f : (wt == 5u) ? 4.8f : 3.9f;
    }
    if (shootingOrReloading)
        speed *= 0.82f;
    return speed;
}

void DriveLowerBodyChannel2(GuestCall& game, uint32_t plw, uint32_t charHolder, uint32_t mhchar,
                            uint32_t channelSet, bool underwater, bool moving, float speed) {
    const uint32_t bodyScnMdl = Memory::Read32(mhchar + kMhcharModel);
    if (!InRam(bodyScnMdl))
        return;

    const uint32_t mdl0 = Memory::Read32(bodyScnMdl + 0xE8u);
    if (mdl0 != g_state.cachedMdl0) {
        g_state.cachedMdl0 = mdl0;
        g_state.cachedMasks = BuildLowerBodyMasks(mdl0, Memory::Read32(mhchar + kMhcharRootNode));
    }

    // Use MH3's authentic Bowgun drawn combat walk (1004) / swim (1053) instead of unarmed co_0064
    // so COG height, hip stance, and wide combat stride match bowgun shoot/reload seamlessly!
    const uint16_t walkMotion = underwater ? kMotionGunWaterSwim : kMotionGunLandWalk;

    const float blendStep = float(GameStep::Scale()) * 0.22f;
    if (moving) {
        g_state.legBlend = std::min(1.0f, g_state.legBlend + blendStep);
    } else {
        g_state.legBlend = std::max(0.0f, g_state.legBlend - blendStep);
    }

    uint32_t ch2Anim = ReadChannelAnim(channelSet, 2u);
    if (g_state.legBlend > 0.001f) {
        if (ch2Anim == 0 || g_state.ch2Motion != walkMotion) {
            const float maxStart = std::max(0.0f, g_state.ch2EndFrame - 1.0f);
            const int32_t startFrame = (g_state.ch2Motion == walkMotion && maxStart > 1.0f)
                ? std::clamp(int32_t(std::lround(std::fmod(std::max(0.0f, g_state.savedWalkFrame), maxStart))), 0, int32_t(maxStart))
                : 0;
            game.Call<kSetChannelMotion>({plw, 2u, walkMotion, 0u, uint32_t(startFrame)});
            // Keep Channel 2 MHchar weight at 0.0 so upper body + Channel 1 aim pitch stay pure
            // and Channel 2 never injects root motion.
            game.Call<kSetChannelWeight>({plw, 2u}, {0.0});
            if (Memory::ReadFloat32(mhchar + kMhcharLoopFrame + 8u) < 0.0f) {
                Memory::WriteFloat32(mhchar + kMhcharLoopFrame + 8u, 0.0f);
            }
            const float nativeEnd = Memory::ReadFloat32(mhchar + kMhcharEndFrame + 8u);
            g_state.ch2EndFrame = (nativeEnd >= 10.0f && nativeEnd <= 240.0f) ? nativeEnd : 40.0f;
            const float nativeRate = Memory::ReadFloat32(mhchar + kMhcharRate + 8u);
            g_state.ch2BaseRate = (nativeRate >= 0.5f && nativeRate <= 2.0f) ? nativeRate : 1.0f;
            if (nativeRate <= 0.01f) {
                Memory::WriteFloat32(mhchar + kMhcharRate + 8u, g_state.ch2BaseRate);
            }
            g_state.ch2Motion = walkMotion;
            ch2Anim = ReadChannelAnim(channelSet, 2u);
        } else {
            g_state.savedWalkFrame = Memory::ReadFloat32(mhchar + kMhcharFrame + 8u);
            game.Call<kSetChannelWeight>({plw, 2u}, {0.0});
        }

        if (!underwater && ch2Anim != 0) {
            const float refSpeed = std::max(2.5f, BaseWalkSpeedForBowgun(plw, false, false));
            const float desiredRate = moving
                ? (g_state.ch2BaseRate * std::clamp(speed / refSpeed, 0.72f, 1.28f))
                : (g_state.ch2BaseRate * 0.75f);
            Memory::WriteFloat32(mhchar + kMhcharRate + 8u, desiredRate);
            game.Virtual<kAnmSetRate>(ch2Anim, {}, {desiredRate});
        }
    } else {
        g_state.ch2Motion = 0;
    }

    g_state.charHolder = charHolder;
    g_state.channelSet = channelSet;
    g_state.activeStep = Memory::Read32(plw + kPlwSteps);
    g_state.legBlendActive = (g_state.cachedMasks.anyMask != 0 && g_state.legBlend > 0.001f);
}

} // namespace

namespace BowgunModern {

bool IsEnabled() noexcept {
    return g_enabled.load(std::memory_order_relaxed);
}

void SetEnabled(bool enabled) noexcept {
    g_enabled.store(enabled, std::memory_order_relaxed);
    if (!enabled) {
        ResetAll();
    }
}

bool IsHoldAimActive() noexcept {
    return IsEnabled() && g_state.holdAim;
}

bool ShouldOverrideAimInput(uint32_t plw) noexcept {
    return IsEnabled() && g_state.holdAim && plw == g_state.plw && Memory::Read8(plw + kPlwScoped) == 0;
}

void StepPlayer(CpuContext* ctx, uint32_t plw) {
    if (!InRam(plw))
        return;

    GuestFrame frame(ctx, 0x60);
    GuestCall game{ctx};

    if (game.Call<kMasterCheck>({plw}) != 1)
        return;

    if (!IsEnabled()) {
        if (g_state.plw == plw)
            ResetAll();
        return;
    }

    // Disengage cleanly in cutscenes, sheathed, non-bowgun, or Tap-R sniper scope mode.
    const bool inDemo = (game.Call<kInEventDemo>({1}) == 1);
    const bool bowgunDrawn = IsBowgun(plw) && (Memory::Read8(plw + kPlwWeaponOut) == 1u);
    const bool scoped = (Memory::Read8(plw + kPlwScoped) != 0u);

    if (inDemo || !bowgunDrawn || scoped) {
        if (g_state.plw == plw)
            ResetAll();
        return;
    }

    g_state.plw = plw;

    const uint8_t mode = Memory::Read8(plw + kPlwMode);
    const uint8_t state = Memory::Read8(plw + kPlwState);
    const uint16_t sub = Memory::Read16(plw + kPlwSubState);
    const bool underwater = (mode == 3u);
    g_state.underwater = underwater;

    const bool rHeld = (game.Call<kCommandBitE0>({plw, 29u}) != 0u);
    const bool turnLocked = (game.Call<kTurnLocked>({plw}) == 1u);
    const bool reloading = (state == 4u && IsReloadSubAction(sub));
    const bool shooting = (state == 4u && IsShootOrRecoilSubAction(sub));
    const bool charging = (state == 4u && IsChargeAimSubAction(sub));
    const bool movableWeaponAct = IsMovableBowgunAction(state, sub);

    // Hold-R aim stays active across idle, walking/swimming drawn, shooting, reloading, and charging,
    // while automatically yielding during rolls/evades/hits/roars/sheathing/items (via TurnLocked).
    const bool validHoldAim =
        (rHeld && (turnLocked || (state == 4u && IsReloadSubAction(sub)))) ||
        charging;

    g_state.wasHoldAim = g_state.holdAim;
    g_state.holdAim = validHoldAim;
    g_state.reloading = reloading;

    // Crosshair recoil feedback when entering a shot sub-action.
    if (shooting && (!IsShootOrRecoilSubAction(g_state.lastSubAction) || g_state.lastSubAction != sub)) {
        g_state.recoilPulse = 1.0f;
    } else {
        g_state.recoilPulse = std::max(0.0f, g_state.recoilPulse - float(GameStep::Scale()) * 0.14f);
    }
    g_state.lastSubAction = (state == 4u) ? sub : 0u;

    // Suppress MH3's floating 3rd-person reticle while our centered crosshair is active.
    SetVanillaReticleHidden(g_state.holdAim || g_state.aimZoom > 0.05f);

    // Rising edge of Hold-R: seed aimYaw/aimPitch from the current camera look direction
    // so zooming in never snaps the view away from where the player was looking.
    if (g_state.holdAim && !g_state.wasHoldAim) {
        if (InRam(g_state.cam) && Memory::Contains(g_state.cam + kCamYaw, 4)) {
            const uint32_t camYaw = Memory::Read32(g_state.cam + kCamYaw);
            const uint32_t camPitch = Memory::Read32(g_state.cam + kCamPitch);
            g_state.aimYawRad = Mh3AngleToRad((camYaw + 0x8000u) & 0xFFFFu);
            const float maxP = underwater ? kWaterMaxPitchRad : kLandMaxPitchRad;
            g_state.aimPitchRad = std::clamp(Mh3SignedAngleToRad(camPitch), -maxP, maxP);
        } else {
            g_state.aimYawRad = Mh3AngleToRad(Memory::Read32(plw + kPlwYaw));
            const int8_t rawPitch = int8_t(Memory::Read8(plw + kPlwAimPitch));
            g_state.aimPitchRad = (float(rawPitch) / 100.0f) * kLandMaxPitchRad;
        }
        g_state.hasCameraTarget = false;
    }

    const uint32_t charHolder = Memory::Read32(plw + kPlwChar);
    const bool hasChar = InRam(charHolder);
    const uint32_t mhchar = hasChar ? (charHolder + 4u) : 0u;
    const uint32_t channelSet = hasChar ? Memory::Read32(mhchar + kMhcharChannelSet) : 0u;

    // If we previously replaced walk motion (1004/1053) with aim idle (1001/1050) during Hold-R
    // and the player just released R while still walking, cleanly restore the drawn walk motion.
    if (g_state.replacedWalkMotion && (!g_state.holdAim || state != 1u)) {
        if (state == 1u && hasChar) {
            const uint16_t restoreMot = underwater ? kMotionGunWaterSwim : kMotionGunLandWalk;
            game.Call<kSetChannelMotion>({plw, 0u, restoreMot, 0u, 0u});
            game.Call<kSetChannelWeight>({plw, 0u}, {1.0});
            game.Call<kSetChannelWeight>({plw, 1u}, {0.0});
        }
        g_state.replacedWalkMotion = false;
    }

    // Read smooth analog left stick (covers gamepad, WASD keyboard, and Android touch stick).
    const ClassicControllerSample sample = ReadHostController();
    const float lx = ShapeAnalogStick(sample.leftX, 55.0f);
    const float ly = ShapeAnalogStick(sample.leftY, 55.0f);
    const float stickMag = std::min(1.0f, std::hypot(lx, ly));
    const bool stickActive = (stickMag > 0.02f);

    const bool flag14 = (Memory::Read8(plw + kPlwFlag14) != 0u);

    // -------------------------------------------------------------------------
    // Case 1: Hold-R Modern Over-the-Shoulder Aim Mode
    // -------------------------------------------------------------------------
    if (g_state.holdAim) {
        // Clamp pitch to valid range (land +-45 deg, underwater +-66 deg)
        const float maxPitch = underwater ? kWaterMaxPitchRad : kLandMaxPitchRad;
        g_state.aimPitchRad = std::clamp(g_state.aimPitchRad, -maxPitch, maxPitch);

        // Compute convergence yaw & pitch from actual bowgun muzzle to the camera's 1000 cm
        // center-screen target point so bullets hit dead-center with zero shoulder parallax error.
        float gunYawRad = g_state.aimYawRad;
        float gunPitchRad = g_state.aimPitchRad;

        if (g_state.hasCameraTarget) {
            const uint32_t muzzleBuf = frame[8];
            game.Call<kMuzzlePos>({plw, muzzleBuf, 0u});
            const float mx = Memory::ReadFloat32(muzzleBuf + 0);
            const float my = Memory::ReadFloat32(muzzleBuf + 4);
            const float mz = Memory::ReadFloat32(muzzleBuf + 8);
            const float dx = g_state.camTarget[0] - mx;
            const float dy = g_state.camTarget[1] - my;
            const float dz = g_state.camTarget[2] - mz;
            const float horiz = std::hypot(dx, dz);
            if (horiz > 25.0f) {
                gunYawRad = WrapAngleRad(std::atan2(dx, dz));
                gunPitchRad = std::clamp(std::atan2(dy, horiz), -maxPitch, maxPitch);
            }
        }

        // Lock hunter facing yaw directly to convergence yaw.
        const uint32_t gunYawU16 = RadToMh3Angle(gunYawRad);
        Memory::Write32(plw + kPlwYaw, gunYawU16);
        Memory::Write32(plw + kPlwWantedYaw, gunYawU16);
        Memory::Write16(plw + kPlwLean, 0u);

        // Split vertical aim pitch between plw->pitch (underwater extreme angles) and plw+0x64F (+-45 deg).
        if (underwater) {
            // Keep body pitch minimal within +-40 deg; tilt body smoothly for steeper underwater shots.
            constexpr float kBodyThreshold = 40.0f * kDegToRad;
            float bodyPitchRad = 0.0f; // MH3 RotX: negative = up, positive = down
            if (gunPitchRad > kBodyThreshold) {
                bodyPitchRad = -(gunPitchRad - kBodyThreshold);
            } else if (gunPitchRad < -kBodyThreshold) {
                bodyPitchRad = -(gunPitchRad + kBodyThreshold);
            }
            const uint32_t bodyPitchU16 = uint32_t(int16_t(std::lround(bodyPitchRad * kRadToAngle))) & 0xFFFFu;
            Memory::Write32(plw + kPlwPitch, bodyPitchU16);
            Memory::Write32(plw + kPlwWantedPitch, bodyPitchU16);

            const float remUpRad = gunPitchRad + bodyPitchRad; // total up = -bodyPitch + aimUp
            const int32_t aimS8 = std::clamp(int32_t(std::lround((remUpRad / kLandMaxPitchRad) * 100.0f)), -100, 100);
            Memory::Write8(plw + kPlwAimPitch, uint8_t(int8_t(aimS8)));
        } else {
            const int32_t aimS8 = std::clamp(int32_t(std::lround((gunPitchRad / kLandMaxPitchRad) * 100.0f)), -100, 100);
            Memory::Write8(plw + kPlwAimPitch, uint8_t(int8_t(aimS8)));
        }

        // If MH3 entered drawn walk/swim state (state == 1), replace channel 0 with aim-idle
        // (1001 land / 1050 water, zero root motion) and apply AimMotion on channel 1 so the
        // hunter continuously aims up/down while strafing 360 deg without rogue forward drift.
        if (state == 1u && hasChar && !flag14) {
            const uint16_t curMot = uint16_t(game.Call<kGetMotionNo>({plw}) & 0xFFFFu);
            const uint16_t aimIdle = underwater ? kMotionGunWaterIdle : kMotionGunLandIdle;
            if (curMot != aimIdle) {
                game.Call<kSetChannelMotion>({plw, 0u, aimIdle, 0u, 0u});
                g_state.replacedWalkMotion = true;
            }
            // Cancel walk speed factor written by func_8025228C
            Memory::WriteFloat32(plw + kPlwWalkSpeed, 0.0f);
            if (underwater) {
                game.Call<kAimMotion>({plw, kMotionGunWaterUp, kMotionGunWaterDown});
            } else {
                game.Call<kAimMotion>({plw, kMotionGunLandUp, kMotionGunLandDown});
            }
        } else if (state == 0u && hasChar && !flag14) {
            // Ensure vertical aim tilt is always updated in idle too.
            if (underwater) {
                game.Call<kAimMotion>({plw, kMotionGunWaterUp, kMotionGunWaterDown});
            } else {
                game.Call<kAimMotion>({plw, kMotionGunLandUp, kMotionGunLandDown});
            }
        }

        // Camera-relative 360 deg strafing during Hold-R (idle, walking, shooting, reloading, charging).
        const bool canStrafe = !flag14 && (state == 0u || state == 1u || movableWeaponAct);
        float moveSpeed = 0.0f;
        const bool moving = canStrafe && stickActive;
        if (moving) {
            float fwd[3], right[3];
            ComputeAimBasis(g_state.aimYawRad, underwater ? g_state.aimPitchRad : 0.0f, fwd, right);

            // Normalize horizontal forward on land; underwater uses 3D forward for vertical swimming!
            if (!underwater) {
                fwd[1] = 0.0f;
            }

            const float baseSpeed = BaseWalkSpeedForBowgun(plw, underwater, shooting || reloading);
            moveSpeed = baseSpeed * stickMag;
            const float stepDist = moveSpeed * float(GameStep::Scale());

            // Direction vector from analog left stick: right * lx + fwd * ly
            float dirX = right[0] * lx + fwd[0] * ly;
            float dirY = underwater ? (fwd[1] * ly * 0.75f) : 0.0f;
            float dirZ = right[2] * lx + fwd[2] * ly;
            const float len = std::sqrt(dirX * dirX + dirY * dirY + dirZ * dirZ);
            if (len > 0.001f) {
                const float inv = stepDist / len;
                Memory::WriteFloat32(plw + kPlwPosition + 0, Memory::ReadFloat32(plw + kPlwPosition + 0) + dirX * inv);
                if (underwater) {
                    Memory::WriteFloat32(plw + kPlwPosition + 4, Memory::ReadFloat32(plw + kPlwPosition + 4) + dirY * inv);
                }
                Memory::WriteFloat32(plw + kPlwPosition + 8, Memory::ReadFloat32(plw + kPlwPosition + 8) + dirZ * inv);
            }
        }

        if (hasChar && InRam(channelSet) && !flag14) {
            DriveLowerBodyChannel2(game, plw, charHolder, mhchar, channelSet, underwater, moving, moveSpeed);
        } else {
            ClearLegState();
        }
        return;
    }

    // -------------------------------------------------------------------------
    // Case 2: Hip-Fire (R not held) — Move While Shooting or Reloading (MH Rise style)
    // -------------------------------------------------------------------------
    if (movableWeaponAct && !flag14) {
        uint32_t curYaw = Memory::Read32(plw + kPlwYaw) & 0xFFFFu;
        const uint32_t stickLvl = game.Call<kStickLevel>({plw, 0u}) & 0xFFu;
        const bool moving = stickActive || (stickLvl >= 1u);
        const float mag = stickActive ? stickMag : (stickLvl >= 2u ? 1.0f : 0.65f);
        float moveSpeed = 0.0f;

        if (moving) {
            const float baseSpeed = BaseWalkSpeedForBowgun(plw, underwater, true);
            moveSpeed = baseSpeed * mag;
            const float stepDist = moveSpeed * float(GameStep::Scale());

            float camForwardYaw = Mh3AngleToRad(curYaw);
            if (InRam(g_state.cam) && Memory::Contains(g_state.cam + kCamYaw, 4)) {
                camForwardYaw = Mh3AngleToRad((Memory::Read32(g_state.cam + kCamYaw) + 0x8000u) & 0xFFFFu);
            }
            float fwd[3], right[3];
            ComputeAimBasis(camForwardYaw, 0.0f, fwd, right);
            const float useLx = stickActive ? lx : 0.0f;
            const float useLy = stickActive ? ly : 1.0f;
            const float dirX = right[0] * useLx + fwd[0] * useLy;
            const float dirZ = right[2] * useLx + fwd[2] * useLy;
            const float len = std::hypot(dirX, dirZ);

            if (len > 0.001f) {
                const float inv = stepDist / len;
                Memory::WriteFloat32(plw + kPlwPosition + 0, Memory::ReadFloat32(plw + kPlwPosition + 0) + dirX * inv);
                Memory::WriteFloat32(plw + kPlwPosition + 8, Memory::ReadFloat32(plw + kPlwPosition + 8) + dirZ * inv);

                if (reloading) {
                    // MH Rise-style hip-fire reload: smoothly pivot hunter toward travel direction
                    // at a calm natural turn rate (~220 deg/s, NOT MH3's twitchy 4004 spin-in-place!).
                    const uint32_t targetYaw = RadToMh3Angle(std::atan2(dirX, dirZ));
                    const int32_t diff = int32_t(int16_t(uint16_t(targetYaw - curYaw)));
                    const int32_t maxStep = std::max(1, int32_t(std::lround(1350.0f * float(GameStep::Scale()))));
                    if (std::abs(diff) <= maxStep) {
                        curYaw = targetYaw;
                    } else {
                        curYaw = uint32_t(int32_t(curYaw) + (diff > 0 ? maxStep : -maxStep)) & 0xFFFFu;
                    }
                    Memory::Write32(plw + kPlwYaw, curYaw);
                }
            }
        }

        // Keep wantedYaw synced with curYaw & lean cleared so PlayerTurnPort doesn't inject
        // a 4004-rate self-axis spin on top of our smooth MH Rise movement.
        Memory::Write32(plw + kPlwWantedYaw, curYaw);
        Memory::Write16(plw + kPlwLean, 0u);

        if (hasChar && InRam(channelSet)) {
            DriveLowerBodyChannel2(game, plw, charHolder, mhchar, channelSet, underwater, moving, moveSpeed);
        } else {
            ClearLegState();
        }
        return;
    }

    // Not in Hold-R aim and not in a movable bowgun action: disengage lower-body Channel 2 blend.
    ClearLegState();
}

bool HandleCameraPitchInput(uint32_t camera, uint32_t work, uint32_t plw, int32_t mouseDeltaY) noexcept {
    g_state.cam = camera;
    if (!IsHoldAimActive() || plw != g_state.plw)
        return false;

    if (Memory::Read8(kSystemWork + kCameraFrozen) != 0u)
        return true;

    const bool invertY = (Memory::Read8(camera + kCamFlags) & 2u) != 0u;
    const float scale = float(GameStep::Scale());
    const float maxPitch = g_state.underwater ? kWaterMaxPitchRad : kLandMaxPitchRad;

    float dPitch = 0.0f;

    // 1. Mouse Y look (mouseDeltaY > 0 means mouse moved DOWN -> pitch DOWN)
    if (mouseDeltaY != 0) {
        const float px = float(std::clamp<int32_t>(mouseDeltaY, -512, 512));
        dPitch -= px * 0.0038f;
    }

    // 2. Smooth analog right stick Y (rightY > 0 = UP -> pitch UP)
    const ClassicControllerSample sample = ReadHostController();
    const float ry = ShapeAnalogStick(sample.rightY, 48.0f);
    if (ry != 0.0f) {
        // ~95 deg/s at full stick (1 tick = 1/30 s -> ~3.17 deg/tick)
        dPitch += ry * (3.15f * kDegToRad) * scale;
    } else if (CamCommand(plw, 9)) {
        // Fallback for keyboard / digital camera keys
        const bool upCmd = CamCommand(plw, 1) || CamCommand(plw, 2);
        const bool downCmd = CamCommand(plw, 3) || CamCommand(plw, 4);
        if (upCmd)
            dPitch += (2.5f * kDegToRad) * scale;
        else if (downCmd)
            dPitch -= (2.5f * kDegToRad) * scale;
    }

    if (invertY)
        dPitch = -dPitch;

    g_state.aimPitchRad = std::clamp(g_state.aimPitchRad + dPitch, -maxPitch, maxPitch);

    // Keep camera work pitch target synced so releasing R has zero snap.
    const uint32_t pitchU16 = uint32_t(int16_t(std::lround(g_state.aimPitchRad * kRadToAngle))) & 0xFFFFu;
    Memory::Write32(work + kCamPitchTarget, pitchU16);
    Memory::Write8(work + kCamManualPitch, 1u);
    Memory::Write8(work + kCamPitchHold, 30u);
    return true;
}

bool HandleCameraYawInput(uint32_t camera, uint32_t work, uint32_t plw, int32_t mouseDeltaX) noexcept {
    g_state.cam = camera;
    if (!IsHoldAimActive() || plw != g_state.plw)
        return false;

    if (Memory::Read8(kSystemWork + kCameraFrozen) != 0u)
        return true;

    const bool invertX = (Memory::Read8(camera + kCamFlags) & 1u) != 0u;
    const float scale = float(GameStep::Scale());

    float dYaw = 0.0f;

    // 1. Mouse X look (in controller_host.cpp, moving mouse RIGHT makes mouseDeltaX < 0,
    //    and decreasing MH3 yaw rotates the view RIGHT!)
    if (mouseDeltaX != 0) {
        const float px = float(std::clamp<int32_t>(mouseDeltaX, -512, 512));
        dYaw += px * 0.0040f;
    }

    // 2. Smooth analog right stick X (rightX > 0 = RIGHT -> DECREASE MH3 yaw)
    const ClassicControllerSample sample = ReadHostController();
    const float rx = ShapeAnalogStick(sample.rightX, 48.0f);
    if (rx != 0.0f) {
        // ~135 deg/s at full stick (1 tick = 1/30 s -> ~4.5 deg/tick)
        dYaw -= rx * (4.5f * kDegToRad) * scale;
    } else if (CamCommand(plw, 9)) {
        // Fallback for keyboard / digital camera keys (bit 6 = left/+yaw, bit 8 = right/-yaw)
        if (CamCommand(plw, 6))
            dYaw += (3.8f * kDegToRad) * scale;
        else if (CamCommand(plw, 8))
            dYaw -= (3.8f * kDegToRad) * scale;
    }

    if (invertX)
        dYaw = -dYaw;

    g_state.aimYawRad = WrapAngleRad(g_state.aimYawRad + dYaw);

    // Keep camera work yaw synced behind aimYawRad so FieldCameraUpdate tracks smoothly.
    const uint32_t camYawU16 = (RadToMh3Angle(g_state.aimYawRad) + 0x8000u) & 0xFFFFu;
    Memory::Write32(work + kCamYawTarget, camYawU16);
    Memory::Write8(work + kCamTurned, 0u);
    Memory::Write8(work + kCamFollowing, 0u);
    Memory::Write8(work + kCamSnapped, 0u);
    return true;
}

bool ApplyAimCamera(CpuContext* ctx, uint32_t cam) {
    g_state.cam = cam;

    if (!IsEnabled()) {
        SetVanillaReticleHidden(false);
        return false;
    }

    const uint32_t plw = Memory::Read32(cam + kCamPlayerWork);
    if (!InRam(plw) || plw != g_state.plw)
        return false;

    // Never interfere with Tap-R first-person sniper scope!
    if (Memory::Read8(plw + kPlwScoped) != 0u) {
        g_state.aimZoom = 0.0f;
        SetVanillaReticleHidden(false);
        return false;
    }

    // Smoothly ramp aimZoom in (~0.16s) and out (~0.18s)
    const float dtStep = float(GameStep::Scale());
    if (g_state.holdAim) {
        g_state.aimZoom = std::min(1.0f, g_state.aimZoom + dtStep * 0.21f);
    } else {
        g_state.aimZoom = std::max(0.0f, g_state.aimZoom - dtStep * 0.19f);
    }

    SetVanillaReticleHidden(g_state.holdAim || g_state.aimZoom > 0.05f);

    if (g_state.aimZoom <= 0.001f) {
        g_state.hasCameraTarget = false;
        return false;
    }

    GuestFrame frame(ctx, 0x80);
    GuestCall game{ctx};

    // Read normal field camera eye, target, and FOV produced just before us by FieldCameraUpdate.
    float normEye[3], normTarget[3];
    for (uint32_t i = 0; i < 3; ++i) {
        normEye[i] = Memory::ReadFloat32(cam + kCamEye + 4u * i);
        normTarget[i] = Memory::ReadFloat32(cam + kCamTarget + 4u * i);
    }
    const float normFov = Memory::ReadFloat32(cam + kCamFov);
    if (normFov > 20.0f && normFov <= 100.0f) {
        g_state.savedFov = normFov;
    }

    // Compute over-the-shoulder aim camera pose around player position.
    const float px = Memory::ReadFloat32(plw + kPlwPosition + 0);
    const float py = Memory::ReadFloat32(plw + kPlwPosition + 4);
    const float pz = Memory::ReadFloat32(plw + kPlwPosition + 8);

    const bool underwater = g_state.underwater;
    const float shoulderR = underwater ? kWaterShoulderR : kLandShoulderR;
    const float backDist = underwater ? kWaterBackDist : kLandBackDist;
    const float eyeH = underwater ? kWaterEyeHeight : kLandEyeHeight;

    float fwd[3], right[3];
    ComputeAimBasis(g_state.aimYawRad, g_state.aimPitchRad, fwd, right);

    // Shoulder pivot slightly to the hunter's right at head/shoulder height.
    const float pivot[3] = {
        px + right[0] * shoulderR,
        py + eyeH,
        pz + right[2] * shoulderR,
    };

    float aimEye[3] = {
        pivot[0] - fwd[0] * backDist,
        pivot[1] - fwd[1] * backDist,
        pivot[2] - fwd[2] * backDist,
    };

    const float aimTarget[3] = {
        pivot[0] + fwd[0] * kConvergeDist,
        pivot[1] + fwd[1] * kConvergeDist,
        pivot[2] + fwd[2] * kConvergeDist,
    };

    // Native wall-collision raycast from hunter center to desired aimEye so camera never clips walls.
    const uint32_t fromBuf = frame[8];
    const uint32_t toBuf = frame[24];
    const uint32_t hitBuf = frame[40];
    Memory::WriteFloat32(fromBuf + 0, px);
    Memory::WriteFloat32(fromBuf + 4, py + eyeH);
    Memory::WriteFloat32(fromBuf + 8, pz);
    Memory::WriteFloat32(toBuf + 0, aimEye[0]);
    Memory::WriteFloat32(toBuf + 4, aimEye[1]);
    Memory::WriteFloat32(toBuf + 8, aimEye[2]);

    const uint32_t areaId = Memory::Contains(kAreaIdAddr, 1) ? Memory::Read8(kAreaIdAddr) : 0u;
    const float rayRadius = Memory::Contains(kCamRayRadAddr, 4) ? Memory::ReadFloat32(kCamRayRadAddr) : 30.0f;
    const int32_t wallHit = int32_t(game.Call<kCameraWallRay>(
        {fromBuf, toBuf, hitBuf, 1u, 0xFFFFu, areaId, 1u}, {double(rayRadius)}));
    if (wallHit > 0) {
        aimEye[0] = Memory::ReadFloat32(hitBuf + 0);
        aimEye[2] = Memory::ReadFloat32(hitBuf + 8);
        Memory::WriteFloat32(toBuf + 0, aimEye[0]);
        Memory::WriteFloat32(toBuf + 8, aimEye[2]);
    }
    // Keep eye safely above floor geometry.
    game.Call<kCameraGround>({toBuf, uint32_t(int32_t(-5)), areaId});
    aimEye[0] = Memory::ReadFloat32(toBuf + 0);
    aimEye[1] = Memory::ReadFloat32(toBuf + 4);
    aimEye[2] = Memory::ReadFloat32(toBuf + 8);

    // Record exact center-screen target point for StepPlayer's parallax convergence.
    g_state.camTarget[0] = aimTarget[0];
    g_state.camTarget[1] = aimTarget[1];
    g_state.camTarget[2] = aimTarget[2];
    g_state.hasCameraTarget = true;

    // Smoothly blend normal camera <-> over-the-shoulder aim camera.
    const float w = SmoothStep(g_state.aimZoom);
    const uint32_t outEye = frame[56];
    const uint32_t outTarget = frame[72];
    for (uint32_t i = 0; i < 3; ++i) {
        const float ex = normEye[i] + (aimEye[i] - normEye[i]) * w;
        const float tx = normTarget[i] + (aimTarget[i] - normTarget[i]) * w;
        Memory::WriteFloat32(outEye + 4u * i, ex);
        Memory::WriteFloat32(outTarget + 4u * i, tx);
        Memory::WriteFloat32(cam + kCamOldEye + 4u * i, ex);
        Memory::WriteFloat32(cam + kCamOldTarget + 4u * i, tx);
    }

    const float outFov = g_state.savedFov + (kAimFovDeg - g_state.savedFov) * w;

    // Keep camera work angles aligned while aiming so releasing R transitions seamlessly.
    if (g_state.holdAim) {
        const uint32_t camYawU16 = (RadToMh3Angle(g_state.aimYawRad) + 0x8000u) & 0xFFFFu;
        const uint32_t camPitchU16 = uint32_t(int16_t(std::lround(g_state.aimPitchRad * kRadToAngle))) & 0xFFFFu;
        Memory::Write32(cam + kCamYaw, camYawU16);
        Memory::Write32(cam + kCamYawTarget, camYawU16);
        Memory::Write32(cam + kCamPitch, camPitchU16);
        Memory::Write32(cam + kCamPitchTarget, camPitchU16);
    }

    // Clear vanilla AimCamera state so it never fights us on release.
    Memory::Write8(cam + kCamAimOn, 0u);
    Memory::Write16(cam + kCamAimOffset, 0u);
    Memory::WriteFloat32(cam + kCamTwist, 0.0f);

    game.Call<kCameraSet>({0u, outEye, outTarget}, {double(outFov), 0.0});
    return true;
}

bool QueryLowerBodyBlend(uint32_t channelSet, uint32_t node, float& legBlend) noexcept {
    if (!g_state.legBlendActive || channelSet == 0 || channelSet != g_state.channelSet)
        return false;
    if (node >= 64u)
        return false;
    const uint64_t bit = (1ULL << node);
    const auto& m = g_state.cachedMasks;
    if ((m.anyMask & bit) == 0ULL)
        return false;
    if (g_state.legBlend <= 0.001f)
        return false;

    if (!InRam(g_state.plw) || !InRam(g_state.charHolder))
        return false;
    if (!IsBowgun(g_state.plw) || Memory::Read8(g_state.plw + kPlwWeaponOut) != 1u ||
        Memory::Read8(g_state.plw + kPlwScoped) != 0u)
        return false;
    const uint32_t curStep = Memory::Read32(g_state.plw + kPlwSteps);
    if (curStep - g_state.activeStep > 2u)
        return false;

    // Monster Hunter Rise-style smooth per-bone blend gradient up the spine:
    //   Legs (100%) -> Hips/Pelvis (100%) -> COG (75% reload / 95% aim)
    //   -> Lower Spine BD-00 (48% reload / 20% aim) -> Upper Chest BD-01 (20% reload / 0% aim)
    // Eliminates waist snapping/broken-spine artifacts AND gives the torso live stride motion!
    float boneFactor = 0.0f;
    if (m.legMask & bit) {
        boneFactor = 1.00f;
    } else if (m.waistMask & bit) {
        boneFactor = g_state.underwater ? 0.55f : 1.00f;
    } else if (m.cogMask & bit) {
        boneFactor = g_state.underwater ? 0.00f : (g_state.reloading ? 0.75f : 0.95f);
    } else if (m.lowerSpineMask & bit) {
        boneFactor = g_state.underwater ? (g_state.reloading ? 0.25f : 0.00f)
                                        : (g_state.reloading ? 0.48f : 0.20f);
    } else if (m.upperChestMask & bit) {
        boneFactor = (!g_state.underwater && g_state.reloading) ? 0.20f : 0.00f;
    }

    const float w = g_state.legBlend * boneFactor;
    if (w <= 0.001f)
        return false;

    legBlend = w;
    return true;
}

ReticleState GetReticleState() noexcept {
    ReticleState st{};
    if (!IsEnabled() || g_state.aimZoom <= 0.05f)
        return st;
    if (!InRam(g_state.plw) || !IsBowgun(g_state.plw) ||
        Memory::Read8(g_state.plw + kPlwWeaponOut) != 1u ||
        Memory::Read8(g_state.plw + kPlwScoped) != 0u)
        return st;

    st.visible = true;
    st.alpha = SmoothStep(g_state.aimZoom);
    st.recoil = g_state.recoilPulse;
    st.reloading = g_state.reloading;
    st.underwater = g_state.underwater;
    return st;
}

} // namespace BowgunModern
