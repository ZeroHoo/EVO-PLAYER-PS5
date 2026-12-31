// SPDX-License-Identifier: GPL-3.0-or-later
// EVO Player LSFG 3.1 + 4.0 compute module (compiled into assets/lsfg/libevo_lsfg.so).
//
// Reuses ps5-vicefx's ps5vk + libpsbc + lsfg-vk + dxbc2spv stack and adds Longshot Oberon's
// FP16 DXBC->SPIR-V translator and LSFG 4.0 compute chain:
//  - Wave-ID ISA patch (evo_lsfg_code_flush replacing ps5vk_flush_cpu_cache in ps5vk_compute.o)
//  - Suppresses hardcoded /data/ps5-*.txt debug dumps from prebuilt driver archives
//  - Supports Lossless Scaling 3.2.2.0 (native 3.1 SPIR-V) and 3.3.0.0 (v2 dual 3.1 + 4.0 cache)
//  - Isolates LSFG 4.0 translation/load failures so LSFG 3.1 playback is never broken
//  - Compiles each model's shared compute pipelines once per session (persisted via PS5VK_SHADER_CACHE_DIR)
//  - Zero-copy input/output binding onto EVO's 64KB_R_X scratch targets via ps5vk_ps5_set_raw_view()
//    (both 8-bit 8_8_8_8_UNORM and 10-bit 2_10_10_10_UNORM)
//  - Inline compute PM4 generation via ps5vk_ps5_build_inline() directly into EVO's AGC DCB

#include "evo_lsfg_module.h"

#include "GS/Renderers/Vulkan/VKLoader.h"
#include "lossless_dll.h"
#include "lsfg4_chain.h"
#include "lsfg_chain.h"
#include "lsfg_common.h"
#include "lsfg_shaders.h"
#include "lsfg_translate.h"
#include "lsfg_vk.h"
#include "dxbc2spv/lsfg_cache.h"

#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <errno.h>
#include <fcntl.h>
#include <memory>
#include <string>
#include <unistd.h>

extern "C" {
void ps5vk_flush_cpu_cache(const void *address, size_t bytes);
void ps5vk_ps5_set_raw_view(VkImageView view, const uint32_t *words);
uint32_t ps5vk_ps5_build_inline(VkCommandBuffer commandBuffer, uint32_t *dst, uint32_t max_words,
                                const void *wait_address, uint32_t wait_value, uint32_t *marker,
                                uint32_t marker_value);
}

namespace {

constexpr uint32_t kFmt8888 = 56u;     /* GFX10 8_8_8_8_UNORM */
constexpr uint32_t kFmt2101010 = 50u;  /* GFX10 2_10_10_10_UNORM */

evo_lsfg_log_fn g_log_fn = nullptr;
std::string g_last_error;

void log_msg(int level, const char *fmt, ...)
{
    if (!g_log_fn)
        return;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    g_log_fn(level, buf);
}

void set_error(const std::string &msg)
{
    g_last_error = msg;
    log_msg(2, "%s", g_last_error.c_str());
}

/* Build GFX10 8-word T# matching EVO's 64KB_R_X (SW_MODE 27) COMP_SWAP=STD render targets
 * and ps5-vicefx's lh_words() (lsfg_hdr.inc). Works for both sampled reads and storage writes. */
void build_raw_tsharp(uint64_t gpu_addr, uint32_t width, uint32_t height, int fmt, uint32_t w[8])
{
    const uint32_t fmt_word = (fmt == EVO_LSFG_FMT_2101010) ? kFmt2101010 : kFmt8888;
    const uint32_t wm1 = width > 0 ? width - 1u : 0u;
    const uint32_t hm1 = height > 0 ? height - 1u : 0u;
    w[0] = static_cast<uint32_t>(gpu_addr >> 8);
    w[1] = (fmt_word << 20) | ((wm1 & 3u) << 30) | static_cast<uint32_t>(gpu_addr >> 40);
    w[2] = ((wm1 >> 2) & 0xfffu) | (hm1 << 14) | 0x80000000u; /* PS5VK_TEXTURE_RESOURCE_LEVEL */
    w[3] = 0x90000000u | 0x01b00000u | 0x0facu;               /* 2D | 64KB_R_X | RGBA */
    w[4] = 0u;
    w[5] = 0x00400000u;                                       /* PS5VK_TEXTURE_SINGLE_LEVEL */
    w[6] = 0u;
    w[7] = 0u;
}

struct LsfgState {
    bool initialized = false;
    uint32_t dll_caps = 0;

    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VmaAllocator allocator = VK_NULL_HANDLE;
    uint32_t queue_family = 0;

    VkCommandPool cmd_pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd_shared[EVO_LSFG_CMD_SLOTS] = {};
    VkCommandBuffer cmd_gen[EVO_LSFG_CMD_SLOTS] = {};

    lsfg::Device lsfg_dev;

    /* LSFG 3.1 state (always required) */
    std::unique_ptr<lsfg::LsfgShaders> shaders31;
    std::unique_ptr<lsfg::LsfgPipelines> pipelines31;
    std::unique_ptr<lsfg::LsfgChain> chain31;

