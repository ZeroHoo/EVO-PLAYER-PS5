/*
 * evo_parallel_io.c - low-latency streaming + parallel read-ahead for network files.
 *
 * Key properties:
 *  - Streaming delivery: workers read in 64 KiB steps and wake pio_read() immediately
 *    instead of blocking FFmpeg until an entire multi-MB chunk finishes.
 *  - Startup ramp-up: only 1 sequential worker fetches the head during open/probe
 *    while remaining workers sit idle ready to service MKV Cues / MP4 moov tail
 *    seeks in < 1 ms without bandwidth contention.
 *  - Pinned tail slot: the final chunk (last_chunk) lives in its own dedicated slot
 *    outside the sliding ring so MKV Cues / MP4 moov stay resident in RAM for every
 *    subsequent seek (0 ms index lookup).
 *  - Urgent preemption: mid-playback seeks cancel a single stale/furthest worker via
 *    AVIOInterruptCB so the seek target starts downloading within ~100 ms.
 *  - Contiguous 16 MiB runs + probe reuse: each worker streams contiguous runs on a
 *    single unbroken TCP connection (avoiding per-chunk reconnects and TCP slow-start)
 *    and reuses WebDAV HEAD probe metadata or hands the probe socket directly to
 *    worker 0.
 */
#include "evo_parallel_io.h"
#include "evo_webdav_io.h"
#include "evo_boot_log.h"
#include "evo_thread.h"

#include <libavformat/avio.h>
#include <libavutil/error.h>
#include <libavutil/mem.h>

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

/* The cache lives in direct memory, allocated from the system rather than the
 * app's 128 MB pool, because flexible (malloc) memory is the scarce one here. */
int32_t sceKernelAllocateDirectMemory(int64_t start, int64_t end, size_t len, size_t align,
                                      int type, int64_t *offset);
int32_t sceKernelMapDirectMemory(void **addr, size_t len, int prot, int flags, int64_t offset,
                                 size_t align);
int32_t sceKernelReleaseDirectMemory(int64_t start, size_t len);
int32_t sceKernelMunmap(void *addr, size_t len);

#define PIO_CHUNK         (2 * 1024 * 1024)       /* 2 MiB chunks (aligned to 2 MiB direct mem) */
#define PIO_WINDOW        64                      /* 64 x 2 MiB = 128 MiB sliding read-ahead */
#define PIO_TAIL_SLOT     PIO_WINDOW              /* dedicated 2 MiB pinned slot for last_chunk */
#define PIO_TOTAL_SLOTS   (PIO_WINDOW + 1)        /* 130 MiB total direct memory */
#define PIO_MAX_WORKERS   4                       /* WAN / CDN: 4 x 16 MiB streams */
#define PIO_LOCAL_WORKERS 3                       /* LAN / Alist proxy: gentler concurrency */
#define PIO_RUN_CHUNKS    8                       /* 8 x 2 MiB = 16 MiB unbroken TCP run */
#define PIO_READ_STEP     (64 * 1024)             /* 64 KiB streaming publish granularity */
#define PIO_RAMP_BYTES    (2LL * 1024 * 1024)     /* ramp full read-ahead after 2 MiB read */
#define PIO_MIN_SIZE      (32LL * 1024 * 1024)    /* smaller files: single connection is fine */
#define PIO_AVIO_BUF_SIZE (256 * 1024)            /* 256 KiB FFmpeg AVIO buffer */

typedef struct {
    int64_t  index;               /* which chunk this slot holds, -1 none */
    int      state;               /* 0 free, 1 fetching (streaming up to len), 2 ready, 3 failed */
    int      len;                 /* valid bytes currently in data[0..len-1] */
    int      want;                /* total expected bytes for this chunk */
    uint32_t gen;                 /* generation bumped on each claim */
    uint8_t *data;
} pio_slot;

