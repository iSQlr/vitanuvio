#include "common.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#ifdef __vita__
#include <psp2/io/stat.h>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/processmgr.h>
#endif

char *xstrdup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    char *r = malloc(n + 1);
    if (r) memcpy(r, s, n + 1);
    return r;
}

char *xstrndup(const char *s, size_t n) {
    if (!s) return NULL;
    char *r = malloc(n + 1);
    if (!r) return NULL;
    memcpy(r, s, n);
    r[n] = '\0';
    return r;
}

char *str_printf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) return NULL;
    char *r = malloc((size_t)n + 1);
    if (!r) return NULL;
    va_start(ap, fmt);
    vsnprintf(r, (size_t)n + 1, fmt, ap);
    va_end(ap);
    return r;
}

int str_icontains(const char *hay, const char *needle) {
    if (!hay || !needle) return 0;
    size_t nl = strlen(needle);
    if (nl == 0) return 1;
    for (; *hay; hay++) {
        size_t i = 0;
        while (i < nl && hay[i] &&
               tolower((unsigned char)hay[i]) == tolower((unsigned char)needle[i]))
            i++;
        if (i == nl) return 1;
    }
    return 0;
}

int str_starts_with(const char *s, const char *prefix) {
    if (!s || !prefix) return 0;
    return strncmp(s, prefix, strlen(prefix)) == 0;
}

int str_ends_with(const char *s, const char *suffix) {
    if (!s || !suffix) return 0;
    size_t a = strlen(s), b = strlen(suffix);
    return a >= b && strcmp(s + a - b, suffix) == 0;
}

char *url_encode_component(const char *s, int keep_colon) {
    static const char hex[] = "0123456789ABCDEF";
    if (!s) return xstrdup("");
    size_t n = strlen(s);
    char *out = malloc(n * 3 + 1);
    if (!out) return NULL;
    char *o = out;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        unsigned char c = *p;
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '!' || c == '~' ||
            c == '*' || c == '\'' || c == '(' || c == ')' || (keep_colon && c == ':')) {
            *o++ = (char)c;
        } else {
            *o++ = '%';
            *o++ = hex[c >> 4];
            *o++ = hex[c & 15];
        }
    }
    *o = '\0';
    return out;
}

uint64_t now_ms(void) {
#ifdef __vita__
    return sceKernelGetProcessTimeWide() / 1000ULL;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
#endif
}

uint64_t epoch_ms(void) {
    time_t t = time(NULL);
    return t > 0 ? (uint64_t)t * 1000ULL : 0;
}

void sb_append(StrBuf *b, const char *str) {
    if (!str) return;
    size_t l = strlen(str);
    if (b->len + l + 1 > b->cap) {
        size_t nc = (b->cap ? b->cap : 256);
        while (nc < b->len + l + 1) nc *= 2;
        char *ns = realloc(b->s, nc);
        if (!ns) return;
        b->s = ns;
        b->cap = nc;
    }
    memcpy(b->s + b->len, str, l + 1);
    b->len += l;
}

void sb_printf(StrBuf *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    char *tmp = malloc((size_t)n + 1);
    if (!tmp) return;
    va_start(ap, fmt);
    vsnprintf(tmp, (size_t)n + 1, fmt, ap);
    va_end(ap);
    sb_append(b, tmp);
    free(tmp);
}

void sb_free(StrBuf *b) {
    free(b->s);
    b->s = NULL;
    b->len = b->cap = 0;
}

void format_time(char *out, size_t n, uint64_t ms) {
    uint64_t s = ms / 1000;
    unsigned h = (unsigned)(s / 3600), m = (unsigned)((s / 60) % 60), sec = (unsigned)(s % 60);
    if (h) snprintf(out, n, "%u:%02u:%02u", h, m, sec);
    else snprintf(out, n, "%u:%02u", m, sec);
}

/* Timezone handling */
TimeZone tz_from_string(const char *s) {
    if (!s) return TZ_SAST;  /* Default to SAST for South Africa */
    if (!strcmp(s, "utc")) return TZ_UTC;
    if (!strcmp(s, "sast")) return TZ_SAST;
    if (!strcmp(s, "local")) return TZ_LOCAL;
    return TZ_SAST;
}

