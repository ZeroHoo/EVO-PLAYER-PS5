// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2025 lsfg-vk
// SPDX-License-Identifier: GPL-3.0-or-later

// PS5SX2 (2026-11-14, AI-assisted): Eden's renderer_vulkan/present/lsfg_chain.h on lsfg_vk.h (lsfg_common.h says what changed:
// the namespace, no MemoryAllocator, the wrapper's handles).

#pragma once

#include <array>
#include <memory>

#include "lsfg_alpha.h"
#include "lsfg_beta.h"
#include "lsfg_common.h"
#include "lsfg_delta.h"
#include "lsfg_gamma.h"
#include "lsfg_generate.h"
#include "lsfg_mipmaps.h"

namespace lsfg {

class LsfgShaders;

constexpr size_t LSFG_DELTA_INSTANCES = 3;

// Shared, resolution-independent compute pipelines (25 unique shaders -> 25 pipelines,
// compiled once per session instead of 76 pipelines on every resolution/flow-scale rebuild).
struct LsfgPipelines {
    LsfgPipelines(const Device& device, const LsfgShaders& shaders);
    LsfgPipelines(const LsfgPipelines&) = delete;
    LsfgPipelines& operator=(const LsfgPipelines&) = delete;

    LsfgPass mipmaps;
    LsfgAlphaPasses alpha;
    LsfgBetaPasses beta;
    LsfgGammaPasses gamma;
    LsfgDeltaPasses delta;
    LsfgPass generate;
};

class LsfgChain {
public:
    LsfgChain(const Device& device, const LsfgShaders& shaders,
              VkExtent2D extent, VkFormat format, f32 flow_scale);
    // EVO Player: zero-copy chain reusing pre-compiled shared pipelines and borrowed views.
    LsfgChain(const Device& device, const LsfgPipelines& pipelines,
              VkExtent2D extent, VkFormat format, f32 flow_scale,
              VkImageView frame_view_0, VkImageView frame_view_1,
              VkImageView output_view);

    LsfgChain(const LsfgChain&) = delete;
    LsfgChain& operator=(const LsfgChain&) = delete;

    // PS5SX2: clears the black 1x1 image once (before the first dispatch).
    void Prepare(CommandBuffer cmdbuf);

    void DispatchShared(CommandBuffer cmdbuf, u64 frame_count, bool run_beta = true);

    void DispatchGeneration(CommandBuffer cmdbuf, u64 frame_count, size_t generation_count,
                            size_t generation, u32 target, VkImage image, VkExtent2D extent);

    // EVO Player: arbitrary interpolation phase t in (0, 1) on dynamic generation slot (0..LSFG_GENERATION_SLOTS-1).
    void DispatchGenerationDynamic(CommandBuffer cmdbuf, u64 frame_count, size_t slot,
                                   f32 timestamp, VkExtent2D extent);

    void SetTarget(const Device& device, size_t generation_count, size_t generation, u32 target,
                   VkImageView view) {
        generate.SetTarget(device, LsfgGenerationSlot(generation_count, generation), target, view);
    }

    [[nodiscard]] LsfgImage& Input(u64 frame_count) {
        return frames[frame_count % frames.size()];
    }

    [[nodiscard]] LsfgImage& FlowLevel(size_t level) {
        return mipmaps.Output(level);
    }

    [[nodiscard]] LsfgImage& AlphaOutput(size_t level, u64 frame_count, size_t index) {
        return alpha[level].Outputs()[frame_count % LSFG_HISTORY_SLOTS][index];
    }

    [[nodiscard]] LsfgImage& BetaOutput(size_t level) {
        return beta.Output(level);
    }

    [[nodiscard]] LsfgImage& GammaOutput(size_t index) {
        return gamma[index].Output();
    }

    [[nodiscard]] LsfgImage& DeltaOutput1(size_t index) {
        return delta[index].Output1();
    }

    [[nodiscard]] LsfgImage& DeltaOutput2(size_t index) {
        return delta[index].Output2();
    }

private:
    std::unique_ptr<LsfgPipelines> owned_pipelines;
    const LsfgPipelines* pipelines{};
    LsfgResources resources;
    DescriptorPool descriptor_pool;
    LsfgImage null_image; // PS5SX2
    bool prepared = false;

    LsfgImagePair frames;
    LsfgMipmaps mipmaps;
    std::array<LsfgAlpha, LSFG_MIP_LEVELS> alpha;
    LsfgBeta beta;
    std::array<LsfgGamma, LSFG_MIP_LEVELS> gamma;
    std::array<LsfgDelta, LSFG_DELTA_INSTANCES> delta;
    LsfgGenerate generate;
};

} // namespace lsfg
