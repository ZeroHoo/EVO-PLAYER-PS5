/* lsfg_cache.c - Dual-model v2 SPIR-V cache for Lossless.dll (LSFG 3.1 + LSFG 4.0).
 *
 * Lossless Scaling 3.2.2 carries LSFG 3.1 shaders as native SPIR-V (resource id + 49).
 * Lossless Scaling 3.3.0.0 carries LSFG 3.1 (255, 256, 280..302) and LSFG 4.0 (401..432) only as SM 5.0 DXBC.
 *
 * Translation backends:
 *   - LSFG 3.1: vkd3d-shader (dxbc2spv) -> preserves the proven 3.1 translation path unchanged.
 *   - LSFG 4.0: custom FP16-preserving translator (dxbc_spirv, adapted from Longshot Oberon) ->
 *     preserves min16float as real 16-bit floats matching 3.2.2's native half-float SPIR-V.
 *
 * Both models share one v2 cache file tied to the DLL by (size, FNV-1a 64) and backend/precision flags.
 * Nothing of Lossless.dll ships with EVO Player: the user's own file is translated on the console. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "dxbc2spv.h"
#include "dxbc_spirv.h"
#include "lsfg_cache.h"

#define PE_RESOURCE_TYPE_RCDATA 10u
#define LSFG_MAX_CACHE_ENTRIES  (LSFG_V31_SHADER_COUNT + LSFG_V40_SHADER_COUNT)
#define LSFG_MAX_CACHE_BYTES    (32u << 20)

uint64_t lsfg_fnv1a64(const void *data, size_t size)
{
    const uint8_t *p = (const uint8_t *)data;
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < size; ++i)
        h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

#if defined(__PROSPERO__) || defined(__ORBIS__) || defined(__FreeBSD__)
int getdents(int fd, char *buf, int nbytes);
#endif

static int is_regular_nonempty(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0;
}

static int find_in(const char *folder, char *out, size_t out_size)
{
    static const char *const k_names[] = {"Lossless.dll", "lossless.dll", "LOSSLESS.DLL"};
    for (size_t i = 0; i < sizeof(k_names) / sizeof(k_names[0]); ++i)
    {
        snprintf(out, out_size, "%s/%s", folder, k_names[i]);
        if (is_regular_nonempty(out))
            return 1;
    }

#if defined(__PROSPERO__) || defined(__ORBIS__) || defined(__FreeBSD__)
    /* POSIX opendir() fails with EPERM in the PS5 app-module sandbox; enumerate via getdents(). */
    int fd = open(folder, O_RDONLY);
    if (fd >= 0)
    {
        char *buf = (char *)malloc(65536);
        int found = 0;
        if (buf)
        {
            for (; !found;)
            {
                const int n = getdents(fd, buf, 65536);
                if (n <= 0)
                    break;
                for (int pos = 0; pos < n;)
                {
                    const struct dirent *e = (const struct dirent *)(buf + pos);
                    if (e->d_reclen == 0)
                        break;
                    pos += e->d_reclen;
                    if (e->d_name[0] != '\0' && strcasecmp(e->d_name, "Lossless.dll") == 0)
                    {
                        snprintf(out, out_size, "%s/%s", folder, e->d_name);
                        if (is_regular_nonempty(out))
                            found = 1;
                        break;
                    }
                }
            }
            free(buf);
        }
        close(fd);
        if (found)
            return 1;
    }
#endif

    DIR *d = opendir(folder);
    if (!d)
        return 0;
    int found = 0;
    for (struct dirent *e; !found && (e = readdir(d)) != NULL;)
        if (strcasecmp(e->d_name, "Lossless.dll") == 0)
        {
            snprintf(out, out_size, "%s/%s", folder, e->d_name);
            if (is_regular_nonempty(out))
                found = 1;
        }
    closedir(d);
    return found;
}

