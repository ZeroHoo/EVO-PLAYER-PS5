/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef EVO_LSFG_MODULE_H
#define EVO_LSFG_MODULE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Log callback into EVO's boot/runtime log: level 0 = info, 1 = warn, 2 = error. */
typedef void (*evo_lsfg_log_fn)(int level, const char *msg);

/* Surface format tags matching EVO's rt_fmt:
 *   0 = 8_8_8_8_UNORM (format word 56, 8-bit SDR)
 *   2 = 2_10_10_10_UNORM (format word 50, 10-bit HDR/SDR)
 * Both use 64KB_R_X tiling (SW_MODE 27) and COMP_SWAP=STD (RGBA). */
#define EVO_LSFG_FMT_8888    0
#define EVO_LSFG_FMT_2101010 2

#define EVO_LSFG_CMD_SLOTS   3

/* Model selectors for evo_lsfg_mod_set_model / evo_lsfg_mod_has_model / evo_lsfg_mod_active_model. */
#define EVO_LSFG_MODEL_31    3
#define EVO_LSFG_MODEL_40    4

/* Exported C ABI symbols of assets/lsfg/libevo_lsfg.so.
 * `dll_path` and `cache_path` are resolved by the host bridge via sandbox-safe
 * evo_opendir/evo_data_path; NULL falls back to internal search / LSFG_CACHE_PATH. */
int         evo_lsfg_mod_init(evo_lsfg_log_fn log_fn,
                              const char *dll_path,
                              const char *cache_path);
int         evo_lsfg_mod_probe_dll(const char *dll_path, uint32_t *out_caps);
int         evo_lsfg_mod_has_model(int model_ver);
int         evo_lsfg_mod_set_model(int model_ver);
int         evo_lsfg_mod_active_model(void);
int         evo_lsfg_mod_needs_rebuild(uint32_t src_w, uint32_t src_h, float flow_scale);
int         evo_lsfg_mod_ensure_chain(uint32_t src_w, uint32_t src_h, float flow_scale);
void        evo_lsfg_mod_reset(void);
uint32_t    evo_lsfg_mod_record_shared(uint32_t frame_slot,
                                       uint64_t curr_gpu_addr,
                                       uint32_t src_w, uint32_t src_h,
                                       int fmt,
                                       uint32_t *dst, uint32_t max_words,
                                       uint32_t *marker, uint32_t marker_value);
uint32_t    evo_lsfg_mod_record_shared_ex(uint32_t frame_slot,
                                          uint64_t curr_gpu_addr,
                                          uint64_t scratch_gpu_addr,
                                          uint32_t src_w, uint32_t src_h,
                                          int fmt,
                                          uint32_t *dst, uint32_t max_words,
                                          uint32_t *marker, uint32_t marker_value);
uint32_t    evo_lsfg_mod_record_gen(uint32_t frame_slot,
                                    uint64_t prev_gpu_addr,
                                    uint64_t curr_gpu_addr,
                                    uint64_t out_gpu_addr,
                                    uint32_t src_w, uint32_t src_h,
                                    int fmt,
                                    float phase,
                                    uint32_t *dst, uint32_t max_words,
                                    uint32_t *marker, uint32_t marker_value);
int         evo_lsfg_mod_can_generate(void);
const char *evo_lsfg_mod_last_error(void);
void        evo_lsfg_mod_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif /* EVO_LSFG_MODULE_H */
