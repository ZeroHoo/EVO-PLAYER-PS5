/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Host-side lazy loader & bridge for /app0/assets/lsfg/libevo_lsfg.so.
 *
 * Keeps ps5vk / libpsbc / lsfg-vk / vkd3d-shader code & data out of EVO's main
 * eboot.bin (which only carries the symbol dispatch table in evo_lsfg_imports.c),
 * and maps libevo_lsfg.so on demand when the user enables LSFG 3.1. */
#include "evo_lsfg.h"

#if defined(EVO_AGC_DEVICE)

#include "evo_boot_log.h"
#include "../../include/evo_data_path.h"
#include "../../include/evo_readdir.h"
#include "../../src/evo_elf_loader.h"
#include "../../src/evo_webkit_imports.h"
#include "../lsfg/evo_lsfg_module.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>

extern void *evo_lsfg_import_lookup(const char *name, int *found);
extern FILE *evo_wk___stderrp;

#define EVO_LSFG_SO_PATH "/app0/assets/lsfg/libevo_lsfg.so"

typedef int         (*fn_mod_init_t)(evo_lsfg_log_fn, const char *, const char *);
typedef int         (*fn_mod_needs_rebuild_t)(uint32_t, uint32_t, float);
typedef int         (*fn_mod_ensure_chain_t)(uint32_t, uint32_t, float);
typedef void        (*fn_mod_reset_t)(void);
typedef uint32_t    (*fn_mod_record_shared_t)(uint32_t, uint64_t, uint32_t, uint32_t, int,
                                              uint32_t *, uint32_t, uint32_t *, uint32_t);
typedef uint32_t    (*fn_mod_record_gen_t)(uint32_t, uint64_t, uint64_t, uint64_t,
                                           uint32_t, uint32_t, int, float,
                                           uint32_t *, uint32_t, uint32_t *, uint32_t);
typedef int         (*fn_mod_can_generate_t)(void);
typedef const char *(*fn_mod_last_error_t)(void);
typedef void        (*fn_mod_shutdown_t)(void);

static struct {
    evo_elf_lib_t         *lib;
    int                    inited;
    int                    failed;       /* recoverable session failure (cleared by evo_lsfg_clear_failure) */
    int                    fatal_failed; /* permanent ELF/ABI load failure for this run */
    char                   err[256];
    FILE                  *stderr_fp;

    fn_mod_init_t          init;
    fn_mod_needs_rebuild_t needs_rebuild;
    fn_mod_ensure_chain_t  ensure_chain;
    fn_mod_reset_t         reset;
    fn_mod_record_shared_t record_shared;
    fn_mod_record_gen_t    record_gen;
    fn_mod_can_generate_t  can_generate;
    fn_mod_last_error_t    last_error;
    fn_mod_shutdown_t      shutdown;
} g_lsfg;

static long long g_lsfg_last_probe_ms = -10000;
static int       g_lsfg_probe_cached = 0;
static char      g_lsfg_cached_dll_path[256];

static void lsfg_log_cb(int level, const char *msg)
{
    if (!msg || !msg[0])
        return;
    if (level >= 2)
        EVO_LOGE("lsfg", "%s", msg);
    else if (level == 1)
        EVO_LOGW("lsfg", "%s", msg);
    else
        EVO_LOGI("lsfg", "%s", msg);
}

static long long lsfg_mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static int file_exists_regular(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0;
}