typedef struct pio_worker {
    struct evo_pio *p;
    int             id;
    pthread_t       tid;
    volatile int    cancel;       /* preempt current fetch for an urgent seek/read */
    int64_t         active_idx;   /* chunk owned by this worker, or -1 if idle (under mu) */
} pio_worker;

struct evo_pio {
    char         url[2048];
    char         headers[2048];
    char         ua[256];
    int64_t      size;
    int64_t      nchunks;
    int64_t      last_chunk;      /* pinned in PIO_TAIL_SLOT */
    int64_t      pos;             /* reader's byte position */
    int64_t      base;            /* first chunk of the sliding window */
    int64_t      urgent_idx;      /* chunk reader is blocked on, or -1 */
    int64_t      waiting_idx;     /* chunk pio_read() is waiting on, or -1 */
    uint64_t     total_read;      /* cumulative bytes delivered to FFmpeg */
    int          ramped;          /* 0 during open/probe, 1 once playback is rolling */
    pio_slot     slot[PIO_TOTAL_SLOTS];
    pio_worker   workers[PIO_MAX_WORKERS];
    int          nworkers;
    int          mu_inited;
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    volatile int stop;
    volatile int aborted;
    AVIOContext *initial_pb;      /* probe connection handed directly to worker 0 */
    AVIOContext *avio;
    uint64_t     bytes, t0_us;    /* throughput, for the log */
    uint8_t     *mem;             /* PIO_TOTAL_SLOTS chunks in direct memory */
    int64_t      mem_off;
    int          logged;
    int          logged_wait;     /* this outage is in evo.log; log its end too */
};

/* Dashboard counters (evo_pio_get_stats). Plain globals rather than a pointer
 * into the reader, so a stats request can never touch a closed one. */
static volatile int       g_st_active, g_st_conns, g_st_ready;
static volatile long long g_st_bytes, g_st_fail, g_st_stall_start_us;

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static int pio_url_is_local(const char *url)
{
    if (!url)
        return 0;
    const char *p = strstr(url, "://");
    if (!p)
        return 0;
    p += 3;
    const char *end = p;
    while (*end && *end != '/' && *end != '?' && *end != '#')
        end++;
    /* Skip optional user:pass@ inside authority. */
    const char *at = NULL;
    for (const char *q = p; q < end; ++q) {
        if (*q == '@')
            at = q;
    }
    if (at)
        p = at + 1;
    const char *host_end = p;
    while (host_end < end && *host_end != ':')
        host_end++;
    const size_t hlen = (size_t)(host_end - p);
    if (hlen == 0 || hlen >= 256)
        return 0;
    char host[256];
    memcpy(host, p, hlen);
    host[hlen] = '\0';
    if (strcasecmp(host, "localhost") == 0)
        return 1;
    if (hlen > 6 && strcasecmp(host + hlen - 6, ".local") == 0)
        return 1;
    if (strncmp(host, "127.", 4) == 0 ||
        strncmp(host, "10.", 3) == 0 ||
        strncmp(host, "192.168.", 8) == 0)
        return 1;
    if (strncmp(host, "172.", 4) == 0) {
        char *ep = NULL;
        long second = strtol(host + 4, &ep, 10);
        if (ep && *ep == '.' && second >= 16 && second <= 31)
            return 1;
    }
    return 0;
}

static inline pio_slot *slot_for_chunk(evo_pio *p, int64_t idx)
{
    if (idx == p->last_chunk)
        return &p->slot[PIO_TAIL_SLOT];
    return &p->slot[idx % PIO_WINDOW];
}

static void update_ready_stat_locked(const evo_pio *p)
{
    int ready = 0;
    for (int i = 0; i < PIO_WINDOW; i++)
        ready += (p->slot[i].state == 2);
    g_st_ready = ready;
}

/* FFmpeg's network calls poll this every ~100 ms. Checking w->cancel as well
 * lets a mid-playback seek preempt a stale worker in ~100 ms instead of waiting
 * 8+ s for an old chunk to finish downloading. */
