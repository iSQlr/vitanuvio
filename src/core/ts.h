#ifndef NUVIO_TS_H
#define NUVIO_TS_H

/* MPEG transport stream demuxer (ISO 13818-1): PAT/PMT, then PES packets of the
 * video and audio streams. Push bytes in any chunk size; whole PES packets come
 * out through the callback. */
#include <stddef.h>
#include <stdint.h>

enum { TS_ES_NONE, TS_ES_H264, TS_ES_HEVC, TS_ES_MPEG2V, TS_ES_AAC, TS_ES_MP3, TS_ES_AC3, TS_ES_EAC3, TS_ES_OTHER };
#define TS_MAX_AUDIO 8
#define TS_NO_PTS INT64_MIN

typedef struct {
    int pid;
    int kind;               /* TS_ES_* */
    char lang[4];           /* ISO 639-2, "" if not given */
} TsStream;

/* is_video: 1 video, 0 audio (track = index into audio[]). pts/dts: 90 kHz, TS_NO_PTS if absent. */
typedef void (*TsPesFn)(void *ud, int is_video, int track, int64_t pts, int64_t dts, const uint8_t *data, size_t len);

typedef struct { int pid, cc; uint8_t *buf; size_t len, cap, want; int64_t pts, dts; int started; } TsPes;

typedef struct {
    TsPesFn cb;
    void *ud;
    uint8_t carry[188];
    size_t ncarry;
    int pmt_pid;
    int have_pmt;
    TsStream video;
    TsStream audio[TS_MAX_AUDIO];
    int naudio;
    int audio_sel;          /* only this audio track's PES are assembled (-1 = all) */
    TsPes pes_v, pes_a[TS_MAX_AUDIO];
    uint64_t packets;
} TsDemux;

int ts_probe(const uint8_t *p, size_t n);   /* looks like TS: sync bytes 188 apart */
void ts_init(TsDemux *d, TsPesFn cb, void *ud);
void ts_feed(TsDemux *d, const uint8_t *p, size_t n);
void ts_flush(TsDemux *d);                  /* emit buffered PES (end of stream / segment) */
void ts_discard(TsDemux *d);                /* drop partial packets (after a seek); keeps the PMT */
void ts_free(TsDemux *d);

/* 33-bit timestamp difference a - b, taking wrap-around into account */
int64_t ts_diff(int64_t a, int64_t b);

#endif
