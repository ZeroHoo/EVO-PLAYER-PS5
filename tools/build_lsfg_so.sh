#!/usr/bin/env bash
# Build projects/evoplayer/assets/lsfg/libevo_lsfg.so:
# Standalone PS5 shared object loaded on demand by EVO's evo_elf_loader.c when
# Settings -> Experimental -> MOTION MODEL is set to LSFG 3.1.
#
# Combines:
#   - third_party/ps5vk-prebuilt/ (ps5vk + libpsbc + libvk_runtime + mesa-util)
#   - third_party/lsfg-vk/ (EVO-adapted video frame + dynamic phase LSFG 3.1 chain)
#   - third_party/vkloader/ (VKLoader + AMD VMA)
#   - third_party/vkd3d-shader/ + projects/evoplayer/media/lsfg/dxbc2spv/ (3.3.0.0 DXBC -> SPIR-V)
#   - projects/evoplayer/media/lsfg/{evo_lsfg_module.cpp, evo_lsfg_emutls.cpp}
#
# Run inside the ps5-dev container:
#   docker compose run --rm ps5-dev ./tools/build_lsfg_so.sh
set -euo pipefail

cd "$(dirname "$0")/.."
ROOT="$(pwd)"
SDK="${PS5_PAYLOAD_SDK:-/opt/ps5-payload-sdk}"
CLANG="$(command -v prospero-clang || echo "$SDK/bin/prospero-clang")"
CLANGXX="$(command -v prospero-clang++ || echo "$SDK/bin/prospero-clang++")"
LLD="$(command -v ld.lld-18 || command -v ld.lld || echo "$SDK/bin/ld.lld")"
OBJCOPY="$(command -v llvm-objcopy-18 || command -v llvm-objcopy)"
AR="$(command -v llvm-ar-18 || command -v llvm-ar)"
READELF="$(command -v llvm-readelf-18 || command -v llvm-readelf)"

die() { echo "ERROR [build_lsfg_so.sh]: $*" >&2; exit 1; }

VK_PREBUILT="$ROOT/third_party/ps5vk-prebuilt"
LSFG_SRC="$ROOT/third_party/lsfg-vk"
VKLOADER="$ROOT/third_party/vkloader"
VKD3D="$ROOT/third_party/vkd3d-shader"
MOD_DIR="$ROOT/projects/evoplayer/media/lsfg"
D2S_DIR="$MOD_DIR/dxbc2spv"
OUT_DIR="$ROOT/projects/evoplayer/assets/lsfg"
OUT="$OUT_DIR/libevo_lsfg.so"
W="$ROOT/build/lsfg"
DEPS="$W/deps"

[[ -f "$VK_PREBUILT/lib/libps5vk.ps5.a" ]] || die "missing $VK_PREBUILT/lib/libps5vk.ps5.a"
[[ -f "$LSFG_SRC/lsfg_chain.cpp" ]] || die "missing $LSFG_SRC/lsfg_chain.cpp"

mkdir -p "$W/obj" "$W/driver" "$DEPS" "$OUT_DIR"

# -----------------------------------------------------------------------------
# 1. Locate or fetch open-source Vulkan Headers + AMD VMA header (MIT/Apache-2.0)
# -----------------------------------------------------------------------------
VULKAN_INC=""
for cand in \
    "${VULKAN_INC_OVERRIDE:-}" \
    "$VKLOADER/include" \
    "$DEPS/vulkan/include" \
    "$SDK/target/user/homebrew/include" \
    "/usr/include"; do
    if [[ -n "$cand" && -f "$cand/vulkan/vulkan.h" ]]; then
        VULKAN_INC="$cand"
        break
    fi
done
if [[ -z "$VULKAN_INC" ]]; then
    echo "=== fetching Khronos Vulkan-Headers v1.3.296 ==="
    mkdir -p "$DEPS/vulkan"
    curl -fsSL "https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/v1.3.296.tar.gz" \
        | tar -xz --strip-components=1 -C "$DEPS/vulkan"
    VULKAN_INC="$DEPS/vulkan/include"
fi

VMA_INC=""
for cand in \
    "${VMA_INC_OVERRIDE:-}" \
    "$VKLOADER/include" \
    "$DEPS/vma" \
    "$SDK/target/user/homebrew/include" \
    "/usr/include"; do
    if [[ -n "$cand" && -f "$cand/vk_mem_alloc.h" ]]; then
        VMA_INC="$cand"
        break
    fi
done
if [[ -z "$VMA_INC" ]]; then
    echo "=== fetching GPUOpen VulkanMemoryAllocator v3.1.0 header ==="
    mkdir -p "$DEPS/vma"
    curl -fsSL "https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator/v3.1.0/include/vk_mem_alloc.h" \
        -o "$DEPS/vma/vk_mem_alloc.h"
    VMA_INC="$DEPS/vma"
fi