static int pio_worker_interrupted(void *opaque)
{
    const pio_worker *w = opaque;
    return w->p->stop || w->p->aborted || w->cancel;
}

static int open_http(evo_pio *p, pio_worker *w, AVIOContext **pb, int64_t offset)
{
    const AVIOInterruptCB cb = { pio_worker_interrupted, w };
    AVDictionary *o = NULL;
    if (p->headers[0])
        av_dict_set(&o, "headers", p->headers, 0);
    if (p->ua[0])
        av_dict_set(&o, "user_agent", p->ua, 0);
    av_dict_set(&o, "rw_timeout", "8000000", 0);
    av_dict_set(&o, "timeout", "8000000", 0);
    av_dict_set(&o, "reconnect", "1", 0);
    av_dict_set(&o, "reconnect_on_network_error", "1", 0);
    av_dict_set(&o, "reconnect_delay_max", "2", 0);
    if (offset > 0) {
        char off[32];
        snprintf(off, sizeof off, "%lld", (long long)offset);
        av_dict_set(&o, "offset", off, 0);
    }
    int r = avio_open2(pb, p->url, AVIO_FLAG_READ, &cb, &o);
    av_dict_free(&o);
    return r;
}

static int can_claim_locked(evo_pio *p, int64_t k)
{
    if (k < 0 || k >= p->nchunks)
        return 0;
    const pio_slot *s = slot_for_chunk(p, k);
    if (s->index == k && s->state != 0)
        return 0;                         /* fetching, ready, or failed */
    if (s->index != k && s->state == 1)
        return 0;                         /* a stale fetch still owns this slot */
    return 1;
}

static int run_has_active_worker_locked(const evo_pio *p, int64_t run_id, int ignore_id)
{
    for (int i = 0; i < p->nworkers; i++) {
        if (i == ignore_id)
            continue;
        const int64_t a = p->workers[i].active_idx;
        if (a >= 0 && a != p->last_chunk && (a / PIO_RUN_CHUNKS) == run_id)
            return 1;
    }
    return 0;
}

static pio_slot *assign_chunk_locked(evo_pio *p, pio_worker *w, int64_t k,
                                     int64_t *out_idx, uint32_t *out_gen, int *out_want)
{
    pio_slot *s = slot_for_chunk(p, k);
    const int64_t off = k * PIO_CHUNK;
    const int want = (int)((p->size - off) < PIO_CHUNK ? (p->size - off) : PIO_CHUNK);
    s->index = k;
    s->state = 1;
    s->len = 0;
    s->want = want;
    s->gen++;
    w->active_idx = k;
    w->cancel = 0;
    *out_idx = k;
    *out_gen = s->gen;
    *out_want = want;
    return s;
}

