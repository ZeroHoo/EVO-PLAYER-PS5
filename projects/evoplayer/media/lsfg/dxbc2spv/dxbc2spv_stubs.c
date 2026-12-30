/* dxbc2spv_stubs.c - the vkd3d-shader front and back ends dxbc2spv does not build (HLSL, d3dbc, DXIL, effects, GLSL,
 * MSL): each fails as "not implemented" if ever reached. Only DXBC/TPF -> SPIR-V is used. */
#include "vkd3d_shader_private.h"

int d3dbc_parse(const struct vkd3d_shader_compile_info *compile_info, uint64_t config_flags,
        struct vkd3d_shader_message_context *message_context, struct vsir_program *program)
{ return VKD3D_ERROR_NOT_IMPLEMENTED; }
int dxil_parse(const struct vkd3d_shader_compile_info *compile_info, uint64_t config_flags,
        struct vkd3d_shader_message_context *message_context, struct vsir_program *program)
{ return VKD3D_ERROR_NOT_IMPLEMENTED; }
int fx_parse(const struct vkd3d_shader_compile_info *compile_info,
        struct vkd3d_shader_code *out, struct vkd3d_shader_message_context *message_context)
{ return VKD3D_ERROR_NOT_IMPLEMENTED; }
int tx_parse(const struct vkd3d_shader_compile_info *compile_info,
        struct vkd3d_shader_code *out, struct vkd3d_shader_message_context *message_context)
{ return VKD3D_ERROR_NOT_IMPLEMENTED; }
int d3dbc_compile(struct vsir_program *program, uint64_t config_flags,
        const struct vkd3d_shader_compile_info *compile_info, const struct vkd3d_shader_code *ctab,
        struct vkd3d_shader_code *out, struct vkd3d_shader_message_context *message_context)
{ return VKD3D_ERROR_NOT_IMPLEMENTED; }
int glsl_compile(struct vsir_program *program, uint64_t config_flags,
        const struct vkd3d_shader_scan_combined_resource_sampler_info *combined_sampler_info,
        const struct vkd3d_shader_compile_info *compile_info,
        struct vkd3d_shader_code *out, struct vkd3d_shader_message_context *message_context)
{ return VKD3D_ERROR_NOT_IMPLEMENTED; }
int msl_compile(struct vsir_program *program, uint64_t config_flags,
        const struct vkd3d_shader_compile_info *compile_info, struct vkd3d_shader_code *out,
        struct vkd3d_shader_message_context *message_context)
{ return VKD3D_ERROR_NOT_IMPLEMENTED; }
int preproc_lexer_parse(const struct vkd3d_shader_compile_info *compile_info,
        struct vkd3d_shader_code *out, struct vkd3d_shader_message_context *message_context)
{ return VKD3D_ERROR_NOT_IMPLEMENTED; }
int hlsl_compile_effect(const struct vkd3d_shader_compile_info *compile_info,
        struct vkd3d_shader_message_context *message_context, struct vkd3d_shader_code *out)
{ return VKD3D_ERROR_NOT_IMPLEMENTED; }
int hlsl_parse(const struct vkd3d_shader_compile_info *compile_info,
        struct vkd3d_shader_message_context *message_context,
        struct vsir_program *program, struct vkd3d_shader_code *reflection_data)
{ return VKD3D_ERROR_NOT_IMPLEMENTED; }
