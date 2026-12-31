// SPDX-License-Identifier: GPL-3.0-or-later
//
// LSFG 4.0 (Lossless Scaling 3.3+) compute pipelines and scheduled frame-generation chain
// for EVO Player on PS5 (ps5vk + VMA).
//
// Chain topology and scheduling adapted from Longshot Oberon (gpu/vk/lsfg4_chain.h and
// gpu/vk/vk_lossless.cpp, GPL-3.0-or-later) onto EVO's ps5vk descriptor-set wrapper
// (no VK_KHR_push_descriptor, no vkCmdClearColorImage in inline compute command buffers,
// dynamic storage-format fallback for R16_SFLOAT -> R32_SFLOAT on ps5vk, and per-slot
// dynamic phase UBOs for arbitrary 24->60 / 30->60 fps interpolation timestamps).

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "lsfg_common.h"
#include "lsfg_vk.h"

namespace lsfg
{
class LsfgShaders;

struct Lsfg4Shape
{
	u16 id;
	u8 constants;
	u8 samplers;
	u8 reads;
	u8 writes;
	u8 sampler_reg[2]; // 0 = CLAMP_TO_BORDER transparent black (s0), 1 = CLAMP_TO_EDGE (s1)
};

constexpr size_t LSFG4_PIPELINE_COUNT = 27;

// Verified binding shapes and sampler registers for Lossless Scaling 3.3's 27 active LSFG 4.0 shaders
// (401..426 and 432; UI-detection shaders 427..431 are omitted for video playback).
extern const std::array<Lsfg4Shape, LSFG4_PIPELINE_COUNT> LSFG4_SHAPES;

struct Lsfg4Formats
{
	VkFormat rgba8 = VK_FORMAT_R8G8B8A8_UNORM;
	VkFormat rg16f = VK_FORMAT_R16G16_SFLOAT;
	VkFormat r16f = VK_FORMAT_R16_SFLOAT;
	bool valid = false;
};

// Probe physical device for storage+sampled+linear formats needed by LSFG 4.0.
// On ps5vk, R16_SFLOAT lacks STORAGE_IMAGE_BIT and transparently falls back to R32_SFLOAT.
Lsfg4Formats ProbeLsfg4Formats(VkPhysicalDevice physical);

// Resolution-independent LSFG 4.0 compute pipelines (27 unique shaders -> 27 pipelines,
// compiled once per session and persisted via PS5VK_SHADER_CACHE_DIR).
struct Lsfg4Pipelines
{
	Lsfg4Pipelines(const Device& device, const LsfgShaders& shaders);
	Lsfg4Pipelines(const Lsfg4Pipelines&) = delete;
	Lsfg4Pipelines& operator=(const Lsfg4Pipelines&) = delete;

	std::array<LsfgPass, LSFG4_PIPELINE_COUNT> passes;
};

// Zero-copy LSFG 4.0 compute chain with lifetime-aliased intermediate images and
// pre-allocated VkDescriptorSets (2 frame parities for features & motion, 2*3 sets for shader 404).
class Lsfg4Chain
{
public:
	Lsfg4Chain(const Device& device, const Lsfg4Pipelines& pipelines, const Lsfg4Formats& formats,
		VkExtent2D extent, f32 flow_scale, VkImageView frame_view_0, VkImageView frame_view_1,
		VkImageView output_view, VkImageView copy_view = VK_NULL_HANDLE);

	Lsfg4Chain(const Lsfg4Chain&) = delete;
	Lsfg4Chain& operator=(const Lsfg4Chain&) = delete;

	// Runs feature extraction (401, optional 402, and 416..421 across all pyramid levels)
	// for the newly arrived source frame at `frame_count % 2`.
	void DispatchFeatures(CommandBuffer cmdbuf, u64 frame_count);

	// Runs motion/occlusion estimation (405..415, 422..426, 432, 403) when `run_motion` is true,
	// then synthesizes the interpolated frame at arbitrary `timestamp` in (0, 1) via shader 404.
	// Because LSFG 4.0's motion passes are timestamp-independent, consecutive phases for the same
	// source frame pair (e.g. 24->60 fps t=0.4 then t=0.8) can pass `run_motion = false` and
	// execute only the single shader 404 dispatch.
	void DispatchGenerationDynamic(CommandBuffer cmdbuf, u64 frame_count, size_t slot,
		f32 timestamp, bool run_motion);

	[[nodiscard]] bool IsValid() const { return valid; }
	[[nodiscard]] f32 EffectiveFlowScale() const { return effective_scale; }
	[[nodiscard]] int Levels() const { return levels; }
	[[nodiscard]] size_t StepCount() const { return steps.size(); }
	[[nodiscard]] size_t ImageCount() const { return images.size(); }
	[[nodiscard]] int GroupCount() const { return group_count; }

private:
	enum class PicFormat : u8
	{
		RGBA8,
		RG16F,
		R16F,
	};

	enum : int
	{
		PIC_NONE = -1,
		PIC_BEFORE = -2,
		PIC_NOW = -3,
		PIC_MADE = -4,
		PIC_COPY = -5,
	};

	struct Picture
	{
		u32 w = 1;
		u32 h = 1;
		PicFormat format = PicFormat::RGBA8;
		bool kept = false; // 2 copies: age 0 (current) and age 1 (previous)
		int from = 0;
		int until = 0;
		int slot = -1;
	};

	struct Read
	{
		int picture = PIC_NONE;
		int age = 0;
	};

	struct Step
	{
		u16 shader = 0;
		size_t program = 0;
		u8 constants = 0; // 0 none; 1 frame-level (401); 2 generation phase (404)
		std::vector<Read> in;
		std::vector<int> out;
		u32 groups[2] = {1, 1};
		int group = 0;
		bool features = false;
		std::array<VkDescriptorSet, 2> sets = {VK_NULL_HANDLE, VK_NULL_HANDLE};
	};

	struct ImageSlotMeta
	{
		u32 w = 0;
		u32 h = 0;
		VkFormat format = VK_FORMAT_UNDEFINED;
		int until = 0;
	};

	void UpdateGenConstants(size_t slot, f32 timestamp);
	void EmitGroupBarrier(CommandBuffer cmdbuf, const std::vector<int>& written_prev,
		const std::vector<int>& written_next);

	const Device* device{};
	const Lsfg4Pipelines* pipelines{};
	VkExtent2D extent{};
	f32 effective_scale = 0.75f;
	int levels = 0;
	int group_count = 0;
	bool valid = false;

	std::array<VkImageView, 2> frame_views = {VK_NULL_HANDLE, VK_NULL_HANDLE};
	VkImageView output_view = VK_NULL_HANDLE;
	VkImageView copy_view = VK_NULL_HANDLE;
	LsfgImage copy_scratch; // allocated only if caller passes copy_view == VK_NULL_HANDLE
	LsfgImage null_image;

	Sampler sampler_black;
	Sampler sampler_edge;
	Buffer ubo_features;
	std::array<Buffer, LSFG_GENERATION_SLOTS> ubo_gen;

	std::vector<Picture> pictures;
	std::vector<Step> steps;
	std::vector<LsfgImage> images;
	std::vector<ImageSlotMeta> image_meta;

	DescriptorPool descriptor_pool;
	size_t gen_step_index = 0;
	std::array<std::array<VkDescriptorSet, LSFG_GENERATION_SLOTS>, 2> gen_sets = {};
};

} // namespace lsfg