static pio_slot *claim_locked(evo_pio *p, pio_worker *w, int64_t pref_idx,
                              int64_t *out_idx, uint32_t *out_gen, int *out_want)
{
    /* 1. Highest priority: the exact chunk pio_read() is blocked on right now. */
    if (p->urgent_idx >= 0) {
        const int64_t u = p->urgent_idx;
        const pio_slot *us = slot_for_chunk(p, u);
        if (us->index == u && (us->state == 1 || us->state == 2)) {
            p->urgent_idx = -1;
        } else if (can_claim_locked(p, u)) {
            p->urgent_idx = -1;
            return assign_chunk_locked(p, w, u, out_idx, out_gen, out_want);
        }
    }

    const int64_t win_end = (p->base + PIO_WINDOW < p->nchunks)
                                ? (p->base + PIO_WINDOW) : p->nchunks;

    /* 2. Startup / probe phase: allow at most 1 sequential worker on [base, base + 2)
     *    so the remaining workers sit idle ready to fetch MKV Cues / MP4 moov on
     *    demand with zero queueing delay and zero bandwidth contention. */
    if (!p->ramped) {
        int seq_busy = 0;
        for (int i = 0; i < p->nworkers; i++) {
            const int64_t a = p->workers[i].active_idx;
            if (a >= 0 && a != p->last_chunk)
                seq_busy++;
        }
        if (seq_busy > 0)
            return NULL;
        const int64_t ramp_end = (p->base + 2 < p->nchunks) ? (p->base + 2) : p->nchunks;
        if (pref_idx >= p->base && pref_idx < ramp_end && can_claim_locked(p, pref_idx))
            return assign_chunk_locked(p, w, pref_idx, out_idx, out_gen, out_want);
        for (int64_t k = p->base; k < ramp_end; k++) {
            if (can_claim_locked(p, k))
                return assign_chunk_locked(p, w, k, out_idx, out_gen, out_want);
        }
        return NULL;
    }

    /* 3. Steady playback: continue this worker's live HTTP stream contiguously. */
    if (pref_idx >= p->base && pref_idx < win_end && can_claim_locked(p, pref_idx))
        return assign_chunk_locked(p, w, pref_idx, out_idx, out_gen, out_want);

    /* 4. Otherwise pick the nearest free chunk in a 16 MiB run with no other active worker,
     *    so parallel workers do not collide and tear down each other's TCP streams. */
    for (int64_t k = p->base; k < win_end; k++) {
        if (k == p->last_chunk) {
            if (can_claim_locked(p, k))
                return assign_chunk_locked(p, w, k, out_idx, out_gen, out_want);
            continue;
        }
        if (run_has_active_worker_locked(p, k / PIO_RUN_CHUNKS, w->id)) {
            k = ((k / PIO_RUN_CHUNKS) + 1) * PIO_RUN_CHUNKS - 1;
            continue;
        }
        if (can_claim_locked(p, k))
            return assign_chunk_locked(p, w, k, out_idx, out_gen, out_want);
    }

    return NULL;
}

/* Cancel at most one busy worker so p->urgent_idx can start immediately. */
static void preempt_for_urgent_locked(evo_pio *p, int64_t idx, const pio_slot *s)
{
    /* If another chunk currently owns our target slot, that exact worker must vacate it. */
    if (s->state == 1 && s->index != idx) {
        for (int i = 0; i < p->nworkers; i++) {
            if (p->workers[i].active_idx == s->index) {
                p->workers[i].cancel = 1;
                return;
            }
        }
        return;
    }

    /* If any worker is already idle or cancelling, do not cancel an extra worker. */
    for (int i = 0; i < p->nworkers; i++) {
        if (p->workers[i].active_idx < 0 || p->workers[i].cancel)
            return;
    }

    /* All workers are busy: preempt a stale worker outside the window first,
     * otherwise the worker fetching furthest ahead of p->base. */
    pio_worker *victim = NULL;
    int64_t worst_score = -1;
    for (int i = 0; i < p->nworkers; i++) {
        const int64_t a = p->workers[i].active_idx;
        if (a == idx)
            return;
        int64_t score;
        if (a != p->last_chunk && (a < p->base || a >= p->base + PIO_WINDOW)) {
            score = 1000000000LL + a;
        } else if (a == p->base) {
            score = 0; /* protect reader's immediate base unless no other choice */
        } else {
            score = (a >= p->base) ? (a - p->base + 1) : 500000000LL;
        }
        if (score > worst_score) {
            worst_score = score;
            victim = &p->workers[i];
        }
    }
    if (victim)
        victim->cancel = 1;
}

