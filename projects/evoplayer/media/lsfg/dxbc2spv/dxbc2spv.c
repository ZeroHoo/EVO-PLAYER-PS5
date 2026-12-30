/* dxbc2spv.c - Lossless Scaling 3.3's LSFG compute shaders (DXBC, shader model 5) to Vulkan SPIR-V, with vkd3d-shader
 * (LGPL-2.1+, the Wine project; built from its 1.19 release, DXBC/TPF -> SPIR-V parts only, dxbc2spv_stubs.c for the
 * rest). Lossless Scaling 3.2.2's DLL carried the SPIR-V itself (resource ids + 49); 3.3.0.0 carries only the DXBC.
 * The bindings follow 3.2.2's SPIR-V so the chain (lsfg_translate.cpp's renumbering) sees the same order: constant
 * buffers 0 + n, samplers 16 + n, textures 32 + n, UAVs 48 + n, all in set 0. */
#include <stdlib.h>
#include <string.h>

#include "vkd3d_shader.h"
#include "dxbc2spv.h"

#define D2S_REGS 16 /* registers of each kind given a binding (the LSFG shaders use at most 9) */

int dxbc2spv(const void *dxbc, size_t size, void **out_spv, size_t *out_size, char **out_messages)
{
    static struct vkd3d_shader_resource_binding binds[4 * D2S_REGS];
    static const struct { enum vkd3d_shader_descriptor_type type; unsigned base, flags; } KIND[4] = {
        {VKD3D_SHADER_DESCRIPTOR_TYPE_CBV, 0, VKD3D_SHADER_BINDING_FLAG_BUFFER},
        {VKD3D_SHADER_DESCRIPTOR_TYPE_SAMPLER, 16, 0},
        {VKD3D_SHADER_DESCRIPTOR_TYPE_SRV, 32, VKD3D_SHADER_BINDING_FLAG_IMAGE},
        {VKD3D_SHADER_DESCRIPTOR_TYPE_UAV, 48, VKD3D_SHADER_BINDING_FLAG_IMAGE},
    };
    for (unsigned k = 0; k < 4; ++k)
        for (unsigned r = 0; r < D2S_REGS; ++r)
        {
            struct vkd3d_shader_resource_binding *b = &binds[k * D2S_REGS + r];
            memset(b, 0, sizeof(*b));
            b->type = KIND[k].type;
            b->register_space = 0;
            b->register_index = r;
            b->shader_visibility = VKD3D_SHADER_VISIBILITY_ALL;
            b->flags = KIND[k].flags;
            b->binding.set = 0;
            b->binding.binding = KIND[k].base + r;
            b->binding.count = 1;
        }
    struct vkd3d_shader_interface_info iface;
    memset(&iface, 0, sizeof(iface));
    iface.type = VKD3D_SHADER_STRUCTURE_TYPE_INTERFACE_INFO;
    iface.bindings = binds;
    iface.binding_count = 4 * D2S_REGS;

    struct vkd3d_shader_spirv_target_info target;
    memset(&target, 0, sizeof(target));
    target.type = VKD3D_SHADER_STRUCTURE_TYPE_SPIRV_TARGET_INFO;
    target.next = &iface;
    target.environment = VKD3D_SHADER_SPIRV_ENVIRONMENT_VULKAN_1_0;

    struct vkd3d_shader_compile_info info;
    memset(&info, 0, sizeof(info));
    info.type = VKD3D_SHADER_STRUCTURE_TYPE_COMPILE_INFO;
    info.next = &target;
    info.source.code = dxbc;
    info.source.size = size;
    info.source_type = VKD3D_SHADER_SOURCE_DXBC_TPF;
    info.target_type = VKD3D_SHADER_TARGET_SPIRV_BINARY;
    info.log_level = VKD3D_SHADER_LOG_WARNING;

    struct vkd3d_shader_code out;
    memset(&out, 0, sizeof(out));
    char *messages = NULL;
    const int rc = vkd3d_shader_compile(&info, &out, &messages);
    if (out_messages)
        *out_messages = messages;
    else
        vkd3d_shader_free_messages(messages);
    if (rc < 0)
        return rc;
    *out_spv = (void *)out.code; /* free with dxbc2spv_free */
    *out_size = out.size;
    return 0;
}

void dxbc2spv_free(void *spv)
{
    struct vkd3d_shader_code c = {spv, 0};
    vkd3d_shader_free_shader_code(&c);
}

void dxbc2spv_free_messages(char *messages)
{
    vkd3d_shader_free_messages(messages);
}
