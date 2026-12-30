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

/* Cached check (re-probes at most every ~2 s) whether user-supplied Lossless.dll
 * is present in evo_data_path("lsfg"), /data/evoplayer/lsfg, /mnt/usb0, /mnt/usb1,
 * /data/viceFx/ps5-lsfg, or /data/ps5-lsfg, and /app0/assets/lsfg/libevo_lsfg.so exists. */
int evo_lsfg_dll_available(void);

/* Clears non-fatal init/runtime failure latch and invalidates the DLL probe cache
 * so toggling settings or starting a new playback session can retry LSFG. */
void evo_lsfg_clear_failure(void);

/* Lazy-loads /app0/assets/lsfg/libevo_lsfg.so via evo_elf_loader and initializes
 * ps5vk + VMA + LSFG shader modules. Idempotent; returns 0 on success, <0 on failure. */
int evo_lsfg_init(void);

/* Returns 1 if (src_w, src_h, flow_scale) requires rebuilding LsfgChain.
 * Caller MUST wait GPU idle before calling evo_lsfg_ensure_chain() when this returns 1. */
int evo_lsfg_needs_rebuild(uint32_t src_w, uint32_t src_h, float flow_scale);

/* Ensures LsfgChain is ready for (src_w, src_h, flow_scale). Returns 0 on success. */
int evo_lsfg_ensure_chain(uint32_t src_w, uint32_t src_h, float flow_scale);

/* Resets temporal history (call on seek / discontinuity / file open). */
void evo_lsfg_reset(void);

/* Records shared analysis passes (mipmaps + alpha [+ beta once count >= 2]) into
 * caller's inline DCB words `dst[0..max_words-1]`, ending with RELEASE_MEM writing
 * `marker_value` to `marker`. Returns dwords written (>0), or 0 on failure. */
uint32_t evo_lsfg_record_shared(uint32_t frame_slot,
                                uint64_t curr_gpu_addr,
                                uint32_t src_w, uint32_t src_h,
                                int fmt,
                                uint32_t *dst, uint32_t max_words,
                                uint32_t *marker, uint32_t marker_value);

/* Records generation passes (gamma + delta + generate) for arbitrary phase t in (0, 1),
 * sampling prev_gpu_addr (Frame A) and curr_gpu_addr (Frame B) and writing out_gpu_addr.
 * Returns dwords written (>0), or 0 if warmup not complete or failure. */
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