static int find_lossless_dll_in_dir(const char *dir_path, char *out, size_t out_size)
{
    if (!dir_path || !dir_path[0])
        return 0;

    static const char *const k_names[] = { "Lossless.dll", "lossless.dll", "LOSSLESS.DLL" };
    for (size_t i = 0; i < sizeof(k_names) / sizeof(k_names[0]); ++i) {
        char cand[256];
        snprintf(cand, sizeof(cand), "%s/%s", dir_path, k_names[i]);
        if (file_exists_regular(cand)) {
            if (out && out_size > 0)
                snprintf(out, out_size, "%s", cand);
            return 1;
        }
    }

    /* Sandbox-safe directory scan via evo_opendir (getdents on PS5 app-module). */
    evo_dir_t *d = evo_opendir(dir_path);
    if (!d)
        return 0;
    int found = 0;
    struct dirent *e;
    while (!found && (e = evo_readdir(d)) != NULL) {
        if (strcasecmp(e->d_name, "Lossless.dll") == 0) {
            char cand[256];
            snprintf(cand, sizeof(cand), "%s/%s", dir_path, e->d_name);
            if (file_exists_regular(cand)) {
                if (out && out_size > 0)
                    snprintf(out, out_size, "%s", cand);
                found = 1;
            }
        }
    }
    evo_closedir(d);
    return found;
}

static int resolve_lossless_dll_path(char *out, size_t out_size)
{
    char data_lsfg[256];
    snprintf(data_lsfg, sizeof(data_lsfg), "%s", evo_data_path("lsfg"));
    if (find_lossless_dll_in_dir(data_lsfg, out, out_size))
        return 1;

    static const char *const k_dirs[] = {
        "/data/evoplayer/lsfg",
        "/mnt/usb0",
        "/mnt/usb1",
        "/data/viceFx/ps5-lsfg",
        "/data/ps5-lsfg",
    };
    for (size_t i = 0; i < sizeof(k_dirs) / sizeof(k_dirs[0]); ++i) {
        if (strcmp(k_dirs[i], data_lsfg) == 0)
            continue;
        if (find_lossless_dll_in_dir(k_dirs[i], out, out_size))
            return 1;
    }
    return 0;
}

int evo_lsfg_dll_available(void)
{
    /* Once loaded and initialized, Lossless.dll is already parsed into memory
     * and libevo_lsfg.so is resident; skip periodic stat/opendir probes. */
    if (g_lsfg.inited)
        return 1;

    const long long now = lsfg_mono_ms();
    if (now - g_lsfg_last_probe_ms < 2000LL)
        return g_lsfg_probe_cached;
    g_lsfg_last_probe_ms = now;

    if (!file_exists_regular(EVO_LSFG_SO_PATH)) {
        g_lsfg_cached_dll_path[0] = '\0';
        g_lsfg_probe_cached = 0;
        return 0;
    }

    /* Fast path: if a previous scan already located Lossless.dll, just stat
     * that exact path instead of re-opening directories every 2 seconds. */
    if (g_lsfg_cached_dll_path[0] && file_exists_regular(g_lsfg_cached_dll_path)) {
        g_lsfg_probe_cached = 1;
        return 1;
    }

    g_lsfg_cached_dll_path[0] = '\0';
    g_lsfg_probe_cached = resolve_lossless_dll_path(
        g_lsfg_cached_dll_path, sizeof(g_lsfg_cached_dll_path));
    return g_lsfg_probe_cached;
}

void evo_lsfg_clear_failure(void)
{
    g_lsfg.failed = 0;
    g_lsfg_cached_dll_path[0] = '\0';
    g_lsfg_last_probe_ms = -10000;
}