static void *worker(void *arg)
{
    pio_worker *w = arg;
    evo_pio *p = w->p;
    AVIOContext *pb = NULL;
    int64_t at = -1;                          /* where pb's next read lands */
    int64_t pref_idx = -1;                    /* contiguous next chunk on live pb */

    if (w->id == 0) {
        pthread_mutex_lock(&p->mu);
        if (p->initial_pb) {
            pb = p->initial_pb;
            p->initial_pb = NULL;
            at = 0;
            pref_idx = 0;
        }
        pthread_mutex_unlock(&p->mu);
    }

    while (!p->stop) {
        pthread_mutex_lock(&p->mu);
        int64_t idx = -1;
        uint32_t my_gen = 0;
        int want = 0;
        pio_slot *s = NULL;
        while (!p->stop && !(s = claim_locked(p, w, pref_idx, &idx, &my_gen, &want)))
            pthread_cond_wait(&p->cv, &p->mu);
        pthread_mutex_unlock(&p->mu);
        if (p->stop)
            break;

        const int64_t off = idx * PIO_CHUNK;
        int got = 0;
        int cancelled = 0;

        for (int attempt = 0; attempt < 3 && got < want && !p->stop && !w->cancel; attempt++) {
            if (!pb || at != off + got) {     /* a new range: (re)connect there */
                if (pb)
                    avio_closep(&pb);
                if (open_http(p, w, &pb, off + got) < 0) {
                    pb = NULL;
                    at = -1;
                    if (!p->stop && !w->cancel)
                        usleep(200000);
                    continue;
                }
                at = off + got;
            }
            while (got < want && !p->stop && !w->cancel) {
                int step = want - got;
                if (step > PIO_READ_STEP)
                    step = PIO_READ_STEP;
                /* Safe: bytes >= got are exclusively owned by this worker while state == 1;
                 * pio_read() only reads [0, s->len) under p->mu after we publish len. */
                const int n = avio_read(pb, s->data + got, step);
                if (n <= 0)
                    break;
                got += n;
                at += n;
                pthread_mutex_lock(&p->mu);
                if (s->index == idx && s->state == 1 && s->gen == my_gen) {
                    s->len = got;
                    p->bytes += (uint64_t)n;
                    g_st_bytes = (long long)p->bytes;
                    if (p->waiting_idx == idx)
                        pthread_cond_broadcast(&p->cv);
                }
                pthread_mutex_unlock(&p->mu);
            }
            if (w->cancel) {
                cancelled = 1;
                break;
            }
            if (got < want) {
                avio_closep(&pb);
                at = -1;
                if (!p->stop && !w->cancel)
                    usleep(200000);           /* don't hammer a host that just dropped us */
            }
        }

        if (cancelled || w->cancel) {
            if (pb)
                avio_closep(&pb);
            at = -1;
            pref_idx = -1;
        }

        pthread_mutex_lock(&p->mu);
        if (s->index == idx && s->state == 1 && s->gen == my_gen) {
            if (got == want) {
                s->len = got;
                s->state = 2;
                pref_idx = (pb && idx + 1 < p->nchunks) ? (idx + 1) : -1;
                update_ready_stat_locked(p);
            } else if (cancelled || w->cancel || p->stop) {
                s->state = 0;
                s->index = -1;
                s->len = 0;
                pref_idx = -1;
            } else {
                s->state = 3;
                g_st_fail++;
                pref_idx = -1;
            }
        }
        w->active_idx = -1;
        w->cancel = 0;
        pthread_cond_broadcast(&p->cv);
        pthread_mutex_unlock(&p->mu);
    }

    if (pb)
        avio_closep(&pb);
    return NULL;
}

