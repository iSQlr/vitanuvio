/* Networking on the PS Vita.
 *
 * Requests go through libcurl with mbedTLS (bundled in the app), because the system's
 * SceHttp/SceSsl can't negotiate the modern TLS that many servers now require (Nuvio's
 * API accepts only ECDHE-ECDSA-AES-GCM, for example) on every firmware. SceHttp stays as
 * a fallback when curl can't connect at all. */
#include "net.h"
#include "common.h"

#include <curl/curl.h>

#include <inttypes.h>
#include <sys/socket.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <psp2/libssl.h>
#include <psp2/net/http.h>
#include <psp2/net/net.h>
#include <psp2/net/netctl.h>
#include <psp2/sysmodule.h>

#define NET_POOL_SIZE  (1 * 1024 * 1024)
#define SSL_POOL_SIZE  (512 * 1024)
#define HTTP_POOL_SIZE (2 * 1024 * 1024)

static int g_tmpl = -1;
static void *g_net_mem = NULL;

/* Share DNS and TLS sessions only. libcurl cannot safely share its connection
 * cache across concurrent workers, even with the share lock callbacks. Each
 * easy/multi owner keeps its own connections. */
static CURLSH *g_share;
static pthread_mutex_t g_share_mu[CURL_LOCK_DATA_LAST];

static void share_lock(CURL *e, curl_lock_data data, curl_lock_access access, void *ud) {
    (void)e; (void)access; (void)ud;
    if ((int)data >= 0 && data < CURL_LOCK_DATA_LAST) pthread_mutex_lock(&g_share_mu[data]);
}

static void share_unlock(CURL *e, curl_lock_data data, void *ud) {
    (void)e; (void)ud;
    if ((int)data >= 0 && data < CURL_LOCK_DATA_LAST) pthread_mutex_unlock(&g_share_mu[data]);
}

