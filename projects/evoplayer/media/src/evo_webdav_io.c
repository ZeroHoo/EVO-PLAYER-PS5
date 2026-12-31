#include "evo_webdav_io.h"

#include "evo_boot_log.h"
#include "evo_net.h"
#include "evo_smb_io.h"

#include <ctype.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#ifndef NO_OPENSSL
#include <openssl/ssl.h>
#endif

#define WEBDAV_MAX_REDIRECTS 5
#define WEBDAV_PROBE_TIMEOUT_SEC 5
#define WEBDAV_HINT_TTL_MS 15000LL

typedef struct {
    char    url[2048];
    int64_t size;
    int     accept_ranges; /* 1 = bytes, 0 = none, -1 = unknown */
    int     is_local;      /* 1 = LAN/loopback host, 0 = WAN/CDN */
    int64_t recorded_ms;
} wd_probe_hint_t;

static pthread_mutex_t g_wd_hint_mu = PTHREAD_MUTEX_INITIALIZER;
static wd_probe_hint_t g_wd_hint = { "", -1, -1, 0, 0 };

static int64_t wd_mono_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static int wd_host_is_local(const char *host)
{
    if (!host || !host[0])
        return 0;
    if (strcasecmp(host, "localhost") == 0)
        return 1;
    const size_t len = strlen(host);
    if (len > 6 && strcasecmp(host + len - 6, ".local") == 0)
        return 1;
    if (strncmp(host, "127.", 4) == 0 ||
        strncmp(host, "10.", 3) == 0 ||
        strncmp(host, "192.168.", 8) == 0)
        return 1;
    if (strncmp(host, "172.", 4) == 0) {
        char *end = NULL;
        long second = strtol(host + 4, &end, 10);
        if (end && *end == '.' && second >= 16 && second <= 31)
            return 1;
    }
    return 0;
}

static int wd_contains_ci(const char *s, size_t len, const char *needle)
{
    const size_t nlen = strlen(needle);
    if (nlen == 0 || len < nlen)
        return 0;
    for (size_t i = 0; i + nlen <= len; ++i) {
        if (strncasecmp(s + i, needle, nlen) == 0)
            return 1;
    }
    return 0;
}

int evo_webdav_is_url(const char *url)
{
    if (!url) return 0;
    return (strncmp(url, "webdav://", 9) == 0 ||
            strncmp(url, "webdavs://", 10) == 0);
}

static size_t wd_b64_encode(const char *src, size_t len, char *dst, size_t cap)
{
    static const char tbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t need = ((len + 2) / 3) * 4 + 1;
    if (!dst || cap < need) return 0;
    size_t i = 0, o = 0;
    while (i + 3 <= len) {
        uint32_t v = ((uint32_t)(unsigned char)src[i] << 16) |
                     ((uint32_t)(unsigned char)src[i + 1] << 8) |
                     (uint32_t)(unsigned char)src[i + 2];
        dst[o++] = tbl[(v >> 18) & 0x3F];
        dst[o++] = tbl[(v >> 12) & 0x3F];
        dst[o++] = tbl[(v >> 6) & 0x3F];
        dst[o++] = tbl[v & 0x3F];
        i += 3;
    }
    size_t rem = len - i;
    if (rem == 1) {
        uint32_t v = (uint32_t)(unsigned char)src[i] << 16;
        dst[o++] = tbl[(v >> 18) & 0x3F];
        dst[o++] = tbl[(v >> 12) & 0x3F];
        dst[o++] = '=';
        dst[o++] = '=';
    } else if (rem == 2) {
        uint32_t v = ((uint32_t)(unsigned char)src[i] << 16) |
                     ((uint32_t)(unsigned char)src[i + 1] << 8);
        dst[o++] = tbl[(v >> 18) & 0x3F];
        dst[o++] = tbl[(v >> 12) & 0x3F];
        dst[o++] = tbl[(v >> 6) & 0x3F];
        dst[o++] = '=';
    }
    dst[o] = '\0';
    return o;
}