    /* LSFG 4.0 state (optional; isolated so failures never break 3.1) */
    bool v40_available = false;
    lsfg::Lsfg4Formats formats40;
    std::unique_ptr<lsfg::LsfgShaders> shaders40;
    std::unique_ptr<lsfg::Lsfg4Pipelines> pipelines40;
    std::unique_ptr<lsfg::Lsfg4Chain> chain40;

    /* Tiny 8x8 dummy images whose views carry EVO's raw T# overrides. */
    lsfg::LsfgImage dummy_frame[2];
    lsfg::LsfgImage dummy_out;
    lsfg::LsfgImage dummy_copy;

    int requested_model = EVO_LSFG_MODEL_31;
    int active_model = 0; /* 0 = no chain, 3 = LSFG 3.1, 4 = LSFG 4.0 */
    uint32_t chain_w = 0;
    uint32_t chain_h = 0;
    float chain_flow_scale = 0.0f;

    uint64_t frame_count = 0;
    uint64_t last_shared_count = 0;
    int last_fmt = -1;
    bool can_generate = false;
    bool v40_motion_valid = false;
    uint64_t v40_motion_count = 0;
};

LsfgState g_st;

uint32_t g_wf_seen = 0;
uint32_t g_wf_codes = 0;
uint32_t g_wf_sites = 0;

void clear_raw_views()
{
    if (g_st.dummy_frame[0].View() != VK_NULL_HANDLE)
        ps5vk_ps5_set_raw_view(g_st.dummy_frame[0].View(), nullptr);
    if (g_st.dummy_frame[1].View() != VK_NULL_HANDLE)
        ps5vk_ps5_set_raw_view(g_st.dummy_frame[1].View(), nullptr);
    if (g_st.dummy_out.View() != VK_NULL_HANDLE)
        ps5vk_ps5_set_raw_view(g_st.dummy_out.View(), nullptr);
    if (g_st.dummy_copy.View() != VK_NULL_HANDLE)
        ps5vk_ps5_set_raw_view(g_st.dummy_copy.View(), nullptr);
}

void destroy_chain()
{
    clear_raw_views();
    g_st.chain31.reset();
    g_st.chain40.reset();
    g_st.active_model = 0;
    g_st.chain_w = 0;
    g_st.chain_h = 0;
    g_st.chain_flow_scale = 0.0f;
    g_st.frame_count = 0;
    g_st.last_shared_count = 0;
    g_st.last_fmt = -1;
    g_st.can_generate = false;
    g_st.v40_motion_valid = false;
    g_st.v40_motion_count = 0;
}

} // namespace

/* ---- Prebuilt driver hooks (redefined in copies of libps5vk.ps5.a / libpsbc_driver.ps5.a) ---- */

/* Wave-ID fix (ps5-vicefx/native/m3b3/fsr4/fsr4_wavefix.inc):
 * Patch libpsbc's TG_SIZE wave-ID extract (bits 20..24 -> bits 6..11) in every compiled
 * compute shader before ps5vk flushes its ISA cache. */
extern "C" __attribute__((used)) void evo_lsfg_code_flush(const void *address, size_t bytes)
{
    if (address && bytes >= 64u && (reinterpret_cast<uintptr_t>(address) & 0xffu) == 0u) {
        auto *w = reinterpret_cast<uint32_t *>(reinterpret_cast<uintptr_t>(address));
        const size_t n = bytes / 4u;
        uint32_t fixed = 0;
        for (size_t i = 0; i + 1 < n; i++) {
            if ((w[i] & 0xff80ff00u) == 0x9380ff00u && w[i + 1] == 0x00050014u) {
                w[i + 1] = 0x00060006u;
                fixed++;
                i++;
            }
        }
        g_wf_seen++;
        if (fixed) {
            g_wf_codes++;
            g_wf_sites += fixed;
        }
    }
    ps5vk_flush_cpu_cache(address, bytes);
}

/* Suppress hardcoded /data/ps5-*.txt debug dumps from prebuilt driver archives. */
extern "C" __attribute__((used)) int evo_lsfg_log_open(const char *path, int flags, ...)
{
    if (path && std::strncmp(path, "/data/ps5-", 10) == 0) {
        errno = ENOENT;
        return -1;
    }
    int mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, int);
        va_end(ap);
    }
    return open(path, flags, mode);
}

extern "C" __attribute__((used)) FILE *evo_lsfg_log_fopen(const char *path, const char *how)
{
    if (path && std::strncmp(path, "/data/ps5-", 10) == 0) {
        errno = ENOENT;
        return nullptr;
    }
    return std::fopen(path, how);
}

/* ---- Exported C ABI ---- */