const char *tz_name(TimeZone tz) {
    switch (tz) {
        case TZ_UTC: return "UTC";
        case TZ_SAST: return "SAST";
        case TZ_LOCAL: return "Local";
    }
    return "SAST";
}

/* SAST is UTC+2 year-round (no DST) */
static int tz_offset_sec(TimeZone tz) {
    switch (tz) {
        case TZ_UTC: return 0;
        case TZ_SAST: return 2 * 3600;
        case TZ_LOCAL: {
            time_t now = time(NULL);
            struct tm local_tm, gmt_tm;
            localtime_r(&now, &local_tm);
            gmtime_r(&now, &gmt_tm);
            time_t local_secs = mktime(&local_tm);
            time_t gmt_secs = mktime(&gmt_tm);
            return (int)(local_secs - gmt_secs);
        }
    }
    return 2 * 3600;
}

uint64_t tz_convert(uint64_t utc_ms, TimeZone tz) {
    int offset = tz_offset_sec(tz);
    if (offset >= 0) return utc_ms + (uint64_t)offset * 1000;
    return utc_ms - (uint64_t)(-offset) * 1000;
}

void format_time_tz(char *out, size_t n, uint64_t utc_ms, TimeZone tz, int show_zone) {
    uint64_t local_ms = tz_convert(utc_ms, tz);
    time_t t = (time_t)(local_ms / 1000);
    struct tm tm;
#ifdef __vita__
    gmtime_r(&t, &tm);  /* We already applied offset */
#else
    gmtime_r(&t, &tm);
#endif
    char zone_suffix[8] = "";
    if (show_zone) {
        snprintf(zone_suffix, sizeof zone_suffix, " %s", tz_name(tz));
    }
    snprintf(out, n, "%02d:%02d%s", tm.tm_hour, tm.tm_min, zone_suffix);
}

void format_date_tz(char *out, size_t n, uint64_t utc_ms, TimeZone tz) {
    uint64_t local_ms = tz_convert(utc_ms, tz);
    time_t t = (time_t)(local_ms / 1000);
    struct tm tm;
#ifdef __vita__
    gmtime_r(&t, &tm);
#else
    gmtime_r(&t, &tm);
#endif
    snprintf(out, n, "%04d-%02d-%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
}

char *file_read_all(const char *path, size_t *len_out) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz < 0 || sz > 16 * 1024 * 1024) { fclose(f); return NULL; }
    fseek(f, 0, SEEK_SET);
    char *buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[rd] = '\0';
    if (len_out) *len_out = rd;
    return buf;
}

int file_write_all(const char *path, const void *data, size_t len) {
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return -1;
    size_t w = fwrite(data, 1, len, f);
    int ok = (w == len) && fflush(f) == 0;
    fclose(f);
    if (!ok) { remove(tmp); return -1; }
    remove(path);
    if (rename(tmp, path) != 0) return -1;
    return 0;
}

void ensure_dir(const char *path) {
#ifdef __vita__
    sceIoMkdir(path, 0777);
#else
    mkdir(path, 0777);
#endif
}

#ifdef DATA_DIR
static uint64_t g_plog_t0;

void vn_plog_reset(void) {
    ensure_dir(DATA_DIR);
    /* Vita rename does not replace an existing destination. Keep the last
     * three attempts so opening a different source preserves diagnostics. */
    const char *logs[] = { DATA_DIR "/playback.log", DATA_DIR "/playback-1.log",
                           DATA_DIR "/playback-2.log", DATA_DIR "/playback-3.log" };
    for (int i = 3; i > 0; --i) {
        FILE *old = fopen(logs[i - 1], "r");
        if (!old) continue;
        fclose(old);
        remove(logs[i]);
        if (rename(logs[i - 1], logs[i]) != 0) break;
    }
    FILE *f = fopen(DATA_DIR "/playback.log", "w");
    if (f) fclose(f);
    g_plog_t0 = now_ms();
}

void vn_plog(const char *fmt, ...) {
    FILE *f = fopen(DATA_DIR "/playback.log", "a");
    if (!f) return;
    fprintf(f, "[%6.2f] ", (double)(now_ms() - g_plog_t0) / 1000.0);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}
#else
void vn_plog_reset(void) {}
void vn_plog(const char *fmt, ...) { (void)fmt; }
#endif
