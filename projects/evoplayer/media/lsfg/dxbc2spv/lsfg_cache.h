/* lsfg_cache.h - v2 dual-model SPIR-V cache for Lossless.dll (3.1 + 4.0) */
#ifndef LSFG_CACHE_H
#define LSFG_CACHE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Primary EVO Player storage directory (writable on PS5) and legacy fallback paths. */
#ifndef LSFG_EVO_ROOT
#define LSFG_EVO_ROOT "/data/evoplayer"
#endif
#ifndef LSFG_EVO_FOLDER
#define LSFG_EVO_FOLDER LSFG_EVO_ROOT "/lsfg"
#endif
#ifndef LSFG_USB_FOLDER
#define LSFG_USB_FOLDER "/mnt/usb0"
#endif
#ifndef LSFG_VFX_FOLDER
#define LSFG_VFX_FOLDER "/data/viceFx/ps5-lsfg"
#endif
#ifndef LSFG_CACHE_PATH
#define LSFG_CACHE_PATH LSFG_EVO_FOLDER "/lsfg-spirv.bin"
#endif

/* On-disk format: 32-byte header followed by `count` records of {uint32_t id, uint32_t size, uint8_t spv[size]}
 * where each `size` is a non-zero multiple of 4.
 * v1 stored only 3.1 (255, 256, 280..302); v2 stores 3.1 and/or 4.0 (401..432) in one file,
 * tracked by `flags` (formerly `reserved`). The DLL's size and FNV-1a 64 tie the cache to one DLL. */
#define LSFG_CACHE_MAGIC      0x53333346u /* "F33S" */
#define LSFG_CACHE_VERSION_V1 1u
#define LSFG_CACHE_VERSION    2u

/* Bitmask stored in lsfg_cache_header.flags (keep in sync with lsfg::CacheFlags in lossless_dll.h). */
#define LSFG_CACHE_FLAG_V31         (1u << 0) /* 25 LSFG 3.1 shaders present */
#define LSFG_CACHE_FLAG_V40         (1u << 1) /* LSFG 4.0 chain shaders (401..426, 432 [+ optional 427..431]) present */
#define LSFG_CACHE_FLAG_V40_FP16    (1u << 2) /* 4.0 shaders translated with FP16 min16float preserved */
#define LSFG_CACHE_FLAG_VKD3D_V1    (1u << 3) /* 3.1 shaders translated via vkd3d-shader backend */
#define LSFG_CACHE_FLAG_DXBC_CUSTOM (1u << 4) /* 4.0 shaders translated via custom dxbc_spirv backend */
#define LSFG_CACHE_FLAG_V40_FAILED  (1u << 5) /* 4.0 translation failed on current backend rev; skip retry */

/* 8-bit dxbc_spirv translator revision stored in flags[23:16]. Bump whenever
 * dxbc_spirv.cpp fixes or extends SM5 coverage so cached V40 / V40_FAILED
 * entries automatically invalidate and re-translate on upgrade (v2 header unchanged). */
#define LSFG_CACHE_FLAG_DXBC_REV_SHIFT 16u
#define LSFG_CACHE_FLAG_DXBC_REV_MASK  (0xFFu << LSFG_CACHE_FLAG_DXBC_REV_SHIFT)
#define LSFG_CACHE_DXBC_REV            1u
#define LSFG_CACHE_FLAG_DXBC_REV_CUR   (LSFG_CACHE_DXBC_REV << LSFG_CACHE_FLAG_DXBC_REV_SHIFT)

#define LSFG_V31_SHADER_COUNT       25u
#define LSFG_V40_ID_FIRST           401u
#define LSFG_V40_ID_LAST            432u
#define LSFG_V40_SHADER_COUNT       32u
#define LSFG_V40_CHAIN_SHADER_COUNT 27u

/* Capability bitmask returned by lsfg_cache_probe_dll() (zero translation). */
#define LSFG_DLL_CAP_V31_SPIRV (1u << 0)
#define LSFG_DLL_CAP_V31_DXBC  (1u << 1)
#define LSFG_DLL_CAP_V40_SPIRV (1u << 2)
#define LSFG_DLL_CAP_V40_DXBC  (1u << 3)

struct lsfg_cache_header
{
    uint32_t magic, version;
    uint64_t dll_size, dll_fnv;
    uint32_t count, flags;
};

uint64_t lsfg_fnv1a64(const void *data, size_t size);

/* Finds Lossless.dll (any case) in LSFG_EVO_FOLDER, LSFG_USB_FOLDER, or LSFG_VFX_FOLDER.
 * Returns 1 when found, 0 and `out` = LSFG_EVO_FOLDER/Lossless.dll when none. */
int lsfg_find_dll(char *out, size_t out_size);

/* Probe `dll_path` PE RCDATA resources without translating; writes LSFG_DLL_CAP_* to `*out_caps`.
 * Returns 0 on success, -1 if unreadable, -2 if not a valid PE DLL. */
int lsfg_cache_probe_dll(const char *dll_path, uint32_t *out_caps);

/* Prepare v2 dual-model SPIR-V cache. `want_flags` accepts LSFG_CACHE_FLAG_V31 / LSFG_CACHE_FLAG_V40 (0 = both).
 * Existing valid entries for the other model in a matching v2 cache are preserved rather than overwritten.
 * If 3.1 succeeds but 4.0 fails to translate on the current backend, 3.1 is still written with V40_FAILED recorded
 * so existing LSFG 3.1 playback is never broken.
 * Returns 0 nothing to do (native SPIR-V DLL), 1 cache already valid, 2 written now, < 0 failed. */
int lsfg_cache_prepare_ex(const char *dll_path, const char *cache_path, uint32_t want_flags,
                          char *msg, size_t msg_size);

/* Backward-compatible wrappers (prepare both 3.1 and available 4.0 shaders into v2 cache). */
int lsfg_cache_prepare_at(const char *dll_path, const char *cache_path, char *msg, size_t msg_size);
int lsfg_cache_prepare(const char *dll_path, char *msg, size_t msg_size);

#ifdef __cplusplus
}
#endif

#endif /* LSFG_CACHE_H */