int lsfg_find_dll(char *out, size_t out_size)
{
    if (find_in(LSFG_EVO_FOLDER, out, out_size))
        return 1;
    if (find_in(LSFG_USB_FOLDER, out, out_size))
        return 1;
    if (find_in(LSFG_VFX_FOLDER, out, out_size))
        return 1;
    snprintf(out, out_size, "%s/Lossless.dll", LSFG_EVO_FOLDER);
    return 0;
}

static void *read_file(const char *path, size_t *out_size)
{
    const int fd = open(path, O_RDONLY);
    if (fd < 0)
        return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0 || st.st_size > (64l << 20))
    {
        close(fd);
        return NULL;
    }
    const size_t n = (size_t)st.st_size;
    uint8_t *buf = (uint8_t *)malloc(n);
    if (!buf)
    {
        close(fd);
        return NULL;
    }
    size_t got = 0;
    while (got < n)
    {
        const ssize_t r = read(fd, buf + got, n - got);
        if (r <= 0)
            break;
        got += (size_t)r;
    }
    close(fd);
    if (got != n)
    {
        free(buf);
        return NULL;
    }
    *out_size = n;
    return buf;
}

struct pe
{
    const uint8_t *d;
    size_t n, sec, rsrc;
    uint32_t nsec;
};

static int rd32(const struct pe *p, size_t o, uint32_t *v)
{
    if (o > p->n || p->n - o < 4)
        return 0;
    memcpy(v, p->d + o, 4);
    return 1;
}

static int rd16(const struct pe *p, size_t o, uint16_t *v)
{
    if (o > p->n || p->n - o < 2)
        return 0;
    memcpy(v, p->d + o, 2);
    return 1;
}

static int rva_off(const struct pe *p, uint32_t rva, size_t *off)
{
    for (uint32_t i = 0; i < p->nsec; ++i)
    {
        uint32_t vs, va, rs, ra;
        const size_t s = p->sec + (size_t)i * 40;
        if (!rd32(p, s + 8, &vs) || !rd32(p, s + 12, &va) || !rd32(p, s + 16, &rs) || !rd32(p, s + 20, &ra))
            return 0;
        const uint32_t span = vs > rs ? vs : rs;
        if (rva >= va && rva - va < span)
        {
            *off = (size_t)ra + (rva - va);
            return 1;
        }
    }
    return 0;
}

static int pe_open(struct pe *p, const uint8_t *d, size_t n)
{
    memset(p, 0, sizeof(*p));
    p->d = d, p->n = n;
    uint32_t lfanew, sig, rsrc_rva;
    uint16_t nsec, optsz, magic;
    if (!rd32(p, 0x3c, &lfanew) || !rd32(p, lfanew, &sig) || sig != 0x00004550u)
        return 0;
    if (!rd16(p, lfanew + 6, &nsec) || !rd16(p, lfanew + 20, &optsz) || !rd16(p, lfanew + 24, &magic))
        return 0;
    const size_t opt = (size_t)lfanew + 24;
    const size_t ddir = opt + (magic == 0x20b ? 112 : 96);
    if (!rd32(p, ddir + 2 * 8, &rsrc_rva) || rsrc_rva == 0)
        return 0;
    p->nsec = nsec;
    p->sec = opt + optsz;
    return rva_off(p, rsrc_rva, &p->rsrc);
}

