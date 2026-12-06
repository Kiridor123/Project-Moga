#pragma once

#include <cstdint>

struct CpuContext;

namespace BowgunModern {

bool IsEnabled() noexcept;
void SetEnabled(bool enabled) noexcept;

// Runs once per player logic step (from PlayerTurnPort, 0x80260304):
//  - Tracks Hold-R 3rd-person modern aim mode (leaving Tap-R sniper scope untouched)
//  - Handles camera-relative 360-deg strafing while aiming, shooting, and reloading
//  - Handles hip-fire movement while shooting or reloading (land & underwater)
//  - Drives Channel 2 lower-body walk/swim animation without touching Channel 1 aim pitch
//  - Syncs hunter yaw/pitch and bowgun aim pitch (+0x64F) to converge on center reticle
void StepPlayer(CpuContext* ctx, uint32_t plw);

// Returns true when Hold-R modern aim is currently controlling the hunter's yaw/pitch
// (PlayerTurnPort should skip its vanilla TurnToward overwrite).
bool IsHoldAimActive() noexcept;

// Called from PlAimInputPort (0x8027A5E0): returns true if modern Hold-R aim owns
// aiming input this step (so vanilla d-pad/left-stick aim hijack is skipped).
bool ShouldOverrideAimInput(uint32_t plw) noexcept;

// Called from CameraPitchInputPort / CameraYawInputPort when Hold-R modern aim is active.
// Returns true if input was handled (suppressing vanilla camera swing-back / pitch snap).
bool HandleCameraPitchInput(uint32_t camera, uint32_t work, uint32_t plw, int32_t mouseDeltaY) noexcept;
bool HandleCameraYawInput(uint32_t camera, uint32_t work, uint32_t plw, int32_t mouseDeltaX) noexcept;

// Called from AimCameraPort (0x802B9C68): applies over-the-shoulder mini-zoom camera
// with smooth zoom-in/out and native wall/ground collision. Returns true if it took over.
bool ApplyAimCamera(CpuContext* ctx, uint32_t cam);

// Queried by AnmObjChrBlend::GetResult (anm_chr_blend.cpp) to blend lower-body walk/swim
// from MHchar Channel 2 while upper body keeps shooting/reloading + Channel 1 aim pitch.
bool QueryLowerBodyBlend(uint32_t channelSet, uint32_t node, float& legBlend) noexcept;

// Queried by TouchControls HUD pass to draw the centered crosshair reticle.
struct ReticleState {
    bool visible = false;
    float alpha = 0.0f;       // 0..1 smooth fade with aim zoom
    float recoil = 0.0f;      // 0..1 shot kick feedback
    bool reloading = false;   // dim/open ticks while reloading
    bool underwater = false;
};
ReticleState GetReticleState() noexcept;

} // namespace BowgunModern
