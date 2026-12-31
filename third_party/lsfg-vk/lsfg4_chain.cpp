// SPDX-License-Identifier: GPL-3.0-or-later
//
// LSFG 4.0 compute pipelines and scheduled frame-generation chain (see lsfg4_chain.h).
// Chain topology credited to Longshot Oberon (gpu/vk/lsfg4_chain.h & vk_lossless.cpp).

#include "lsfg4_chain.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

#include "lsfg_shaders.h"

#ifdef ORBIS_VULKAN
extern "C" void* ps5vk_debug_image_storage(VkImage image, size_t* bytes);
extern "C" void ps5vk_flush_cpu_cache(const void* address, size_t bytes);
#endif

namespace lsfg
{

const std::array<Lsfg4Shape, LSFG4_PIPELINE_COUNT> LSFG4_SHAPES = {{
	{401, 1, 1, 1, 8, {1, 0}},
	{402, 0, 1, 1, 3, {1, 0}},
	{403, 0, 2, 4, 2, {0, 1}},
	{404, 1, 2, 13, 1, {0, 1}},
	{405, 0, 2, 9, 3, {0, 1}},
	{406, 0, 1, 3, 4, {0, 0}},
	{407, 0, 1, 4, 4, {0, 0}},
	{408, 0, 1, 4, 4, {0, 0}},
	{409, 0, 1, 4, 4, {0, 0}},
	{410, 0, 2, 5, 1, {0, 1}},
	{411, 0, 2, 9, 4, {0, 1}},
	{412, 0, 1, 4, 4, {0, 0}},
	{413, 0, 1, 4, 4, {0, 0}},
	{414, 0, 1, 4, 4, {0, 0}},
	{415, 0, 2, 5, 1, {0, 1}},
	{416, 0, 1, 1, 2, {0, 0}},
	{417, 0, 1, 2, 2, {0, 0}},
	{418, 0, 1, 4, 2, {0, 0}},
	{419, 0, 1, 2, 4, {0, 0}},
	{420, 0, 1, 6, 4, {0, 0}},
	{421, 0, 1, 4, 4, {0, 0}},
	{422, 0, 2, 10, 2, {0, 1}},
	{423, 0, 1, 2, 2, {0, 0}},
	{424, 0, 1, 2, 2, {0, 0}},
	{425, 0, 1, 2, 2, {0, 0}},
	{426, 0, 2, 4, 2, {0, 1}},
	{432, 0, 1, 4, 4, {1, 0}},
}};

namespace
{

constexpr int LSFG4_MOST_LEVELS = 10;
constexpr int LSFG4_FINE_LEVELS = 3;
constexpr int LSFG4_AGES = 2;

struct Lsfg4Constants
{
	u32 offset[2];      // I@0:8
	u32 colour_kind;    // A@8:4
	u32 hdr;            // H@12:4
	f32 inverse_scale;  // R@16:4
	f32 time;           // T@20:4
	u32 unused[2];      // pad to 32 bytes
};
static_assert(sizeof(Lsfg4Constants) == 32);

bool SupportsComputeImageFormat(VkPhysicalDevice physical, VkFormat fmt)
{
	VkFormatProperties props = {};
	vkGetPhysicalDeviceFormatProperties(physical, fmt, &props);
	const VkFormatFeatureFlags want =
		VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT |
		VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
		VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
	return (props.optimalTilingFeatures & want) == want;
}

size_t ShapeIndex(u16 id)
{
	for (size_t i = 0; i < LSFG4_SHAPES.size(); ++i)
	{
		if (LSFG4_SHAPES[i].id == id)
			return i;
	}
	return LSFG4_SHAPES.size();
}

int LevelsFor(u32 fw, u32 fh)
{
	int l = LSFG4_MOST_LEVELS;
	const double shortest = static_cast<double>(std::min(fw, fh));
	while (l > 0 && std::ceil(shortest / std::pow(2.0, l + 1)) < 2.0)
		--l;
	return l;
}

LsfgPass MakePassForShape(const Device& device, const LsfgShaders& shaders, const Lsfg4Shape& s)
{
	if (s.constants)
	{
		return LsfgPass(device, shaders, s.id,
			{{s.constants, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER},
			 {s.samplers, VK_DESCRIPTOR_TYPE_SAMPLER},
			 {s.reads, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE},
			 {s.writes, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}});
	}
	return LsfgPass(device, shaders, s.id,
		{{s.samplers, VK_DESCRIPTOR_TYPE_SAMPLER},
		 {s.reads, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE},
		 {s.writes, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}});
}

void WriteConstantsBuffer(Buffer& buf, f32 inv_scale, f32 timestamp)
{
	if (!buf)
		return;
	Lsfg4Constants c = {};
	c.inverse_scale = inv_scale;
	c.time = timestamp;
	const std::span<u8> mapped = buf.Mapped();
	std::memcpy(mapped.data(), &c, sizeof(c));
	buf.Flush();
#ifdef ORBIS_VULKAN
	ps5vk_flush_cpu_cache(mapped.data(), mapped.size());
#endif
}

} // Anonymous namespace

Lsfg4Formats ProbeLsfg4Formats(VkPhysicalDevice physical)
{
	Lsfg4Formats out;
	if (physical == VK_NULL_HANDLE)
		return out;

	if (!SupportsComputeImageFormat(physical, VK_FORMAT_R8G8B8A8_UNORM))
		return out;
	out.rgba8 = VK_FORMAT_R8G8B8A8_UNORM;

	if (SupportsComputeImageFormat(physical, VK_FORMAT_R16G16_SFLOAT))
		out.rg16f = VK_FORMAT_R16G16_SFLOAT;
	else if (SupportsComputeImageFormat(physical, VK_FORMAT_R16G16B16A16_SFLOAT))
		out.rg16f = VK_FORMAT_R16G16B16A16_SFLOAT;
	else
		return out;

	if (SupportsComputeImageFormat(physical, VK_FORMAT_R16_SFLOAT))
		out.r16f = VK_FORMAT_R16_SFLOAT;
	else if (SupportsComputeImageFormat(physical, VK_FORMAT_R32_SFLOAT))
		out.r16f = VK_FORMAT_R32_SFLOAT;
	else if (SupportsComputeImageFormat(physical, VK_FORMAT_R16G16_SFLOAT))
		out.r16f = VK_FORMAT_R16G16_SFLOAT;
	else if (SupportsComputeImageFormat(physical, VK_FORMAT_R16G16B16A16_SFLOAT))
		out.r16f = VK_FORMAT_R16G16B16A16_SFLOAT;
	else
		return out;

	out.valid = true;
	return out;
}

Lsfg4Pipelines::Lsfg4Pipelines(const Device& device, const LsfgShaders& shaders)
{
	for (size_t i = 0; i < LSFG4_SHAPES.size(); ++i)
	{
		passes[i] = MakePassForShape(device, shaders, LSFG4_SHAPES[i]);
		if (!device.Ok())
			return;
	}
}

Lsfg4Chain::Lsfg4Chain(const Device& device_, const Lsfg4Pipelines& pipelines_, const Lsfg4Formats& formats,
	VkExtent2D extent_, f32 flow_scale, VkImageView frame_view_0, VkImageView frame_view_1,
	VkImageView output_view_, VkImageView copy_view_)
	: device{&device_}
	, pipelines{&pipelines_}
	, extent{extent_}
	, frame_views{frame_view_0, frame_view_1}
	, output_view{output_view_}
	, copy_view{copy_view_}
{
	if (!device->Ok() || !formats.valid)
	{
		if (device->Ok())
			device->Fail("LSFG 4.0 required storage image formats unavailable", VK_ERROR_FORMAT_NOT_SUPPORTED);
		return;
	}

	const u32 w = extent.width;
	const u32 h = extent.height;
	const u32 min_dim = std::min(w, h);
	if (min_dim < 257u)
	{
		device->Fail("video resolution too small for LSFG 4.0 (requires >= 257px short side)", VK_ERROR_INITIALIZATION_FAILED);
		return;
	}

	// Ensure flow pyramid reaches at least 7 levels (min(flow_w, flow_h) >= 257) even on 480p/540p with Low scale.
	f32 scale = std::clamp(flow_scale, 0.25f, 1.0f);
	const f32 min_scale = 257.5f / static_cast<f32>(min_dim);
	if (scale < min_scale)
		scale = std::min(1.0f, min_scale);
	effective_scale = scale;

	const u32 flow_w = static_cast<u32>(std::floor(static_cast<f32>(w) * scale));
	const u32 flow_h = static_cast<u32>(std::floor(static_cast<f32>(h) * scale));
	levels = LevelsFor(flow_w, flow_h);
	if (levels < 7)
	{
		device->Fail("LSFG 4.0 pyramid levels < 7", VK_ERROR_INITIALIZATION_FAILED);
		return;
	}

	// 1. Describe the exact LSFG 4.0 step graph (adapted from Longshot Oberon's lsfg4_chain.h).
	const auto up = [](u32 v, u32 d) -> u32 { return (v + d - 1u) / d; };
	const auto sw = [&](int n) -> u32 { return std::max(1u, up(flow_w, 1u << n)); };
	const auto sh = [&](int n) -> u32 { return std::max(1u, up(flow_h, 1u << n)); };
	const auto add_pic = [&](int n, PicFormat f, bool kept = false) -> int {
		pictures.push_back({sw(n), sh(n), f, kept, 0, 0, -1});
		return static_cast<int>(pictures.size()) - 1;
	};
	const auto add_pics = [&](int count, int n, PicFormat f = PicFormat::RGBA8, bool kept = false) {
		std::vector<int> v;
		v.reserve(static_cast<size_t>(count));
		for (int i = 0; i < count; ++i)
			v.push_back(add_pic(n, f, kept));
		return v;
	};
	const auto reads = [](std::initializer_list<std::vector<int>> groups, int age = 0) {
		std::vector<Read> r;
		for (const auto& g : groups)
			for (int p : g)
				r.push_back({p, age});
		return r;
	};
	const auto add_step = [&](u16 shader, std::vector<Read> in, std::vector<int> out, u32 gx, u32 gy) -> Step& {
		Step& s = steps.emplace_back();
		s.shader = shader;
		s.program = ShapeIndex(shader);
		s.in = std::move(in);
		s.out = std::move(out);
		s.groups[0] = gx;
		s.groups[1] = gy;
		return s;
	};
	const auto at8x8 = [&](int n) { return std::array<u32, 2>{up(sw(n), 8u), up(sh(n), 8u)}; };
	const auto at8x4 = [&](int n) { return std::array<u32, 2>{up(sw(n), 8u), up(sh(n), 4u)}; };
	const int L = levels;

	// Downsample pyramid for current frame (401 writes OutputC to PIC_COPY and Output0..6 to sizes[0..6]).
	std::vector<int> sizes;
	sizes.reserve(static_cast<size_t>(L));
	for (int k = 0; k < 7; ++k)
		sizes.push_back(add_pic(k, PicFormat::RGBA8));
	{
		std::vector<int> out{PIC_COPY};
		out.insert(out.end(), sizes.begin(), sizes.end());
		Step& s = add_step(401, {{PIC_NOW, 0}}, std::move(out), up(w, 64u), up(h, 64u));
		s.constants = 1;
		s.features = true;
	}
	if (L > 7)
	{
		std::vector<int> out;
		for (int k = 7; k < 10; ++k)
			out.push_back(add_pic(k, PicFormat::RGBA8));
		for (int k = 7; k < L; ++k)
			sizes.push_back(out[static_cast<size_t>(k - 7)]);
		add_step(402, {{sizes[6], 0}}, std::move(out), up(sw(6), 8u), up(sh(6), 8u)).features = true;
	}

	// Per-level features (416..421), kept for 2 frames (age 0 and age 1).
	std::vector<std::vector<int>> features(static_cast<size_t>(L));
	for (int k = L - 1; k >= 0; --k)
	{
		const auto g1 = at8x8(k + 1);
		const auto g2 = at8x8(k + 2);
		const std::vector<int> a = add_pics(2, k + 1);
		const std::vector<int> b = add_pics(2, k + 1);
		const std::vector<int> m = add_pics(2, k + 1);
		add_step(416, reads({{sizes[static_cast<size_t>(k)]}}), a, g1[0], g1[1]).features = true;
		add_step(417, reads({a}), b, g1[0], g1[1]).features = true;
		add_step(418, reads({a, b}), m, g1[0], g1[1]).features = true;
		const std::vector<int> d = add_pics(4, k + 2);
		const std::vector<int> e = add_pics(4, k + 2);
		add_step(419, reads({m}), d, g2[0], g2[1]).features = true;
		add_step(420, reads({m, d}), e, g2[0], g2[1]).features = true;
		features[static_cast<size_t>(k)] = add_pics(4, k + 2, PicFormat::RGBA8, true);
		add_step(421, reads({e}), features[static_cast<size_t>(k)], g2[0], g2[1]).features = true;
	}

	// Bidirectional optical flow, secondary flow (3 finest levels), and 4 occlusion/visibility maps.
	const auto both = [&](int k, bool back) {
		std::vector<Read> r = reads({features[static_cast<size_t>(k)]}, back ? 0 : 1);
		const std::vector<Read> s = reads({features[static_cast<size_t>(k)]}, back ? 1 : 0);
		r.insert(r.end(), s.begin(), s.end());
		return r;
	};
	std::array<int, 2> flow = {PIC_NONE, PIC_NONE};
	std::array<int, 2> second = {PIC_NONE, PIC_NONE};
	std::array<int, 4> shown = {PIC_NONE, PIC_NONE, PIC_NONE, PIC_NONE};

	for (int k = L - 1; k >= 0; --k)
	{
		const auto g = at8x4(k + 2);
		const auto gh = at8x4(k + 3);

		std::array<int, 2> new_flow{};
		for (int way = 0; way < 2; ++way)
		{
			std::vector<Read> in = both(k, way == 1);
			in.push_back({flow[static_cast<size_t>(way)], 0});
			const std::vector<int> t1 = add_pics(3, k + 2);
			add_step(405, std::move(in), t1, g[0], g[1]);
			const std::vector<int> t2 = add_pics(4, k + 3);
			const std::vector<int> t3 = add_pics(4, k + 3);
			const std::vector<int> t4 = add_pics(4, k + 3);
			const std::vector<int> t5 = add_pics(4, k + 3);
			add_step(406, reads({t1}), t2, gh[0], gh[1]);
			add_step(407, reads({t2}), t3, gh[0], gh[1]);
			add_step(408, reads({t3}), t4, gh[0], gh[1]);
			add_step(409, reads({t4}), t5, gh[0], gh[1]);
			const std::vector<int> t6 = add_pics(4, k + 2);
			add_step(432, reads({t5}), t6, g[0], g[1]);
			new_flow[static_cast<size_t>(way)] = add_pic(k + 2, PicFormat::RG16F);
			std::vector<Read> fin = reads({t6});
			fin.push_back({flow[static_cast<size_t>(way)], 0});
			add_step(410, std::move(fin), {new_flow[static_cast<size_t>(way)]}, g[0], g[1]);
		}
		flow = new_flow;

		if (k < LSFG4_FINE_LEVELS)
		{
			std::array<int, 2> new_second{};
			for (int way = 0; way < 2; ++way)
			{
				std::vector<Read> in = both(k, way == 1);
				in.push_back({second[static_cast<size_t>(way)], 0});
				const std::vector<int> t1 = add_pics(4, k + 2);
				add_step(411, std::move(in), t1, g[0], g[1]);
				const std::vector<int> t2 = add_pics(4, k + 3);
				const std::vector<int> t3 = add_pics(4, k + 3);
				const std::vector<int> t4 = add_pics(4, k + 3);
				add_step(412, reads({t1}), t2, gh[0], gh[1]);
				add_step(413, reads({t2}), t3, gh[0], gh[1]);
				add_step(414, reads({t3}), t4, gh[0], gh[1]);
				const std::vector<int> t5 = add_pics(4, k + 2);
				add_step(432, reads({t4}), t5, g[0], g[1]);
				new_second[static_cast<size_t>(way)] = add_pic(k + 2, PicFormat::RG16F);
				std::vector<Read> fin = reads({t5});
				fin.push_back({second[static_cast<size_t>(way)], 0});
				add_step(415, std::move(fin), {new_second[static_cast<size_t>(way)]}, g[0], g[1]);
			}
			second = new_second;
		}

		std::array<int, 4> new_shown{};
		for (int way = 0; way < 2; ++way)
		{
			std::vector<Read> in = both(k, way == 1);
			in.push_back({flow[static_cast<size_t>(way)], 0});
			in.push_back({k < LSFG4_FINE_LEVELS ? second[static_cast<size_t>(way)] : PIC_NONE, 0});
			const std::vector<int> t1 = add_pics(2, k + 2);
			add_step(422, std::move(in), t1, g[0], g[1]);
			const std::vector<int> t2 = add_pics(2, k + 3);
			const std::vector<int> t3 = add_pics(2, k + 3);
			const std::vector<int> t4 = add_pics(2, k + 3);
			add_step(423, reads({t1}), t2, gh[0], gh[1]);
			add_step(424, reads({t2}), t3, gh[0], gh[1]);
			add_step(425, reads({t3}), t4, gh[0], gh[1]);
			const std::vector<int> t5 = add_pics(4, k + 2);
			std::vector<Read> r = reads({t4});
			r.push_back({PIC_NONE, 0});
			r.push_back({PIC_NONE, 0});
			add_step(432, std::move(r), t5, g[0], g[1]);
			new_shown[static_cast<size_t>(way)] = add_pic(k + 2, PicFormat::R16F);
			new_shown[static_cast<size_t>(way + 2)] = add_pic(k + 2, PicFormat::R16F);
			add_step(426,
				{{t5[0], 0}, {t5[1], 0}, {shown[static_cast<size_t>(way)], 0}, {shown[static_cast<size_t>(way + 2)], 0}},
				{new_shown[static_cast<size_t>(way)], new_shown[static_cast<size_t>(way + 2)]}, g[0], g[1]);
		}
		shown = new_shown;
	}

	const int j1 = add_pic(2, PicFormat::R16F);
	const int j2 = add_pic(2, PicFormat::R16F);
	add_step(403, {{second[0], 0}, {second[1], 0}, {shown[2], 0}, {shown[3], 0}}, {j1, j2}, up(w, 64u), up(h, 64u));

	// Final synthesis pass (404): only pass that depends on interpolation timestamp `phase`.
	Step& made = add_step(404,
		{{PIC_BEFORE, 0}, {PIC_NOW, 0}, {flow[0], 0}, {flow[1], 0}, {second[0], 0}, {second[1], 0},
		 {shown[0], 0}, {shown[1], 0}, {shown[2], 0}, {shown[3], 0}, {j1, 0}, {j2, 0}, {PIC_NONE, 0}},
		{PIC_MADE}, up(w, 16u), up(h, 16u));
	made.constants = 2;

	// 2. Schedule steps into parallel dependency groups and alias non-overlapping picture lifetimes.
	int features_until = -1;
	for (Step& s : steps)
	{
		if (s.program >= LSFG4_SHAPES.size())
		{
			device->Fail("LSFG 4.0 unknown shader in chain", VK_ERROR_INITIALIZATION_FAILED);
			return;
		}
		const Lsfg4Shape& want = LSFG4_SHAPES[s.program];
		if (s.in.size() != want.reads || s.out.size() != want.writes ||
			(s.constants != 0u) != (want.constants != 0u))
		{
			device->Fail("LSFG 4.0 step binding mismatch", VK_ERROR_INITIALIZATION_FAILED);
			return;
		}
		for (const Read& r : s.in)
		{
			if (r.picture >= 0 && r.age == 0)
				s.group = std::max(s.group, pictures[static_cast<size_t>(r.picture)].from + 1);
		}
		if (s.features)
			features_until = std::max(features_until, s.group);
		else
			s.group = std::max(s.group, features_until + 1);
		for (int p : s.out)
		{
			if (p >= 0)
			{
				pictures[static_cast<size_t>(p)].from = s.group;
				pictures[static_cast<size_t>(p)].until = s.group;
			}
		}
	}

	for (const Step& s : steps)
	{
		if (!s.features && s.group <= features_until)
		{
			device->Fail("LSFG 4.0 schedule phase ordering violation", VK_ERROR_INITIALIZATION_FAILED);
			return;
		}
		for (const Read& r : s.in)
		{
			if (r.picture >= 0)
				pictures[static_cast<size_t>(r.picture)].until = std::max(pictures[static_cast<size_t>(r.picture)].until, s.group);
		}
	}

	std::stable_sort(steps.begin(), steps.end(), [](const Step& a, const Step& b) {
		return a.group < b.group;
	});
	group_count = steps.empty() ? 0 : (steps.back().group + 1);

	gen_step_index = steps.size();
	for (size_t i = 0; i < steps.size(); ++i)
	{
		if (steps[i].shader == 404u)
		{
			gen_step_index = i;
			break;
		}
	}
	if (gen_step_index >= steps.size())
	{
		device->Fail("LSFG 4.0 missing shader 404 step", VK_ERROR_INITIALIZATION_FAILED);
		return;
	}

	const auto resolve_format = [&](PicFormat pf) -> VkFormat {
		switch (pf)
		{
			case PicFormat::RG16F: return formats.rg16f;
			case PicFormat::R16F: return formats.r16f;
			case PicFormat::RGBA8:
			default: return formats.rgba8;
		}
	};

	std::vector<size_t> pic_order(pictures.size());
	for (size_t i = 0; i < pictures.size(); ++i)
		pic_order[i] = i;
	std::stable_sort(pic_order.begin(), pic_order.end(), [&](size_t a, size_t b) {
		return pictures[a].from < pictures[b].from;
	});

	const auto add_slot = [&](u32 pw, u32 ph, VkFormat fmt, int until) -> int {
		image_meta.push_back({pw, ph, fmt, until});
		return static_cast<int>(image_meta.size()) - 1;
	};

	for (size_t idx : pic_order)
	{
		Picture& p = pictures[idx];
		const VkFormat vk_fmt = resolve_format(p.format);
		if (p.kept)
		{
			p.slot = add_slot(p.w, p.h, vk_fmt, std::numeric_limits<int>::max());
			for (int age = 1; age < LSFG4_AGES; ++age)
				add_slot(p.w, p.h, vk_fmt, std::numeric_limits<int>::max());
			continue;
		}
		p.slot = -1;
		for (size_t i = 0; i < image_meta.size(); ++i)
		{
			ImageSlotMeta& m = image_meta[i];
			if (m.w == p.w && m.h == p.h && m.format == vk_fmt && m.until < p.from)
			{
				p.slot = static_cast<int>(i);
				m.until = p.until;
				break;
			}
		}
		if (p.slot < 0)
			p.slot = add_slot(p.w, p.h, vk_fmt, p.until);
	}

	// 3. Allocate GPU images, samplers, null 1x1 black image, and UBOs.
	const VkImageUsageFlags img_usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
	images.reserve(image_meta.size());
	for (const ImageSlotMeta& m : image_meta)
	{
		images.emplace_back(*device, VkExtent2D{m.w, m.h}, m.format, img_usage);
		if (!device->Ok())
			return;
	}

	if (copy_view == VK_NULL_HANDLE)
	{
		copy_scratch = LsfgImage(*device, VkExtent2D{w, h}, formats.rgba8, img_usage);
		if (!device->Ok())
			return;
		copy_view = copy_scratch.View();
	}

	null_image = LsfgImage(*device, VkExtent2D{1u, 1u}, formats.rgba8,
		VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
	if (!device->Ok())
		return;
#ifdef ORBIS_VULKAN
	// Clear null_image on CPU once so inline compute command buffers never record vkCmdClearColorImage.
	if (null_image.Handle() != VK_NULL_HANDLE)
	{
		size_t null_bytes = 0;
		if (void* ptr = ps5vk_debug_image_storage(null_image.Handle(), &null_bytes); ptr && null_bytes)
		{
			std::memset(ptr, 0, null_bytes);
			ps5vk_flush_cpu_cache(ptr, null_bytes);
		}
		null_image.SetLayout(VK_IMAGE_LAYOUT_GENERAL);
	}
#endif

	sampler_black = CreateLsfgSampler(*device, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER, VK_COMPARE_OP_NEVER, false);
	sampler_edge = CreateLsfgSampler(*device, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_COMPARE_OP_NEVER, false);
	if (!device->Ok())
		return;

	ubo_features = CreateUploadBuffer(*device, sizeof(Lsfg4Constants),
		VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
	WriteConstantsBuffer(ubo_features, 1.0f / effective_scale, 0.0f);
	for (size_t s = 0; s < LSFG_GENERATION_SLOTS; ++s)
	{
		ubo_gen[s] = CreateUploadBuffer(*device, sizeof(Lsfg4Constants),
			VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
		WriteConstantsBuffer(ubo_gen[s], 1.0f / effective_scale, 0.5f);
	}
	if (!device->Ok())
		return;

	// 4. Size and create the VkDescriptorPool from exact descriptor counts across all parities/slots.
	u32 total_sets = 0;
	u32 ubo_descs = 0;
	u32 smp_descs = 0;
	u32 srv_descs = 0;
	u32 uav_descs = 0;
	for (size_t idx = 0; idx < steps.size(); ++idx)
	{
		const Lsfg4Shape& sh_info = LSFG4_SHAPES[steps[idx].program];
		const u32 copies = (idx == gen_step_index) ? static_cast<u32>(2u * LSFG_GENERATION_SLOTS) : 2u;
		total_sets += copies;
		ubo_descs += copies * sh_info.constants;
		smp_descs += copies * sh_info.samplers;
		srv_descs += copies * sh_info.reads;
		uav_descs += copies * sh_info.writes;
	}

	std::array<VkDescriptorPoolSize, 4> pool_sizes = {{
		{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, std::max(ubo_descs, 8u)},
		{VK_DESCRIPTOR_TYPE_SAMPLER, std::max(smp_descs, 8u)},
		{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, std::max(srv_descs, 8u)},
		{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, std::max(uav_descs, 8u)},
	}};
	VkDescriptorPoolCreateInfo dpci = {};
	dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
	dpci.maxSets = total_sets + 8u;
	dpci.poolSizeCount = static_cast<u32>(pool_sizes.size());
	dpci.pPoolSizes = pool_sizes.data();
	VkDescriptorPool raw_pool = VK_NULL_HANDLE;
	const VkResult dpr = vkCreateDescriptorPool(device->device, &dpci, nullptr, &raw_pool);
	if (dpr != VK_SUCCESS)
	{
		device->Fail("vkCreateDescriptorPool (LSFG 4.0)", dpr);
		return;
	}
	descriptor_pool = DescriptorPool(device->device, raw_pool);

	// 5. Allocate and pre-write all descriptor sets (zero per-frame vkUpdateDescriptorSets).
	auto resolve_view = [&](int pic, int age, size_t parity) -> VkImageView {
		if (pic == PIC_BEFORE)
			return frame_views[1u - parity];
		if (pic == PIC_NOW)
			return frame_views[parity];
		if (pic == PIC_MADE)
			return output_view;
		if (pic == PIC_COPY)
			return copy_view;
		if (pic < 0)
			return null_image.View();
		const Picture& q = pictures[static_cast<size_t>(pic)];
		if (!q.kept)
			return images[static_cast<size_t>(q.slot)].View();
		const size_t idx = (parity + static_cast<size_t>(LSFG4_AGES) - static_cast<size_t>(age % LSFG4_AGES)) %
			static_cast<size_t>(LSFG4_AGES);
		return images[static_cast<size_t>(q.slot) + idx].View();
	};

	LsfgDescriptorWriter::SetNullView(null_image.View());
	for (size_t idx = 0; idx < steps.size(); ++idx)
	{
		Step& s = steps[idx];
		const Lsfg4Shape& sh_info = LSFG4_SHAPES[s.program];
		const LsfgPass& pass = pipelines->passes[s.program];

		if (idx == gen_step_index)
		{
			std::array<VkDescriptorSetLayout, 2 * LSFG_GENERATION_SLOTS> layouts;
			layouts.fill(pass.SetLayout());
			DescriptorSets allocated = AllocateDescriptorSets(*device, *descriptor_pool, layouts);
			if (!device->Ok())
			{
				LsfgDescriptorWriter::SetNullView(VK_NULL_HANDLE);
				return;
			}
			for (size_t parity = 0; parity < 2; ++parity)
			{
				for (size_t slot = 0; slot < LSFG_GENERATION_SLOTS; ++slot)
				{
					VkDescriptorSet ds = allocated[parity * LSFG_GENERATION_SLOTS + slot];
					gen_sets[parity][slot] = ds;
					LsfgDescriptorWriter writer(ds);
					writer.AddUniformBuffer(*ubo_gen[slot], sizeof(Lsfg4Constants));
					for (u8 si = 0; si < sh_info.samplers; ++si)
						writer.AddSampler(sh_info.sampler_reg[si] == 0 ? *sampler_black : *sampler_edge);
					for (const Read& r : s.in)
						writer.AddSampledView(resolve_view(r.picture, r.age, parity));
					for (int out_pic : s.out)
						writer.AddStorageView(resolve_view(out_pic, 0, parity));
					writer.Build(*device);
				}
			}
		}
		else
		{
			std::array<VkDescriptorSetLayout, 2> layouts = {pass.SetLayout(), pass.SetLayout()};
			DescriptorSets allocated = AllocateDescriptorSets(*device, *descriptor_pool, layouts);
			if (!device->Ok())
			{
				LsfgDescriptorWriter::SetNullView(VK_NULL_HANDLE);
				return;
			}
			for (size_t parity = 0; parity < 2; ++parity)
			{
				s.sets[parity] = allocated[parity];
				LsfgDescriptorWriter writer(allocated[parity]);
				if (sh_info.constants)
					writer.AddUniformBuffer(*ubo_features, sizeof(Lsfg4Constants));
				for (u8 si = 0; si < sh_info.samplers; ++si)
					writer.AddSampler(sh_info.sampler_reg[si] == 0 ? *sampler_black : *sampler_edge);
				for (const Read& r : s.in)
					writer.AddSampledView(resolve_view(r.picture, r.age, parity));
				for (int out_pic : s.out)
					writer.AddStorageView(resolve_view(out_pic, 0, parity));
				writer.Build(*device);
			}
		}
	}
	LsfgDescriptorWriter::SetNullView(VK_NULL_HANDLE);

	valid = device->Ok();
}

void Lsfg4Chain::UpdateGenConstants(size_t slot, f32 timestamp)
{
	WriteConstantsBuffer(ubo_gen[slot % LSFG_GENERATION_SLOTS], 1.0f / effective_scale, timestamp);
}

void Lsfg4Chain::EmitGroupBarrier(CommandBuffer cmdbuf, const std::vector<int>& written_prev,
	const std::vector<int>& written_next)
{
	std::vector<VkImageMemoryBarrier> barriers;
	barriers.reserve(written_prev.size() + written_next.size() + 1u);
	auto push_img = [&](LsfgImage& img, VkAccessFlags src_access, VkAccessFlags dst_access) {
		if (img.Handle() == VK_NULL_HANDLE)
			return;
		VkImageMemoryBarrier b = {};
		b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		b.srcAccessMask = (img.Layout() == VK_IMAGE_LAYOUT_UNDEFINED) ? 0u : src_access;
		b.dstAccessMask = dst_access;
		b.oldLayout = img.Layout();
		b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
		b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		b.image = img.Handle();
		b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
		barriers.push_back(b);
		img.SetLayout(VK_IMAGE_LAYOUT_GENERAL);
	};

	const VkAccessFlags rw = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
	for (int slot : written_prev)
	{
		if (slot >= 0 && static_cast<size_t>(slot) < images.size())
			push_img(images[static_cast<size_t>(slot)], VK_ACCESS_SHADER_WRITE_BIT, rw);
	}
	for (int slot : written_next)
	{
		if (slot >= 0 && static_cast<size_t>(slot) < images.size())
		{
			if (std::find(written_prev.begin(), written_prev.end(), slot) == written_prev.end())
				push_img(images[static_cast<size_t>(slot)], VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
		}
	}
	if (copy_scratch.Handle() != VK_NULL_HANDLE && copy_scratch.Layout() == VK_IMAGE_LAYOUT_UNDEFINED)
		push_img(copy_scratch, 0u, VK_ACCESS_SHADER_WRITE_BIT);

	if (!barriers.empty())
	{
		cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
			0, {}, {}, barriers);
	}
}

void Lsfg4Chain::DispatchFeatures(CommandBuffer cmdbuf, u64 frame_count)
{
	if (!valid)
		return;

	const size_t parity = static_cast<size_t>(frame_count % 2u);
	auto collect_group_outputs = [&](int group, std::vector<int>& out_slots) {
		out_slots.clear();
		for (const Step& s : steps)
		{
			if (!s.features || s.group != group)
				continue;
			for (int p : s.out)
			{
				if (p < 0)
					continue;
				const Picture& q = pictures[static_cast<size_t>(p)];
				const int slot = q.kept ? (q.slot + static_cast<int>(parity)) : q.slot;
				if (std::find(out_slots.begin(), out_slots.end(), slot) == out_slots.end())
					out_slots.push_back(slot);
			}
		}
	};

	std::vector<int> prev_written;
	std::vector<int> next_written;
	int cur_group = -1;
	u16 bound_shader = 0;

	for (const Step& s : steps)
	{
		if (!s.features)
			continue;
		if (s.group != cur_group)
		{
			collect_group_outputs(s.group, next_written);
			EmitGroupBarrier(cmdbuf, prev_written, next_written);
			prev_written.swap(next_written);
			cur_group = s.group;
		}
		const LsfgPass& pass = pipelines->passes[s.program];
		if (bound_shader != s.shader)
		{
			pass.BindPipeline(cmdbuf);
			bound_shader = s.shader;
		}
		pass.BindSet(cmdbuf, s.sets[parity]);
		cmdbuf.Dispatch(s.groups[0], s.groups[1], 1u);
	}

	if (!prev_written.empty())
	{
		next_written.clear();
		EmitGroupBarrier(cmdbuf, prev_written, next_written);
	}
}

void Lsfg4Chain::DispatchGenerationDynamic(CommandBuffer cmdbuf, u64 frame_count, size_t slot,
	f32 timestamp, bool run_motion)
{
	if (!valid)
		return;

	const size_t parity = static_cast<size_t>(frame_count % 2u);
	const size_t s_idx = slot % LSFG_GENERATION_SLOTS;
	UpdateGenConstants(s_idx, timestamp);

	if (run_motion)
	{
		auto collect_group_outputs = [&](int group, std::vector<int>& out_slots) {
			out_slots.clear();
			for (size_t i = 0; i < steps.size(); ++i)
			{
				const Step& s = steps[i];
				if (s.features || i == gen_step_index || s.group != group)
					continue;
				for (int p : s.out)
				{
					if (p < 0)
						continue;
					const Picture& q = pictures[static_cast<size_t>(p)];
					const int islot = q.kept ? (q.slot + static_cast<int>(parity)) : q.slot;
					if (std::find(out_slots.begin(), out_slots.end(), islot) == out_slots.end())
						out_slots.push_back(islot);
				}
			}
		};

		std::vector<int> prev_written;
		std::vector<int> next_written;
		int cur_group = -1;
		u16 bound_shader = 0;

		for (size_t i = 0; i < steps.size(); ++i)
		{
			const Step& s = steps[i];
			if (s.features || i == gen_step_index)
				continue;
			if (s.group != cur_group)
			{
				collect_group_outputs(s.group, next_written);
				EmitGroupBarrier(cmdbuf, prev_written, next_written);
				prev_written.swap(next_written);
				cur_group = s.group;
			}
			const LsfgPass& pass = pipelines->passes[s.program];
			if (bound_shader != s.shader)
			{
				pass.BindPipeline(cmdbuf);
				bound_shader = s.shader;
			}
			pass.BindSet(cmdbuf, s.sets[parity]);
			cmdbuf.Dispatch(s.groups[0], s.groups[1], 1u);
		}

		// Flush the last motion group outputs (flow/second/shown/j1/j2) before shader 404 reads them.
		if (!prev_written.empty())
		{
			next_written.clear();
			EmitGroupBarrier(cmdbuf, prev_written, next_written);
		}
	}

	const Step& gen = steps[gen_step_index];
	const LsfgPass& gen_pass = pipelines->passes[gen.program];
	gen_pass.Bind(cmdbuf, gen_sets[parity][s_idx]);
	cmdbuf.Dispatch(gen.groups[0], gen.groups[1], 1u);
}

} // namespace lsfg
