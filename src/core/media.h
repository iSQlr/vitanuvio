#ifndef NUVIO_MEDIA_H
#define NUVIO_MEDIA_H

/* A demuxed media source for HLS and DASH manifests and plain MPEG-TS over HTTP.
 * A background thread downloads (and decrypts) segments, demuxes them and
 * queues compressed packets: H.264 access units and single audio frames, each
 * stamped with its presentation time in milliseconds from the start. */
#include "ts.h"
#include <stddef.h>
#include <stdint.h>

enum { MS_HLS = 1, MS_TS = 2, MS_DASH = 3 };

typedef struct {
    int64_t t_ms;           /* presentation time */
    uint8_t *data;
    size_t len;
    int gen;                /* bumps on every seek / track change: drop older packets */
    int preroll;            /* before the seek target: decode, don't show / play */
    int key;                /* video: contains an IDR */
} MPacket;

typedef struct {
    int kind;               /* MS_HLS / MS_DASH / MS_TS */
    int live;               /* live HLS: no duration, no seeking */
    int vkind;              /* TS_ES_* of the video, TS_ES_NONE until known */
    int width, height, bit_depth, profile, ref_frames;
    int naudio, audio_sel;
    struct { int kind; char lang[4]; int sample_rate, channels; } audio[TS_MAX_AUDIO];
    char variant[64];       /* "1280x720, 2.5 Mbit/s" for HLS */
    int var_h;              /* its height, 0 unknown */
    int auto_q;             /* automatic quality (switches with the connection) */
    int bitrate_kbps;        /* advertised stream bitrate or measured segment rate */
    int bw_kbps;            /* measured download speed, 0 not yet */
} MsInfo;

typedef struct MediaSrc MediaSrc;

/* Blocking: fetches the playlist (or the start of the TS) and starts the download thread.
 * max_h: tallest manifest variant to choose, fixed; 0 = automatic (up to 720p, adapting to the connection). Returns NULL with a reason in err; *not_media is set
 * when the URL is neither a supported manifest nor TS (so the caller can try another player). */
MediaSrc *ms_open(const char *url, char **hdr_names, char **hdr_values, int nhdr, int max_h,
                  char *err, int errlen, int *not_media);
void ms_info(MediaSrc *m, MsInfo *out);
uint64_t ms_duration_ms(MediaSrc *m);    /* 0 when unknown / live */
int ms_gen(MediaSrc *m);
/* HLS and DASH quality options. Choices include Auto at index 0. */
int ms_quality_count(MediaSrc *m);
int ms_quality_current(MediaSrc *m);
int ms_quality_label(MediaSrc *m, int choice, char *out, size_t outlen);
int ms_quality_select(MediaSrc *m, int choice, uint64_t position_ms); /* 1 if already selected, 0 if a switch is queued */
int ms_quality_auto_step_down(MediaSrc *m, uint64_t position_ms);

/* 1 got a packet, 0 nothing yet, -1 end of stream, -2 error (see ms_error) */
int ms_pop_video(MediaSrc *m, MPacket *out, int wait_ms);
int ms_pop_audio(MediaSrc *m, MPacket *out, int wait_ms);
void ms_packet_free(MPacket *p);

void ms_seek(MediaSrc *m, uint64_t ms);
void ms_select_audio(MediaSrc *m, int track);
int ms_queue_full(MediaSrc *m);
int ms_waiting(MediaSrc *m);             /* the queues ran dry and more is still coming */
int64_t ms_buffered_until(MediaSrc *m);  /* latest queued time, ms */
const char *ms_error(MediaSrc *m);
void ms_close(MediaSrc *m);              /* stops the thread and frees everything */

/* Quick check from the URL alone: HLS or DASH manifest path or format hint. */
int ms_url_is_manifest(const char *url);

#endif
