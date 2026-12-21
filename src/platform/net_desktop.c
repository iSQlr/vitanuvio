/* Desktop networking (preview build): libcurl. Lets the desktop build load real
 * add-on catalogs, metadata and artwork so screenshots match the device. The
 * streaming GET is here too, so the HLS / TS source can be tested on the desktop. */
#include "../core/net.h"
#include "../core/common.h"

#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <inttypes.h>
#include <string.h>
#include <strings.h>

typedef struct {
    char *buf;
    size_t len, cap, max;
    int too_big;
} Sink;

static size_t on_data(char *p, size_t sz, size_t n, void *ud) {
    Sink *s = ud;
    size_t add = sz * n;
    if (s->len + add + 1 > s->max) { s->too_big = 1; return 0; }
    if (s->len + add + 1 > s->cap) {
        size_t nc = s->cap ? s->cap * 2 : 65536;
        while (nc < s->len + add + 1) nc *= 2;
        char *nb = realloc(s->buf, nc);
        if (!nb) return 0;
        s->buf = nb;
        s->cap = nc;
    }
    memcpy(s->buf + s->len, p, add);
    s->len += add;
    s->buf[s->len] = '\0';
    return add;
}

int net_init(void) {
    return curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK ? 0 : -1;
}

void net_fini(void) {
    curl_global_cleanup();
}

int net_is_connected(void) { return 1; }
int net_is_wifi(void) { return 0; }

static int request(const char *method, const char *url, const HttpHeader *hdrs, int nhdrs, int verified,
                 const char *body, size_t body_len, char **out, size_t *out_len, size_t max_len) {
    *out = NULL;
    if (out_len) *out_len = 0;
    CURL *c = curl_easy_init();
    if (!c) return -1;
    Sink s = { 0 };
    s.max = max_len + 1;
    struct curl_slist *list = NULL;
    for (int i = 0; i < nhdrs; i++) {
        if (!hdrs[i].name || !hdrs[i].value) continue;
        char *h = str_printf("%s: %s", hdrs[i].name, hdrs[i].value);
        if (h) { list = curl_slist_append(list, h); free(h); }
    }
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_USERAGENT, USER_AGENT);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, verified ? 0L : 1L);
    if (verified) curl_easy_setopt(c, CURLOPT_PROTOCOLS, (long)CURLPROTO_HTTPS);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 40L);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, on_data);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &s);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    if (list) curl_easy_setopt(c, CURLOPT_HTTPHEADER, list);
    if (method && strcmp(method, "GET") != 0) {
        curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, method);
        curl_easy_setopt(c, CURLOPT_POSTFIELDS, body ? body : "");
        curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)(body ? body_len : 0));
    }
    CURLcode rc = curl_easy_perform(c);
    long status = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(list);
    curl_easy_cleanup(c);
    if (rc != CURLE_OK || s.too_big) {
        free(s.buf);
        return s.too_big ? -2 : -1;
    }
    if (!s.buf) s.buf = xstrdup("");
    *out = s.buf;
    if (out_len) *out_len = s.len;
    return (int)status;
}

int http_request(const char *method, const char *url, const HttpHeader *hdrs, int nhdrs,
                 const char *body, size_t body_len, char **out, size_t *out_len, size_t max_len) {
    return request(method, url, hdrs, nhdrs, 0, body, body_len, out, out_len, max_len);
}

int http_request_verified(const char *method, const char *url, const HttpHeader *hdrs, int nhdrs,
                          const char *body, size_t body_len, char **out, size_t *out_len, size_t max_len) {
    return request(method, url, hdrs, nhdrs, 1, body, body_len, out, out_len, max_len);
}

int http_get(const char *url, const HttpHeader *hdrs, int nhdrs, char **out, size_t *out_len, size_t max_len) {
    return http_request("GET", url, hdrs, nhdrs, NULL, 0, out, out_len, max_len);
}

/* Streaming GET, as on the Vita (net_vita.c): curl's multi interface in pull mode. The
 * desktop build has no video decoder, but the HLS / TS source runs here for testing. */
