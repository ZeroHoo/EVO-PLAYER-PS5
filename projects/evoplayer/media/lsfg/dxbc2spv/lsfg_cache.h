/* lsfg_cache.h - the LSFG SPIR-V cache for a Lossless.dll without SPIR-V (Lossless Scaling 3.3.0.0): see lsfg_cache.c */
#ifndef LSFG_CACHE_H
#define LSFG_CACHE_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#ifndef LSFG_EVO_ROOT
#define LSFG_EVO_ROOT "/data/evoplayer"
#endif
#ifndef LSFG_EVO_FOLDER
#define LSFG_EVO_FOLDER LSFG_EVO_ROOT "/lsfg"
#endif
#ifndef LSFG_USB_FOLDER
#define LSFG_USB_FOLDER "/mnt/usb0"
#endif
#ifndef LSFG_VFX_ROOT
#define LSFG_VFX_ROOT "/data/viceFx"
#endif
#define LSFG_VFX_FOLDER LSFG_VFX_ROOT "/ps5-lsfg"
#define LSFG_OLD_FOLDER "/data/ps5-lsfg"
#ifndef LSFG_CACHE_PATH
#define LSFG_CACHE_PATH LSFG_EVO_FOLDER "/lsfg-spirv.bin"
#endif

/* The file: a header, then per shader {id, size, size bytes of SPIR-V (a multiple of 4)}. The ids are the chain's
 * (lossless_dll.h PerformanceShaderIds: 255, 256, 280..302); the DLL's size and FNV-1a 64 tie it to one DLL. */
#define LSFG_CACHE_MAGIC 0x53333346u /* "F33S" */
#define LSFG_CACHE_VERSION 1u
struct lsfg_cache_header
{
    uint32_t magic, version;
    uint64_t dll_size, dll_fnv;
    uint32_t count, reserved;
};

uint64_t lsfg_fnv1a64(const void *data, size_t size);

/* The player's Lossless.dll: LSFG_VFX_FOLDER first, then LSFG_OLD_FOLDER, any case of the name (as lossless_dll.cpp's
 * FindLosslessDllAny); 0 and `out` = LSFG_VFX_FOLDER/Lossless.dll when neither has one. */
int lsfg_find_dll(char *out, size_t out_size);

/* Run by the loader before the launch: when `dll_path` holds no SPIR-V (no resource 304) but has the DXBC shaders,
 * translates them (dxbc2spv) into `cache_path` (or LSFG_CACHE_PATH when NULL), unless a cache for this very DLL is
 * there already. Returns 0 nothing to do (no DLL, or one with SPIR-V), 1 the cache is there for it, 2 written now,
 * < 0 failed; `msg` says what. */
int lsfg_cache_prepare_at(const char *dll_path, const char *cache_path, char *msg, size_t msg_size);
int lsfg_cache_prepare(const char *dll_path, char *msg, size_t msg_size);

#ifdef __cplusplus
}
#endif
#endif