static int pio_read(void *opaque, uint8_t *dst, int len)
{
    evo_pio *p = opaque;
    if (p->pos >= p->size)
        return AVERROR_EOF;
    if (len <= 0)
        return 0;

    const int64_t idx = p->pos / PIO_CHUNK;
    const int     in  = (int)(p->pos - idx * PIO_CHUNK);

    pthread_mutex_lock(&p->mu);
    /* Reading the pinned tail chunk (MKV Cues / MP4 moov) must not shift p->base
     * away from chunk 0 during open. */
    if (idx != p->last_chunk && (idx < p->base || idx >= p->base + PIO_WINDOW / 2)) {
        p->base = idx;
        pthread_cond_broadcast(&p->cv);
    }

    pio_slot *s = slot_for_chunk(p, idx);
    const uint64_t t_wait = now_us();
    const uint64_t give_up = t_wait + 30000000u;   /* 30 s without the bytes: an error */
    int saw_fail = 0;

    int have_bytes = (s->index == idx) &&
                     (s->state == 2 || (s->state == 1 && s->len > in));
    if (!have_bytes && !g_st_stall_start_us)
        g_st_stall_start_us = (long long)t_wait;

    p->waiting_idx = idx;

    while (!p->stop && !p->aborted && !have_bytes) {
        /* A worker gave up on it: hand it back and retry. */
        if (s->index == idx && s->state == 3) {
            s->state = 0;
            s->index = -1;
            s->len = 0;
            saw_fail = 1;
        }
        /* If nobody is actively fetching `idx`, raise urgent demand and preempt if needed. */
        if (!(s->index == idx && s->state == 1)) {
            p->urgent_idx = idx;
            preempt_for_urgent_locked(p, idx, s);
            pthread_cond_broadcast(&p->cv);
        }
        const uint64_t waited = now_us() - t_wait;
        if (!p->logged_wait && ((saw_fail && waited > 2000000u) || waited > 8000000u)) {
            p->logged_wait = 1;
            evo_boot_log("pio: reader waiting %.1f s on chunk %lld (%s)", waited / 1e6,
                         (long long)idx, saw_fail ? "connection failed" : "slow");
        }
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 50000000;                    /* 50 ms fallback (worker wakes immediately) */
        if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
        pthread_cond_timedwait(&p->cv, &p->mu, &ts);

        have_bytes = (s->index == idx) &&
                     (s->state == 2 || (s->state == 1 && s->len > in));
        if (now_us() > give_up)
            break;
    }
    p->waiting_idx = -1;

    if (p->aborted || p->stop) {
        g_st_stall_start_us = 0;
        pthread_mutex_unlock(&p->mu);
        return AVERROR_EXIT;
    }
    if (!have_bytes) {
        pthread_mutex_unlock(&p->mu);
        evo_boot_log("pio: chunk %lld not fetched in 30 s - read error", (long long)idx);
        return AVERROR(EIO);
    }

    g_st_stall_start_us = 0;
    if (p->logged_wait) {
        p->logged_wait = 0;
        evo_boot_log("pio: reader has data again - outage over");
    }

    int n = s->len - in;
    if (n > len)
        n = len;
    memcpy(dst, s->data + in, (size_t)n);
    p->pos += n;
    p->total_read += (uint64_t)n;
    if (!p->ramped && p->total_read >= PIO_RAMP_BYTES) {
        p->ramped = 1;
        pthread_cond_broadcast(&p->cv);
    }

    /* Finished a completed ring chunk: free its slot for read-ahead further down.
     * Never evict PIO_TAIL_SLOT, and keep chunk 0 pinned while ramping up open. */
    if (p->pos / PIO_CHUNK != idx) {
        if (idx != p->last_chunk) {
            if (s->state == 2 && (p->ramped || idx != 0)) {
                s->state = 0;
                s->index = -1;
                s->len = 0;
            }
            if (p->pos < p->size && (p->pos / PIO_CHUNK) != p->last_chunk)
                p->base = p->pos / PIO_CHUNK;
            pthread_cond_broadcast(&p->cv);
            update_ready_stat_locked(p);
        }
    }
    const uint64_t total_bytes = p->bytes;
    pthread_mutex_unlock(&p->mu);

    if (!p->logged && total_bytes > 128u * 1024 * 1024) {
        p->logged = 1;
        const double s_ = (now_us() - p->t0_us) / 1e6;
        evo_boot_log("pio: first 128 MB at %.0f Mbit/s over %d connections",
                     (double)total_bytes * 8 / 1e6 / s_, p->nworkers);
    }
    return n;
}