int evo_lsfg_init(void)
{
    if (g_lsfg.inited)
        return 0;
    if (g_lsfg.fatal_failed || g_lsfg.failed)
        return -1;

    if (!file_exists_regular(EVO_LSFG_SO_PATH)) {
        snprintf(g_lsfg.err, sizeof(g_lsfg.err), "libevo_lsfg.so not present");
        return -1;
    }

    char dll_path[256] = "";
    if (g_lsfg_cached_dll_path[0] && file_exists_regular(g_lsfg_cached_dll_path)) {
        snprintf(dll_path, sizeof(dll_path), "%s", g_lsfg_cached_dll_path);
    } else if (!resolve_lossless_dll_path(dll_path, sizeof(dll_path))) {
        g_lsfg_cached_dll_path[0] = '\0';
        g_lsfg_probe_cached = 0;
        g_lsfg_last_probe_ms = lsfg_mono_ms();
        snprintf(g_lsfg.err, sizeof(g_lsfg.err), "Lossless.dll not present");
        return -1;
    } else {
        snprintf(g_lsfg_cached_dll_path, sizeof(g_lsfg_cached_dll_path), "%s", dll_path);
        g_lsfg_probe_cached = 1;
        g_lsfg_last_probe_ms = lsfg_mono_ms();
    }

    /* Prepare writable LSFG directory via sceKernelMkdir (evo_mkdir) in active data root. */
    (void)evo_mkdir(evo_data_dir());
    char lsfg_dir[256];
    snprintf(lsfg_dir, sizeof(lsfg_dir), "%s", evo_data_path("lsfg"));
    (void)evo_mkdir(lsfg_dir);

    /* Enable ps5vk on-disk ISA shader cache so LsfgPipelines skips LLPC
     * recompilation on subsequent sessions (default /app0/ps5vk-shader-cache
     * is on read-only app0). */
    char vkcache_dir[256];
    snprintf(vkcache_dir, sizeof(vkcache_dir), "%s/vkcache", lsfg_dir);
    if (evo_mkdir(vkcache_dir) == 0) {
        setenv("PS5VK_SHADER_CACHE_DIR", vkcache_dir, 1);
        EVO_LOGI("lsfg", "ps5vk shader cache dir: %s", vkcache_dir);
    }

    char cache_path[256];
    snprintf(cache_path, sizeof(cache_path), "%s/lsfg-spirv.bin", lsfg_dir);

    /* Ensure __stderrp / __stdoutp shims are non-NULL before running module ctors. */
    if (!evo_wk___stderrp) {
        char stderr_path[256];
        snprintf(stderr_path, sizeof(stderr_path), "%s/lsfg-stderr.log", lsfg_dir);
        g_lsfg.stderr_fp = fopen(stderr_path, "w");
        if (!g_lsfg.stderr_fp)
            g_lsfg.stderr_fp = fopen("/dev/null", "w");
        if (g_lsfg.stderr_fp) {
            setvbuf(g_lsfg.stderr_fp, NULL, _IOLBF, 0);
            evo_webkit_shims_set_output(g_lsfg.stderr_fp);
        }
    }

    if (!g_lsfg.lib) {
        evo_elf_stats_t st;
        char err[200] = "";
        EVO_LOGI("lsfg", "loading %s", EVO_LSFG_SO_PATH);
        g_lsfg.lib = evo_elf_load(EVO_LSFG_SO_PATH, "libevo_lsfg.so",
                                  evo_lsfg_import_lookup, &st, err, (int)sizeof(err));
        if (!g_lsfg.lib) {
            snprintf(g_lsfg.err, sizeof(g_lsfg.err), "evo_elf_load failed: %s", err);
            EVO_LOGE("lsfg", "%s", g_lsfg.err);
            g_lsfg.fatal_failed = 1;
            g_lsfg.failed = 1;
            return -2;
        }
        EVO_LOGI("lsfg", "loaded libevo_lsfg.so (imports=%u unbound=%u weak_null=%u relocs=%u)",
                 st.imports, st.unbound, st.weak_null, st.relocs);
        if (st.unbound > 0) {
            snprintf(g_lsfg.err, sizeof(g_lsfg.err),
                     "libevo_lsfg.so has %u unbound imports (refusing to execute)", st.unbound);
            EVO_LOGE("lsfg", "%s", g_lsfg.err);
            g_lsfg.fatal_failed = 1;
            g_lsfg.failed = 1;
            return -3;
        }

        evo_elf_run_init(g_lsfg.lib);

        g_lsfg.init          = (fn_mod_init_t)evo_elf_sym(g_lsfg.lib, "evo_lsfg_mod_init");
        g_lsfg.needs_rebuild = (fn_mod_needs_rebuild_t)evo_elf_sym(g_lsfg.lib, "evo_lsfg_mod_needs_rebuild");
        g_lsfg.ensure_chain  = (fn_mod_ensure_chain_t)evo_elf_sym(g_lsfg.lib, "evo_lsfg_mod_ensure_chain");
        g_lsfg.reset         = (fn_mod_reset_t)evo_elf_sym(g_lsfg.lib, "evo_lsfg_mod_reset");
        g_lsfg.record_shared = (fn_mod_record_shared_t)evo_elf_sym(g_lsfg.lib, "evo_lsfg_mod_record_shared");
        g_lsfg.record_gen    = (fn_mod_record_gen_t)evo_elf_sym(g_lsfg.lib, "evo_lsfg_mod_record_gen");
        g_lsfg.can_generate  = (fn_mod_can_generate_t)evo_elf_sym(g_lsfg.lib, "evo_lsfg_mod_can_generate");
        g_lsfg.last_error    = (fn_mod_last_error_t)evo_elf_sym(g_lsfg.lib, "evo_lsfg_mod_last_error");
        g_lsfg.shutdown      = (fn_mod_shutdown_t)evo_elf_sym(g_lsfg.lib, "evo_lsfg_mod_shutdown");

        if (!g_lsfg.init || !g_lsfg.needs_rebuild || !g_lsfg.ensure_chain || !g_lsfg.reset ||
            !g_lsfg.record_shared || !g_lsfg.record_gen || !g_lsfg.can_generate || !g_lsfg.shutdown) {
            snprintf(g_lsfg.err, sizeof(g_lsfg.err), "libevo_lsfg.so missing exported ABI symbol");
            EVO_LOGE("lsfg", "%s", g_lsfg.err);
            g_lsfg.fatal_failed = 1;
            g_lsfg.failed = 1;
            return -4;
        }
    }

    const int rc = g_lsfg.init(lsfg_log_cb, dll_path, cache_path);
    if (rc != 0) {
        const char *me = g_lsfg.last_error ? g_lsfg.last_error() : "";
        snprintf(g_lsfg.err, sizeof(g_lsfg.err), "mod_init rc=%d: %s", rc, me ? me : "");
        EVO_LOGE("lsfg", "%s", g_lsfg.err);
        g_lsfg.failed = 1;
        return rc;
    }

    g_lsfg.inited = 1;
    g_lsfg.failed = 0;
    g_lsfg.err[0] = '\0';
    return 0;
}