/* Locate resource `id` strictly under RT_RCDATA (type 10), first language entry; matches lossless_dll.cpp. */
static int pe_rcdata_resource(const struct pe *p, uint32_t id, const uint8_t **data, size_t *size)
{
    uint16_t tn, ti;
    if (!rd16(p, p->rsrc + 12, &tn) || !rd16(p, p->rsrc + 14, &ti))
        return 0;
    for (uint32_t t = 0; t < (uint32_t)tn + ti && t < 4096; ++t)
    {
        uint32_t tname, tofs;
        if (!rd32(p, p->rsrc + 16 + t * 8, &tname) || !rd32(p, p->rsrc + 20 + t * 8, &tofs) || !(tofs & 0x80000000u))
            continue;
        if (tname != PE_RESOURCE_TYPE_RCDATA)
            continue;
        const size_t nd = p->rsrc + (tofs & 0x7fffffffu);
        uint16_t nn, ni;
        if (!rd16(p, nd + 12, &nn) || !rd16(p, nd + 14, &ni))
            continue;
        for (uint32_t k = 0; k < (uint32_t)nn + ni && k < 65536; ++k)
        {
            uint32_t name, nofs;
            if (!rd32(p, nd + 16 + k * 8, &name) || !rd32(p, nd + 20 + k * 8, &nofs) || name != id || !(nofs & 0x80000000u))
                continue;
            const size_t ld = p->rsrc + (nofs & 0x7fffffffu);
            uint32_t lname, lofs, drva, dsz;
            if (!rd32(p, ld + 16, &lname) || !rd32(p, ld + 20, &lofs) || (lofs & 0x80000000u))
                return 0;
            if (!rd32(p, p->rsrc + lofs, &drva) || !rd32(p, p->rsrc + lofs + 4, &dsz) || dsz == 0)
                return 0;
            size_t off;
            if (!rva_off(p, drva, &off) || off > p->n || p->n - off < dsz)
                return 0;
            *data = p->d + off, *size = dsz;
            return 1;
        }
    }
    return 0;
}

static const uint32_t k_v31_ids[LSFG_V31_SHADER_COUNT] = {
    255, 256, 280, 281, 282, 283, 284, 285, 286, 287, 288, 289, 290,
    291, 292, 293, 294, 295, 296, 297, 298, 299, 300, 301, 302,
};

/* Active LSFG 4.0 compute chain shaders (401..426 and 432). Shaders 427..431 are UI-detection passes
 * not used for video interpolation, still cached opportunistically when present in Lossless.dll 3.3+. */
static const uint32_t k_v40_chain_ids[LSFG_V40_CHAIN_SHADER_COUNT] = {
    401, 402, 403, 404, 405, 406, 407, 408, 409, 410, 411, 412, 413, 414,
    415, 416, 417, 418, 419, 420, 421, 422, 423, 424, 425, 426, 432,
};

static const uint32_t k_v40_extra_ids[5] = {427, 428, 429, 430, 431};

static int is_spirv(const uint8_t *r, size_t rs)
{
    return rs >= 20 && (rs & 3u) == 0 && !memcmp(r, "\x03\x02\x23\x07", 4);
}

static int is_dxbc(const uint8_t *r, size_t rs)
{
    return rs >= 32 && !memcmp(r, "DXBC", 4);
}

static int is_v31_id(uint32_t id)
{
    return id == 255u || id == 256u || (id >= 280u && id <= 302u);
}

static int is_v40_id(uint32_t id)
{
    return id >= LSFG_V40_ID_FIRST && id <= LSFG_V40_ID_LAST;
}

static uint32_t probe_pe_caps(const struct pe *p)
{
    uint32_t caps = 0;
    const uint8_t *r = NULL;
    size_t rs = 0;

    int v31_spv = 1, v31_dxbc = 1;
    for (uint32_t i = 0; i < LSFG_V31_SHADER_COUNT; ++i)
    {
        if (v31_spv && (!pe_rcdata_resource(p, k_v31_ids[i] + 49u, &r, &rs) || !is_spirv(r, rs)))
            v31_spv = 0;
        if (v31_dxbc && (!pe_rcdata_resource(p, k_v31_ids[i], &r, &rs) || !is_dxbc(r, rs)))
            v31_dxbc = 0;
    }
    if (v31_spv)
        caps |= LSFG_DLL_CAP_V31_SPIRV;
    if (v31_dxbc)
        caps |= LSFG_DLL_CAP_V31_DXBC;

    int v40_spv = 1, v40_dxbc = 1;
    for (uint32_t i = 0; i < LSFG_V40_CHAIN_SHADER_COUNT; ++i)
    {
        if (!pe_rcdata_resource(p, k_v40_chain_ids[i], &r, &rs))
        {
            v40_spv = 0;
            v40_dxbc = 0;
            break;
        }
        if (v40_spv && !is_spirv(r, rs))
            v40_spv = 0;
        if (v40_dxbc && !is_dxbc(r, rs))
            v40_dxbc = 0;
    }
    if (v40_spv)
        caps |= LSFG_DLL_CAP_V40_SPIRV;
    if (v40_dxbc)
        caps |= LSFG_DLL_CAP_V40_DXBC;
    return caps;
}

