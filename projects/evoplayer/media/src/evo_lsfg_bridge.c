/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Host-side lazy loader & bridge for /app0/assets/lsfg/libevo_lsfg.so.
 *
 * Keeps ps5vk / libpsbc / lsfg-vk / vkd3d-shader / dxbc_spirv code & data out of
 * EVO's main eboot.bin (which only carries the symbol dispatch table in
 * evo_lsfg_imports.c), and maps libevo_lsfg.so on demand when the user enables
 * LSFG 3.1 or LSFG 4.0. */
#include "evo_lsfg.h"

#if defined(EVO_AGC_DEVICE)

#include "evo_boot_log.h"
#include "../../include/evo_data_path.h"
#include "../../include/evo_readdir.h"
#include "../../src/evo_elf_loader.h"
#include "../../src/evo_webkit_imports.h"
#include "../lsfg/evo_lsfg_module.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

extern void *evo_lsfg_import_lookup(const char *name, int *found);
extern FILE *evo_wk___stderrp;

#define EVO_LSFG_SO_PATH "/app0/assets/lsfg/libevo_lsfg.so"

typedef int         (*fn_mod_init_t)(evo_lsfg_log_fn, const char *, const char *);
typedef int         (*fn_mod_has_model_t)(int);
typedef int         (*fn_mod_set_model_t)(int);
typedef int         (*fn_mod_active_model_t)(void);
typedef int         (*fn_mod_needs_rebuild_t)(uint32_t, uint32_t, float);
typedef int         (*fn_mod_ensure_chain_t)(uint32_t, uint32_t, float);
typedef void        (*fn_mod_reset_t)(void);
typedef uint32_t    (*fn_mod_record_shared_t)(uint32_t, uint64_t, uint32_t, uint32_t, int,
                                              uint32_t *, uint32_t, uint32_t *, uint32_t);
typedef uint32_t    (*fn_mod_record_shared_ex_t)(uint32_t, uint64_t, uint64_t, uint32_t, uint32_t, int,
                                                 uint32_t *, uint32_t, uint32_t *, uint32_t);
typedef uint32_t    (*fn_mod_record_gen_t)(uint32_t, uint64_t, uint64_t, uint64_t,
                                           uint32_t, uint32_t, int, float,
                                           uint32_t *, uint32_t, uint32_t *, uint32_t);
typedef int         (*fn_mod_can_generate_t)(void);
typedef const char *(*fn_mod_last_error_t)(void);
typedef void        (*fn_mod_shutdown_t)(void);

static struct {
    evo_elf_lib_t            *lib;
    int                       inited;
    int                       failed;          /* recoverable session failure (cleared by evo_lsfg_clear_failure) */
    int                       fatal_failed;    /* permanent ELF/ABI load failure for this run */
    int                       requested_model; /* EVO_LSFG_MODEL_31 or EVO_LSFG_MODEL_40 */
    char                      err[256];
    FILE                     *stderr_fp;

    fn_mod_init_t             init;
    fn_mod_has_model_t        has_model;
    fn_mod_set_model_t        set_model;
    fn_mod_active_model_t     active_model;
    fn_mod_needs_rebuild_t    needs_rebuild;
    fn_mod_ensure_chain_t     ensure_chain;
    fn_mod_reset_t            reset;
    fn_mod_record_shared_t    record_shared;
    fn_mod_record_shared_ex_t record_shared_ex;
    fn_mod_record_gen_t       record_gen;
    fn_mod_can_generate_t     can_generate;
    fn_mod_last_error_t       last_error;
    fn_mod_shutdown_t         shutdown;
} g_lsfg = {
    .requested_model = EVO_LSFG_MODEL_31,
};

static long long g_lsfg_last_probe_ms = -10000;
static int       g_lsfg_probe_cached = 0;
static uint32_t  g_lsfg_caps_cached = 0;
static int       g_lsfg_caps_valid = 0;
static char      g_lsfg_cached_dll_path[256];
static off_t     g_lsfg_cached_dll_size = -1;
static time_t    g_lsfg_cached_dll_mtime = 0;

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

static int stat_regular_file(const char *path, off_t *out_size, time_t *out_mtime)
{
    if (!path || !path[0])
        return 0;
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0)
        return 0;
    if (out_size)
        *out_size = st.st_size;
    if (out_mtime)
        *out_mtime = st.st_mtime;
    return 1;
}

