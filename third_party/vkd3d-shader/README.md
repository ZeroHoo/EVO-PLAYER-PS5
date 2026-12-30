# vkd3d-shader (DXBC -> SPIR-V part)

From **vkd3d 1.19** (the Wine project, <https://gitlab.winehq.org/wine/vkd3d>, release tarball `vkd3d-1.19.tar.xz`),
**LGPL-2.1-or-later** (`COPYING`, `AUTHORS`). Only what translating shader model 4/5 bytecode (DXBC/TPF) to Vulkan
SPIR-V needs is kept, unchanged:

- `libs/vkd3d-shader/`: `vkd3d_shader_main.c`, `dxbc.c`, `tpf.c`, `ir.c`, `spirv.c`, `checksum.c`, `d3d_asm.c`,
  `vkd3d_shader_private.h`, `hlsl.h`;
- `libs/vkd3d-common/`: `debug.c`, `error.c`, `memory.c`, `utf8.c`;
- `include/`: the public and private headers those include; `include/private/vkd3d_version.h` and
  `include/private/spirv_grammar.h` as the release's build generates them.

Added for ViceFX:

- `include/config.h`: the configure results the PS5 payload SDK and a Linux host share (no `gettid`, `dlfcn`,
  `pthread_setname_np`).
- `include/spirv/unified1/spirv.h` and `GLSL.std.450.h`: the Khronos SPIR-V headers (MIT-style licence in each file),
  with the eight `EXT` names vkd3d 1.19 uses and that header version lacks defined at its end.

The front and back ends ViceFX does not build (HLSL, d3dbc, DXIL, effects, GLSL, MSL) are stubbed in
`native/dxbc2spv/dxbc2spv_stubs.c`; `native/dxbc2spv/dxbc2spv.c` is the call ViceFX makes.

Why: Lossless Scaling 3.3.0.0's `Lossless.dll` carries LSFG's compute shaders only as DXBC (3.2.2 also carried them as
SPIR-V). The ViceFX loader translates the player's own DLL on their console, once per DLL, into
`/data/viceFx/ps5-lsfg/lsfg-spirv.bin` (`native/dxbc2spv/lsfg_cache.c`); no shader of the DLL is in this repository.
