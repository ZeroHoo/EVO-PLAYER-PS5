/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Adapted from Longshot Oberon (gpu/vk/dxbc_spirv.h) for EVO Player PS5 LSFG 4.0.
 *
 * Direct3D 11 compute shaders (shader model 5.0 bytecode in a DXBC container) to SPIR-V,
 * for Lossless Scaling 3.3's shaders in the user's own Lossless.dll.
 *
 * Minimum precision (min16float) is kept as real 16-bit floats when `half` is true:
 * an operation runs at 16 bits where all non-literal float inputs are 16-bit, and a
 * 16-bit result is rounded to 16 bits before storing.
 *
 * Bindings, all in set 0:
 *   constant buffer n -> n
 *   sampler n         -> 100 + n
 *   texture n         -> 200 + n
 *   UAV n             -> 300 + n
 * Ordering matches lsfg_translate.cpp's RenumberBindingsInOrder().
 */
#ifndef EVO_LSFG_DXBC_SPIRV_H
#define EVO_LSFG_DXBC_SPIRV_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
#include <string>
#include <vector>

namespace dxbc_spirv {

struct Options {
    bool half = true; /* false: lower min16float to 32-bit float */
};

struct Info {
    uint32_t local[3] = {1, 1, 1};
    uint32_t instructions = 0;
    bool uses_half = false;
    std::vector<uint32_t> constants, samplers, textures, uavs;
};

/* Translate DXBC SM 5.0 compute shader into SPIR-V words; returns false on refusal with `why`. */
bool translate(const uint8_t* data, size_t size, std::vector<uint32_t>& spirv, std::string& why,
               const Options& options = {}, Info* info = nullptr);

} // namespace dxbc_spirv

extern "C" {
#endif

/* C ABI wrapper for lsfg_cache.c.
 * Allocates `*out_spv` via malloc() (free with dxbc_spirv_free_c).
 * Returns 0 on success, < 0 on failure (writing human-readable reason into err_buf). */
int  dxbc_spirv_translate_c(const uint8_t *dxbc, size_t size, int half_fp16,
                            void **out_spv, size_t *out_size,
                            char *err_buf, size_t err_size);
void dxbc_spirv_free_c(void *spv);

#ifdef __cplusplus
}
#endif

#endif /* EVO_LSFG_DXBC_SPIRV_H */