extern "C" {

int evo_lsfg_mod_probe_dll(const char *dll_path, uint32_t *out_caps)
{
    return lsfg_cache_probe_dll(dll_path, out_caps);
}

int evo_lsfg_mod_init(evo_lsfg_log_fn log_fn,
                      const char *dll_path_arg,
                      const char *cache_path_arg)
{
    g_log_fn = log_fn;
    g_last_error.clear();
    if (g_st.initialized)
        return 0;

    /* 1. Locate Lossless.dll, probe capabilities, and prepare v2 dual-model cache. */
    char dll_path[256] = {};
    if (dll_path_arg && dll_path_arg[0]) {
        std::snprintf(dll_path, sizeof(dll_path), "%s", dll_path_arg);
    } else if (!lsfg_find_dll(dll_path, sizeof(dll_path))) {
        set_error("Lossless.dll not found in /data/evoplayer/lsfg, /mnt/usb0, or /data/viceFx/ps5-lsfg");
        return -1;
    }
    const char *cache_path = (cache_path_arg && cache_path_arg[0]) ? cache_path_arg : LSFG_CACHE_PATH;
    lsfg::SetLsfgSpirvCachePath(cache_path);

    g_st.dll_caps = 0;
    (void)lsfg_cache_probe_dll(dll_path, &g_st.dll_caps);
    log_msg(0, "found Lossless.dll at %s (caps=0x%x v3.1=%d v4.0=%d, cache=%s)",
            dll_path, g_st.dll_caps,
            (g_st.dll_caps & (LSFG_DLL_CAP_V31_SPIRV | LSFG_DLL_CAP_V31_DXBC)) ? 1 : 0,
            (g_st.dll_caps & (LSFG_DLL_CAP_V40_SPIRV | LSFG_DLL_CAP_V40_DXBC)) ? 1 : 0,
            cache_path);

    char cache_msg[320] = {};
    const int cache_rc = lsfg_cache_prepare_at(dll_path, cache_path, cache_msg, sizeof(cache_msg));
    if (cache_msg[0])
        log_msg(cache_rc < 0 ? 2 : 0, "cache: %s", cache_msg);
    if (cache_rc < 0) {
        set_error(cache_msg[0] ? cache_msg : "DXBC to SPIR-V translation failed");
        return -2;
    }

    lsfg::ShaderModules modules31;
    uint64_t dll_size = 0;
    const lsfg::LosslessStatus lstatus =
        lsfg::LoadShaderModulesForSet(dll_path, lsfg::LsfgShaderSet::V31_Performance, modules31, &dll_size);
    if (lstatus != lsfg::LosslessStatus::Ok) {
        set_error(std::string("LoadShaderModules(3.1) failed: ") + lsfg::LosslessStatusText(lstatus));
        return -3;
    }
    log_msg(0, "loaded %zu LSFG 3.1 shaders from %s (%llu bytes, %s, flags=0x%x)",
            modules31.size(), dll_path, static_cast<unsigned long long>(dll_size),
            lsfg::ShadersFromCache() ? "cached DXBC->SPIR-V" : "native SPIR-V",
            lsfg::LastCacheFlags());

    /* 2. Bring up ps5vk + VMA. */
    if (!Vulkan::LoadVulkanLibrary()) {
        set_error("Vulkan::LoadVulkanLibrary failed");
        return -4;
    }

    VkApplicationInfo app_info = {};
    app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app_info.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici = {};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app_info;
    VkResult vr = vkCreateInstance(&ici, nullptr, &g_st.instance);
    if (vr != VK_SUCCESS || g_st.instance == VK_NULL_HANDLE) {
        set_error(std::string("vkCreateInstance failed: ") + lsfg::VkResultName(vr));
        evo_lsfg_mod_shutdown();
        return -5;
    }
    if (!Vulkan::LoadVulkanInstanceFunctions(g_st.instance)) {
        set_error("Vulkan::LoadVulkanInstanceFunctions failed");
        evo_lsfg_mod_shutdown();
        return -6;
    }

    uint32_t pd_count = 0;
    vkEnumeratePhysicalDevices(g_st.instance, &pd_count, nullptr);
    if (pd_count == 0) {
        set_error("vkEnumeratePhysicalDevices returned 0 devices");
        evo_lsfg_mod_shutdown();
        return -7;
    }
    pd_count = 1;
    vr = vkEnumeratePhysicalDevices(g_st.instance, &pd_count, &g_st.physical);
    if (vr != VK_SUCCESS || g_st.physical == VK_NULL_HANDLE) {
        set_error(std::string("vkEnumeratePhysicalDevices failed: ") + lsfg::VkResultName(vr));
        evo_lsfg_mod_shutdown();
        return -8;
    }

    uint32_t qcount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g_st.physical, &qcount, nullptr);
    VkQueueFamilyProperties qprops[8] = {};
    if (qcount > 8)
        qcount = 8;
    vkGetPhysicalDeviceQueueFamilyProperties(g_st.physical, &qcount, qprops);
    uint32_t qf = UINT32_MAX;
    for (uint32_t i = 0; i < qcount; ++i) {
        if (qprops[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            qf = i;
            break;
        }
    }
    if (qf == UINT32_MAX) {
        set_error("no graphics/compute queue family");
        evo_lsfg_mod_shutdown();
        return -9;
    }
    g_st.queue_family = qf;

    const float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = qf;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;

    VkDeviceCreateInfo dci = {};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;

    vr = vkCreateDevice(g_st.physical, &dci, nullptr, &g_st.device);
    if (vr != VK_SUCCESS || g_st.device == VK_NULL_HANDLE) {
        set_error(std::string("vkCreateDevice failed: ") + lsfg::VkResultName(vr));
        evo_lsfg_mod_shutdown();
        return -10;
    }
    if (!Vulkan::LoadVulkanDeviceFunctions(g_st.device)) {
        set_error("Vulkan::LoadVulkanDeviceFunctions failed");
        evo_lsfg_mod_shutdown();
        return -11;
    }

    VmaAllocatorCreateInfo vci = {};
    vci.vulkanApiVersion = VK_API_VERSION_1_1;
    vci.flags = VMA_ALLOCATOR_CREATE_EXTERNALLY_SYNCHRONIZED_BIT;
    vci.physicalDevice = g_st.physical;
    vci.device = g_st.device;
    vci.instance = g_st.instance;
    vr = vmaCreateAllocator(&vci, &g_st.allocator);
    if (vr != VK_SUCCESS || g_st.allocator == VK_NULL_HANDLE) {
        set_error(std::string("vmaCreateAllocator failed: ") + lsfg::VkResultName(vr));
        evo_lsfg_mod_shutdown();
        return -12;
    }

    /* 3. Probe 3.1 storage-image format (ps5vk needs R32_SFLOAT in place of R8_UNORM). */
    auto supports_storage = [&](VkFormat f) {
        VkFormatProperties props = {};
        vkGetPhysicalDeviceFormatProperties(g_st.physical, f, &props);
        return (props.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0;
    };
    const bool r8_ok = supports_storage(lsfg::LSFG_FLOW_FORMAT);
    if (!r8_ok) {
        if (!supports_storage(VK_FORMAT_R32_SFLOAT)) {
            set_error("ps5vk supports neither R8_UNORM nor R32_SFLOAT storage images");
            evo_lsfg_mod_shutdown();
            return -13;
        }
        size_t retyped = 0;
        for (auto &[id, words] : modules31)
            retyped += lsfg::RetypeStorageImages(words, lsfg::SPIRV_IMAGE_FORMAT_R8, lsfg::SPIRV_IMAGE_FORMAT_R32F);
        lsfg::SetLsfgFlowFormat(VK_FORMAT_R32_SFLOAT);
        log_msg(0, "3.1 flow format: R32_SFLOAT (%zu R8 storage declarations retyped)", retyped);
    } else {
        lsfg::SetLsfgFlowFormat(lsfg::LSFG_FLOW_FORMAT);
    }

    /* 4. Create LSFG 3.1 shader modules once (reused across resolution / flow-scale changes). */
    g_st.lsfg_dev.physical = g_st.physical;
    g_st.lsfg_dev.device = g_st.device;
    g_st.lsfg_dev.allocator = g_st.allocator;
    g_st.lsfg_dev.error.clear();

    g_st.shaders31 = std::make_unique<lsfg::LsfgShaders>(g_st.lsfg_dev, modules31);
    if (!g_st.shaders31->IsValid() || !g_st.lsfg_dev.Ok()) {
        set_error(g_st.lsfg_dev.error.empty() ? "LsfgShaders(3.1) init failed" : g_st.lsfg_dev.error);
        evo_lsfg_mod_shutdown();
        return -14;
    }

    /* 5. Optionally load LSFG 4.0 shaders (isolated: any failure leaves 3.1 completely intact). */
    g_st.v40_available = false;
    g_st.formats40 = lsfg::ProbeLsfg4Formats(g_st.physical);
    if ((g_st.dll_caps & (LSFG_DLL_CAP_V40_SPIRV | LSFG_DLL_CAP_V40_DXBC)) != 0u) {
        if (!g_st.formats40.valid) {
            log_msg(1, "LSFG 4.0 unavailable: required compute image formats unsupported by driver");
        } else {
            lsfg::ShaderModules modules40;
            const lsfg::LosslessStatus st40 =
                lsfg::LoadShaderModulesForSet(dll_path, lsfg::LsfgShaderSet::V40, modules40);
            if (st40 != lsfg::LosslessStatus::Ok) {
                log_msg(1, "LSFG 4.0 unavailable: LoadShaderModules(4.0) -> %s", lsfg::LosslessStatusText(st40));
            } else {
                g_st.lsfg_dev.error.clear();
                g_st.shaders40 = std::make_unique<lsfg::LsfgShaders>(g_st.lsfg_dev, modules40);
                if (!g_st.shaders40->IsValid() || !g_st.lsfg_dev.Ok()) {
                    log_msg(1, "LSFG 4.0 shader module creation failed (%s) -> keeping 3.1 only",
                            g_st.lsfg_dev.error.c_str());
                    g_st.shaders40.reset();
                    g_st.lsfg_dev.error.clear();
                } else {
                    g_st.v40_available = true;
                    log_msg(0, "LSFG 4.0 shaders ready (%zu modules, fp16=%d, formats: rgba8=%d rg16f=%d r16f=%d)",
                            modules40.size(),
                            (lsfg::LastCacheFlags() & lsfg::CacheFlags::V40_FP16) ? 1 : 0,
                            static_cast<int>(g_st.formats40.rgba8),
                            static_cast<int>(g_st.formats40.rg16f),
                            static_cast<int>(g_st.formats40.r16f));
                }
            }
        }
    } else {
        log_msg(0, "LSFG 4.0 not present in Lossless.dll (3.2.x DLL); LSFG 3.1 available");
    }

    /* 6. Create 4 tiny 8x8 dummy images whose VkImageViews receive EVO's raw T# overrides. */
    const VkExtent2D tiny{8u, 8u};
    const VkImageUsageFlags dummy_usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
    g_st.dummy_frame[0] = lsfg::LsfgImage(g_st.lsfg_dev, tiny, VK_FORMAT_R8G8B8A8_UNORM, dummy_usage);
    g_st.dummy_frame[1] = lsfg::LsfgImage(g_st.lsfg_dev, tiny, VK_FORMAT_R8G8B8A8_UNORM, dummy_usage);
    g_st.dummy_out = lsfg::LsfgImage(g_st.lsfg_dev, tiny, VK_FORMAT_R8G8B8A8_UNORM, dummy_usage);
    g_st.dummy_copy = lsfg::LsfgImage(g_st.lsfg_dev, tiny, VK_FORMAT_R8G8B8A8_UNORM, dummy_usage);
    if (!g_st.lsfg_dev.Ok() || g_st.dummy_frame[0].View() == VK_NULL_HANDLE ||
        g_st.dummy_frame[1].View() == VK_NULL_HANDLE || g_st.dummy_out.View() == VK_NULL_HANDLE ||
        g_st.dummy_copy.View() == VK_NULL_HANDLE) {
        set_error(g_st.lsfg_dev.error.empty() ? "dummy view allocation failed" : g_st.lsfg_dev.error);
        evo_lsfg_mod_shutdown();
        return -15;
    }

    /* 7. Command pool and per-slot command buffers (EVO_LSFG_CMD_SLOTS = 3). */
    VkCommandPoolCreateInfo pci = {};
    pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = qf;
    vr = vkCreateCommandPool(g_st.device, &pci, nullptr, &g_st.cmd_pool);
    if (vr != VK_SUCCESS || g_st.cmd_pool == VK_NULL_HANDLE) {
        set_error(std::string("vkCreateCommandPool failed: ") + lsfg::VkResultName(vr));
        evo_lsfg_mod_shutdown();
        return -16;
    }

    VkCommandBufferAllocateInfo cbai = {};
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = g_st.cmd_pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = EVO_LSFG_CMD_SLOTS;
    if (vkAllocateCommandBuffers(g_st.device, &cbai, g_st.cmd_shared) != VK_SUCCESS ||
        vkAllocateCommandBuffers(g_st.device, &cbai, g_st.cmd_gen) != VK_SUCCESS) {
        set_error("vkAllocateCommandBuffers failed");
        evo_lsfg_mod_shutdown();
        return -17;
    }

    g_st.initialized = true;
    log_msg(0, "LSFG module initialized (3.1=ready, 4.0=%s)", g_st.v40_available ? "ready" : "unavailable");
    return 0;
}

int evo_lsfg_mod_has_model(int model_ver)
{
    if (!g_st.initialized)
        return 0;
    if (model_ver == EVO_LSFG_MODEL_40)
        return (g_st.v40_available && g_st.shaders40) ? 1 : 0;
    if (model_ver == EVO_LSFG_MODEL_31)
        return g_st.shaders31 ? 1 : 0;
    return 0;
}

int evo_lsfg_mod_set_model(int model_ver)
{
    const int target = (model_ver == EVO_LSFG_MODEL_40) ? EVO_LSFG_MODEL_40 : EVO_LSFG_MODEL_31;
    g_st.requested_model = target;
    return 0;
}

int evo_lsfg_mod_active_model(void)
{
    return g_st.active_model;
}

int evo_lsfg_mod_needs_rebuild(uint32_t src_w, uint32_t src_h, float flow_scale)
{
    if (!g_st.initialized)
        return 1;
    if (g_st.active_model != g_st.requested_model)
        return 1;
    if (g_st.active_model == EVO_LSFG_MODEL_40 && !g_st.chain40)
        return 1;
    if (g_st.active_model == EVO_LSFG_MODEL_31 && !g_st.chain31)
        return 1;
    if (g_st.active_model == 0)
        return 1;
    if (g_st.chain_w != src_w || g_st.chain_h != src_h)
        return 1;
    if (std::fabs(g_st.chain_flow_scale - flow_scale) > 0.005f)
        return 1;
    return 0;
}

int evo_lsfg_mod_ensure_chain(uint32_t src_w, uint32_t src_h, float flow_scale)
{
    if (!g_st.initialized || !g_st.shaders31) {
        set_error("evo_lsfg_mod_ensure_chain called before init");
        return -1;
    }
    if (src_w < 64u || src_h < 64u || src_w > 4096u || src_h > 2304u) {
        set_error("invalid video resolution for LSFG");
        return -2;
    }
    if (flow_scale < 0.25f)
        flow_scale = 0.25f;
    if (flow_scale > 1.0f)
        flow_scale = 1.0f;

    if (!evo_lsfg_mod_needs_rebuild(src_w, src_h, flow_scale))
        return 0;

    destroy_chain();
    g_st.lsfg_dev.error.clear();

    const VkExtent2D ext{src_w, src_h};
    bool compiled_now = false;

    if (g_st.requested_model == EVO_LSFG_MODEL_40) {
        if (!g_st.v40_available || !g_st.shaders40) {
            set_error("LSFG 4.0 shaders unavailable for current Lossless.dll");
            return -4;
        }
        if (!g_st.pipelines40) {
            g_wf_seen = g_wf_codes = g_wf_sites = 0;
            g_st.pipelines40 = std::make_unique<lsfg::Lsfg4Pipelines>(g_st.lsfg_dev, *g_st.shaders40);
            if (!g_st.lsfg_dev.Ok() || !g_st.pipelines40) {
                const std::string err = g_st.lsfg_dev.error.empty() ? "Lsfg4Pipelines compile failed" : g_st.lsfg_dev.error;
                g_st.pipelines40.reset();
                g_st.lsfg_dev.error.clear();
                set_error(err);
                return -3;
            }
            compiled_now = true;
            if (g_wf_sites > 0u) {
                log_msg(0, "compiled %u shared LSFG 4.0 pipelines (wavefix: %u/%u, %u sites)",
                        g_wf_seen, g_wf_codes, g_wf_seen, g_wf_sites);
            } else {
                log_msg(0, "compiled %u shared LSFG 4.0 pipelines", g_wf_seen);
            }
        }

        g_st.chain40 = std::make_unique<lsfg::Lsfg4Chain>(
            g_st.lsfg_dev, *g_st.pipelines40, g_st.formats40, ext, flow_scale,
            g_st.dummy_frame[0].View(), g_st.dummy_frame[1].View(),
            g_st.dummy_out.View(), g_st.dummy_copy.View());

        if (!g_st.lsfg_dev.Ok() || !g_st.chain40 || !g_st.chain40->IsValid()) {
            const std::string err = g_st.lsfg_dev.error.empty() ? "Lsfg4Chain build failed" : g_st.lsfg_dev.error;
            destroy_chain();
            g_st.lsfg_dev.error.clear();
            set_error(err);
            return -3;
        }

        g_st.active_model = EVO_LSFG_MODEL_40;
        g_st.chain_w = src_w;
        g_st.chain_h = src_h;
        g_st.chain_flow_scale = flow_scale;

        log_msg(0, "built LSFG 4.0 chain %ux%u flow=%.0f%% (eff=%.0f%%, %d levels, %zu steps in %d groups, %zu images, pipelines=%s)",
                src_w, src_h, static_cast<double>(flow_scale * 100.0f),
                static_cast<double>(g_st.chain40->EffectiveFlowScale() * 100.0f),
                g_st.chain40->Levels(), g_st.chain40->StepCount(), g_st.chain40->GroupCount(),
                g_st.chain40->ImageCount(), compiled_now ? "compiled" : "reused");
        return 0;
    }

    /* LSFG 3.1 path */
    if (!g_st.pipelines31) {
        g_wf_seen = g_wf_codes = g_wf_sites = 0;
        g_st.pipelines31 = std::make_unique<lsfg::LsfgPipelines>(g_st.lsfg_dev, *g_st.shaders31);
        if (!g_st.lsfg_dev.Ok() || !g_st.pipelines31) {
            const std::string err = g_st.lsfg_dev.error.empty() ? "LsfgPipelines compile failed" : g_st.lsfg_dev.error;
            g_st.pipelines31.reset();
            g_st.lsfg_dev.error.clear();
            set_error(err);
            return -3;
        }
        compiled_now = true;
        if (g_wf_sites > 0u) {
            log_msg(0, "compiled %u shared LSFG 3.1 pipelines (wavefix: %u/%u, %u sites)",
                    g_wf_seen, g_wf_codes, g_wf_seen, g_wf_sites);
        } else {
            log_msg(0, "compiled %u shared LSFG 3.1 pipelines", g_wf_seen);
        }
    }

    g_st.chain31 = std::make_unique<lsfg::LsfgChain>(
        g_st.lsfg_dev, *g_st.pipelines31, ext, VK_FORMAT_R8G8B8A8_UNORM, flow_scale,
        g_st.dummy_frame[0].View(), g_st.dummy_frame[1].View(), g_st.dummy_out.View());

    if (!g_st.lsfg_dev.Ok() || !g_st.chain31) {
        const std::string err = g_st.lsfg_dev.error.empty() ? "LsfgChain build failed" : g_st.lsfg_dev.error;
        destroy_chain();
        g_st.lsfg_dev.error.clear();
        set_error(err);
        return -3;
    }

    g_st.active_model = EVO_LSFG_MODEL_31;
    g_st.chain_w = src_w;
    g_st.chain_h = src_h;
    g_st.chain_flow_scale = flow_scale;

    log_msg(0, "built LSFG 3.1 chain %ux%u flow=%.0f%% (pipelines=%s)",
            src_w, src_h, static_cast<double>(flow_scale * 100.0f),
            compiled_now ? "compiled" : "reused");
    return 0;
}

void evo_lsfg_mod_reset(void)
{
    g_st.frame_count = 0;
    g_st.last_shared_count = 0;
    g_st.last_fmt = -1;
    g_st.can_generate = false;
    g_st.v40_motion_valid = false;
    g_st.v40_motion_count = 0;
}

uint32_t evo_lsfg_mod_record_shared_ex(uint32_t frame_slot,
                                       uint64_t curr_gpu_addr,
                                       uint64_t scratch_gpu_addr,
                                       uint32_t src_w, uint32_t src_h,
                                       int fmt,
                                       uint32_t *dst, uint32_t max_words,
                                       uint32_t *marker, uint32_t marker_value)
{
    if (!g_st.initialized || g_st.active_model == 0 || !dst || !marker || max_words < 64u ||
        curr_gpu_addr == 0u || (curr_gpu_addr & 0x1fffffull) != 0u ||
        src_w != g_st.chain_w || src_h != g_st.chain_h)
        return 0;

    if (g_st.active_model == EVO_LSFG_MODEL_40) {
        if (!g_st.chain40 || scratch_gpu_addr == 0u || (scratch_gpu_addr & 0x1fffffull) != 0u) {
            set_error("LSFG 4.0 record_shared requires 2MB-aligned scratch_gpu_addr for OutputC");
            return 0;
        }
    } else if (!g_st.chain31) {
        return 0;
    }

    if (g_st.last_fmt >= 0 && g_st.last_fmt != fmt) {
        log_msg(0, "format changed %d -> %d, resetting LSFG history", g_st.last_fmt, fmt);
        evo_lsfg_mod_reset();
    }
    g_st.last_fmt = fmt;

    const uint64_t count = g_st.frame_count;
    const size_t curr_idx = static_cast<size_t>(count % 2u);
    uint32_t words[8];
    build_raw_tsharp(curr_gpu_addr, src_w, src_h, fmt, words);
    ps5vk_ps5_set_raw_view(g_st.dummy_frame[curr_idx].View(), words);

    if (g_st.active_model == EVO_LSFG_MODEL_40) {
        uint32_t w_copy[8];
        build_raw_tsharp(scratch_gpu_addr, src_w, src_h, fmt, w_copy);
        ps5vk_ps5_set_raw_view(g_st.dummy_copy.View(), w_copy);
    }

    VkCommandBuffer cmd = g_st.cmd_shared[frame_slot % EVO_LSFG_CMD_SLOTS];
    if (vkResetCommandBuffer(cmd, 0) != VK_SUCCESS)
        return 0;
    VkCommandBufferBeginInfo bi = {};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(cmd, &bi) != VK_SUCCESS)
        return 0;

    bool ready_to_gen = false;
    if (g_st.active_model == EVO_LSFG_MODEL_40) {
        g_st.chain40->DispatchFeatures(lsfg::CommandBuffer(cmd), count);
        ready_to_gen = (count >= 1u); /* LSFG 4.0 keeps 2 frame ages (A + B) */
    } else {
        const bool run_beta = (count >= 2u);
        g_st.chain31->DispatchShared(lsfg::CommandBuffer(cmd), count, run_beta);
        ready_to_gen = run_beta; /* LSFG 3.1 keeps 3 frame ages */
    }

    if (vkEndCommandBuffer(cmd) != VK_SUCCESS)
        return 0;

    const uint32_t dwords = ps5vk_ps5_build_inline(cmd, dst, max_words, nullptr, 0u, marker, marker_value);
    if (dwords == 0u) {
        set_error("ps5vk_ps5_build_inline failed for shared passes");
        return 0;
    }

    g_st.last_shared_count = count;
    g_st.frame_count = count + 1u;
    g_st.can_generate = ready_to_gen;
    g_st.v40_motion_valid = false;
    return dwords;
}

uint32_t evo_lsfg_mod_record_shared(uint32_t frame_slot,
                                    uint64_t curr_gpu_addr,
                                    uint32_t src_w, uint32_t src_h,
                                    int fmt,
                                    uint32_t *dst, uint32_t max_words,
                                    uint32_t *marker, uint32_t marker_value)
{
    return evo_lsfg_mod_record_shared_ex(frame_slot, curr_gpu_addr, 0u,
                                         src_w, src_h, fmt,
                                         dst, max_words, marker, marker_value);
}

uint32_t evo_lsfg_mod_record_gen(uint32_t frame_slot,
                                 uint64_t prev_gpu_addr,
                                 uint64_t curr_gpu_addr,
                                 uint64_t out_gpu_addr,
                                 uint32_t src_w, uint32_t src_h,
                                 int fmt,
                                 float phase,
                                 uint32_t *dst, uint32_t max_words,
                                 uint32_t *marker, uint32_t marker_value)
{
    if (!g_st.initialized || g_st.active_model == 0 || !g_st.can_generate ||
        !dst || !marker || max_words < 64u ||
        prev_gpu_addr == 0u || curr_gpu_addr == 0u || out_gpu_addr == 0u ||
        (prev_gpu_addr & 0x1fffffull) != 0u || (curr_gpu_addr & 0x1fffffull) != 0u ||
        (out_gpu_addr & 0x1fffffull) != 0u ||
        src_w != g_st.chain_w || src_h != g_st.chain_h)
        return 0;

    if (g_st.active_model == EVO_LSFG_MODEL_40 ? !g_st.chain40 : !g_st.chain31)
        return 0;

    if (g_st.last_fmt >= 0 && g_st.last_fmt != fmt)
        return 0;

    if (phase < 0.001f)
        phase = 0.001f;
    if (phase > 0.999f)
        phase = 0.999f;

    const uint64_t count = g_st.last_shared_count;
    const size_t curr_idx = static_cast<size_t>(count % 2u);
    const size_t prev_idx = 1u - curr_idx;

    uint32_t w_prev[8], w_curr[8], w_out[8];
    build_raw_tsharp(prev_gpu_addr, src_w, src_h, fmt, w_prev);
    build_raw_tsharp(curr_gpu_addr, src_w, src_h, fmt, w_curr);
    build_raw_tsharp(out_gpu_addr, src_w, src_h, fmt, w_out);

    ps5vk_ps5_set_raw_view(g_st.dummy_frame[prev_idx].View(), w_prev);
    ps5vk_ps5_set_raw_view(g_st.dummy_frame[curr_idx].View(), w_curr);
    ps5vk_ps5_set_raw_view(g_st.dummy_out.View(), w_out);

    const uint32_t slot = frame_slot % EVO_LSFG_CMD_SLOTS;
    VkCommandBuffer cmd = g_st.cmd_gen[slot];
    if (vkResetCommandBuffer(cmd, 0) != VK_SUCCESS)
        return 0;
    VkCommandBufferBeginInfo bi = {};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(cmd, &bi) != VK_SUCCESS)
        return 0;

    if (g_st.active_model == EVO_LSFG_MODEL_40) {
        const bool run_motion = !(g_st.v40_motion_valid && g_st.v40_motion_count == count);
        g_st.chain40->DispatchGenerationDynamic(lsfg::CommandBuffer(cmd), count, slot, phase, run_motion);
    } else {
        g_st.chain31->DispatchGenerationDynamic(lsfg::CommandBuffer(cmd), count, slot, phase, VkExtent2D{src_w, src_h});
    }

    if (vkEndCommandBuffer(cmd) != VK_SUCCESS)
        return 0;

    const uint32_t dwords = ps5vk_ps5_build_inline(cmd, dst, max_words, nullptr, 0u, marker, marker_value);
    if (dwords == 0u) {
        set_error("ps5vk_ps5_build_inline failed for generation passes");
        return 0;
    }

    if (g_st.active_model == EVO_LSFG_MODEL_40) {
        g_st.v40_motion_valid = true;
        g_st.v40_motion_count = count;
    }
    return dwords;
}