typedef struct {
    int use_tls;
    char host[256];
    int port;
    char user[256];
    char pass[256];
    char path[1536];
} wd_url_t;

static int wd_parse_url(const char *url, wd_url_t *out)
{
    if (!url || !out) return -1;
    memset(out, 0, sizeof(*out));

    const char *p = NULL;
    if (strncmp(url, "webdavs://", 10) == 0) {
        out->use_tls = 1;
        out->port = 443;
        p = url + 10;
    } else if (strncmp(url, "webdav://", 9) == 0) {
        out->use_tls = 0;
        out->port = 80;
        p = url + 9;
    } else if (strncasecmp(url, "https://", 8) == 0) {
        out->use_tls = 1;
        out->port = 443;
        p = url + 8;
    } else if (strncasecmp(url, "http://", 7) == 0) {
        out->use_tls = 0;
        out->port = 80;
        p = url + 7;
    } else {
        return -1;
    }

    const char *slash = strchr(p, '/');
    char authority[768];
    size_t auth_len = slash ? (size_t)(slash - p) : strlen(p);
    if (auth_len == 0 || auth_len >= sizeof(authority)) return -1;
    memcpy(authority, p, auth_len);
    authority[auth_len] = '\0';

    if (slash) {
        if (strlen(slash) >= sizeof(out->path)) return -1;
        snprintf(out->path, sizeof(out->path), "%s", slash);
    } else {
        snprintf(out->path, sizeof(out->path), "/");
    }

    const char *host_part = authority;
    const char *at = strrchr(authority, '@');
    if (at) {
        char creds[512];
        size_t clen = (size_t)(at - authority);
        if (clen >= sizeof(creds)) return -1;
        memcpy(creds, authority, clen);
        creds[clen] = '\0';
        const char *colon = strchr(creds, ':');
        if (colon) {
            char eu[256];
            size_t ulen = (size_t)(colon - creds);
            if (ulen >= sizeof(eu)) return -1;
            memcpy(eu, creds, ulen);
            eu[ulen] = '\0';
            if (evo_url_decode(eu, out->user, sizeof(out->user)) < 0) return -1;
            if (evo_url_decode(colon + 1, out->pass, sizeof(out->pass)) < 0) return -1;
        } else {
            if (evo_url_decode(creds, out->user, sizeof(out->user)) < 0) return -1;
        }
        host_part = at + 1;
    }

    const char *colon = strrchr(host_part, ':');
    if (colon) {
        size_t hlen = (size_t)(colon - host_part);
        if (hlen == 0 || hlen >= sizeof(out->host)) return -1;
        memcpy(out->host, host_part, hlen);
        out->host[hlen] = '\0';
        out->port = atoi(colon + 1);
        if (out->port <= 0 || out->port > 65535) return -1;
    } else {
        if (!host_part[0] || strlen(host_part) >= sizeof(out->host)) return -1;
        snprintf(out->host, sizeof(out->host), "%s", host_part);
    }
    return 0;
}

static int wd_build_http_url(const wd_url_t *u, char *dst, size_t cap)
{
    const char *scheme = u->use_tls ? "https" : "http";
    const int def_port = u->use_tls ? 443 : 80;
    int n = 0;
    if (u->port != def_port) {
        n = snprintf(dst, cap, "%s://%s:%d%s", scheme, u->host, u->port, u->path);
    } else {
        n = snprintf(dst, cap, "%s://%s%s", scheme, u->host, u->path);
    }
    return (n > 0 && (size_t)n < cap) ? 0 : -1;
}

static int wd_open_sock(const char *host, int port, int timeout_sec)
{
    struct addrinfo hints, *res = NULL, *rp = NULL;
    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", port);
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res) return -1;

    int sock = -1;
    for (rp = res; rp != NULL; rp = rp->ai_next) {
        sock = evo_net_connect_addr(rp, timeout_sec * 1000, NULL);
        if (sock >= 0) {
            struct timeval tv;
            tv.tv_sec = timeout_sec;
            tv.tv_usec = 0;
            setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
            int nodelay = 1;
            setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
            break;
        }
    }
    freeaddrinfo(res);
    return sock;
}