static int file_exists_regular(const char *path)
{
    return stat_regular_file(path, NULL, NULL);
}

/* Lightweight PE RCDATA probe (reads only headers + RCDATA directory + 4-byte resource magics via lseek/read,
 * zero full-file read, zero translation, zero libevo_lsfg.so load). */
typedef struct {
    int      fd;
    uint64_t fsz;
    uint64_t sec;
    uint32_t nsec;
    uint64_t rsrc;
} bridge_pe_t;

static int bpe_rd(const bridge_pe_t *p, uint64_t off, void *dst, size_t n)
{
    if (off > p->fsz || p->fsz - off < n)
        return 0;
    if (lseek(p->fd, (off_t)off, SEEK_SET) != (off_t)off)
        return 0;
    uint8_t *out = (uint8_t *)dst;
    size_t got = 0;
    while (got < n) {
        const ssize_t r = read(p->fd, out + got, n - got);
        if (r <= 0)
            return 0;
        got += (size_t)r;
    }
    return 1;
}

static int bpe_rd16(const bridge_pe_t *p, uint64_t off, uint16_t *v)
{
    return bpe_rd(p, off, v, sizeof(*v));
}

static int bpe_rd32(const bridge_pe_t *p, uint64_t off, uint32_t *v)
{
    return bpe_rd(p, off, v, sizeof(*v));
}

static int bpe_rva_off(const bridge_pe_t *p, uint32_t rva, uint64_t *off)
{
    for (uint32_t i = 0; i < p->nsec && i < 128u; ++i) {
        uint32_t hdr[4];
        if (!bpe_rd(p, p->sec + (uint64_t)i * 40ull + 8ull, hdr, sizeof(hdr)))
            return 0;
        const uint32_t vs = hdr[0], va = hdr[1], rs = hdr[2], ra = hdr[3];
        const uint32_t span = vs > rs ? vs : rs;
        if (rva >= va && rva - va < span) {
            *off = (uint64_t)ra + (rva - va);
            return 1;
        }
    }
    return 0;
}

static int bpe_find_rcdata_magic(const bridge_pe_t *p, uint64_t rcdata_dir, uint32_t id, uint8_t magic[4])
{
    uint16_t cnt[2];
    if (!bpe_rd(p, rcdata_dir + 12ull, cnt, sizeof(cnt)))
        return 0;
    const uint32_t total = (uint32_t)cnt[0] + (uint32_t)cnt[1];
    for (uint32_t k = 0; k < total && k < 4096u; ++k) {
        uint32_t ent[2];
        if (!bpe_rd(p, rcdata_dir + 16ull + (uint64_t)k * 8ull, ent, sizeof(ent)))
            return 0;
        if (ent[0] != id || !(ent[1] & 0x80000000u))
            continue;
        const uint64_t ld = p->rsrc + (ent[1] & 0x7fffffffu);
        uint32_t lent[2];
        if (!bpe_rd(p, ld + 16ull, lent, sizeof(lent)) || (lent[1] & 0x80000000u))
            return 0;
        uint32_t leaf[2];
        if (!bpe_rd(p, p->rsrc + lent[1], leaf, sizeof(leaf)) || leaf[1] < 20u)
            return 0;
        uint64_t data_off = 0;
        if (!bpe_rva_off(p, leaf[0], &data_off))
            return 0;
        return bpe_rd(p, data_off, magic, 4u);
    }
    return 0;
}