int evo_lsfg_needs_rebuild(uint32_t src_w, uint32_t src_h, float flow_scale)
{
    if (!g_lsfg.inited || !g_lsfg.needs_rebuild)
        return 1;
    return g_lsfg.needs_rebuild(src_w, src_h, flow_scale);
}

int evo_lsfg_ensure_chain(uint32_t src_w, uint32_t src_h, float flow_scale)
{
    if (!g_lsfg.inited) {
        const int rc = evo_lsfg_init();
        if (rc != 0)
            return rc;
    }
    const int rc = g_lsfg.ensure_chain(src_w, src_h, flow_scale);
    if (rc != 0) {
        const char *me = g_lsfg.last_error ? g_lsfg.last_error() : "";
        snprintf(g_lsfg.err, sizeof(g_lsfg.err), "ensure_chain rc=%d: %s", rc, me ? me : "");
        EVO_LOGE("lsfg", "%s", g_lsfg.err);
    }
    return rc;
}

void evo_lsfg_reset(void)
{
    if (g_lsfg.inited && g_lsfg.reset)
        g_lsfg.reset();
}

uint32_t evo_lsfg_record_shared(uint32_t frame_slot,
                                uint64_t curr_gpu_addr,
                                uint32_t src_w, uint32_t src_h,
                                int fmt,
                                uint32_t *dst, uint32_t max_words,
                                uint32_t *marker, uint32_t marker_value)
{
    if (!g_lsfg.inited || !g_lsfg.record_shared)
        return 0;
    return g_lsfg.record_shared(frame_slot, curr_gpu_addr, src_w, src_h, fmt,
                                dst, max_words, marker, marker_value);
}