typedef struct {
    int     status;
    int64_t content_length; /* >= 0 when known, else -1 */
    int     accept_ranges;  /* 1 = bytes, 0 = none, -1 = unknown */
    char    location[2048];
} wd_probe_resp_t;

/* Sends one HEAD (or Range: bytes=0-0 GET) and extracts status, Location,
 * Content-Length / Content-Range, and Accept-Ranges headers. */
static int wd_probe_once(const wd_url_t *u, const char *method, const char *auth_hdr,
                         wd_probe_resp_t *out)
{
    if (out) {
        memset(out, 0, sizeof(*out));
        out->content_length = -1;
        out->accept_ranges = -1;
    }

#ifdef NO_OPENSSL
    if (u->use_tls) return -1;
#endif

    int sock = wd_open_sock(u->host, u->port, WEBDAV_PROBE_TIMEOUT_SEC);
    if (sock < 0) return -1;

#ifndef NO_OPENSSL
    SSL *ssl = NULL;
    if (u->use_tls) {
        SSL_CTX *ctx = evo_net_get_ssl_ctx();
        if (!ctx) { close(sock); return -1; }
        ssl = SSL_new(ctx);
        if (!ssl) { close(sock); return -1; }
        SSL_set_fd(ssl, sock);
        SSL_set_tlsext_host_name(ssl, u->host);
        if (SSL_connect(ssl) != 1) {
            SSL_free(ssl);
            close(sock);
            return -1;
        }
    }
#endif

    char host_hdr[300];
    const int def_port = u->use_tls ? 443 : 80;
    if (u->port != def_port) snprintf(host_hdr, sizeof(host_hdr), "%s:%d", u->host, u->port);
    else snprintf(host_hdr, sizeof(host_hdr), "%s", u->host);

    char req[3072];
    int rlen = snprintf(req, sizeof(req),
                        "%s %s HTTP/1.1\r\n"
                        "Host: %s\r\n"
                        "User-Agent: EVO-Player/WebDAV\r\n"
                        "%s"
                        "%s"
                        "Connection: close\r\n\r\n",
                        method, u->path, host_hdr,
                        (auth_hdr && auth_hdr[0]) ? auth_hdr : "",
                        (strcmp(method, "GET") == 0) ? "Range: bytes=0-0\r\n" : "");
    if (rlen <= 0 || (size_t)rlen >= sizeof(req)) {
#ifndef NO_OPENSSL
        if (ssl) { SSL_shutdown(ssl); SSL_free(ssl); }
#endif
        close(sock);
        return -1;
    }

    size_t sent = 0;
    while (sent < (size_t)rlen) {
        ssize_t n = 0;
#ifndef NO_OPENSSL
        if (ssl) n = SSL_write(ssl, req + sent, (int)((size_t)rlen - sent));
        else
#endif
            n = send(sock, req + sent, (size_t)rlen - sent, 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
#ifndef NO_OPENSSL
            if (ssl) { SSL_shutdown(ssl); SSL_free(ssl); }
#endif
            close(sock);
            return -1;
        }
        sent += (size_t)n;
    }

    char resp[8192];
    size_t got = 0;
    char *hdr_end = NULL;
    while (got + 1 < sizeof(resp)) {
        ssize_t n = 0;
#ifndef NO_OPENSSL
        if (ssl) n = SSL_read(ssl, resp + got, (int)(sizeof(resp) - 1 - got));
        else
#endif
            n = recv(sock, resp + got, sizeof(resp) - 1 - got, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        got += (size_t)n;
        resp[got] = '\0';
        hdr_end = strstr(resp, "\r\n\r\n");
        if (hdr_end) break;
    }

#ifndef NO_OPENSSL
    if (ssl) { SSL_shutdown(ssl); SSL_free(ssl); }
#endif
    close(sock);

    if (got == 0) return -1;
    resp[got] = '\0';

    char *sp = strchr(resp, ' ');
    if (!sp) return -1;
    int status = atoi(sp + 1);
    if (out) {
        out->status = status;
        if (status == 206)
            out->accept_ranges = 1;
    }

    int64_t parsed_cl = -1;
    int64_t parsed_cr_total = -1;

    /* Scan all header lines for Location, Content-Length, Content-Range, Accept-Ranges. */
    char *line = strstr(resp, "\r\n");
    while (line && (!hdr_end || line < hdr_end)) {
        line += 2;
        char *next = strstr(line, "\r\n");
        if (!next || next == line) break;
        if (out && strncasecmp(line, "Location:", 9) == 0 && !out->location[0]) {
            const char *v = line + 9;
            while (v < next && (*v == ' ' || *v == '\t')) v++;
            size_t vlen = (size_t)(next - v);
            while (vlen > 0 && (v[vlen - 1] == ' ' || v[vlen - 1] == '\t')) vlen--;
            if (vlen >= sizeof(out->location)) vlen = sizeof(out->location) - 1;
            memcpy(out->location, v, vlen);
            out->location[vlen] = '\0';
        } else if (out && strncasecmp(line, "Content-Length:", 15) == 0) {
            const char *v = line + 15;
            while (v < next && (*v == ' ' || *v == '\t')) v++;
            if (v < next && isdigit((unsigned char)*v)) {
                char *end = NULL;
                long long val = strtoll(v, &end, 10);
                if (end > v && val >= 0)
                    parsed_cl = (int64_t)val;
            }
        } else if (out && strncasecmp(line, "Content-Range:", 14) == 0) {
            const char *slash = memchr(line + 14, '/', (size_t)(next - (line + 14)));
            if (slash && slash + 1 < next && isdigit((unsigned char)slash[1])) {
                char *end = NULL;
                long long total = strtoll(slash + 1, &end, 10);
                if (end > slash + 1 && total > 0) {
                    parsed_cr_total = (int64_t)total;
                    out->accept_ranges = 1;
                }
            }
        } else if (out && strncasecmp(line, "Accept-Ranges:", 14) == 0) {
            const char *v = line + 14;
            while (v < next && (*v == ' ' || *v == '\t')) v++;
            size_t vlen = (size_t)(next - v);
            if (wd_contains_ci(v, vlen, "bytes"))
                out->accept_ranges = 1;
            else if (wd_contains_ci(v, vlen, "none") && out->accept_ranges < 0)
                out->accept_ranges = 0;
        }
        line = next;
    }

    if (out) {
        if (parsed_cr_total > 0)
            out->content_length = parsed_cr_total;
        else if (status == 200 && parsed_cl >= 0)
            out->content_length = parsed_cl;
    }
    return 0;
}

int evo_webdav_resolve_stream(const char *webdav_url,
                              char *out_http_url, size_t out_url_cap,
                              char *out_headers, size_t out_headers_cap)
{
    if (!evo_webdav_is_url(webdav_url) || !out_http_url || out_url_cap == 0) return -1;
    out_http_url[0] = '\0';
    if (out_headers && out_headers_cap > 0) out_headers[0] = '\0';

    wd_url_t origin;
    if (wd_parse_url(webdav_url, &origin) != 0) return -1;

    char auth_hdr[1024] = {0};
    if (origin.user[0] &&
        strcmp(origin.user, "anonymous") != 0 &&
        strcmp(origin.user, "guest") != 0) {
        char raw[520];
        char b64[720];
        int n = snprintf(raw, sizeof(raw), "%s:%s", origin.user, origin.pass);
        if (n > 0 && (size_t)n < sizeof(raw) &&
            wd_b64_encode(raw, (size_t)n, b64, sizeof(b64)) > 0) {
            snprintf(auth_hdr, sizeof(auth_hdr), "Authorization: Basic %s\r\n", b64);
        }
    }

    wd_url_t cur = origin;
    int keep_auth = (auth_hdr[0] != '\0');
    int64_t final_size = -1;
    int final_ranges = -1;

    for (int hop = 0; hop < WEBDAV_MAX_REDIRECTS; ++hop) {
        wd_probe_resp_t resp;
        const char *hdr = keep_auth ? auth_hdr : "";
        if (wd_probe_once(&cur, "HEAD", hdr, &resp) != 0) {
            /* Probe failed (e.g. NO_OPENSSL host build or transient timeout):
             * fall back cleanly to the current URL so FFmpeg can attempt open. */
            break;
        }
        if (resp.status == 405 || resp.status == 501) {
            if (wd_probe_once(&cur, "GET", hdr, &resp) != 0) {
                break;
            }
        }

        if ((resp.status == 301 || resp.status == 302 || resp.status == 303 ||
             resp.status == 307 || resp.status == 308) && resp.location[0]) {
            wd_url_t next;
            if (wd_parse_url(resp.location, &next) == 0) {
                int same_origin = (next.use_tls == origin.use_tls) &&
                                  (next.port == origin.port) &&
                                  (strcasecmp(next.host, origin.host) == 0);
                if (!same_origin) {
                    /* Cross-origin 302 (e.g. Alist -> cloud CDN): drop Basic Auth! */
                    keep_auth = 0;
                }
                cur = next;
                continue;
            } else if (resp.location[0] == '/' && strlen(resp.location) < sizeof(cur.path)) {
                snprintf(cur.path, sizeof(cur.path), "%s", resp.location);
                continue;
            }
        }

        if (resp.status == 200 || resp.status == 206) {
            final_size = resp.content_length;
            final_ranges = resp.accept_ranges;
        }
        break;
    }

    if (wd_build_http_url(&cur, out_http_url, out_url_cap) != 0) return -1;
    if (out_headers && out_headers_cap > 0) {
        if (keep_auth) {
            snprintf(out_headers, out_headers_cap, "%s", auth_hdr);
        } else {
            out_headers[0] = '\0';
        }
    }

    const int is_local = wd_host_is_local(cur.host);
    pthread_mutex_lock(&g_wd_hint_mu);
    snprintf(g_wd_hint.url, sizeof(g_wd_hint.url), "%s", out_http_url);
    g_wd_hint.size = final_size;
    g_wd_hint.accept_ranges = final_ranges;
    g_wd_hint.is_local = is_local;
    g_wd_hint.recorded_ms = wd_mono_ms();
    pthread_mutex_unlock(&g_wd_hint_mu);

    EVO_LOGI("webdav", "resolved stream -> %s://%s:%d (auth=%d size=%lld ranges=%d local=%d)",
             cur.use_tls ? "https" : "http", cur.host, cur.port, keep_auth,
             (long long)final_size, final_ranges, is_local);
    return 0;
}

int evo_webdav_take_probe_hint(const char *http_url,
                               int64_t *out_size,
                               int *out_seekable,
                               int *out_is_local)
{
    if (!http_url || !http_url[0])
        return 0;

    int hit = 0;
    const int64_t now = wd_mono_ms();
    pthread_mutex_lock(&g_wd_hint_mu);
    if (g_wd_hint.url[0] &&
        strcmp(g_wd_hint.url, http_url) == 0 &&
        (now - g_wd_hint.recorded_ms) >= 0 &&
        (now - g_wd_hint.recorded_ms) <= WEBDAV_HINT_TTL_MS) {
        if (out_size)     *out_size = g_wd_hint.size;
        if (out_seekable) *out_seekable = g_wd_hint.accept_ranges;
        if (out_is_local) *out_is_local = g_wd_hint.is_local;
        g_wd_hint.url[0] = '\0';
        g_wd_hint.size = -1;
        g_wd_hint.accept_ranges = -1;
        hit = 1;
    }
    pthread_mutex_unlock(&g_wd_hint_mu);
    return hit;
}