# -----------------------------------------------------------------------------
# 2. Compiler flags (PIC, emulated TLS -> zero PT_TLS, no exceptions, hidden)
# -----------------------------------------------------------------------------
COMMON_FLAGS=(
    -O2 -march=znver2 -msse4.1 -mavx2 -mno-vzeroupper
    -fPIC -femulated-tls -fno-plt -fno-stack-protector
    -fvisibility=hidden -ffunction-sections -fdata-sections
    -DORBIS_VULKAN
    -DLSFG_SPIRV_CACHE=\"/data/evoplayer/lsfg/lsfg-spirv.bin\"
)
CXXFLAGS=(
    -std=c++20 -fno-exceptions
    "${COMMON_FLAGS[@]}"
    -I"$VULKAN_INC" -I"$VMA_INC" -I"$LSFG_SRC" -I"$VKLOADER" -I"$MOD_DIR"
)
CFLAGS=(
    -std=c11
    "${COMMON_FLAGS[@]}"
    -I"$D2S_DIR" -I"$VKD3D/include" -I"$VKD3D/include/private" -I"$VKD3D/libs/vkd3d-shader"
    -DLIBVKD3D_SHADER_SOURCE -DHAVE_CONFIG_H -DVKD3D_NO_TRACE_MESSAGES -DVKD3D_NO_DEBUG_MESSAGES
    -Wno-error -w
)

OBJS=()

echo "=== compiling LSFG 3.1 + 4.0 compute chains ==="
for f in lossless_dll lsfg_alpha lsfg_beta lsfg_chain lsfg4_chain lsfg_common lsfg_delta lsfg_gamma \
         lsfg_generate lsfg_mipmaps lsfg_shaders lsfg_translate lsfg_vk; do
    obj="$W/obj/$f.o"
    "$CLANGXX" "${CXXFLAGS[@]}" -c "$LSFG_SRC/$f.cpp" -o "$obj"
    OBJS+=("$obj")
done

echo "=== compiling VKLoader + VMA ==="
"$CLANGXX" "${CXXFLAGS[@]}" -c "$VKLOADER/VKLoader.cpp" -o "$W/obj/VKLoader.o"
"$CLANGXX" "${CXXFLAGS[@]}" -w -c "$VKLOADER/vk_mem_alloc.cpp" -o "$W/obj/vk_mem_alloc.o"
OBJS+=("$W/obj/VKLoader.o" "$W/obj/vk_mem_alloc.o")

echo "=== compiling dxbc2spv + vkd3d-shader subset (3.3.0.0 DXBC -> SPIR-V) ==="
D2S_SRCS=(
    "$D2S_DIR/dxbc2spv.c"
    "$D2S_DIR/dxbc2spv_stubs.c"
    "$D2S_DIR/lsfg_cache.c"
    "$VKD3D/libs/vkd3d-shader/vkd3d_shader_main.c"
    "$VKD3D/libs/vkd3d-shader/dxbc.c"
    "$VKD3D/libs/vkd3d-shader/tpf.c"
    "$VKD3D/libs/vkd3d-shader/ir.c"
    "$VKD3D/libs/vkd3d-shader/spirv.c"
    "$VKD3D/libs/vkd3d-shader/checksum.c"
    "$VKD3D/libs/vkd3d-shader/d3d_asm.c"
    "$VKD3D/libs/vkd3d-common/debug.c"
    "$VKD3D/libs/vkd3d-common/error.c"
    "$VKD3D/libs/vkd3d-common/memory.c"
    "$VKD3D/libs/vkd3d-common/utf8.c"
)
for src in "${D2S_SRCS[@]}"; do
    base="$(basename "$src" .c)"
    obj="$W/obj/d2s_${base}.o"
    "$CLANG" "${CFLAGS[@]}" -c "$src" -o "$obj"
    OBJS+=("$obj")
done

echo "=== compiling custom FP16 dxbc_spirv translator (LSFG 4.0) ==="
"$CLANGXX" "${CXXFLAGS[@]}" -I"$D2S_DIR" -c "$D2S_DIR/dxbc_spirv.cpp" -o "$W/obj/d2s_dxbc_spirv.o"
OBJS+=("$W/obj/d2s_dxbc_spirv.o")

echo "=== compiling EVO LSFG module + emutls ==="
"$CLANGXX" "${CXXFLAGS[@]}" -c "$MOD_DIR/evo_lsfg_emutls.cpp" -o "$W/obj/evo_lsfg_emutls.o"
"$CLANGXX" "${CXXFLAGS[@]}" -c "$MOD_DIR/evo_lsfg_module.cpp" -o "$W/obj/evo_lsfg_module.o"
OBJS+=("$W/obj/evo_lsfg_emutls.o" "$W/obj/evo_lsfg_module.o")

# -----------------------------------------------------------------------------
# 3. Prepare patched copies of prebuilt ps5vk + libpsbc driver archives
# -----------------------------------------------------------------------------
echo "=== patching prebuilt ps5vk + libpsbc archives ==="
cp "$VK_PREBUILT/lib/libps5vk.ps5.a" "$W/driver/libps5vk.ps5.a"
cp "$VK_PREBUILT/lib/libpsbc_driver.ps5.a" "$W/driver/libpsbc_driver.ps5.a"