int lsfg_cache_probe_dll(const char *dll_path, uint32_t *out_caps)
{
    if (out_caps)
        *out_caps = 0;
    if (!dll_path || !dll_path[0])
        return -1;
    size_t n = 0;
    uint8_t *dll = (uint8_t *)read_file(dll_path, &n);
    if (!dll)
        return -1;
    struct pe p;
    const int ok = pe_open(&p, dll, n);
    if (ok && out_caps)
        *out_caps = probe_pe_caps(&p);
    free(dll);
    return ok ? 0 : -2;
}

/* Validate v2 cache header AND walk all record headers to verify the file is intact (not truncated). */
static int cache_validate_v2(const char *cache_path, uint64_t dll_size, uint64_t dll_fnv,
                             struct lsfg_cache_header *out_hdr)
{
    const int fd = open(cache_path, O_RDONLY);
    if (fd < 0)
        return 0;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < (off_t)sizeof(struct lsfg_cache_header) ||
        st.st_size > (off_t)LSFG_MAX_CACHE_BYTES)
    {
        close(fd);
        return 0;
    }
    struct lsfg_cache_header h;
    if (read(fd, &h, sizeof(h)) != (ssize_t)sizeof(h))
    {
        close(fd);
        return 0;
    }
    if (h.magic != LSFG_CACHE_MAGIC || h.version != LSFG_CACHE_VERSION ||
        h.dll_size != dll_size || h.dll_fnv != dll_fnv ||
        h.count == 0u || h.count > LSFG_MAX_CACHE_ENTRIES)
    {
        close(fd);
        return 0;
    }
    const uint32_t expect_min =
        ((h.flags & LSFG_CACHE_FLAG_V31) ? LSFG_V31_SHADER_COUNT : 0u) +
        ((h.flags & LSFG_CACHE_FLAG_V40) ? LSFG_V40_CHAIN_SHADER_COUNT : 0u);
    if (expect_min == 0u || h.count < expect_min)
    {
        close(fd);
        return 0;
    }
    uint64_t pos = sizeof(h);
    const uint64_t file_size = (uint64_t)st.st_size;
    int intact = 1;
    for (uint32_t i = 0; i < h.count; ++i)
    {
        uint32_t rec[2];
        if (pos + sizeof(rec) > file_size || read(fd, rec, sizeof(rec)) != (ssize_t)sizeof(rec))
        {
            intact = 0;
            break;
        }
        pos += sizeof(rec);
        if (rec[1] < 20u || (rec[1] & 3u) != 0u || rec[1] > file_size - pos)
        {
            intact = 0;
            break;
        }
        pos += rec[1];
        if (lseek(fd, (off_t)pos, SEEK_SET) != (off_t)pos)
        {
            intact = 0;
            break;
        }
    }
    close(fd);
    if (!intact)
        return 0;
    if (out_hdr)
        *out_hdr = h;
    return 1;
}

static int write_all(int fd, const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    while (n)
    {
        const ssize_t w = write(fd, b, n);
        if (w <= 0)
            return 0;
        b += w, n -= (size_t)w;
    }
    return 1;
}