static int64_t pio_seek(void *opaque, int64_t offset, int whence)
{
    evo_pio *p = opaque;
    if (whence == AVSEEK_SIZE)
        return p->size;
    whence &= ~AVSEEK_FORCE;
    int64_t to = whence == SEEK_SET ? offset : whence == SEEK_CUR ? p->pos + offset
               : whence == SEEK_END ? p->size + offset : -1;
    if (to < 0 || to > p->size)
        return AVERROR(EINVAL);
    p->pos = to;
    return to;
}

evo_pio *evo_pio_open(const char *url, const char *headers, const char *user_agent)
{
    if (!url || (strncmp(url, "http://", 7) && strncmp(url, "https://", 8)))
        return NULL;
    evo_pio *p = calloc(1, sizeof *p);
    if (!p)
        return NULL;
    snprintf(p->url, sizeof p->url, "%s", url);
    if (headers)
        snprintf(p->headers, sizeof p->headers, "%s", headers);
    if (user_agent)
        snprintf(p->ua, sizeof p->ua, "%s", user_agent);
    p->urgent_idx = -1;
    p->waiting_idx = -1;
    p->mem_off = -1;
    for (int i = 0; i < PIO_MAX_WORKERS; i++) {
        p->workers[i].p = p;
        p->workers[i].id = i;
        p->workers[i].active_idx = -1;
    }

    int64_t hint_size = -1;
    int hint_seekable = -1;
    int is_local = pio_url_is_local(url);
    int reused_hint = 0;

    /* Reuse WebDAV HEAD probe metadata when available to avoid a duplicate HTTP GET. */
    if (evo_webdav_take_probe_hint(url, &hint_size, &hint_seekable, &is_local)) {
        if (hint_seekable == 0) {
            evo_boot_log("pio: not used (size %lld, ranges no [hint])", (long long)hint_size);
            free(p);
            return NULL;
        }
        if (hint_size > 0 && hint_seekable == 1) {
            p->size = hint_size;
            reused_hint = 1;
        }
    }

    if (!reused_hint) {
        /* Probe once via worker 0's interrupt callback and KEEP the live connection
         * for worker 0 instead of closing and reconnecting from scratch. */
        AVIOContext *pb = NULL;
        if (open_http(p, &p->workers[0], &pb, 0) < 0) {
            free(p);
            return NULL;
        }
        p->size = avio_size(pb);
        const int seekable = (pb->seekable & AVIO_SEEKABLE_NORMAL) != 0;
        if (p->size < PIO_MIN_SIZE || !seekable) {
            evo_boot_log("pio: not used (size %lld, ranges %s)",
                         (long long)p->size, seekable ? "yes" : "no");
            avio_closep(&pb);
            free(p);
            return NULL;
        }
        p->initial_pb = pb;
    } else if (p->size < PIO_MIN_SIZE) {
        evo_boot_log("pio: not used (size %lld, ranges yes [hint])", (long long)p->size);
        free(p);
        return NULL;
    }

    p->nchunks = (p->size + PIO_CHUNK - 1) / PIO_CHUNK;
    p->last_chunk = p->nchunks - 1;

    const size_t bytes = (size_t)PIO_TOTAL_SLOTS * PIO_CHUNK;
    void *va = NULL;
    if (sceKernelAllocateDirectMemory(0, (int64_t)16 << 30, bytes, 0x200000, 12, &p->mem_off) != 0 ||
        sceKernelMapDirectMemory(&va, bytes, 0x33, 0, p->mem_off, 0x200000) != 0) {
        evo_boot_log("pio: no direct memory for the cache");
        evo_pio_close(p);
        return NULL;
    }
    p->mem = va;
    for (int i = 0; i < PIO_TOTAL_SLOTS; i++) {
        p->slot[i].index = -1;
        p->slot[i].data = p->mem + (size_t)i * PIO_CHUNK;
    }
    pthread_mutex_init(&p->mu, NULL);
    pthread_cond_init(&p->cv, NULL);
    p->mu_inited = 1;
    p->t0_us = now_us();

    const int want_workers = is_local ? PIO_LOCAL_WORKERS : PIO_MAX_WORKERS;
    /* evo_thread_create, not pthread_create: these workers run FFmpeg's HTTP
     * reader, and the console's default thread stack is too small for it.
     * Hold p->mu while spawning so workers see the final p->nworkers value. */
    pthread_mutex_lock(&p->mu);
    for (int i = 0; i < want_workers; i++) {
        if (evo_thread_create(&p->workers[p->nworkers].tid, worker, &p->workers[p->nworkers]) == 0)
            p->nworkers++;
    }
    pthread_mutex_unlock(&p->mu);
    if (p->nworkers == 0) {
        evo_pio_close(p);
        return NULL;
    }

    uint8_t *iobuf = av_malloc(PIO_AVIO_BUF_SIZE);
    p->avio = iobuf ? avio_alloc_context(iobuf, PIO_AVIO_BUF_SIZE, 0, p, pio_read, NULL, pio_seek) : NULL;
    if (!p->avio) {
        av_free(iobuf);
        evo_pio_close(p);
        return NULL;
    }
    p->avio->seekable = AVIO_SEEKABLE_NORMAL;
    g_st_bytes = 0;
    g_st_fail = 0;
    g_st_ready = 0;
    g_st_stall_start_us = 0;
    g_st_conns = p->nworkers;
    g_st_active = 1;
    evo_boot_log("pio: %lld MB file, %d workers (%s, %s), %d MB ring + %d MB tail",
                 (long long)(p->size >> 20), p->nworkers,
                 is_local ? "LAN" : "WAN",
                 reused_hint ? "probe-reused" : "conn-reused",
                 (PIO_WINDOW * PIO_CHUNK) >> 20, PIO_CHUNK >> 20);
    return p;
}