static struct curl_slist *curl_headers(const HttpHeader *hdrs, int nhdrs, const char *range) {
    struct curl_slist *list = NULL;
    for (int i = 0; i < nhdrs; i++) {
        if (!hdrs[i].name || !hdrs[i].value) continue;
        char *h = str_printf("%s: %s", hdrs[i].name, hdrs[i].value);
        if (h) { list = curl_slist_append(list, h); free(h); }
    }
    if (range) { char *h = str_printf("Range: %s", range); if (h) { list = curl_slist_append(list, h); free(h); } }
    return list;
}

static void curl_common(CURL *e, const char *url, struct curl_slist *h) {
    curl_easy_setopt(e, CURLOPT_URL, url);
    curl_easy_setopt(e, CURLOPT_USERAGENT, USER_AGENT);
    curl_easy_setopt(e, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(e, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(e, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(e, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(e, CURLOPT_LOW_SPEED_TIME, 30L);
    if (h) curl_easy_setopt(e, CURLOPT_HTTPHEADER, h);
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

static void cs_pump(CurlStream *s, int timeout_ms) {
    int running = 0;
    curl_multi_perform(s->m, &running);
    int left;
    CURLMsg *msg;
    while ((msg = curl_multi_info_read(s->m, &left)))
        if (msg->msg == CURLMSG_DONE) { s->done = 1; s->res = msg->data.result; }
    if (!s->done && running) curl_multi_poll(s->m, NULL, 0, timeout_ms, NULL);
    else if (!running && !s->done) s->done = 1;
}

static void cs_free(CurlStream *s) {
    if (s->m && s->e) curl_multi_remove_handle(s->m, s->e);
    if (s->e) curl_easy_cleanup(s->e);
    if (s->m) curl_multi_cleanup(s->m);
    curl_slist_free_all(s->h);
    free(s->buf);
    free(s);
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
    curl_easy_setopt(s->e, CURLOPT_ACCEPT_ENCODING, NULL);   /* byte ranges must be raw */
    curl_easy_setopt(s->e, CURLOPT_WRITEFUNCTION, cs_write);
    curl_easy_setopt(s->e, CURLOPT_WRITEDATA, s);
    curl_easy_setopt(s->e, CURLOPT_HEADERFUNCTION, cs_header);
    curl_easy_setopt(s->e, CURLOPT_HEADERDATA, s);
    curl_multi_add_handle(s->m, s->e);
    uint64_t until = now_ms() + 30000;
    while (!s->headers_done && !s->done && !s->aborted && now_ms() < until) cs_pump(s, 200);
    long code = 0;
    curl_easy_getinfo(s->e, CURLINFO_RESPONSE_CODE, &code);
    if (code != 200 && code != 206) {
        *status_out = code > 0 ? (int)code : (s->done ? -1000 - (int)s->res : -1);
        cs_free(s);
        return NULL;
    }
    *status_out = (int)code;
    if (code == 206) {
        *start_out = s->have_cr ? s->cr_start : offset;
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
        if (s->paused) { s->paused = 0; curl_easy_pause(s->e, CURLPAUSE_CONT); }
        cs_pump(s, 100);
    }
}

struct HttpStream { CurlStream *cs; };

HttpStream *hs_open(const char *url, const HttpHeader *hdrs, int nhdrs, uint64_t offset,
                    int *status_out, uint64_t *total_out, uint64_t *start_out) {
    *status_out = 0;
    *total_out = *start_out = 0;
    CurlStream *cs = cs_open(url, hdrs, nhdrs, offset, status_out, total_out, start_out);
    if (!cs) return NULL;
    HttpStream *hs = calloc(1, sizeof *hs);
    if (!hs) { cs_free(cs); return NULL; }
    hs->cs = cs;
    return hs;
}
int hs_read(HttpStream *s, void *buf, size_t len) { return s ? cs_read(s->cs, buf, len > 0x7FFFFFFF ? 0x7FFFFFFF : len) : -1; }
void hs_abort(HttpStream *s) { if (s) { s->cs->aborted = 1; curl_multi_wakeup(s->cs->m); } }
void hs_close(HttpStream *s) { if (s) { cs_free(s->cs); free(s); } }