static uint32_t probe_lossless_dll_pe_caps(const char *path)
{
    const int fd = open(path, O_RDONLY);
    if (fd < 0)
        return 0;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 128 || st.st_size > (64l << 20)) {
        close(fd);
        return 0;
    }
    bridge_pe_t p;
    memset(&p, 0, sizeof(p));
    p.fd = fd;
    p.fsz = (uint64_t)st.st_size;

    uint16_t mz = 0, nsec = 0, optsz = 0, opt_magic = 0;
    uint32_t lfanew = 0, sig = 0, rsrc_rva = 0;
    if (!bpe_rd16(&p, 0, &mz) || mz != 0x5A4Du ||
        !bpe_rd32(&p, 0x3c, &lfanew) ||
        !bpe_rd32(&p, lfanew, &sig) || sig != 0x00004550u ||
        !bpe_rd16(&p, (uint64_t)lfanew + 6ull, &nsec) ||
        !bpe_rd16(&p, (uint64_t)lfanew + 20ull, &optsz) ||
        !bpe_rd16(&p, (uint64_t)lfanew + 24ull, &opt_magic)) {
        close(fd);
        return 0;
    }
    const uint64_t opt = (uint64_t)lfanew + 24ull;
    const uint64_t ddir = opt + (opt_magic == 0x20bu ? 112ull : 96ull);
    p.nsec = nsec;
    p.sec = opt + optsz;
    if (!bpe_rd32(&p, ddir + 16ull, &rsrc_rva) || rsrc_rva == 0u || !bpe_rva_off(&p, rsrc_rva, &p.rsrc)) {
        close(fd);
        return 0;
    }

    uint16_t tcnt[2];
    if (!bpe_rd(&p, p.rsrc + 12ull, tcnt, sizeof(tcnt))) {
        close(fd);
        return 0;
    }
    uint64_t rcdata_dir = 0;
    const uint32_t ttotal = (uint32_t)tcnt[0] + (uint32_t)tcnt[1];
    for (uint32_t t = 0; t < ttotal && t < 1024u; ++t) {
        uint32_t tent[2];
        if (!bpe_rd(&p, p.rsrc + 16ull + (uint64_t)t * 8ull, tent, sizeof(tent)))
            break;
        if (tent[0] == 10u && (tent[1] & 0x80000000u)) {
            rcdata_dir = p.rsrc + (tent[1] & 0x7fffffffu);
            break;
        }
    }

    uint32_t caps = 0;
    if (rcdata_dir != 0u) {
        uint8_t m[4], m2[4];
        if (bpe_find_rcdata_magic(&p, rcdata_dir, 255u + 49u, m) && memcmp(m, "\x03\x02\x23\x07", 4) == 0)
            caps |= EVO_LSFG_CAP_V31_SPIRV;
        if (bpe_find_rcdata_magic(&p, rcdata_dir, 255u, m) && memcmp(m, "DXBC", 4) == 0)
            caps |= EVO_LSFG_CAP_V31_DXBC;
        if (bpe_find_rcdata_magic(&p, rcdata_dir, 401u, m) && bpe_find_rcdata_magic(&p, rcdata_dir, 432u, m2)) {
            if (memcmp(m, "\x03\x02\x23\x07", 4) == 0 && memcmp(m2, "\x03\x02\x23\x07", 4) == 0)
                caps |= EVO_LSFG_CAP_V40_SPIRV;
            else if (memcmp(m, "DXBC", 4) == 0 && memcmp(m2, "DXBC", 4) == 0)
                caps |= EVO_LSFG_CAP_V40_DXBC;
        }
    }

    close(fd);
    return caps;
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
        g_lsfg_cached_dll_size = -1;
        g_lsfg_cached_dll_mtime = 0;
        g_lsfg_probe_cached = 0;
        g_lsfg_caps_cached = 0;
        g_lsfg_caps_valid = 0;
        return 0;
    }

    /* Fast path: if a previous scan already located Lossless.dll, just stat
     * that exact path instead of re-opening directories every 2 seconds.
     * Invalidate cached PE capabilities if size or mtime changed (hot FTP replace). */
    if (g_lsfg_cached_dll_path[0]) {
        off_t cur_size = -1;
        time_t cur_mtime = 0;
        if (stat_regular_file(g_lsfg_cached_dll_path, &cur_size, &cur_mtime)) {
            if (cur_size != g_lsfg_cached_dll_size || cur_mtime != g_lsfg_cached_dll_mtime) {
                g_lsfg_cached_dll_size = cur_size;
                g_lsfg_cached_dll_mtime = cur_mtime;
                g_lsfg_caps_cached = 0;
                g_lsfg_caps_valid = 0;
            }
            g_lsfg_probe_cached = 1;
            return 1;
        }
    }

    g_lsfg_cached_dll_path[0] = '\0';
    g_lsfg_cached_dll_size = -1;
    g_lsfg_cached_dll_mtime = 0;
    g_lsfg_caps_cached = 0;
    g_lsfg_caps_valid = 0;
    g_lsfg_probe_cached = resolve_lossless_dll_path(
        g_lsfg_cached_dll_path, sizeof(g_lsfg_cached_dll_path));
    if (g_lsfg_probe_cached)
        (void)stat_regular_file(g_lsfg_cached_dll_path, &g_lsfg_cached_dll_size, &g_lsfg_cached_dll_mtime);
    return g_lsfg_probe_cached;
}