# Avoid vkGetInstanceProcAddr symbol collision with VKLoader's global function pointer.
"$OBJCOPY" --redefine-sym vkGetInstanceProcAddr=ps5vk_driver_vkGetInstanceProcAddr "$W/driver/libps5vk.ps5.a"

# Redirect hardcoded /data/ps5-*.txt debug dumps through evo_lsfg_log_{open,fopen}.
for a in "$W/driver/libps5vk.ps5.a" "$W/driver/libpsbc_driver.ps5.a"; do
    "$OBJCOPY" --redefine-sym open=evo_lsfg_log_open --redefine-sym fopen=evo_lsfg_log_fopen "$a"
done

# Drop Mesa's 2.9 MiB unused format unit-test table.
if "$AR" t "$W/driver/libpsbc_driver.ps5.a" | grep -x 'u_format_tests.ps5.o' > /dev/null; then
    "$AR" d "$W/driver/libpsbc_driver.ps5.a" u_format_tests.ps5.o
fi

# Wave-ID fix (fsr4_wavefix.inc): in ps5vk_compute.o alone, intercept ps5vk_flush_cpu_cache
# with evo_lsfg_code_flush so every compiled compute shader has TG_SIZE bits 20..24 -> 6..11 patched.
rm -rf "$W/driver/fix" && mkdir -p "$W/driver/fix"
(
    cd "$W/driver/fix"
    "$AR" x ../libps5vk.ps5.a ps5vk_compute.o
    "$OBJCOPY" --redefine-sym ps5vk_flush_cpu_cache=evo_lsfg_code_flush ps5vk_compute.o
    "$AR" r ../libps5vk.ps5.a ps5vk_compute.o
)

# -----------------------------------------------------------------------------
# 4. Link standalone shared object (16 KiB pages, zero PT_TLS, C ABI exports only)
# -----------------------------------------------------------------------------
cat > "$W/exports.map" << 'EOF'
{
  global:
    evo_lsfg_mod_init;
    evo_lsfg_mod_probe_dll;
    evo_lsfg_mod_has_model;
    evo_lsfg_mod_set_model;
    evo_lsfg_mod_active_model;
    evo_lsfg_mod_needs_rebuild;
    evo_lsfg_mod_ensure_chain;
    evo_lsfg_mod_reset;
    evo_lsfg_mod_record_shared;
    evo_lsfg_mod_record_shared_ex;
    evo_lsfg_mod_record_gen;
    evo_lsfg_mod_can_generate;
    evo_lsfg_mod_last_error;
    evo_lsfg_mod_shutdown;
  local:
    *;
};
EOF

builtins="$(clang-18 --print-resource-dir 2>/dev/null || clang --print-resource-dir)/lib/linux/libclang_rt.builtins-x86_64.a"
[[ -f "$builtins" ]] || die "no compiler-rt builtins at $builtins"

echo "=== linking $OUT ==="
"$LLD" -shared -o "$OUT.tmp" -soname libevo_lsfg.so \
    -z now -z max-page-size=0x4000 -z separate-loadable-segments \
    --gc-sections --strip-debug --no-dependent-libraries \
    --version-script "$W/exports.map" \
    "${OBJS[@]}" \
    "$VK_PREBUILT/lib/mesa-util/u_thread.o" \
    "$VK_PREBUILT/lib/mesa-util/anon_file.o" \
    "$VK_PREBUILT/lib/mesa-util/os_file.o" \
    --whole-archive \
    "$W/driver/libps5vk.ps5.a" \
    "$VK_PREBUILT/lib/libvk_runtime.ps5.a" \
    "$W/driver/libpsbc_driver.ps5.a" \
    "$VK_PREBUILT/lib/libpsbc_support.ps5.a" \
    --no-whole-archive \
    --start-group \
    "$SDK/target/lib/libc++.a" \
    "$SDK/target/lib/libc++abi.a" \
    "$SDK/target/lib/libunwind.a" \
    "$builtins" \
    --end-group \
    > "$W/link.log" 2>&1 || { tail -40 "$W/link.log" >&2; die "link failed (see $W/link.log)"; }
mv "$OUT.tmp" "$OUT"

# -----------------------------------------------------------------------------
# 5. Verify ELF constraints for evo_elf_loader.c + regenerate import table
# -----------------------------------------------------------------------------
tls=$("$READELF" -lW "$OUT" | grep -c " TLS " || true)
[[ "$tls" == 0 ]] || die "$OUT has a PT_TLS segment (evo_elf_loader rejects PT_TLS)"

relocs=$("$READELF" -rW "$OUT" | awk '$3 ~ /^R_X86_64/ {print $3}' | sort | uniq -c | tr '\n' ' ')
und=$("$READELF" --dyn-syms -W "$OUT" | awk '$7=="UND" && $8!="" {n++} END {print n+0}')
echo "  ok $OUT ($(du -h "$OUT" | cut -f1)): $und undefined imports; relocations: $relocs"

python3 "$ROOT/tools/gen_lsfg_imports.py" "$OUT"