enum spv_owner
{
    SPV_OWNER_NONE = 0,
    SPV_OWNER_VKD3D = 1,
    SPV_OWNER_CUSTOM = 2,
    SPV_OWNER_MALLOC = 3,
};

struct spv_entry
{
    uint32_t id;
    void *spv;
    size_t size;
    enum spv_owner owner;
};

static void free_entries(struct spv_entry *entries, size_t count)
{
    for (size_t i = 0; i < count; ++i)
    {
        if (!entries[i].spv)
            continue;
        if (entries[i].owner == SPV_OWNER_VKD3D)
            dxbc2spv_free(entries[i].spv);
        else if (entries[i].owner == SPV_OWNER_CUSTOM)
            dxbc_spirv_free_c(entries[i].spv);
        else if (entries[i].owner == SPV_OWNER_MALLOC)
            free(entries[i].spv);
        entries[i].spv = NULL;
        entries[i].size = 0;
        entries[i].owner = SPV_OWNER_NONE;
    }
}

/* Copy already-valid cached entries for one model set (keep_v31 != 0 -> 3.1, else -> 4.0) from a validated v2 file
 * so preparing one model never clobbers the other model's cached SPIR-V. */
static int load_preserved_entries(const char *cache_path, int keep_v31,
                                  struct spv_entry *entries, size_t *io_count, size_t max_entries)
{
    size_t fsz = 0;
    uint8_t *buf = (uint8_t *)read_file(cache_path, &fsz);
    if (!buf || fsz < sizeof(struct lsfg_cache_header))
    {
        free(buf);
        return 0;
    }
    struct lsfg_cache_header h;
    memcpy(&h, buf, sizeof(h));
    size_t at = sizeof(h);
    const size_t base = *io_count;
    size_t added = 0;
    for (uint32_t i = 0; i < h.count; ++i)
    {
        uint32_t rec[2];
        if (fsz - at < sizeof(rec))
            goto fail;
        memcpy(rec, buf + at, sizeof(rec));
        at += sizeof(rec);
        if (rec[1] < 20u || (rec[1] & 3u) != 0u || fsz - at < rec[1])
            goto fail;
        const int match = keep_v31 ? is_v31_id(rec[0]) : is_v40_id(rec[0]);
        if (match)
        {
            if (*io_count >= max_entries || !is_spirv(buf + at, rec[1]))
                goto fail;
            void *copy = malloc(rec[1]);
            if (!copy)
                goto fail;
            memcpy(copy, buf + at, rec[1]);
            entries[*io_count].id = rec[0];
            entries[*io_count].spv = copy;
            entries[*io_count].size = rec[1];
            entries[*io_count].owner = SPV_OWNER_MALLOC;
            ++(*io_count);
            ++added;
        }
        at += rec[1];
    }
    free(buf);
    if (keep_v31 ? (added == LSFG_V31_SHADER_COUNT) : (added >= LSFG_V40_CHAIN_SHADER_COUNT))
        return 1;
    free_entries(entries + base, *io_count - base);
    *io_count = base;
    return 0;

fail:
    free(buf);
    free_entries(entries + base, *io_count - base);
    *io_count = base;
    return 0;
}

static int translate_v31_vkd3d(const struct pe *p, uint32_t id, struct spv_entry *out,
                               char *err_buf, size_t err_size)
{
    const uint8_t *r = NULL;
    size_t rs = 0;
    if (!pe_rcdata_resource(p, id, &r, &rs) || !is_dxbc(r, rs))
    {
        snprintf(err_buf, err_size, "missing DXBC resource %u", id);
        return -2;
    }
    void *spv = NULL;
    size_t sn = 0;
    char *m = NULL;
    const int t = dxbc2spv(r, rs, &spv, &sn, &m);
    if (t < 0 || !spv || sn < 20u || (sn & 3u) != 0u)
    {
        snprintf(err_buf, err_size, "shader %u did not translate (vkd3d %d): %.140s", id, t, m ? m : "");
        if (spv)
            dxbc2spv_free(spv);
        if (m)
            dxbc2spv_free_messages(m);
        return -3;
    }
    if (m)
        dxbc2spv_free_messages(m);
    out->id = id;
    out->spv = spv;
    out->size = sn;
    out->owner = SPV_OWNER_VKD3D;
    return 0;
}

