#ifndef NUVIO_FMP4_H
#define NUVIO_FMP4_H

/* Fragmented MP4 (ISO/IEC 14496-12), as used by HLS with EXT-X-MAP: the init
 * segment (moov) describes the tracks, media segments are moof + mdat pairs.
 * Samples come out like the TS demuxer's: H.264 as Annex B access units (with
 * SPS / PPS before keyframes), AAC with an ADTS header, times at 90 kHz. */
#include <stddef.h>
#include <stdint.h>

#define FMP4_MAX_TRACKS 8

typedef struct {
    uint32_t id;
    int video;                 /* 1 video, 0 audio, -1 other (subtitles, ...) */
    int kind;                  /* TS_ES_* */
    int encrypted;             /* encv / enca: DRM */
    uint32_t timescale;
    char lang[4];
    /* H.264 */
    int nal_len;               /* 1, 2 or 4 */
    uint8_t *ps;               /* SPS + PPS in Annex B, put before keyframes */
    size_t nps;
    int width, height;
    /* AAC */
    int aot, sr_index, channels, sample_rate;
    /* trex defaults */
    uint32_t def_dur, def_size, def_flags;
} Fmp4Track;

typedef struct {
    Fmp4Track trk[FMP4_MAX_TRACKS];
    int ntrk;
} Fmp4Init;

/* track: index into init->trk; key: sync sample. pts/dts: 90 kHz, wrapped to 33 bits like MPEG-TS. */
typedef void (*Fmp4SampleFn)(void *ud, int track, int64_t pts, int64_t dts, const uint8_t *data, size_t len, int key);

int fmp4_can_open_file(const uint8_t *p, size_t n, uint64_t total);
int fmp4_is_mp4(const uint8_t *p, size_t n);                    /* starts with an ISO BMFF box */
int fmp4_parse_init(Fmp4Init *init, const uint8_t *p, size_t n); /* 0 ok (found a moov) */
void fmp4_init_free(Fmp4Init *init);
/* every moof/mdat pair in the buffer; returns the number of samples delivered, -1 on a broken file */
int fmp4_parse_segment(const Fmp4Init *init, const uint8_t *p, size_t n, Fmp4SampleFn fn, void *ud);

/* ADTS header for one raw AAC frame of payload_len bytes */
void fmp4_adts_header(uint8_t out[7], int aot, int sr_index, int channels, size_t payload_len);

typedef struct {
    uint64_t offset;
    uint32_t size;
    double start, duration;
} Fmp4Ref;

int fmp4_parse_sidx(const uint8_t *data, size_t len, uint64_t file_off, Fmp4Ref **out);

#endif