int evo_lsfg_mod_can_generate(void)
{
    if (!g_st.initialized || !g_st.can_generate)
        return 0;
    if (g_st.active_model == EVO_LSFG_MODEL_40)
        return g_st.chain40 ? 1 : 0;
    if (g_st.active_model == EVO_LSFG_MODEL_31)
        return g_st.chain31 ? 1 : 0;
    return 0;
}

const char *evo_lsfg_mod_last_error(void)
{
    return g_last_error.c_str();
}

void evo_lsfg_mod_shutdown(void)
{
    destroy_chain();
    g_st.pipelines31.reset();
    g_st.pipelines40.reset();
    g_st.dummy_frame[0] = {};
    g_st.dummy_frame[1] = {};
    g_st.dummy_out = {};
    g_st.dummy_copy = {};
    g_st.shaders31.reset();
    g_st.shaders40.reset();
    g_st.v40_available = false;
    g_st.formats40 = {};
    g_st.dll_caps = 0;
    if (g_st.cmd_pool != VK_NULL_HANDLE && g_st.device != VK_NULL_HANDLE) {
        vkDestroyCommandPool(g_st.device, g_st.cmd_pool, nullptr);
        g_st.cmd_pool = VK_NULL_HANDLE;
    }
    for (int i = 0; i < EVO_LSFG_CMD_SLOTS; ++i) {
        g_st.cmd_shared[i] = VK_NULL_HANDLE;
        g_st.cmd_gen[i] = VK_NULL_HANDLE;
    }
    if (g_st.allocator != VK_NULL_HANDLE) {
        vmaDestroyAllocator(g_st.allocator);
        g_st.allocator = VK_NULL_HANDLE;
    }
    if (g_st.device != VK_NULL_HANDLE) {
        vkDestroyDevice(g_st.device, nullptr);
        g_st.device = VK_NULL_HANDLE;
    }
    if (g_st.instance != VK_NULL_HANDLE) {
        vkDestroyInstance(g_st.instance, nullptr);
        g_st.instance = VK_NULL_HANDLE;
    }
    g_st.physical = VK_NULL_HANDLE;
    g_st.lsfg_dev = {};
    g_st.initialized = false;
}

} /* extern "C" */