uint32_t evo_lsfg_record_gen(uint32_t frame_slot,
                             uint64_t prev_gpu_addr,
                             uint64_t curr_gpu_addr,
                             uint64_t out_gpu_addr,
                             uint32_t src_w, uint32_t src_h,
                             int fmt,
                             float phase,
                             uint32_t *dst, uint32_t max_words,
                             uint32_t *marker, uint32_t marker_value)
{
    if (!g_lsfg.inited || !g_lsfg.record_gen)
        return 0;
    return g_lsfg.record_gen(frame_slot, prev_gpu_addr, curr_gpu_addr, out_gpu_addr,
                             src_w, src_h, fmt, phase, dst, max_words, marker, marker_value);
}

int evo_lsfg_can_generate(void)
{
    if (!g_lsfg.inited || !g_lsfg.can_generate)
        return 0;
    return g_lsfg.can_generate();
}

const char *evo_lsfg_last_error(void)
{
    if (g_lsfg.err[0])
        return g_lsfg.err;
    if (g_lsfg.inited && g_lsfg.last_error) {
        const char *me = g_lsfg.last_error();
        if (me && me[0])
            return me;
    }
    return "";
}

void evo_lsfg_shutdown(void)
{
    if (g_lsfg.inited && g_lsfg.shutdown) {
        g_lsfg.shutdown();
    }
    g_lsfg.inited = 0;
    g_lsfg.failed = 0;
    if (g_lsfg.stderr_fp) {
        if (evo_wk___stderrp == g_lsfg.stderr_fp)
            evo_webkit_shims_set_output(NULL);
        fclose(g_lsfg.stderr_fp);
        g_lsfg.stderr_fp = NULL;
    }
}

#else /* !EVO_AGC_DEVICE (host compile check / tests) */

int evo_lsfg_dll_available(void) { return 0; }
void evo_lsfg_clear_failure(void) {}
int evo_lsfg_init(void) { return -1; }
int evo_lsfg_needs_rebuild(uint32_t src_w, uint32_t src_h, float flow_scale)
{
    (void)src_w; (void)src_h; (void)flow_scale;
    return 0;
}
int evo_lsfg_ensure_chain(uint32_t src_w, uint32_t src_h, float flow_scale)
{
    (void)src_w; (void)src_h; (void)flow_scale;
    return -1;
}
void evo_lsfg_reset(void) {}
uint32_t evo_lsfg_record_shared(uint32_t frame_slot, uint64_t curr_gpu_addr,
                                uint32_t src_w, uint32_t src_h, int fmt,
                                uint32_t *dst, uint32_t max_words,
                                uint32_t *marker, uint32_t marker_value)
{
    (void)frame_slot; (void)curr_gpu_addr; (void)src_w; (void)src_h; (void)fmt;
    (void)dst; (void)max_words; (void)marker; (void)marker_value;
    return 0;
}
uint32_t evo_lsfg_record_gen(uint32_t frame_slot, uint64_t prev_gpu_addr,
                             uint64_t curr_gpu_addr, uint64_t out_gpu_addr,
                             uint32_t src_w, uint32_t src_h, int fmt, float phase,
                             uint32_t *dst, uint32_t max_words,
                             uint32_t *marker, uint32_t marker_value)
{
    (void)frame_slot; (void)prev_gpu_addr; (void)curr_gpu_addr; (void)out_gpu_addr;
    (void)src_w; (void)src_h; (void)fmt; (void)phase;
    (void)dst; (void)max_words; (void)marker; (void)marker_value;
    return 0;
}
int evo_lsfg_can_generate(void) { return 0; }
const char *evo_lsfg_last_error(void) { return "LSFG not enabled on host build"; }
void evo_lsfg_shutdown(void) {}

#endif /* EVO_AGC_DEVICE */