uint32_t evo_lsfg_dll_caps(void)
{
    if (!evo_lsfg_dll_available())
        return 0;
    if (!g_lsfg_caps_valid && g_lsfg_cached_dll_path[0]) {
        g_lsfg_caps_cached = probe_lossless_dll_pe_caps(g_lsfg_cached_dll_path);
        g_lsfg_caps_valid = 1;
    }
    return g_lsfg_caps_cached;
}

int evo_lsfg_v40_available(void)
{
    if (g_lsfg.inited && g_lsfg.has_model)
        return g_lsfg.has_model(EVO_LSFG_MODEL_40);
    const uint32_t caps = evo_lsfg_dll_caps();
    return (caps & (EVO_LSFG_CAP_V40_SPIRV | EVO_LSFG_CAP_V40_DXBC)) != 0u ? 1 : 0;
}

void evo_lsfg_clear_failure(void)
{
    g_lsfg.failed = 0;
    g_lsfg_cached_dll_path[0] = '\0';
    g_lsfg_cached_dll_size = -1;
    g_lsfg_cached_dll_mtime = 0;
    g_lsfg_caps_cached = 0;
    g_lsfg_caps_valid = 0;
    g_lsfg_last_probe_ms = -10000;
}

int evo_lsfg_set_model(int model_ver)
{
    const int target = (model_ver == EVO_LSFG_MODEL_40) ? EVO_LSFG_MODEL_40 : EVO_LSFG_MODEL_31;
    g_lsfg.requested_model = target;
    if (g_lsfg.inited && g_lsfg.set_model)
        return g_lsfg.set_model(target);
    return 0;
}

int evo_lsfg_active_model(void)
{
    if (g_lsfg.inited && g_lsfg.active_model)
        return g_lsfg.active_model();
    return g_lsfg.inited ? EVO_LSFG_MODEL_31 : 0;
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
        g_lsfg_cached_dll_size = -1;
        g_lsfg_cached_dll_mtime = 0;
        g_lsfg_probe_cached = 0;
        g_lsfg_caps_cached = 0;
        g_lsfg_caps_valid = 0;
        g_lsfg_last_probe_ms = lsfg_mono_ms();
        snprintf(g_lsfg.err, sizeof(g_lsfg.err), "Lossless.dll not present");
        return -1;
    } else {
        snprintf(g_lsfg_cached_dll_path, sizeof(g_lsfg_cached_dll_path), "%s", dll_path);
        (void)stat_regular_file(dll_path, &g_lsfg_cached_dll_size, &g_lsfg_cached_dll_mtime);
        g_lsfg_probe_cached = 1;
        g_lsfg_caps_cached = probe_lossless_dll_pe_caps(dll_path);
        g_lsfg_caps_valid = 1;
        g_lsfg_last_probe_ms = lsfg_mono_ms();
    }

    /* Prepare writable LSFG directory via sceKernelMkdir (evo_mkdir) in active data root. */
    (void)evo_mkdir(evo_data_dir());
    char lsfg_dir[256];
    snprintf(lsfg_dir, sizeof(lsfg_dir), "%s", evo_data_path("lsfg"));
    (void)evo_mkdir(lsfg_dir);

    /* Enable ps5vk on-disk ISA shader cache so LsfgPipelines/Lsfg4Pipelines skip LLPC
     * recompilation on subsequent sessions (default /app0/ps5vk-shader-cache is read-only). */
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

        g_lsfg.init             = (fn_mod_init_t)evo_elf_sym(g_lsfg.lib, "evo_lsfg_mod_init");
        g_lsfg.has_model        = (fn_mod_has_model_t)evo_elf_sym(g_lsfg.lib, "evo_lsfg_mod_has_model");
        g_lsfg.set_model        = (fn_mod_set_model_t)evo_elf_sym(g_lsfg.lib, "evo_lsfg_mod_set_model");
        g_lsfg.active_model     = (fn_mod_active_model_t)evo_elf_sym(g_lsfg.lib, "evo_lsfg_mod_active_model");
        g_lsfg.needs_rebuild    = (fn_mod_needs_rebuild_t)evo_elf_sym(g_lsfg.lib, "evo_lsfg_mod_needs_rebuild");
        g_lsfg.ensure_chain     = (fn_mod_ensure_chain_t)evo_elf_sym(g_lsfg.lib, "evo_lsfg_mod_ensure_chain");
        g_lsfg.reset            = (fn_mod_reset_t)evo_elf_sym(g_lsfg.lib, "evo_lsfg_mod_reset");
        g_lsfg.record_shared    = (fn_mod_record_shared_t)evo_elf_sym(g_lsfg.lib, "evo_lsfg_mod_record_shared");
        g_lsfg.record_shared_ex = (fn_mod_record_shared_ex_t)evo_elf_sym(g_lsfg.lib, "evo_lsfg_mod_record_shared_ex");
        g_lsfg.record_gen       = (fn_mod_record_gen_t)evo_elf_sym(g_lsfg.lib, "evo_lsfg_mod_record_gen");
        g_lsfg.can_generate     = (fn_mod_can_generate_t)evo_elf_sym(g_lsfg.lib, "evo_lsfg_mod_can_generate");
        g_lsfg.last_error       = (fn_mod_last_error_t)evo_elf_sym(g_lsfg.lib, "evo_lsfg_mod_last_error");
        g_lsfg.shutdown         = (fn_mod_shutdown_t)evo_elf_sym(g_lsfg.lib, "evo_lsfg_mod_shutdown");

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
    if (g_lsfg.set_model)
        g_lsfg.set_model(g_lsfg.requested_model);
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
    if (g_lsfg.set_model)
        g_lsfg.set_model(g_lsfg.requested_model);
    const int rc = g_lsfg.ensure_chain(src_w, src_h, flow_scale);
    if (rc != 0) {
        const char *me = g_lsfg.last_error ? g_lsfg.last_error() : "";
        snprintf(g_lsfg.err, sizeof(g_lsfg.err), "ensure_chain rc=%d: %s", rc, me ? me : "");
        EVO_LOGE("lsfg", "%s", g_lsfg.err);
    } else {
        g_lsfg.err[0] = '\0';
    }
    return rc;
}

