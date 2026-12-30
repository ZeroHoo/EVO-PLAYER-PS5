/* lsfg_cache.c - Lossless Scaling 3.3.0.0's Lossless.dll carries LSFG's compute shaders only as DXBC (3.2.2 also had
 * them as SPIR-V, resource id + 49, which the chain reads). The loader translates the DXBC (dxbc2spv, vkd3d-shader) once
 * per DLL and writes the SPIR-V to LSFG_CACHE_PATH; the module (lossless_dll.cpp) reads it when the DLL has no SPIR-V.
 * Nothing of the DLL ships with ViceFX: the player's own file is translated on their console. */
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
#include "lsfg_cache.h"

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
    if (find_in(LSFG_EVO_FOLDER, out, out_size) ||
        find_in("/download0/evoplayer/lsfg", out, out_size) ||
        find_in(LSFG_USB_FOLDER, out, out_size) ||
        find_in("/mnt/usb1", out, out_size) ||
        find_in(LSFG_VFX_FOLDER, out, out_size) ||
        find_in(LSFG_OLD_FOLDER, out, out_size))
        return 1;
    snprintf(out, out_size, "%s/Lossless.dll", LSFG_EVO_FOLDER);
    return 0;
}

static void *read_file(const char *path, size_t *size)
{
    const int fd = open(path, O_RDONLY);
    if (fd < 0)
        return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0 || st.st_size > (64 << 20))
    {
        close(fd);
        return NULL;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)st.st_size);
    size_t got = 0;
    while (buf && got < (size_t)st.st_size)
    {
        const ssize_t n = read(fd, buf + got, (size_t)st.st_size - got);
        if (n <= 0)
            break;
        got += (size_t)n;
    }
    close(fd);
    if (!buf || got != (size_t)st.st_size)
    {
        free(buf);
        return NULL;
    }
    *size = got;
    return buf;
}

/* ---- the PE resources (RCDATA by id), as lossless_dll.cpp reads them ---- */
struct pe
{
    const uint8_t *d;
    size_t n;
    uint32_t nsec;
    size_t sec; /* the section table */
    size_t rsrc; /* the resource directory's file offset */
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
/* the data of resource `id` of any type (the first language), 0 when there is none */
static int pe_resource(const struct pe *p, uint32_t id, const uint8_t **data, size_t *size)
{
    uint16_t tn, ti;
    if (!rd16(p, p->rsrc + 12, &tn) || !rd16(p, p->rsrc + 14, &ti))
        return 0;
    for (uint32_t t = 0; t < (uint32_t)tn + ti && t < 4096; ++t)
    {
        uint32_t tname, tofs;
        if (!rd32(p, p->rsrc + 16 + t * 8, &tname) || !rd32(p, p->rsrc + 20 + t * 8, &tofs) || !(tofs & 0x80000000u))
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

static int cache_matches(const char *cache_path, uint64_t size, uint64_t fnv)
{
    const int fd = open(cache_path, O_RDONLY);
    if (fd < 0)
        return 0;
    struct lsfg_cache_header h;
    const int ok = read(fd, &h, sizeof(h)) == (ssize_t)sizeof(h) && h.magic == LSFG_CACHE_MAGIC &&
                   h.version == LSFG_CACHE_VERSION && h.dll_size == size && h.dll_fnv == fnv && h.count == 25;
    close(fd);
    return ok;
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

int lsfg_cache_prepare_at(const char *dll_path, const char *cache_path, char *msg, size_t msg_size)
{
    static const uint32_t IDS[25] = {255, 256, 280, 281, 282, 283, 284, 285, 286, 287, 288, 289, 290,
                                     291, 292, 293, 294, 295, 296, 297, 298, 299, 300, 301, 302};
    const char *cpath = (cache_path && cache_path[0]) ? cache_path : LSFG_CACHE_PATH;
    size_t n = 0;
    uint8_t *dll = (uint8_t *)read_file(dll_path, &n);
    if (!dll)
    {
        snprintf(msg, msg_size, "no Lossless.dll at %s", dll_path);
        return -1;
    }
    const uint64_t fnv = lsfg_fnv1a64(dll, n);
    struct pe p;
    const uint8_t *r;
    size_t rs;
    int rc = 0;
    if (!pe_open(&p, dll, n))
        snprintf(msg, msg_size, "%s is not a Windows DLL", dll_path), rc = -1;
    else if (pe_resource(&p, 255 + 49, &r, &rs) && rs >= 4 && !memcmp(r, "\x03\x02\x23\x07", 4))
        snprintf(msg, msg_size, "Lossless.dll (%zu bytes) has its own SPIR-V (Lossless Scaling 3.2.x): no cache needed", n);
    else if (cache_matches(cpath, n, fnv))
        snprintf(msg, msg_size, "Lossless.dll (%zu bytes, id %016llx): its SPIR-V is in %s", n,
                 (unsigned long long)fnv, cpath), rc = 1;
    else
    {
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
        struct lsfg_cache_header h = {LSFG_CACHE_MAGIC, LSFG_CACHE_VERSION, n, fnv, 25, 0};
        int ok = fd >= 0 && write_all(fd, &h, sizeof(h));
        size_t total = 0;
        for (int i = 0; ok && i < 25; ++i)
        {
            if (!pe_resource(&p, IDS[i], &r, &rs) || rs < 4 || memcmp(r, "DXBC", 4))
            {
                snprintf(msg, msg_size, "Lossless.dll (%zu bytes) has neither SPIR-V nor DXBC shader %u: not a "
                         "Lossless Scaling 3.x DLL?", n, IDS[i]);
                ok = 0, rc = -2;
                break;
            }
            void *spv = NULL;
            size_t sn = 0;
            char *m = NULL;
            const int t = dxbc2spv(r, rs, &spv, &sn, &m);
            if (t < 0 || (sn & 3))
            {
                snprintf(msg, msg_size, "shader %u did not translate (vkd3d %d): %.160s", IDS[i], t, m ? m : "");
                ok = 0, rc = -3;
            }
            else
            {
                const uint32_t e[2] = {IDS[i], (uint32_t)sn};
                ok = write_all(fd, e, sizeof(e)) && write_all(fd, spv, sn);
                total += sn;
            }
            if (spv)
                dxbc2spv_free(spv);
            if (m)
                dxbc2spv_free_messages(m);
        }
        if (fd >= 0)
            close(fd);
        if (ok && rename(tmp, cpath) == 0)
            snprintf(msg, msg_size, "Lossless.dll (%zu bytes, id %016llx) has no SPIR-V (Lossless Scaling 3.3?): its 25 "
                     "shaders translated from DXBC, %zu bytes of SPIR-V written to %s", n,
                     (unsigned long long)fnv, total, cpath), rc = 2;
        else
        {
            if (rc == 0)
                snprintf(msg, msg_size, "could not write %s (errno %d)", cpath, errno), rc = -4;
            (void)unlink(tmp);
        }
    }
    free(dll);
    return rc;
}

int lsfg_cache_prepare(const char *dll_path, char *msg, size_t msg_size)
{
    return lsfg_cache_prepare_at(dll_path, LSFG_CACHE_PATH, msg, msg_size);
}
