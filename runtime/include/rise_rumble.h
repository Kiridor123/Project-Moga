#pragma once

#include <cstdint>

struct CpuContext;

namespace RiseRumble {

// 0 = Off, 1 = Soft (45%), 2 = Normal / MH Rise (80%), 3 = Strong (100%)
int GetLevel() noexcept;
void SetLevel(int level) noexcept;
void PlayPreviewPulse() noexcept;

// Gameplay event hooks
void OnWeaponHitMonster(uint32_t monster, int32_t dealtDamage) noexcept;
void OnPlayerHealthChange(uint32_t plw, int16_t deltaHp, int16_t newHp) noexcept;
void StepPlayer(CpuContext* ctx, uint32_t plw);
void StepCameraShake(uint32_t cam) noexcept;
void StepNativeRumble(bool motorActive, int8_t stepsLeft) noexcept;

// Called by controller_host.cpp on the SDL polling thread to drive SDL_RumbleGamepad
// and SDL_RumbleGamepadTriggers safely.
struct MotorSample {
    uint16_t lowFreq = 0;      // Heavy bass motor (0..65535)
    uint16_t highFreq = 0;     // Crisp detail motor (0..65535)
    uint16_t triggerLeft = 0;  // Optional Impulse Trigger L
    uint16_t triggerRight = 0; // Optional Impulse Trigger R
};
MotorSample SampleMotors(bool menuOpen) noexcept;

} // namespace RiseRumble
