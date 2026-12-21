#ifndef NUVIO_COMMON_H
#define NUVIO_COMMON_H

#include <stddef.h>
#include <stdint.h>

#define APP_NAME     "VitaNuvio"
#define APP_VERSION  "1.0.0"
#define USER_AGENT   "VitaNuvio/1.0 (PlayStation Vita)"

#ifndef DATA_DIR
#define DATA_DIR "ux0:data/NuvioVita"
#endif

#define ARRAY_LEN(a) ((int)(sizeof(a) / sizeof((a)[0])))
#define CLAMP(v, lo, hi) ((v) < (lo) ? (lo) : ((v) > (hi) ? (hi) : (v)))

char *xstrdup(const char *s);               /* NULL-safe strdup (NULL -> NULL) */
char *xstrndup(const char *s, size_t n);
char *str_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int str_icontains(const char *hay, const char *needle);
int str_starts_with(const char *s, const char *prefix);
int str_ends_with(const char *s, const char *suffix);
/* Percent-encode like JS encodeURIComponent, but keeps ':' (Stremio ids). */
char *url_encode_component(const char *s, int keep_colon);
uint64_t now_ms(void);      /* monotonic */
uint64_t epoch_ms(void);    /* wall clock, ms since 1970 */

/* Growable string buffer */
typedef struct {
    char *s;
    size_t len, cap;
} StrBuf;
void sb_append(StrBuf *b, const char *str);
void sb_printf(StrBuf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void sb_free(StrBuf *b);
void format_time(char *out, size_t n, uint64_t ms);  /* h:mm:ss or m:ss */

/* Timezone handling */
typedef enum { TZ_UTC, TZ_SAST, TZ_LOCAL } TimeZone;
TimeZone tz_from_string(const char *s);
const char *tz_name(TimeZone tz);
uint64_t tz_convert(uint64_t utc_ms, TimeZone tz);
void format_time_tz(char *out, size_t n, uint64_t utc_ms, TimeZone tz, int show_zone);
void format_date_tz(char *out, size_t n, uint64_t utc_ms, TimeZone tz);

/* File helpers */
char *file_read_all(const char *path, size_t *len_out);
int file_write_all(const char *path, const void *data, size_t len); /* atomic-ish */
void ensure_dir(const char *path);
/* Playback log (DATA_DIR/playback.log), to send when a stream won't play. reset: start a new log. */
void vn_plog_reset(void);
void vn_plog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#endif
