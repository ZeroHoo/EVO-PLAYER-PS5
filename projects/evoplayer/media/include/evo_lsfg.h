/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef EVO_LSFG_H
#define EVO_LSFG_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Surface format tags matching EVO's rt_fmt:
 *   0 = 8_8_8_8_UNORM (format word 56, 8-bit SDR)
 *   2 = 2_10_10_10_UNORM (format word 50, 10-bit HDR/SDR) */
#define EVO_LSFG_FMT_8888    0
#define EVO_LSFG_FMT_2101010 2

/* Model selectors matching evo_lsfg_module.h. */
#define EVO_LSFG_MODEL_31    3
#define EVO_LSFG_MODEL_40    4

/* Capability bitmask returned by evo_lsfg_dll_caps() (matches LSFG_DLL_CAP_*). */
#define EVO_LSFG_CAP_V31_SPIRV (1u << 0)
#define EVO_LSFG_CAP_V31_DXBC  (1u << 1)
#define EVO_LSFG_CAP_V40_SPIRV (1u << 2)
#define EVO_LSFG_CAP_V40_DXBC  (1u << 3)

/* Cached check (re-probes at most every ~2 s) whether user-supplied Lossless.dll
 * is present in evo_data_path("lsfg"), /data/evoplayer/lsfg, /mnt/usb0, /mnt/usb1,
 * /data/viceFx/ps5-lsfg, or /data/ps5-lsfg, and /app0/assets/lsfg/libevo_lsfg.so exists. */
int evo_lsfg_dll_available(void);

/* Lightweight PE RCDATA capability probe (zero translation, cached alongside DLL path).
 * Returns EVO_LSFG_CAP_* bitmask, or 0 if no valid Lossless.dll is found. */
uint32_t evo_lsfg_dll_caps(void);

/* Returns 1 if LSFG 4.0 is supported by the installed Lossless.dll (3.3+) and, once
 * initialized, loaded cleanly without falling back. */
int evo_lsfg_v40_available(void);

/* Clears non-fatal init/runtime failure latch and invalidates the DLL probe cache
 * so toggling settings or starting a new playback session can retry LSFG. */
void evo_lsfg_clear_failure(void);

/* Lazy-loads /app0/assets/lsfg/libevo_lsfg.so via evo_elf_loader and initializes
 * ps5vk + VMA + LSFG shader modules (3.1 + optional 4.0). Idempotent; returns 0 on success. */
int evo_lsfg_init(void);

/* Selects desired LSFG model version (EVO_LSFG_MODEL_31 or EVO_LSFG_MODEL_40).
 * May be called before evo_lsfg_init(). Triggers rebuild on next needs_rebuild/ensure_chain. */
int evo_lsfg_set_model(int model_ver);

/* Returns active model version of the currently built chain (3, 4, or 0 if none). */
int evo_lsfg_active_model(void);

/* Returns 1 if (src_w, src_h, flow_scale) or selected model requires rebuilding chain.
 * Caller MUST wait GPU idle before calling evo_lsfg_ensure_chain() when this returns 1. */
int evo_lsfg_needs_rebuild(uint32_t src_w, uint32_t src_h, float flow_scale);

/* Ensures active LSFG chain is ready for (src_w, src_h, flow_scale). Returns 0 on success. */
int evo_lsfg_ensure_chain(uint32_t src_w, uint32_t src_h, float flow_scale);

/* Resets temporal history (call on seek / discontinuity / file open). */
void evo_lsfg_reset(void);

/* Records shared analysis passes (3.1: mipmaps + alpha [+ beta]; 4.0: features) into
 * caller's inline DCB words `dst[0..max_words-1]`, ending with RELEASE_MEM writing
 * `marker_value` to `marker`. `scratch_gpu_addr` is a 2 MB-aligned full-frame scratch
 * target (UP_SLOT_INTERP_MV1) used by LSFG 4.0 shader 401's OutputC (ignored by 3.1). */
uint32_t evo_lsfg_record_shared(uint32_t frame_slot,
                                uint64_t curr_gpu_addr,
                                uint32_t src_w, uint32_t src_h,
                                int fmt,
                                uint32_t *dst, uint32_t max_words,
                                uint32_t *marker, uint32_t marker_value);
uint32_t evo_lsfg_record_shared_ex(uint32_t frame_slot,
                                   uint64_t curr_gpu_addr,
                                   uint64_t scratch_gpu_addr,
                                   uint32_t src_w, uint32_t src_h,
                                   int fmt,
                                   uint32_t *dst, uint32_t max_words,
                                   uint32_t *marker, uint32_t marker_value);

/* Records generation passes for arbitrary phase t in (0, 1), sampling prev_gpu_addr
 * (Frame A) and curr_gpu_addr (Frame B) and writing out_gpu_addr. */
uint32_t evo_lsfg_record_gen(uint32_t frame_slot,
                             uint64_t prev_gpu_addr,
                             uint64_t curr_gpu_addr,
                             uint64_t out_gpu_addr,
                             uint32_t src_w, uint32_t src_h,
                             int fmt,
                             float phase,
                             uint32_t *dst, uint32_t max_words,
                             uint32_t *marker, uint32_t marker_value);

/* Returns 1 once warmup frames are fed and generation can produce frames. */
int evo_lsfg_can_generate(void);

/* Last error message (never NULL). */
const char *evo_lsfg_last_error(void);

/* Releases LSFG Vulkan resources (call from evo_agc_runtime_shutdown after GPU idle). */
void evo_lsfg_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif /* EVO_LSFG_H */