static int translate_v40_custom(const struct pe *p, uint32_t id, int half_fp16, struct spv_entry *out,
                                char *err_buf, size_t err_size)
{
    const uint8_t *r = NULL;
    size_t rs = 0;
    if (!pe_rcdata_resource(p, id, &r, &rs) || !is_dxbc(r, rs))
    {
        snprintf(err_buf, err_size, "missing DXBC resource %u", id);
        return -2;
    }
    void *spv = NULL;
    size_t sn = 0;
    char why[160] = {0};
    const int t = dxbc_spirv_translate_c(r, rs, half_fp16, &spv, &sn, why, sizeof(why));
    if (t < 0 || !spv || sn < 20u || (sn & 3u) != 0u)
    {
        snprintf(err_buf, err_size, "shader %u did not translate (dxbc_spirv %d): %.120s", id, t, why);
        if (spv)
            dxbc_spirv_free_c(spv);
        return -3;
    }
    out->id = id;
    out->spv = spv;
    out->size = sn;
    out->owner = SPV_OWNER_CUSTOM;
    return 0;
}

int lsfg_cache_prepare_ex(const char *dll_path, const char *cache_path, uint32_t want_flags,
                          char *msg, size_t msg_size)
{
    const char *cpath = (cache_path && cache_path[0]) ? cache_path : LSFG_CACHE_PATH;
    if (want_flags == 0u)
        want_flags = LSFG_CACHE_FLAG_V31 | LSFG_CACHE_FLAG_V40;

    const uint32_t k_v31_backend = LSFG_CACHE_FLAG_VKD3D_V1;
    const uint32_t k_v40_backend_mask = LSFG_CACHE_FLAG_DXBC_CUSTOM | LSFG_CACHE_FLAG_V40_FP16 |
                                        LSFG_CACHE_FLAG_DXBC_REV_MASK;
    const uint32_t k_v40_backend = LSFG_CACHE_FLAG_DXBC_CUSTOM | LSFG_CACHE_FLAG_V40_FP16 |
                                   LSFG_CACHE_FLAG_DXBC_REV_CUR;

    size_t n = 0;
    uint8_t *dll = (uint8_t *)read_file(dll_path, &n);
    if (!dll)
    {
        snprintf(msg, msg_size, "no Lossless.dll at %s", dll_path);
        return -1;
    }
    const uint64_t fnv = lsfg_fnv1a64(dll, n);
    struct pe p;
    if (!pe_open(&p, dll, n))
    {
        snprintf(msg, msg_size, "%s is not a Windows DLL", dll_path);
        free(dll);
        return -1;
    }

    const uint32_t caps = probe_pe_caps(&p);
    const int want_v31 = (want_flags & LSFG_CACHE_FLAG_V31) != 0u;
    const int want_v40 = (want_flags & LSFG_CACHE_FLAG_V40) != 0u;

    /* Explicit 4.0-only request on a DLL lacking 4.0 resources (e.g. 3.2.2) must report missing, not "native SPIR-V". */
    if (want_v40 && !want_v31 && !(caps & (LSFG_DLL_CAP_V40_SPIRV | LSFG_DLL_CAP_V40_DXBC)))
    {
        snprintf(msg, msg_size, "Lossless.dll (%zu bytes) has no LSFG 4.0 shaders (requires Lossless Scaling 3.3+)", n);
        free(dll);
        return -2;
    }

    const int need_v31 = want_v31 && !(caps & LSFG_DLL_CAP_V31_SPIRV);
    const int need_v40 = want_v40 && !(caps & LSFG_DLL_CAP_V40_SPIRV) && ((caps & LSFG_DLL_CAP_V40_DXBC) != 0u);

    if (!need_v31 && !need_v40)
    {
        snprintf(msg, msg_size, "Lossless.dll (%zu bytes) has native SPIR-V: no cache needed", n);
        free(dll);
        return 0;
    }

    struct lsfg_cache_header existing;
    memset(&existing, 0, sizeof(existing));
    const int has_v2 = cache_validate_v2(cpath, n, fnv, &existing);
    const int have_valid_v31 =
        has_v2 && ((existing.flags & LSFG_CACHE_FLAG_V31) != 0u) &&
        ((existing.flags & k_v31_backend) == k_v31_backend);
    const int have_valid_v40 =
        has_v2 && ((existing.flags & (LSFG_CACHE_FLAG_V40 | LSFG_CACHE_FLAG_V40_FAILED)) != 0u) &&
        ((existing.flags & k_v40_backend_mask) == k_v40_backend);

    if ((!need_v31 || have_valid_v31) && (!need_v40 || have_valid_v40))
    {
        snprintf(msg, msg_size,
                 "Lossless.dll (%zu bytes, id %016llx): v2 cache ready in %s (v3.1=%d v4.0=%d fp16=%d)",
                 n, (unsigned long long)fnv, cpath,
                 (existing.flags & LSFG_CACHE_FLAG_V31) ? 1 : 0,
                 (existing.flags & LSFG_CACHE_FLAG_V40) ? 1 : 0,
                 (existing.flags & LSFG_CACHE_FLAG_V40_FP16) ? 1 : 0);
        free(dll);
        return 1;
    }

    struct spv_entry entries[LSFG_MAX_CACHE_ENTRIES];
    memset(entries, 0, sizeof(entries));
    size_t count = 0;
    uint32_t out_flags = 0;
    char err_buf[200] = {0};
    char v40_err[200] = {0};

    /* 1. LSFG 3.1 set: preserve existing valid entries if present, else translate via vkd3d-shader. */
    if (have_valid_v31 && load_preserved_entries(cpath, 1, entries, &count, LSFG_MAX_CACHE_ENTRIES))
    {
        out_flags |= LSFG_CACHE_FLAG_V31 | k_v31_backend;
    }
    else if (need_v31)
    {
        for (uint32_t i = 0; i < LSFG_V31_SHADER_COUNT; ++i)
        {
            const int tr = translate_v31_vkd3d(&p, k_v31_ids[i], &entries[count], err_buf, sizeof(err_buf));
            if (tr < 0)
            {
                snprintf(msg, msg_size, "LSFG 3.1 %s", err_buf);
                free_entries(entries, count);
                free(dll);
                return tr;
            }
            ++count;
        }
        out_flags |= LSFG_CACHE_FLAG_V31 | k_v31_backend;
    }

    /* 2. LSFG 4.0 set: preserve existing valid entries if present, else translate via dxbc_spirv (FP16). */
    if (have_valid_v40 && (existing.flags & LSFG_CACHE_FLAG_V40) &&
        load_preserved_entries(cpath, 0, entries, &count, LSFG_MAX_CACHE_ENTRIES))
    {
        out_flags |= LSFG_CACHE_FLAG_V40 | k_v40_backend;
    }
    else if (have_valid_v40 && (existing.flags & LSFG_CACHE_FLAG_V40_FAILED))
    {
        out_flags |= LSFG_CACHE_FLAG_V40_FAILED | k_v40_backend;
    }
    else if (need_v40)
    {
        const size_t base = count;
        int v40_ok = 1;
        for (uint32_t i = 0; i < LSFG_V40_CHAIN_SHADER_COUNT; ++i)
        {
            const int tr = translate_v40_custom(&p, k_v40_chain_ids[i], 1, &entries[count], v40_err, sizeof(v40_err));
            if (tr < 0)
            {
                v40_ok = 0;
                break;
            }
            ++count;
        }
        if (v40_ok)
        {
            /* Opportunistically cache optional UI-detection shaders (427..431) so all 32 IDs are stored when valid. */
            char opt_err[96] = {0};
            for (uint32_t i = 0; i < 5u && count < LSFG_MAX_CACHE_ENTRIES; ++i)
            {
                if (translate_v40_custom(&p, k_v40_extra_ids[i], 1, &entries[count], opt_err, sizeof(opt_err)) == 0)
                    ++count;
            }
            out_flags |= LSFG_CACHE_FLAG_V40 | k_v40_backend;
        }
        else
        {
            free_entries(entries + base, count - base);
            count = base;
            out_flags |= LSFG_CACHE_FLAG_V40_FAILED | k_v40_backend;
            if (!(out_flags & LSFG_CACHE_FLAG_V31))
            {
                snprintf(msg, msg_size, "LSFG 4.0 %s", v40_err);
                free_entries(entries, count);
                free(dll);
                return -3;
            }
        }
    }

    /* Host bridge creates parent directory via evo_mkdir (sceKernelMkdir).
     * Only attempt POSIX mkdir as a fallback if using the default path and missing. */
    struct stat dst;
    if (!cache_path || !cache_path[0])
    {
        if (stat(LSFG_EVO_FOLDER, &dst) != 0)
        {
            (void)mkdir(LSFG_EVO_ROOT, 0777);
            (void)mkdir(LSFG_EVO_FOLDER, 0777);
        }
    }

    char tmp[320];
    snprintf(tmp, sizeof(tmp), "%s.new", cpath);
    const int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    struct lsfg_cache_header h = {LSFG_CACHE_MAGIC, LSFG_CACHE_VERSION, n, fnv, (uint32_t)count, out_flags};
    int ok = fd >= 0 && write_all(fd, &h, sizeof(h));
    size_t total = 0;
    for (size_t i = 0; ok && i < count; ++i)
    {
        const uint32_t e[2] = {entries[i].id, (uint32_t)entries[i].size};
        ok = write_all(fd, e, sizeof(e)) && write_all(fd, entries[i].spv, entries[i].size);
        total += entries[i].size;
    }
    if (fd >= 0)
        close(fd);
    free_entries(entries, count);

    int rc;
    if (ok && rename(tmp, cpath) == 0)
    {
        if (v40_err[0])
            snprintf(msg, msg_size,
                     "v2 cache written to %s (%zu shaders, %zu bytes; v3.1 ok, v4.0 skipped: %.110s)",
                     cpath, count, total, v40_err);
        else
            snprintf(msg, msg_size,
                     "v2 cache written to %s (%zu shaders, %zu bytes; v3.1=%d v4.0=%d fp16=%d)",
                     cpath, count, total,
                     (out_flags & LSFG_CACHE_FLAG_V31) ? 1 : 0,
                     (out_flags & LSFG_CACHE_FLAG_V40) ? 1 : 0,
                     (out_flags & LSFG_CACHE_FLAG_V40_FP16) ? 1 : 0);
        rc = 2;
    }
    else
    {
        snprintf(msg, msg_size, "could not write %s (errno %d)", cpath, errno);
        (void)unlink(tmp);
        rc = -4;
    }
    free(dll);
    return rc;
}

int lsfg_cache_prepare_at(const char *dll_path, const char *cache_path, char *msg, size_t msg_size)
{
    return lsfg_cache_prepare_ex(dll_path, cache_path, LSFG_CACHE_FLAG_V31 | LSFG_CACHE_FLAG_V40, msg, msg_size);
}

int lsfg_cache_prepare(const char *dll_path, char *msg, size_t msg_size)
{
    return lsfg_cache_prepare_at(dll_path, LSFG_CACHE_PATH, msg, msg_size);
}