void evo_pio_abort(evo_pio *p)
{
    if (!p)
        return;
    p->aborted = 1;
    if (p->mu_inited) {
        pthread_mutex_lock(&p->mu);
        pthread_cond_broadcast(&p->cv);
        pthread_mutex_unlock(&p->mu);
    }
}

AVIOContext *evo_pio_avio(evo_pio *p)
{
    return p ? p->avio : NULL;
}

void evo_pio_close(evo_pio *p)
{
    if (!p)
        return;
    if (p->avio)
        g_st_active = 0;   /* only an open reader (one that got this far) set it */
    if (p->mu_inited) {
        pthread_mutex_lock(&p->mu);
        p->stop = 1;
        pthread_cond_broadcast(&p->cv);
        pthread_mutex_unlock(&p->mu);
        for (int i = 0; i < p->nworkers; i++)
            pthread_join(p->workers[i].tid, NULL);
        pthread_mutex_destroy(&p->mu);
        pthread_cond_destroy(&p->cv);
        p->mu_inited = 0;
    }
    if (p->initial_pb)
        avio_closep(&p->initial_pb);
    if (p->avio) {
        av_freep(&p->avio->buffer);
        avio_context_free(&p->avio);
    }
    if (p->mem)
        sceKernelMunmap(p->mem, (size_t)PIO_TOTAL_SLOTS * PIO_CHUNK);
    if (p->mem_off >= 0 && p->mem)
        sceKernelReleaseDirectMemory(p->mem_off, (size_t)PIO_TOTAL_SLOTS * PIO_CHUNK);
    free(p);
}

void evo_pio_get_stats(evo_pio_stats_t *o)
{
    memset(o, 0, sizeof *o);
    o->active = g_st_active;
    if (!o->active)
        return;
    o->connections    = g_st_conns;
    o->ready_chunks   = g_st_ready;
    o->window_chunks  = PIO_WINDOW;
    o->chunk_mb       = PIO_CHUNK >> 20;
    o->bytes          = g_st_bytes;
    o->chunk_failures = g_st_fail;
    const long long t = g_st_stall_start_us;
    o->stall_ms = t ? (long long)(now_us() - (uint64_t)t) / 1000 : 0;
}
