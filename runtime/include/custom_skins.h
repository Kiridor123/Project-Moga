#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct NativeDrawSnapshot;
struct NativeLightingSnapshot;

namespace CustomSkins {

inline constexpr uint32_t kMaxSkinBones = 128;

struct SkinEntry {
    std::string id;          // Filename stem or filename (e.g. "2B_Classic.glb")
    std::string displayName; // Human-friendly name (e.g. "2B Classic")
    std::string path;        // Full filesystem path
};

// Per-draw payload recorded into NativeFramePacket on the game/draw thread
// and consumed by the render thread inside Draw(const Packet&).
struct SkinDrawSubmission {
    std::string skinPath;
    uint32_t boneCount = 0;
    std::array<float, kMaxSkinBones * 12> boneMatrices{}; // Row-major 3x4 view-space skin matrices
};

// ---- UI / Config API (thread-safe) ----
std::string GetSkinsDirectory();
std::vector<SkinEntry> ListAvailableSkins();
std::string GetActiveSkinId();
void SetActiveSkinId(const std::string& skinId);
bool HasActiveSkin() noexcept;

// ---- Frame & Scene Hooks (game / draw thread) ----
void BeginFrame();
void NoteViewCamera(uint32_t worldMtxAddr, uint32_t cameraAddr);
// Called from MH3_ModelSceneOpa / MH3_ModelSceneXlu / Scene::Handler (tasks 6 & 7).
// Returns true if `scnMdl` is a local-hunter body/armor model that should be suppressed
// while a custom .glb skin is active (also submits the custom skin draw once per view).
bool InterceptModelSceneDraw(uint32_t scnMdl, bool isXlu);

// ---- Render Thread Execution ----
void RenderCustomSkin(const SkinDrawSubmission& sub,
                      const NativeDrawSnapshot& drawSnap,
                      const NativeLightingSnapshot& lightSnap);

} // namespace CustomSkins