static void share_init(void) {
    for (int i = 0; i < CURL_LOCK_DATA_LAST; i++) pthread_mutex_init(&g_share_mu[i], NULL);
    g_share = curl_share_init();
    if (!g_share) return;
    curl_share_setopt(g_share, CURLSHOPT_LOCKFUNC, share_lock);
    curl_share_setopt(g_share, CURLSHOPT_UNLOCKFUNC, share_unlock);
    curl_share_setopt(g_share, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
    curl_share_setopt(g_share, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION);
}

int net_init(void) {
    sceSysmoduleLoadModule(SCE_SYSMODULE_NET);
    g_net_mem = malloc(NET_POOL_SIZE);
    SceNetInitParam p;
    p.memory = g_net_mem;
    p.size = NET_POOL_SIZE;
    p.flags = 0;
    sceNetInit(&p); /* may already be initialised: ignore */
    sceNetCtlInit();
    sceSysmoduleLoadModule(SCE_SYSMODULE_SSL);
    sceSysmoduleLoadModule(SCE_SYSMODULE_HTTPS);
    sceSslInit(SSL_POOL_SIZE);
    if (sceHttpInit(HTTP_POOL_SIZE) < 0) return -1;
    /* The Vita's root CA store is from ~2016 and lacks most modern roots
     * (e.g. Let's Encrypt ISRG Root X1), so strict verification breaks most
     * add-ons. Traffic is still encrypted. */
    sceHttpsDisableOption(SCE_HTTPS_FLAG_SERVER_VERIFY);
    g_tmpl = sceHttpCreateTemplate(USER_AGENT, SCE_HTTP_VERSION_1_1, SCE_TRUE);
    if (g_tmpl < 0) return -1;
    sceHttpSetConnectTimeOut(g_tmpl, 15 * 1000 * 1000);
    sceHttpSetSendTimeOut(g_tmpl, 20 * 1000 * 1000);
    sceHttpSetRecvTimeOut(g_tmpl, 20 * 1000 * 1000);
    sceHttpSetResolveTimeOut(g_tmpl, 5 * 1000 * 1000);
    sceHttpSetAutoRedirect(g_tmpl, SCE_TRUE);
    sceHttpSetResponseHeaderMaxSize(g_tmpl, 16 * 1024);
    curl_global_init(CURL_GLOBAL_DEFAULT);
    share_init();
    return 0;
}

void net_fini(void) {
    if (g_share) curl_share_cleanup(g_share);
    g_share = NULL;
    curl_global_cleanup();
    if (g_tmpl >= 0) sceHttpDeleteTemplate(g_tmpl);
    g_tmpl = -1;
    sceHttpTerm();
    sceSslTerm();
    sceNetCtlTerm();
    sceNetTerm();
    free(g_net_mem);
    g_net_mem = NULL;
}

int net_is_connected(void) {
    int state = 0;
    if (sceNetCtlInetGetState(&state) < 0) return 0;
    return state == SCE_NETCTL_STATE_CONNECTED;
}

int net_is_wifi(void) {
    SceNetCtlInfo info = { 0 };
    return net_is_connected() && sceNetCtlInetGetInfo(SCE_NETCTL_INFO_GET_SSID, &info) >= 0 && *info.ssid;
}

static int method_id(const char *m) {
    if (!m || !strcmp(m, "GET")) return SCE_HTTP_METHOD_GET;
    if (!strcmp(m, "POST")) return SCE_HTTP_METHOD_POST;
    if (!strcmp(m, "HEAD")) return SCE_HTTP_METHOD_HEAD;
    if (!strcmp(m, "PUT")) return SCE_HTTP_METHOD_PUT;
    if (!strcmp(m, "DELETE")) return SCE_HTTP_METHOD_DELETE;
    return SCE_HTTP_METHOD_GET;
}

/* Creates connection + request and sends it. Returns 0 or negative error. */
static int open_request_ex(const char *method, const char *url, const HttpHeader *hdrs, int nhdrs,
                           const char *range, const char *body, size_t body_len,
                           int *conn_out, int *req_out) {
    *conn_out = *req_out = -1;
    if (g_tmpl < 0) return -1;
    int conn = sceHttpCreateConnectionWithURL(g_tmpl, url, SCE_TRUE);
    if (conn < 0) return conn;
    int req = sceHttpCreateRequestWithURL(conn, method_id(method), url, body ? body_len : 0);
    if (req < 0) {
        sceHttpDeleteConnection(conn);
        return req;
    }
    for (int i = 0; i < nhdrs; i++) {
        if (hdrs[i].name && hdrs[i].value)
            sceHttpAddRequestHeader(req, hdrs[i].name, hdrs[i].value, SCE_HTTP_HEADER_OVERWRITE);
    }
    if (range) sceHttpAddRequestHeader(req, "Range", range, SCE_HTTP_HEADER_OVERWRITE);
    *conn_out = conn;
    *req_out = req;
    int r = sceHttpSendRequest(req, body, body ? (unsigned)body_len : 0);
    if (r < 0) return r;
    return 0;
}

static int open_request(const char *url, const HttpHeader *hdrs, int nhdrs,
                        const char *range, int *conn_out, int *req_out) {
    return open_request_ex("GET", url, hdrs, nhdrs, range, NULL, 0, conn_out, req_out);
}

static void close_request(int conn, int req) {
    if (req >= 0) sceHttpDeleteRequest(req);
    if (conn >= 0) sceHttpDeleteConnection(conn);
}

int http_get(const char *url, const HttpHeader *hdrs, int nhdrs,
             char **out, size_t *out_len, size_t max_len) {
    return http_request("GET", url, hdrs, nhdrs, NULL, 0, out, out_len, max_len);
}

static int sce_http_request(const char *method, const char *url, const HttpHeader *hdrs, int nhdrs,
                            const char *body, size_t body_len, char **out, size_t *out_len, size_t max_len) {
    *out = NULL;
    if (out_len) *out_len = 0;
    int conn, req;
    int r = open_request_ex(method, url, hdrs, nhdrs, NULL, body, body_len, &conn, &req);
    if (r < 0) {
        close_request(conn, req);
        return r;
    }
    int status = 0;
    r = sceHttpGetStatusCode(req, &status);
    if (r < 0) {
        close_request(conn, req);
        return r;
    }
    size_t cap = 64 * 1024, len = 0;
    unsigned long long clen = 0;
    if (sceHttpGetResponseContentLength(req, &clen) >= 0 && clen > 0 && clen < max_len)
        cap = (size_t)clen + 1;
    char *buf = malloc(cap);
    if (!buf) {
        close_request(conn, req);
        return -1;
    }
    for (;;) {
        if (len + 16 * 1024 + 1 > cap) {
            size_t ncap = cap * 2;
            if (ncap > max_len + 1) ncap = max_len + 1;
            if (ncap <= len + 1) { /* too large */
                free(buf);
                close_request(conn, req);
                return -2;
            }
            char *nb = realloc(buf, ncap);
            if (!nb) {
                free(buf);
                close_request(conn, req);
                return -1;
            }
            buf = nb;
            cap = ncap;
        }
        int rd = sceHttpReadData(req, buf + len, (unsigned)(cap - len - 1));
        if (rd < 0) {
            free(buf);
            close_request(conn, req);
            return rd;
        }
        if (rd == 0) break;
        len += (size_t)rd;
    }
    buf[len] = '\0';
    close_request(conn, req);
    *out = buf;
    if (out_len) *out_len = len;
    return status;
}

/* ------------------------------------------------------------------ curl */

static struct curl_slist *curl_headers(const HttpHeader *hdrs, int nhdrs, const char *range) {
    struct curl_slist *l = NULL;
    for (int i = 0; i < nhdrs; i++) {
        if (!hdrs[i].name || !hdrs[i].value) continue;
        char *h = str_printf("%s: %s", hdrs[i].name, hdrs[i].value);
        if (h) { l = curl_slist_append(l, h); free(h); }
    }
    if (range) { char *h = str_printf("Range: %s", range); if (h) { l = curl_slist_append(l, h); free(h); } }
    l = curl_slist_append(l, "Expect:");   /* no 100-continue round trip on POST */
    return l;
}

static void curl_common(CURL *e, const char *url, struct curl_slist *h) {
    curl_easy_setopt(e, CURLOPT_URL, url);
    curl_easy_setopt(e, CURLOPT_HTTPHEADER, h);
    curl_easy_setopt(e, CURLOPT_USERAGENT, USER_AGENT);
    curl_easy_setopt(e, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(e, CURLOPT_MAXREDIRS, 8L);
    /* the console has no current CA bundle; traffic is still encrypted (as with SceHttp) */
    curl_easy_setopt(e, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(e, CURLOPT_SSL_VERIFYHOST, 0L);
    curl_easy_setopt(e, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(e, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(e, CURLOPT_LOW_SPEED_TIME, 30L);
    curl_easy_setopt(e, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(e, CURLOPT_ACCEPT_ENCODING, "");   /* gzip / zstd where offered */
    if (g_share) curl_easy_setopt(e, CURLOPT_SHARE, g_share);
    curl_easy_setopt(e, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(e, CURLOPT_BUFFERSIZE, 128L * 1024);    /* fewer, larger reads on the slow CPU */
}

typedef struct { char *buf; size_t len, cap, max; int too_big; } MemBuf;

static size_t mem_write(char *p, size_t sz, size_t n, void *ud) {
    MemBuf *m = ud;
    if (!sz || !n) return 0;
    if (m->len >= m->max || n > (m->max - m->len - 1) / sz) { m->too_big = 1; return 0; }
    size_t add = sz * n;
    if (m->len + add + 1 > m->cap) {
        size_t nc = m->cap ? m->cap : 64 * 1024;
        if (nc > m->max) nc = m->max;
        while (nc < m->len + add + 1) nc = nc > m->max / 2 ? m->max : nc * 2;
        char *nb = realloc(m->buf, nc);
        if (!nb) return 0;
        m->buf = nb;
        m->cap = nc;
    }
    memcpy(m->buf + m->len, p, add);
    m->len += add;
    m->buf[m->len] = 0;
    return add;
}

/* status (>0), or a negative curl error (-1000 - CURLcode) */
static int curl_request(const char *method, const char *url, const HttpHeader *hdrs, int nhdrs, int verified,
                        const char *body, size_t body_len, char **out, size_t *out_len, size_t max_len) {
    *out = NULL;
    if (out_len) *out_len = 0;
    CURL *e = curl_easy_init();
    if (!e) return -1;
    struct curl_slist *h = curl_headers(hdrs, nhdrs, NULL);
    MemBuf m = { NULL, 0, 0, max_len, 0 };
    curl_common(e, url, h);
    if (verified) {
        curl_easy_setopt(e, CURLOPT_SSL_VERIFYPEER, 1L);
        curl_easy_setopt(e, CURLOPT_SSL_VERIFYHOST, 2L);
        curl_easy_setopt(e, CURLOPT_CAINFO, "app0:assets/cacert.pem");
        curl_easy_setopt(e, CURLOPT_PROTOCOLS, (long)CURLPROTO_HTTPS);
        curl_easy_setopt(e, CURLOPT_REDIR_PROTOCOLS, (long)CURLPROTO_HTTPS);
        curl_easy_setopt(e, CURLOPT_FOLLOWLOCATION, 0L);
    }
    curl_easy_setopt(e, CURLOPT_TIMEOUT, verified ? 15L : 60L);
    curl_easy_setopt(e, CURLOPT_WRITEFUNCTION, mem_write);
    curl_easy_setopt(e, CURLOPT_WRITEDATA, &m);
    if (method && strcmp(method, "GET")) {
        if (!strcmp(method, "POST")) curl_easy_setopt(e, CURLOPT_POST, 1L);
        else curl_easy_setopt(e, CURLOPT_CUSTOMREQUEST, method);
    }
    if (body) {
        curl_easy_setopt(e, CURLOPT_POSTFIELDS, body);
        curl_easy_setopt(e, CURLOPT_POSTFIELDSIZE, (long)body_len);
    }
    CURLcode rc = curl_easy_perform(e);
    long status = 0;
    curl_easy_getinfo(e, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(h);
    curl_easy_cleanup(e);
    if (rc != CURLE_OK || status <= 0) {
        free(m.buf);
        return m.too_big ? -2 : -1000 - (int)rc;
    }
    if (!m.buf) m.buf = xstrdup("");
    *out = m.buf;
    if (out_len) *out_len = m.len;
    return (int)status;
}

int http_request(const char *method, const char *url, const HttpHeader *hdrs, int nhdrs,
                 const char *body, size_t body_len, char **out, size_t *out_len, size_t max_len) {
    int st = curl_request(method, url, hdrs, nhdrs, 0, body, body_len, out, out_len, max_len);
    if (st > 0 || st == -2) return st;
    /* curl couldn't connect at all: try the system's HTTP library before giving up */
    int st2 = sce_http_request(method, url, hdrs, nhdrs, body, body_len, out, out_len, max_len);
    return st2 > 0 ? st2 : st;
}

int http_request_verified(const char *method, const char *url, const HttpHeader *hdrs, int nhdrs,
                          const char *body, size_t body_len, char **out, size_t *out_len, size_t max_len) {
    return curl_request(method, url, hdrs, nhdrs, 1, body, body_len, out, out_len, max_len);
}

/* Streaming GET (the video player's Reader): curl's multi interface in pull mode. hs_read
 * drives the transfer until data arrives; the buffer is capped by pausing the transfer. */
#define STREAM_BUF_MAX (2 * 1024 * 1024)

typedef struct {
    CURL *e;
    CURLM *m;
    struct curl_slist *h;
    char *buf;
    size_t len, off, cap;
    int paused, done, headers_done;
    CURLcode res;
    volatile int aborted;
    uint64_t cr_start, cr_total, clen;
    int have_cr, have_clen;
} CurlStream;

static size_t cs_write(char *p, size_t sz, size_t n, void *ud) {
    CurlStream *s = ud;
    size_t add = sz * n;
    if (s->aborted) return 0;
    if (s->len - s->off + add > STREAM_BUF_MAX) { s->paused = 1; return CURL_WRITEFUNC_PAUSE; }
    if (s->off && s->off == s->len) s->off = s->len = 0;
    if (s->len + add > s->cap) {
        if (s->off) { memmove(s->buf, s->buf + s->off, s->len - s->off); s->len -= s->off; s->off = 0; }
        if (s->len + add > s->cap) {
            size_t nc = s->cap ? s->cap : 256 * 1024;
            while (nc < s->len + add) nc *= 2;
            char *nb = realloc(s->buf, nc);
            if (!nb) return 0;
            s->buf = nb;
            s->cap = nc;
        }
    }
    memcpy(s->buf + s->len, p, add);
    s->len += add;
    s->headers_done = 1;
    return add;
}

static size_t cs_header(char *p, size_t sz, size_t n, void *ud) {
    CurlStream *s = ud;
    size_t len = sz * n;
    char line[256];
    size_t l = len < sizeof line - 1 ? len : sizeof line - 1;
    memcpy(line, p, l);
    line[l] = 0;
    if (!strncasecmp(line, "HTTP/", 5)) { s->have_cr = s->have_clen = 0; }   /* a new response (redirect) */
    else if (!strncasecmp(line, "Content-Range:", 14)) {
        unsigned long long a = 0, b = 0, t = 0;
        const char *v = line + 14;
        while (*v == ' ') v++;
        if (sscanf(v, "bytes %llu-%llu/%llu", &a, &b, &t) >= 2) { s->cr_start = a; s->cr_total = t; s->have_cr = 1; }
    } else if (!strncasecmp(line, "Content-Length:", 15)) {
        s->clen = strtoull(line + 15, NULL, 10);
        s->have_clen = 1;
    } else if ((line[0] == '\r' || line[0] == '\n')) {
        long code = 0;
        curl_easy_getinfo(s->e, CURLINFO_RESPONSE_CODE, &code);
        if (code < 300 || code >= 400) s->headers_done = 1;   /* the final response's headers */
    }
    return len;
}

static void cs_pump(CurlStream *s, int timeout_ms, int opening) {
    int running = 0;
    if (curl_multi_perform(s->m, &running) != CURLM_OK) goto failed;
    int left;
    CURLMsg *msg;
    while ((msg = curl_multi_info_read(s->m, &left)))
        if (msg->msg == CURLMSG_DONE) { s->done = 1; s->res = msg->data.result; }
    /* perform may already have delivered this read. Polling now holds those
     * bytes until the next socket event, delaying the demuxer. */
    if (!s->done && running) {
        if (s->off == s->len && !(opening && s->headers_done))
            if (curl_multi_poll(s->m, NULL, 0, timeout_ms, NULL) != CURLM_OK) goto failed;
    }
    else if (!running && !s->done) goto failed;
    return;
failed:
    s->done = 1;
    s->res = CURLE_RECV_ERROR;
}

static void cs_free(CurlStream *s) {
    if (s->m && s->e) curl_multi_remove_handle(s->m, s->e);
    if (s->e) curl_easy_cleanup(s->e);
    if (s->m) curl_multi_cleanup(s->m);
    curl_slist_free_all(s->h);
    free(s->buf);
    free(s);
}

/* Set the receive window before TCP negotiates scaling. A small default
 * window limits throughput to roughly one window per round trip. */
static int stream_socket_options(void *data, curl_socket_t fd, curlsocktype purpose) {
    (void)data;
    if (purpose != CURLSOCKTYPE_IPCXN) return CURL_SOCKOPT_OK;
    int before = 0, after = 0;
    socklen_t len = sizeof before;
    if (getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &before, &len) != 0)
        return CURL_SOCKOPT_OK;
    for (int size = 256 * 1024; size > before; size /= 2) {
        if (setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof size) == 0) break;
    }
    len = sizeof after;
    if (getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &after, &len) == 0)
        vn_plog("stream: TCP receive buffer %d -> %d bytes", before, after);
    return CURL_SOCKOPT_OK;
}

static CurlStream *cs_open(const char *url, const HttpHeader *hdrs, int nhdrs, uint64_t offset,
                           int *status_out, uint64_t *total_out, uint64_t *start_out) {
    CurlStream *s = calloc(1, sizeof(CurlStream));
    if (!s) return NULL;
    char range[64];
    snprintf(range, sizeof range, "bytes=%" PRIu64 "-", offset);
    s->e = curl_easy_init();
    s->m = curl_multi_init();
    s->h = curl_headers(hdrs, nhdrs, range);
    if (!s->e || !s->m) { cs_free(s); return NULL; }
    curl_common(s->e, url, s->h);
    curl_easy_setopt(s->e, CURLOPT_SOCKOPTFUNCTION, stream_socket_options);
    curl_easy_setopt(s->e, CURLOPT_ACCEPT_ENCODING, NULL);   /* byte ranges must be raw */
    curl_easy_setopt(s->e, CURLOPT_WRITEFUNCTION, cs_write);
    curl_easy_setopt(s->e, CURLOPT_WRITEDATA, s);
    curl_easy_setopt(s->e, CURLOPT_HEADERFUNCTION, cs_header);
    curl_easy_setopt(s->e, CURLOPT_HEADERDATA, s);
    if (curl_multi_add_handle(s->m, s->e) != CURLM_OK) { cs_free(s); return NULL; }
    uint64_t until = now_ms() + 30000;
    while (!s->headers_done && !s->done && !s->aborted && now_ms() < until) cs_pump(s, 200, 1);
    long code = 0;
    curl_easy_getinfo(s->e, CURLINFO_RESPONSE_CODE, &code);
    if ((code == 200 || code == 206) && (!s->headers_done || s->aborted || (s->done && s->res != CURLE_OK))) {
        *status_out = -1000 - (int)(s->res ? s->res : CURLE_RECV_ERROR);
        cs_free(s);
        return NULL;
    }
    if (code != 200 && code != 206) {
        *status_out = code > 0 ? (int)code : (s->done ? -1000 - (int)s->res : -1);
        cs_free(s);
        return NULL;
    }
    *status_out = (int)code;
    if (code == 206) {
        if (offset && !s->have_cr) {
            cs_free(s);
            return NULL;
        }
        *start_out = s->have_cr ? s->cr_start : 0;
        *total_out = s->have_cr && s->cr_total ? s->cr_total : (s->have_clen ? *start_out + s->clen : 0);
    } else {
        *start_out = 0;
        *total_out = s->have_clen ? s->clen : 0;
    }
    return s;
}

static int cs_read(CurlStream *s, void *buf, size_t len) {
    for (;;) {
        if (s->aborted) return -1;
        if (s->off < s->len) {
            size_t n = s->len - s->off < len ? s->len - s->off : len;
            memcpy(buf, s->buf + s->off, n);
            s->off += n;
            if (s->off == s->len) s->off = s->len = 0;
            return (int)n;
        }
        if (s->done) return s->res == CURLE_OK ? 0 : -1000 - (int)s->res;
        if (s->paused) {
            s->paused = 0;
            CURLcode rc = curl_easy_pause(s->e, CURLPAUSE_CONT);
            if (rc != CURLE_OK) return -1000 - (int)rc;
            if (s->off < s->len) continue;
        }
        cs_pump(s, 100, 0);
    }
}

struct HttpStream {
    CurlStream *cs;   /* curl, or ... */
    int conn;         /* ... SceHttp when curl couldn't connect */
    int req;
};

/* Parse "bytes 100-200/1234" */
static void parse_content_range(const char *v, unsigned vlen, uint64_t *start, uint64_t *total) {
    char tmp[128];
    if (vlen >= sizeof(tmp)) vlen = sizeof(tmp) - 1;
    memcpy(tmp, v, vlen);
    tmp[vlen] = '\0';
    unsigned long long a = 0, b = 0, t = 0;
    if (sscanf(tmp, "bytes %llu-%llu/%llu", &a, &b, &t) == 3) {
        *start = a;
        *total = t;
    } else if (sscanf(tmp, "bytes %llu-%llu/*", &a, &b) == 2) {
        *start = a;
    }
}

HttpStream *hs_open(const char *url, const HttpHeader *hdrs, int nhdrs, uint64_t offset,
                    int *status_out, uint64_t *total_out, uint64_t *start_out) {
    *status_out = 0;
    *total_out = 0;
    *start_out = 0;
    CurlStream *cs = cs_open(url, hdrs, nhdrs, offset, status_out, total_out, start_out);
    if (cs) {
        HttpStream *hs = calloc(1, sizeof(HttpStream));
        if (!hs) { cs_free(cs); return NULL; }
        hs->cs = cs;
        hs->conn = hs->req = -1;
        return hs;
    }
    if (*status_out > 0) return NULL;   /* the server answered (404 etc): no point retrying */
    char range[64];
    snprintf(range, sizeof(range), "bytes=%" PRIu64 "-", offset);
    *status_out = 0;
    *total_out = 0;
    *start_out = 0;
    int conn, req;
    int r = open_request(url, hdrs, nhdrs, range, &conn, &req);
    if (r < 0) {
        close_request(conn, req);
        *status_out = r;
        return NULL;
    }
    int status = 0;
    if (sceHttpGetStatusCode(req, &status) < 0 || (status != 200 && status != 206)) {
        close_request(conn, req);
        *status_out = status ? status : -1;
        return NULL;
    }
    *status_out = status;
    unsigned long long clen = 0;
    int have_len = sceHttpGetResponseContentLength(req, &clen) >= 0;
    if (status == 206) {
        char *hdr = NULL;
        unsigned hsize = 0;
        uint64_t start = UINT64_MAX, total = 0;
        if (sceHttpGetAllResponseHeaders(req, &hdr, &hsize) >= 0 && hdr) {
            const char *val = NULL;
            unsigned vlen = 0;
            if (sceHttpParseResponseHeader(hdr, hsize, "Content-Range", &val, &vlen) >= 0 && val)
                parse_content_range(val, vlen, &start, &total);
        }
        if (start == UINT64_MAX) {
            if (offset) { close_request(conn, req); return NULL; }
            start = 0;
        }
        if (total == 0 && have_len) total = start + clen;
        *start_out = start;
        *total_out = total;
    } else {
        *start_out = 0;
        *total_out = have_len ? clen : 0;
    }
    HttpStream *s = calloc(1, sizeof(HttpStream));
    if (!s) {
        close_request(conn, req);
        return NULL;
    }
    s->conn = conn;
    s->req = req;
    return s;
}

int hs_read(HttpStream *s, void *buf, size_t len) {
    if (!s) return -1;
    if (len > 0x7FFFFFFF) len = 0x7FFFFFFF;
    if (s->cs) return cs_read(s->cs, buf, len);
    return sceHttpReadData(s->req, buf, (unsigned)len);
}

void hs_abort(HttpStream *s) {
    if (!s) return;
    if (s->cs) { s->cs->aborted = 1; curl_multi_wakeup(s->cs->m); }
    else sceHttpAbortRequest(s->req);
}

void hs_close(HttpStream *s) {
    if (!s) return;
    if (s->cs) cs_free(s->cs);
    else close_request(s->conn, s->req);
    free(s);
}
