#ifndef NUVIO_HLS_H
#define NUVIO_HLS_H

/* HTTP Live Streaming playlists (RFC 8216): master playlists list the variants
 * (qualities), media playlists list the segments of one variant. */
#include <stdint.h>

typedef struct {
    char *url;
    int bandwidth;          /* bits per second, 0 if not given */
    int width, height;      /* 0 if not given */
    char *codecs;           /* "avc1.4d401f,mp4a.40.2" or NULL */
    char *audio_group;      /* AUDIO="..." or NULL */
} HlsVariant;

enum { HLS_KEY_NONE, HLS_KEY_AES128, HLS_KEY_OTHER };

typedef struct {
    char *url;
    double start, duration;   /* seconds from the start of the playlist */
    int64_t br_off, br_len;   /* byte range, br_len < 0 = whole resource */
    int key_method;           /* HLS_KEY_* */
    char *key_url;            /* AES-128 key, NULL when none */
    uint8_t iv[16];           /* explicit IV, or the media sequence number */
    int discontinuity;        /* timestamps restart here */
    int64_t pts_offset;       /* DASH media time to playback time, in 90 kHz ticks */
    int64_t seq;              /* media sequence number */
    char *map_url;            /* fMP4 init segment (EXT-X-MAP), NULL for TS */
    int64_t map_off, map_len; /* its byte range, map_len < 0 = whole resource */
} HlsSegment;

typedef struct {
    HlsSegment *seg;
    int nseg;
    double total, target;     /* seconds */
    int endlist;              /* VOD (or finished live): no more segments will come */
    int64_t media_seq;
    int fmp4;                 /* EXT-X-MAP: fragmented MP4 segments */
} HlsMedia;

int hls_is_playlist(const char *text);        /* starts with #EXTM3U */
int hls_is_master(const char *text);          /* has #EXT-X-STREAM-INF */

/* Returns the number of variants (0 = none), *out is allocated. */
int hls_parse_master(const char *text, const char *base_url, HlsVariant **out);
void hls_variants_free(HlsVariant *v, int n);

/* EXT-X-MEDIA TYPE=AUDIO: audio kept in its own playlist (uri), or muxed into the variant (uri NULL) */
typedef struct {
    char *group, *name, *lang, *uri;
    int is_default;
} HlsRendition;
int hls_parse_audio(const char *text, const char *base_url, HlsRendition **out);   /* count */
void hls_renditions_free(HlsRendition *r, int n);
/* The variant to play: H.264 only, the sharpest no taller than max_h (else the smallest). -1 if none */
int hls_pick_variant(const HlsVariant *v, int n, int max_h);

/* Adaptive quality. The variants the player may switch between once `chosen` plays: H.264 with a
 * picture, the same audio group (so separate-audio playlists stay valid), lowest bitrate first.
 * Returns the count written to idx. */
int hls_upgrade_ready(int *votes, int *target, int want, int live, int buffered);
int hls_abr_candidates(const HlsVariant *v, int n, int chosen, int *idx, int max);
/* Of those, the best no taller than max_h and (cap_kbps > 0) no more than cap_kbps; else the lowest.
 * Returns a variant index. */
int hls_abr_pick(const HlsVariant *v, const int *idx, int nidx, int max_h, int cap_kbps);
int hls_abr_start(const HlsVariant *v, const int *idx, int nidx, int max_h, int cap_kbps);
/* Keep an automatic pick at or below a ceiling in the bitrate-sorted candidate list. */
int hls_abr_limit(const int *idx, int nidx, int variant, int max_idx);

int hls_parse_media(const char *text, const char *base_url, HlsMedia *out);   /* 0 ok */
void hls_media_free(HlsMedia *m);
int hls_segment_at(const HlsMedia *m, double sec);   /* segment index holding that time */

/* Resolve a playlist reference against the playlist's URL. */
char *hls_resolve(const char *base, const char *ref);

#endif