void evo_lsfg_reset(void)
{
    if (g_lsfg.inited && g_lsfg.reset)
        g_lsfg.reset();
}

uint32_t evo_lsfg_record_shared_ex(uint32_t frame_slot,
                                   uint64_t curr_gpu_addr,
                                   uint64_t scratch_gpu_addr,
                                   uint32_t src_w, uint32_t src_h,
                                   int fmt,
                                   uint32_t *dst, uint32_t max_words,
                                   uint32_t *marker, uint32_t marker_value)
{
    if (!g_lsfg.inited)
        return 0;
    if (g_lsfg.record_shared_ex) {
        return g_lsfg.record_shared_ex(frame_slot, curr_gpu_addr, scratch_gpu_addr,
                                       src_w, src_h, fmt, dst, max_words, marker, marker_value);
    }
    if (g_lsfg.record_shared) {
        return g_lsfg.record_shared(frame_slot, curr_gpu_addr,
                                    src_w, src_h, fmt, dst, max_words, marker, marker_value);
    }
    return 0;
}

uint32_t evo_lsfg_record_shared(uint32_t frame_slot,
                                uint64_t curr_gpu_addr,
                                uint32_t src_w, uint32_t src_h,
                                int fmt,
                                uint32_t *dst, uint32_t max_words,
                                uint32_t *marker, uint32_t marker_value)
{
    return evo_lsfg_record_shared_ex(frame_slot, curr_gpu_addr, 0u,
                                     src_w, src_h, fmt, dst, max_words, marker, marker_value);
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
uint32_t evo_lsfg_dll_caps(void) { return 0; }
int evo_lsfg_v40_available(void) { return 0; }
void evo_lsfg_clear_failure(void) {}
int evo_lsfg_init(void) { return -1; }
int evo_lsfg_set_model(int model_ver) { (void)model_ver; return 0; }
int evo_lsfg_active_model(void) { return 0; }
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
uint32_t evo_lsfg_record_shared_ex(uint32_t frame_slot, uint64_t curr_gpu_addr,
                                   uint64_t scratch_gpu_addr,
                                   uint32_t src_w, uint32_t src_h, int fmt,
                                   uint32_t *dst, uint32_t max_words,
                                   uint32_t *marker, uint32_t marker_value)
{
    (void)frame_slot; (void)curr_gpu_addr; (void)scratch_gpu_addr;
    (void)src_w; (void)src_h; (void)fmt;
    (void)dst; (void)max_words; (void)marker; (void)marker_value;
    return 0;
}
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
