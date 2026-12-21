/* HLS / DASH / MPEG-TS media source: playlist handling, segment download with AES-128,
 * demuxing, timestamps and the packet queues the player's decoders read from. */
#include "media.h"
#include "aes128.h"
#include "common.h"
#include "dash.h"
#include "es.h"
#include "fmp4.h"
#include "hls.h"
#include "net.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#ifdef __vita__
#include <psp2/kernel/cpu.h>
#include <psp2/kernel/threadmgr.h>
static void nap_ms(int ms) { sceKernelDelayThread((SceUInt)ms * 1000); }
#else
#include <unistd.h>
static void nap_ms(int ms) { usleep((useconds_t)ms * 1000); }
#endif

#define VQ_BYTES   (6 * 1024 * 1024)   /* compressed video queued ahead (~30-60 s at 540p) */
#define VQ_COUNT   1500
#define AQ_COUNT   3000                /* audio frames (~60 s) */
#define CHUNK      (64 * 1024)
#define PLAYLIST_MAX (8 * 1024 * 1024)
#define MAX_HDR    16
#define ABR_MAX_H  480                 /* automatic quality: up to 480p (the Vita's own decoder) */
#define ABR_START_KBPS 2000            /* first variant: quick to start on the Vita's Wi-Fi; adapts from there */
#define ABR_MAX_CAND 32


/* how one stream's segments are read: MPEG-TS straight into the demuxer, fMP4 and
 * packed audio (ID3 + ADTS) buffered whole, then parsed */
typedef struct {
    MediaSrc *m;
    int alt;                   /* 1: the separate audio playlist */
    int mode;                  /* 0 not known yet, 1 TS, 2 buffered */
    uint8_t *buf;
    size_t len, cap;
    Fmp4Init init;
    char *init_url;
    int64_t init_off;
    int have_init;
    int64_t pts_offset;
    int64_t expect;            /* DASH: this segment's start in the fMP4 reader's (33-bit) time, unwrapped */
} SegState;

typedef struct QNode { MPacket p; struct QNode *next; } QNode;
typedef struct { QNode *head, *tail; int count; size_t bytes; } Queue;

struct MediaSrc {
    pthread_mutex_t mu;
    pthread_cond_t cv;         /* the worker waits here for room / a request */
    pthread_t thr;
    int thr_ok, quit;
    char *url;
    HttpHeader hdr[MAX_HDR];
    int nhdr;
    MsInfo info;

    DashMpd *mpd;
    double dash_origin;
    int *dash_video;
    int dash_audio[TS_MAX_AUDIO];

    /* segmented streams */
    char *media_url;
    HlsMedia pl;
    int seg;                   /* next segment to download */
    int fetch_error_status;
    pthread_t next_thread;
    HttpStream *next_stream;
    char *next_url;
    uint8_t *next_buf;
    size_t next_len;
    int64_t next_seq;
    int next_active, next_failed, take_next, next_audio;
    uint64_t next_total, next_started, video_started;
    int abr_height;
    int64_t last_seq;
    char *key_url;
    uint8_t key[16];

    /* qualities (master playlists) */
    HlsVariant *vars;
    int nvars, cur_var;
    int cand[ABR_MAX_CAND], ncand;
    int abr;                   /* automatic: switch with the measured speed */
    int abr_max_idx;           /* automatic quality ceiling after decoder pressure, candidate index */
    int steady, upgrade_target;
    int bw_kbps;               /* measured download speed (smoothed) */
    uint64_t blocked_ms;       /* time spent waiting for queue room (says nothing about the network) */
    uint8_t *fetch_buf;
    uint64_t fetched;          /* bytes downloaded */
    unsigned seg_logged;       /* segment timings written to playback.log */

    /* audio in its own playlist (EXT-X-MEDIA TYPE=AUDIO with a URI) */
    HlsRendition *rend;
    int nrend;
    int alt_on;
    HlsMedia apl;
    char *amedia_url;
    int aseg;
    int64_t alast_seq;
    int a_started;
    TsDemux adm;
    SegState sst[2];           /* 0 main, 1 separate audio */

    /* plain TS */
    uint64_t total;
    int64_t first_pts;
    uint64_t dur_ms;
    uint64_t ts_off;           /* next byte to download */

    /* shared state (mu) */
    Queue qv, qa;
    int eof, failed;
    char err[256];
    int gen;
    int64_t seek_req;          /* -1 none */
    int audio_req;             /* -1 none */
    int quality_req;           /* -1 none, -2 automatic, else a variant index */
    uint64_t quality_pos;
    int quality_sel;           /* UI choice index, guarded by mu */
    int64_t buffered_until, video_until, audio_until;
    HttpStream *cur;           /* the download in progress, so a seek / close can abort it */

    /* worker-only */
    TsDemux dmx;
    int64_t base_pts, base_ms;
    int have_base;
    int64_t target_ms;         /* packets before this are pre-roll */
    int need_idr;
    int64_t vt_last, at_last;
    int audio_fraction, fraction_rate;
    int64_t dur_ms_cached;
};

static void abort_cur(MediaSrc *m);
static int segment_playlist(MediaSrc *m, const char *url, int rep, HlsMedia *out);
static void dash_reload(MediaSrc *m);

/* ------------------------------------------------------------------ queues */

static void q_push(Queue *q, QNode *n) {
    n->next = NULL;
    if (q->tail) q->tail->next = n; else q->head = n;
    q->tail = n;
    q->count++;
    q->bytes += n->p.len;
}

static QNode *q_pop(Queue *q) {
    QNode *n = q->head;
    if (!n) return NULL;
    q->head = n->next;
    if (!q->head) q->tail = NULL;
    q->count--;
    q->bytes -= n->p.len;
    return n;
}

static void q_clear(Queue *q) {
    QNode *n;
    while ((n = q_pop(q))) { free(n->p.data); free(n); }
}

void ms_packet_free(MPacket *p) { if (p) { free(p->data); p->data = NULL; p->len = 0; } }

static void push_packet(MediaSrc *m, int video, int64_t t, const uint8_t *data, size_t len, int key) {
    QNode *n = malloc(sizeof *n);
    if (!n) return;
    n->p.data = malloc(len ? len : 1);
    if (!n->p.data) { free(n); return; }
    memcpy(n->p.data, data, len);
    n->p.len = len;
    n->p.t_ms = t;
    n->p.key = key;
    pthread_mutex_lock(&m->mu);
    if (m->seek_req >= 0 || m->audio_req >= 0 || m->quality_req != -1) {   /* stale: queued state is about to flush */
        pthread_mutex_unlock(&m->mu);
        free(n->p.data);
        free(n);
        return;
    }
    n->p.gen = m->gen;
    n->p.preroll = t < m->target_ms - 5;
    q_push(video ? &m->qv : &m->qa, n);
    if (!video && t > m->audio_until) m->audio_until = t;
    if (video && t > m->video_until) m->video_until = t;
    if (t > m->buffered_until) m->buffered_until = t;
    pthread_mutex_unlock(&m->mu);
}

/* ------------------------------------------------------------------ demux callback */

static int64_t to_ms(MediaSrc *m, int64_t pts) {
    if (m->mpd) return pts / 90;
    if (!m->have_base) { m->base_pts = pts; m->have_base = 1; }
    return m->base_ms + ts_diff(pts, m->base_pts) / 90;
}

static int ac3_frame_size(const uint8_t *data, size_t len, int *rate) {
    static const int rates[] = { 48000, 44100, 32000 };
    static const int bitrates[] = { 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224,
                                    256, 320, 384, 448, 512, 576, 640 };
    if (len < 7 || data[0] != 0x0B || data[1] != 0x77 || (data[5] >> 3) > 10) return 0;
    int code = data[4] & 63, index = data[4] >> 6;
    if (index >= 3 || code >= 38) return 0;
    *rate = rates[index];
    int kbps = bitrates[code / 2];
    if (index == 1) return 2 * (kbps * 320 / 147 + (code & 1));
    return kbps * (index == 0 ? 4 : 6);
}

/* one PES / sample of a known kind: video access units, or audio split into frames */
static void deliver(MediaSrc *m, int is_video, int kind, int track, int64_t pts, int64_t dts, const uint8_t *data, size_t len) {
    int64_t ts = pts != TS_NO_PTS ? pts : dts;
    if (is_video) {
        if (m->info.vkind == TS_ES_NONE) {
            pthread_mutex_lock(&m->mu);
            m->info.vkind = kind;
            pthread_mutex_unlock(&m->mu);
        }
        if (kind != TS_ES_H264) return;   /* the player reports the codec */
        int64_t t = ts != TS_NO_PTS ? to_ms(m, ts) : m->vt_last + 33;
        m->vt_last = t;
        int key = h264_has_idr(data, len);
        if (!m->info.profile) {
            H264Sps sps;
            if (h264_find_sps(data, len, &sps) == 0) {
                pthread_mutex_lock(&m->mu);
                m->info.width = sps.width;
                m->info.height = sps.height;
                m->info.bit_depth = sps.bit_depth;
                m->info.profile = sps.profile;
                m->info.ref_frames = sps.ref_frames;
                pthread_mutex_unlock(&m->mu);
            }
        }
        if (m->need_idr) {
            if (!key) return;   /* the decoder needs a keyframe to start from */
            m->need_idr = 0;
        }
        push_packet(m, 1, t, data, len, key);
        return;
    }
    /* audio: one queue entry per frame */
    if (track < 0 || track >= TS_MAX_AUDIO) return;
    if (ts == TS_NO_PTS && !m->have_base) return;
    int64_t t = ts != TS_NO_PTS ? to_ms(m, ts) : m->at_last;
    if (ts != TS_NO_PTS) m->audio_fraction = 0;
    size_t off = 0;
    while (off + 4 <= len) {
        int flen = 0, sr = 0, ch = 0, samples = 0;
        if (kind == TS_ES_AAC) {
            AdtsHeader h;
            if (adts_parse(data + off, len - off, &h) < 0) { off++; continue; }
            flen = h.frame_len; sr = h.sample_rate; ch = h.channels; samples = 1024;
        } else if (kind == TS_ES_MP3) {
            MpaHeader h;
            if (mpa_parse(data + off, len - off, &h) < 0) { off++; continue; }
            flen = h.frame_len; sr = h.sample_rate; ch = h.channels; samples = h.samples;
        } else if (kind == TS_ES_AC3) {
            flen = ac3_frame_size(data + off, len - off, &sr);
            if (!flen) { off++; continue; }
            samples = 1536;
        } else {
            return;
        }
        if (off + (size_t)flen > len) break;
        if (m->info.audio[track].sample_rate != sr || m->info.audio[track].channels != ch || m->info.audio[track].kind != kind) {
            pthread_mutex_lock(&m->mu);
            m->info.audio[track].sample_rate = sr;
            m->info.audio[track].channels = ch;
            m->info.audio[track].kind = kind;
            pthread_mutex_unlock(&m->mu);
        }
        push_packet(m, 0, t, data + off, (size_t)flen, 0);
        /* Carry fractional milliseconds instead of losing 1/3 ms per AAC frame. */
        int rate = sr ? sr : 48000;
        if (rate != m->fraction_rate) { m->audio_fraction = 0; m->fraction_rate = rate; }
        int ticks = samples * 1000 + m->audio_fraction;
        t += ticks / rate;
        m->audio_fraction = ticks % rate;
        off += (size_t)flen;
    }
    m->at_last = t;
}

static void on_pes(void *ud, int is_video, int track, int64_t pts, int64_t dts, const uint8_t *data, size_t len) {
    MediaSrc *m = ud;
    if (is_video) { deliver(m, 1, m->dmx.video.kind, 0, pts, dts, data, len); return; }
    if (m->alt_on) return;   /* sound comes from the separate audio playlist */
    deliver(m, 0, track < m->dmx.naudio ? m->dmx.audio[track].kind : TS_ES_NONE, track, pts, dts, data, len);
}

static void on_alt_pes(void *ud, int is_video, int track, int64_t pts, int64_t dts, const uint8_t *data, size_t len) {
    MediaSrc *m = ud;
    if (is_video) return;
    deliver(m, 0, track < m->adm.naudio ? m->adm.audio[track].kind : TS_ES_NONE, m->info.audio_sel, pts, dts, data, len);
}

static int audio_index(const Fmp4Init *in, int ti) {
    int k = 0;
    for (int i = 0; i < ti; i++) if (in->trk[i].video == 0) k++;
    return k;
}

/* v (a 33-bit wrapped time) plus the multiple of 2^33 that puts it nearest expect */
static int64_t unwrap33(int64_t v, int64_t expect) {
    const int64_t w = 1LL << 33;
    int64_t d = expect - v;
    int64_t k = d >= 0 ? (d + w / 2) / w : -((-d + w / 2) / w);
    return v + k * w;
}

static void on_sample(void *ud, int ti, int64_t pts, int64_t dts, const uint8_t *d, size_t n, int key) {
    (void)key;
    SegState *ss = ud;
    MediaSrc *m = (MediaSrc *)ss->m;
    const Fmp4Track *t = &ss->init.trk[ti];
    if (m->mpd) {
        /* The reader wraps times at 33 bits (~26.5 h), like MPEG-TS. Live DASH media times count from
         * 1970, far past that: put back the whole value nearest the segment's own start first. */
        if (pts != TS_NO_PTS) pts = unwrap33(pts, ss->expect) + ss->pts_offset;
        if (dts != TS_NO_PTS) dts = unwrap33(dts, ss->expect) + ss->pts_offset;
    }
    if (t->video == 1) { if (!ss->alt) deliver(m, 1, t->kind, 0, pts, dts, d, n); return; }
    if (t->video != 0) return;
    if (ss->alt) { deliver(m, 0, t->kind, m->info.audio_sel, pts, dts, d, n); return; }
    int at = audio_index(&ss->init, ti);
    if (m->alt_on || at != m->info.audio_sel) return;
    deliver(m, 0, t->kind, at, pts, dts, d, n);
}

static uint32_t syncsafe(const uint8_t *p) { return (uint32_t)(p[0] & 0x7F) << 21 | (uint32_t)(p[1] & 0x7F) << 14 | (uint32_t)(p[2] & 0x7F) << 7 | (p[3] & 0x7F); }

/* packed audio (RFC 8216 3.4): ID3 tag with the MPEG-TS timestamp, then ADTS or MP3 frames */
static void packed_audio(MediaSrc *m, SegState *ss, const uint8_t *p, size_t n) {
    int64_t pts = TS_NO_PTS;
    size_t off = 0;
    while (off + 10 <= n && !memcmp(p + off, "ID3", 3)) {
        int ver = p[off + 3];
        size_t sz = syncsafe(p + off + 6), end = off + 10 + sz;
        if (end > n) end = n;
        size_t f = off + 10;
        while (f + 10 <= end) {
            size_t fs = ver >= 4 ? syncsafe(p + f + 4) : ((size_t)p[f + 4] << 24 | (size_t)p[f + 5] << 16 | (size_t)p[f + 6] << 8 | p[f + 7]);
            if (!memcmp(p + f, "PRIV", 4) && fs >= 53 && f + 10 + fs <= end &&
                !memcmp(p + f + 10, "com.apple.streaming.transportStreamTimestamp", 44)) {
                const uint8_t *t = p + f + 10 + 45;
                pts = (int64_t)(t[3] & 1) << 32 | (int64_t)t[4] << 24 | (int64_t)t[5] << 16 | (int64_t)t[6] << 8 | t[7];
            }
            if (!fs) break;
            f += 10 + fs;
        }
        off = end + ((p[off + 5] & 0x10) ? 10 : 0);
    }
    if (off >= n) return;
    AdtsHeader ah;
    MpaHeader mh;
    int kind = adts_parse(p + off, n - off, &ah) == 0 ? TS_ES_AAC : mpa_parse(p + off, n - off, &mh) == 0 ? TS_ES_MP3 : TS_ES_NONE;
    if (kind == TS_ES_NONE) return;
    if (!ss->alt && m->alt_on) return;
    deliver(m, 0, kind, ss->alt ? m->info.audio_sel : 0, pts, TS_NO_PTS, p + off, n - off);
}

static void sync_streams(MediaSrc *m) {
    /* publish the track list once the PMT is known (a separate audio playlist has its own list) */
    if (m->alt_on || !m->dmx.have_pmt || m->info.naudio == m->dmx.naudio) return;
    pthread_mutex_lock(&m->mu);
    m->info.naudio = m->dmx.naudio;
    for (int i = 0; i < m->dmx.naudio; i++) {
        m->info.audio[i].kind = m->dmx.audio[i].kind;
        memcpy(m->info.audio[i].lang, m->dmx.audio[i].lang, 4);
    }
    pthread_mutex_unlock(&m->mu);
}

/* ------------------------------------------------------------------ download helpers */

/* 1 = the worker should drop what it's doing (seek, track change, quit) */
static int interrupted(MediaSrc *m) {
    pthread_mutex_lock(&m->mu);
    int r = m->quit || m->seek_req >= 0 || m->audio_req >= 0 || m->quality_req != -1;
    pthread_mutex_unlock(&m->mu);
    return r;
}

/* wait for room in the queues; 1 if interrupted */
static int wait_room(MediaSrc *m) {
    uint64_t t0 = 0;
    pthread_mutex_lock(&m->mu);
    if (m->qv.bytes > VQ_BYTES || m->qv.count > VQ_COUNT || m->qa.count > AQ_COUNT) t0 = now_ms();
    while (!m->quit && m->seek_req < 0 && m->audio_req < 0 &&
           (m->qv.bytes > VQ_BYTES || m->qv.count > VQ_COUNT || m->qa.count > AQ_COUNT))
        pthread_cond_wait(&m->cv, &m->mu);
    int r = m->quit || m->seek_req >= 0 || m->audio_req >= 0 || m->quality_req != -1;
    pthread_mutex_unlock(&m->mu);
    if (t0) m->blocked_ms += now_ms() - t0;
    return r;
}

static void set_cur(MediaSrc *m, HttpStream *s) {
    pthread_mutex_lock(&m->mu);
    m->cur = s;
    pthread_mutex_unlock(&m->mu);
}

typedef void (*SinkFn)(MediaSrc *m, uint8_t *p, size_t n, void *ud);

/* One speculative live GET. Only the media worker touches playlists, decryption
 * and demux state. Transfer ownership of the socket after joining the reader. */
#define LOOKAHEAD (2 * 1024 * 1024)
static void *read_next(void *arg) {
    MediaSrc *m = arg;
    int status;
    uint64_t total, start;
    HttpStream *s = hs_open(m->next_url, m->hdr, m->nhdr, 0, &status, &total, &start);
    if (!s) return NULL;
    pthread_mutex_lock(&m->mu);
    m->next_total = total;
    m->next_stream = s;
    pthread_mutex_unlock(&m->mu);
    while (m->next_len < LOOKAHEAD && !interrupted(m) &&
           !__atomic_load_n(&m->take_next, __ATOMIC_ACQUIRE)) {
        int n = hs_read(s, m->next_buf + m->next_len, CHUNK);
        if (n < 0) { m->next_failed = 1; break; }
        if (!n) break;
        m->next_len += (size_t)n;
    }
    return NULL;
}

static HttpStream *take_next(MediaSrc *m, const HlsSegment *sg) {
    if (!m->next_active) return NULL;
    __atomic_store_n(&m->take_next, 1, __ATOMIC_RELEASE);
    pthread_join(m->next_thread, NULL);
    pthread_mutex_lock(&m->mu);
    HttpStream *s = m->next_stream;
    m->next_stream = NULL;
    pthread_mutex_unlock(&m->mu);
    if (!sg || m->next_failed || sg->seq != m->next_seq || sg->br_len >= 0 ||
        strcmp(sg->url, m->next_url) || interrupted(m)) {
        if (s) hs_close(s);
        s = NULL;
    }
    free(m->next_url);
    m->next_active = 0;
    return s;
}

/* The worker advances m->seg before catching up audio. Overlap the small
 * audio GET with video, then use the same bounded slot for upcoming video.
 * Init maps are parsed serially by load_init before cached bytes reach a sink. */
static void start_next(MediaSrc *m, int audio) {
    if (!m->info.live || m->mpd || m->next_active || interrupted(m)) return;
    int want_audio = !audio && m->alt_on && m->aseg < m->apl.nseg;
    /* Avoid competing for bandwidth with the sound track when a slow
     * video segment is about to trigger a quality change. */
    if (audio && m->abr && m->ncand > 1 && !m->bw_kbps) return;
    if (audio && m->abr && m->seg > 0 && m->seg <= m->pl.nseg &&
        now_ms() - m->video_started > m->pl.seg[m->seg - 1].duration * 1000) return;
    int index = m->seg + !audio;
    if (!want_audio && index >= m->pl.nseg) return;
    HlsSegment *sg = want_audio ? &m->apl.seg[m->aseg] : &m->pl.seg[index];
    if (sg->br_len >= 0 || sg->discontinuity ||
        sg->key_method == HLS_KEY_OTHER || !sg->url) return;
    m->next_audio = want_audio;
    m->next_started = now_ms();
    if (!m->next_buf) m->next_buf = malloc(LOOKAHEAD + CHUNK);
    if (!m->next_buf) return;
    m->next_url = xstrdup(sg->url);
    if (!m->next_url) return;
    m->next_seq = sg->seq;
    m->next_len = m->next_failed = m->take_next = 0;
    if (!pthread_create(&m->next_thread, NULL, read_next, m)) m->next_active = 1;
    else free(m->next_url);
}

/* streams url[off, off+len) (len < 0: to the end) into sink. 0 done, 1 interrupted, -1 failed */
static int fetch(MediaSrc *m, const char *url, uint64_t off, int64_t len, SinkFn sink, void *ud, uint64_t *total_out) {
    int status = 0;
    uint64_t total = 0, start = 0;
    int audio = m->alt_on && m->aseg >= 0 && m->aseg < m->apl.nseg &&
                url == m->apl.seg[m->aseg].url;
    int live_seg = m->info.live && !m->mpd && len < 0 && !off &&
                   (audio || (m->seg >= 0 && m->seg < m->pl.nseg && url == m->pl.seg[m->seg].url));
    HttpStream *s = NULL;
    if (live_seg && m->next_active && audio == m->next_audio)
        s = take_next(m, audio ? &m->apl.seg[m->aseg] : &m->pl.seg[m->seg]);
    size_t cached = s ? m->next_len : 0;
    if (s) {
        total = m->next_total;
        if (!audio) m->video_started = m->next_started;
        vn_plog("live: prefetched %s %u KB", audio ? "audio" : "video", (unsigned)(cached >> 10));
    }
    /* Do not wait for the video server's first response before requesting
     * sound. When using a cached prefix, drain it before reusing the slot. */
    if (live_seg && !s && m->alt_on) start_next(m, audio);
    for (int attempt = 0; attempt < 3 && !s; attempt++) {
        if (interrupted(m)) return 1;
        s = hs_open(url, m->hdr, m->nhdr, off, &status, &total, &start);
        if (!s && status >= 400 && status < 500) break;   /* not coming back */
        if (!s && attempt < 2) nap_ms((live_seg ? 200 : 500) * (attempt + 1));
    }
    if (!s) {
        m->fetch_error_status = status;
        pthread_mutex_lock(&m->mu);
        if (status > 0) snprintf(m->err, sizeof m->err, "The stream's server returned HTTP %d", status);
        else snprintf(m->err, sizeof m->err, "Couldn't download the stream (error 0x%08X)", (unsigned)status);
        pthread_mutex_unlock(&m->mu);
        return -1;
    }
    if (total_out) *total_out = total;
    set_cur(m, s);
    uint8_t *buf = m->fetch_buf;
    for (size_t at = 0; at < cached;) {
        if (wait_room(m)) { set_cur(m, NULL); hs_close(s); return 1; }
        size_t n = cached - at > CHUNK ? CHUNK : cached - at;
        memcpy(buf, m->next_buf + at, n);
        sink(m, buf, n, ud);
        m->fetched += n;
        at += n;
    }
    /* A speculative GET for a long segment can compete with the current
     * picture for the whole TCP window. Delay it until playback has a
     * reserve or most of the current segment has arrived. */
    int defer_next = live_seg && !audio && !m->alt_on &&
                     m->pl.seg[m->seg].duration > 4.0;
    if (live_seg && !defer_next) start_next(m, audio);
    uint64_t received = cached;
    int resumes = 0;
    /* The server may ignore Range. Discard bytes up to the requested offset. */
    uint64_t read_ms = 0, sink_ms = 0;
    uint64_t skip = start < off ? off - start : 0;
    int64_t left = len;
    int rc = 0;
    while (left != 0) {
        if (wait_room(m)) { rc = 1; break; }
        size_t want = CHUNK;
        if (left > 0 && skip < want && (uint64_t)left < want - skip) want = (size_t)left + (size_t)skip;
        uint64_t read_start = now_ms();
        int n = hs_read(s, buf, want);
        read_ms += now_ms() - read_start;
        if (live_seg && (n < 0 || (!n && total && received < total)) &&
            received && resumes < 2 && !interrupted(m)) {
            /* Only continue at an exact byte boundary. Replaying the prefix
             * corrupts TS continuity and AES-CBC state. */
            resumes++;
            uint64_t size, pos;
            HttpStream *retry = hs_open(url, m->hdr, m->nhdr, received, &status, &size, &pos);
            if (retry && status == 206 && pos == received && (!total || !size || total == size)) {
                set_cur(m, retry);
                hs_close(s);
                s = retry;
                total = size;
                vn_plog("live: resumed segment at %llu bytes", (unsigned long long)received);
                continue;
            }
            if (retry) hs_close(retry);
            m->fetch_error_status = status;
            n = -1;
        }
        if (n == 0 && live_seg && total && received < total) n = -1;
        if (n == 0) break;
        if (n < 0) { rc = interrupted(m) ? 1 : -1; break; }
        received += (unsigned)n;
        uint8_t *p = buf;
        size_t got = (size_t)n;
        if (skip) {
            size_t k = got < skip ? got : (size_t)skip;
            skip -= k; p += k; got -= k;
            if (!got) continue;
        }
        if (left > 0 && (int64_t)got > left) got = (size_t)left;
        m->fetched += got;
        uint64_t sink_start = now_ms();
        sink(m, p, got, ud);
        sink_ms += now_ms() - sink_start;
        if (defer_next && total && received >= total - total / 4) {
            start_next(m, 0);
            defer_next = 0;
        } else if (defer_next && !total && received >= 512 * 1024) {
            pthread_mutex_lock(&m->mu);
            int64_t ahead = m->qv.head ? m->video_until - m->qv.head->p.t_ms : 0;
            pthread_mutex_unlock(&m->mu);
            if (ahead >= 3000) { start_next(m, 0); defer_next = 0; }
        }
        if (left > 0) left -= (int64_t)got;
    }
    if (m->info.live && read_ms + sink_ms >= 1000)
        vn_plog("live: %llu ms reading, %llu ms processing, %llu KB received",
                (unsigned long long)read_ms, (unsigned long long)sink_ms,
                (unsigned long long)(received >> 10));
    if (rc == 0 && left > 0) rc = -1;
    set_cur(m, NULL);
    hs_close(s);
    if (rc < 0) {
        pthread_mutex_lock(&m->mu);
        snprintf(m->err, sizeof m->err, "The connection to the stream dropped");
        pthread_mutex_unlock(&m->mu);
    }
    return rc;
}

static void sink_ts(MediaSrc *m, uint8_t *p, size_t n, void *ud) {
    (void)ud;
    ts_feed(&m->dmx, p, n);
    sync_streams(m);
}

#define SEG_MAX (48 * 1024 * 1024)

/* one segment's bytes: TS goes straight to the demuxer, anything else is kept for the end */
static void sink_seg(MediaSrc *m, uint8_t *p, size_t n, void *ud) {
    SegState *ss = ud;
    if (!n) return;
    if (ss->mode == 0) ss->mode = p[0] == 0x47 ? 1 : 2;
    if (ss->mode == 1) {
        ts_feed(ss->alt ? &m->adm : &m->dmx, p, n);
        if (!ss->alt) sync_streams(m);
        return;
    }
    if (ss->len + n > ss->cap) {
        size_t cap = ss->cap ? ss->cap : 1 << 20;
        while (cap < ss->len + n) cap *= 2;
        if (cap > SEG_MAX) return;
        uint8_t *g = realloc(ss->buf, cap);
        if (!g) return;
        ss->buf = g;
        ss->cap = cap;
    }
    memcpy(ss->buf + ss->len, p, n);
    ss->len += n;
}

static void seg_finish(MediaSrc *m, SegState *ss) {
    if (ss->mode == 1) ts_flush(ss->alt ? &m->adm : &m->dmx);
    else if (ss->mode == 2 && ss->len) {
        if (fmp4_is_mp4(ss->buf, ss->len)) {
            if (!ss->have_init && fmp4_parse_init(&ss->init, ss->buf, ss->len) == 0) ss->have_init = 1;   /* moov in the segment */
            if (ss->have_init) fmp4_parse_segment(&ss->init, ss->buf, ss->len, on_sample, ss);
        } else packed_audio(m, ss, ss->buf, ss->len);
    }
    ss->mode = 0;
    ss->len = 0;
}

static void seg_discard(MediaSrc *m, SegState *ss) {
    if (ss->mode == 1) ts_discard(ss->alt ? &m->adm : &m->dmx);
    ss->mode = 0;
    ss->len = 0;
}

typedef struct { Aes128Cbc aes; uint8_t pend[CHUNK + 64]; size_t npend; int on; SegState *ss; } Crypt;

static void sink_aes(MediaSrc *m, uint8_t *p, size_t n, void *ud) {
    Crypt *c = ud;
    if (!c->on) { sink_seg(m, p, n, c->ss); return; }
    while (n) {
        size_t room = sizeof c->pend - c->npend, k = n < room ? n : room;
        memcpy(c->pend + c->npend, p, k);
        c->npend += k; p += k; n -= k;
        /* decrypt all whole blocks but the last (it carries the padding) */
        size_t whole = c->npend / 16 * 16;
        if (whole >= 32) {
            size_t take = whole - 16;
            aes128_cbc_decrypt(&c->aes, c->pend, take);
            sink_seg(m, c->pend, take, c->ss);
            memmove(c->pend, c->pend + take, c->npend - take);
            c->npend -= take;
        }
    }
}

static void aes_finish(MediaSrc *m, Crypt *c) {
    if (!c->on || !c->npend) return;
    size_t whole = c->npend / 16 * 16;
    aes128_cbc_decrypt(&c->aes, c->pend, whole);
    size_t keep = whole;
    int pad = whole ? c->pend[whole - 1] : 0;
    if (pad >= 1 && pad <= 16 && (size_t)pad <= whole) keep -= (size_t)pad;   /* PKCS#7 */
    sink_seg(m, c->pend, keep, c->ss);
    c->npend = 0;
}

static int get_key(MediaSrc *m, const char *url) {
    if (m->key_url && !strcmp(m->key_url, url)) return 0;
    char *body = NULL;
    size_t blen = 0;
    int st = http_get(url, m->hdr, m->nhdr, &body, &blen, 4096);
    if (st < 200 || st >= 300 || blen != 16) {
        free(body);
        pthread_mutex_lock(&m->mu);
        snprintf(m->err, sizeof m->err, "Couldn't get the stream's decryption key (HTTP %d)", st);
        pthread_mutex_unlock(&m->mu);
        return -1;
    }
    memcpy(m->key, body, 16);
    free(body);
    free(m->key_url);
    m->key_url = xstrdup(url);
    return 0;
}

/* ------------------------------------------------------------------ HLS */

static char *get_text(MediaSrc *m, const char *url, int *status) {
    char *body = NULL;
    size_t len = 0;
    *status = http_get(url, m->hdr, m->nhdr, &body, &len, PLAYLIST_MAX);
    if (*status < 200 || *status >= 300) { free(body); return NULL; }
    return body;
}

static int reload_live(MediaSrc *m) {
    HlsMedia nm = { 0 };
    if (m->mpd) dash_reload(m);
    int rep = m->mpd ? m->dash_video[m->cur_var] : 0;
    if (segment_playlist(m, m->media_url, rep, &nm) < 0) return -1;
    int next = nm.nseg;
    for (int i = 0; i < nm.nseg; i++) if (nm.seg[i].seq > m->last_seq) { next = i; break; }
    hls_media_free(&m->pl);
    m->pl = nm;
    m->seg = next;
    if (nm.endlist && !m->mpd) { pthread_mutex_lock(&m->mu); m->info.live = 0; pthread_mutex_unlock(&m->mu); }
    return 0;
}

typedef struct { uint8_t *p; size_t n, cap; } Buf;

static void sink_buf(MediaSrc *m, uint8_t *p, size_t n, void *ud) {
    (void)m;
    Buf *b = ud;
    if (n > 8 * 1024 * 1024 - b->n) return;
    if (b->n + n > b->cap) {
        size_t cap = b->cap ? b->cap * 2 : 64 * 1024;
        while (cap < b->n + n) cap *= 2;
        if (cap > 8 * 1024 * 1024) return;
        uint8_t *g = realloc(b->p, cap);
        if (!g) return;
        b->p = g;
        b->cap = cap;
    }
    memcpy(b->p + b->n, p, n);
    b->n += n;
}

static void set_err(MediaSrc *m, const char *msg) {
    pthread_mutex_lock(&m->mu);
    snprintf(m->err, sizeof m->err, "%s", msg);
    pthread_mutex_unlock(&m->mu);
}

/* DASH and HLS share the segmented downloader, fMP4 demuxer and quality controls. */
static int dash_playlist(MediaSrc *m, int index, HlsMedia *out) {
    const DashMpd *mpd = m->mpd;
    const DashRep *rep = &mpd->reps[index];
    DashSeg *segments = NULL;
    Fmp4Ref *refs = NULL;
    int count;
    double offset = mpd->period_start - (double)rep->pto / rep->timescale;
    if (offset < -1e10 || offset > 1e10) return -1;
    if (rep->addr == DASH_BASE && rep->index_r1 && rep->index_r1 >= rep->index_r0 &&
        rep->index_r1 < INT64_MAX && rep->index_r1 - rep->index_r0 < PLAYLIST_MAX) {
        Buf buf = { 0 };
        int rc = fetch(m, rep->base, rep->index_r0, (int64_t)(rep->index_r1 - rep->index_r0 + 1),
                       sink_buf, &buf, NULL);
        count = rc ? -1 : fmp4_parse_sidx(buf.p, buf.n, rep->index_r0, &refs);
        free(buf.p);
    } else {
        count = dash_segments(mpd, rep, (double)time(NULL), &segments);
    }
    if (count <= 0) return -1;
    DashSeg init = dash_init_seg(rep);
    HlsMedia pl = { .endlist = !mpd->live, .fmp4 = 1, .target = mpd->mup > 0 ? mpd->mup * 2 : 4 };
    pl.seg = calloc((size_t)count, sizeof *pl.seg);
    if (!pl.seg) goto done;
    for (int i = 0; i < count; i++) {
        HlsSegment *seg = &pl.seg[pl.nseg++];
        seg->url = xstrdup(refs ? rep->base : segments[i].url);
        seg->start = refs ? refs[i].start + offset : segments[i].t;
        if (seg->start < -1e10 || seg->start > 1e10) {
            hls_media_free(&pl);
            goto done;
        }
        seg->duration = refs ? refs[i].duration : segments[i].d;
        seg->seq = (int64_t)(seg->start * 1000000);
        seg->br_off = refs ? (int64_t)refs[i].offset : (int64_t)segments[i].r0;
        seg->br_len = refs ? refs[i].size : segments[i].r1 ? (int64_t)(segments[i].r1 - segments[i].r0 + 1) : -1;
        seg->map_url = xstrdup(init.url);
        seg->map_off = (int64_t)init.r0;
        seg->map_len = init.r1 ? (int64_t)(init.r1 - init.r0 + 1) : -1;
        seg->pts_offset = (int64_t)((offset - m->dash_origin) * 90000);
        if (!seg->url || (init.url && !seg->map_url)) {
            hls_media_free(&pl);
            goto done;
        }
        pl.total = seg->start + seg->duration;
    }
done:
    free(init.url);
    dash_segs_free(segments, segments ? count : 0);
    free(refs);
    if (!pl.nseg) return -1;
    *out = pl;
    return 0;
}

static void dash_reload(MediaSrc *m) {
    const char *url = m->mpd->location ? m->mpd->location : m->url;
    int status;
    char *body = get_text(m, url, &status);
    if (!body) return;
    DashMpd *next = dash_parse(body, strlen(body), url, (double)time(NULL));
    free(body);
    if (!next) return;
    /* A rolling manifest can update the timeline and URLs. Keep the selected track
     * indices stable, including when the server reorders its representations. */
    DashMpd *old = m->mpd;
    int valid = next->nreps == old->nreps;
    for (int i = 0; valid && i < old->nreps; i++) {
        int j = i;
        for (; j < next->nreps; j++) {
            const DashRep *a = &old->reps[i], *b = &next->reps[j];
            if (a->kind == b->kind && a->h == b->h && a->bw == b->bw && a->drm == b->drm &&
                !strcmp(a->id, b->id) && !strcmp(a->lang, b->lang) && !strcmp(a->codecs, b->codecs)) break;
        }
        if (j == next->nreps) valid = 0;
        else {
            DashRep swap = next->reps[i];
            next->reps[i] = next->reps[j];
            next->reps[j] = swap;
        }
    }
    if (valid) { m->mpd = next; dash_free(old); }
    else dash_free(next);
}

static int segment_playlist(MediaSrc *m, const char *url, int rep, HlsMedia *out) {
    if (m->mpd) return dash_playlist(m, rep, out);
    int status;
    char *body = get_text(m, url, &status);
    if (!body) return -1;
    int rc = hls_parse_media(body, url, out);
    free(body);
    return rc;
}

/* the fMP4 init segment (EXT-X-MAP) for this segment, fetched when it changes. 0 ok, 1 interrupted, -1 failed */
static int load_init(MediaSrc *m, SegState *ss, HlsSegment *sg) {
    if (!sg->map_url) return 0;
    if (ss->have_init && ss->init_url && !strcmp(ss->init_url, sg->map_url) && ss->init_off == sg->map_off) return 0;
    Buf b = { 0 };
    int rc = fetch(m, sg->map_url, (uint64_t)sg->map_off, sg->map_len, sink_buf, &b, NULL);
    if (rc != 0) { free(b.p); return rc; }
    Fmp4Init in;
    int ok = fmp4_parse_init(&in, b.p, b.n) == 0;
    free(b.p);
    if (!ok) { set_err(m, "The stream's fMP4 header couldn't be read"); return -1; }
    for (int i = 0; i < in.ntrk; i++)
        if (in.trk[i].encrypted && in.trk[i].video >= 0) {
            fmp4_init_free(&in);
            set_err(m, "This stream is DRM-protected, which VitaNuvio can't play");
            return -1;
        }
    fmp4_init_free(&ss->init);
    ss->init = in;
    ss->have_init = 1;
    free(ss->init_url);
    ss->init_url = xstrdup(sg->map_url);
    ss->init_off = sg->map_off;
    /* what the player needs to know about the tracks */
    pthread_mutex_lock(&m->mu);
    int na = 0;
    for (int i = 0; i < in.ntrk; i++) {
        const Fmp4Track *t = &in.trk[i];
        if (t->video == 1 && !ss->alt) {
            m->info.vkind = t->kind;
            if (t->width && !m->info.width) { m->info.width = t->width; m->info.height = t->height; }
        } else if (t->video == 0 && na < TS_MAX_AUDIO) {
            int slot = ss->alt ? m->info.audio_sel : na;
            if (ss->alt ? na == 0 : !m->alt_on) {
                m->info.audio[slot].kind = t->kind;
                if (!ss->alt) memcpy(m->info.audio[slot].lang, t->lang, 4);
            }
            na++;
        }
    }
    if (!ss->alt && !m->alt_on) m->info.naudio = na;
    pthread_mutex_unlock(&m->mu);
    return 0;
}

static int play_segment(MediaSrc *m, HlsSegment *sg, SegState *ss) {
    Crypt *crypt = NULL;
    if (sg->key_method == HLS_KEY_OTHER) {
        pthread_mutex_lock(&m->mu);
        snprintf(m->err, sizeof m->err, "This stream is DRM-protected, which VitaNuvio can't play");
        pthread_mutex_unlock(&m->mu);
        return -1;
    }
    if (sg->key_method == HLS_KEY_AES128) {
        if (get_key(m, sg->key_url) < 0) return -1;
        crypt = calloc(1, sizeof *crypt);
        if (!crypt) { set_err(m, "Out of memory"); return -1; }
        aes128_cbc_init(&crypt->aes, m->key, sg->iv);
        crypt->on = 1;
        crypt->ss = ss;
    }
    ss->pts_offset = sg->pts_offset;
    ss->expect = (int64_t)((sg->start - m->dash_origin) * 90000) - sg->pts_offset;
    int irc = load_init(m, ss, sg);
    if (irc != 0) { free(crypt); return irc; }
    if (sg->discontinuity && !ss->alt) { m->have_base = 0; m->base_ms = (int64_t)(sg->start * 1000); }
    uint64_t seg_t0 = now_ms(), seg_f0 = m->fetched, seg_b0 = m->blocked_ms;
    int rc = fetch(m, sg->url, (uint64_t)sg->br_off, sg->br_len, crypt ? sink_aes : sink_seg, crypt ? (void *)crypt : ss, NULL);
    if (rc == 0) {
        /* playback.log: whether downloads keep ahead of playback (the first few, then any slower than
         * the segment plays; time waiting for queue room isn't counted) */
        uint64_t took = now_ms() - seg_t0, waited = m->blocked_ms - seg_b0;
        took = took > waited ? took - waited : 0;
        if (m->seg_logged < 8 || (sg->duration > 0 && took > (uint64_t)(sg->duration * 1000))) {
            m->seg_logged++;
            vn_plog("segment%s: %u KB in %llu ms, plays %.1f s%s", ss->alt ? " (audio)" : "",
                    (unsigned)((m->fetched - seg_f0) >> 10), (unsigned long long)took, sg->duration,
                    sg->duration > 0 && took > (uint64_t)(sg->duration * 1000) ? " (slower than real time)" : "");
        }
    }
    if (rc == 0) { if (crypt) aes_finish(m, crypt); seg_finish(m, ss); }
    else seg_discard(m, ss);
    free(crypt);
    return rc;
}

/* the separate audio playlist of rendition i */
static int load_alt(MediaSrc *m, int i) {
    if (i < 0 || i >= m->nrend || !m->rend[i].uri) return -1;
    HlsMedia nm = { 0 };
    if (segment_playlist(m, m->rend[i].uri, m->dash_audio[i], &nm) < 0) return -1;
    hls_media_free(&m->apl);
    m->apl = nm;
    free(m->amedia_url);
    m->amedia_url = xstrdup(m->rend[i].uri);
    m->aseg = 0;
    m->a_started = 0;
    ts_discard(&m->adm);
    seg_discard(m, &m->sst[1]);
    fmp4_init_free(&m->sst[1].init);
    m->sst[1].have_init = 0;
    return 0;
}

static void reload_alt(MediaSrc *m) {
    HlsMedia nm = { 0 };
    if (segment_playlist(m, m->amedia_url, m->dash_audio[m->info.audio_sel], &nm) < 0) return;
    int next = nm.nseg;
    for (int i = 0; i < nm.nseg; i++) if (nm.seg[i].seq > m->alast_seq) { next = i; break; }
    hls_media_free(&m->apl);
    m->apl = nm;
    m->aseg = next;
}

/* fetch separate-audio segments until the audio is a little ahead of the video (all = to the end) */
static void alt_catch_up(MediaSrc *m, int all) {
    int fails = 0;
    while (m->alt_on && m->aseg < m->apl.nseg && !interrupted(m)) {
        if (!all && m->a_started && m->at_last > m->vt_last + 1500) break;
        HlsSegment *sg = &m->apl.seg[m->aseg];
        int rc = play_segment(m, sg, &m->sst[1]);
        if (rc == 1) break;
        if (rc == 0 || ++fails > 2) {   /* a broken audio segment shouldn't stop the picture */
            m->alast_seq = sg->seq;
            m->aseg++;
            m->a_started = 1;
            fails = 0;
            if (rc != 0) { pthread_mutex_lock(&m->mu); m->err[0] = 0; pthread_mutex_unlock(&m->mu); }
        }
    }
}

/* give up until the user seeks (which retries) or closes */
static void fail_wait(MediaSrc *m) {
    pthread_mutex_lock(&m->mu);
    m->failed = 1;
    if (!m->err[0]) snprintf(m->err, sizeof m->err, "The stream stopped loading");
    while (!m->quit && m->seek_req < 0 && m->audio_req < 0 && m->quality_req == -1) pthread_cond_wait(&m->cv, &m->mu);
    pthread_mutex_unlock(&m->mu);
}

/* ------------------------------------------------------------------ quality */

static void set_variant_info(MediaSrc *m) {
    const HlsVariant *v = &m->vars[m->cur_var];
    pthread_mutex_lock(&m->mu);
    if (v->height) snprintf(m->info.variant, sizeof m->info.variant, "%dx%d, %.1f Mbit/s", v->width, v->height, v->bandwidth / 1e6);
    else if (v->bandwidth) snprintf(m->info.variant, sizeof m->info.variant, "%.1f Mbit/s", v->bandwidth / 1e6);
    else m->info.variant[0] = 0;
    m->info.var_h = v->height;
    m->info.bitrate_kbps = v->bandwidth / 1000;
    m->info.auto_q = m->abr;
    m->quality_sel = m->abr ? 0 : 1;
    if (!m->abr)
        for (int i = 0; i < m->ncand; i++) if (m->cand[i] == m->cur_var) m->quality_sel = i + 1;
    pthread_mutex_unlock(&m->mu);
}

/* a segment's download: bytes over the time, less any time spent waiting for room */
static void measure(MediaSrc *m, uint64_t bytes, uint64_t ms, uint64_t blocked) {
    if (blocked * 10 >= ms) return;   /* mostly waiting: not a measure of the network */
    ms -= blocked;
    if (ms < 50 || bytes < 32768) return;
    int kbps = (int)(bytes * 8 / ms);
    m->bw_kbps = m->bw_kbps ? (m->bw_kbps * 3 + kbps) / 4 : kbps;
    pthread_mutex_lock(&m->mu);
    m->info.bw_kbps = m->bw_kbps;
    pthread_mutex_unlock(&m->mu);
}

/* moves to variant k: its playlist, positioned after the segment just played. 0 ok */
static int switch_variant(MediaSrc *m, int k, double resume_sec, int manual) {
    HlsMedia nm = { 0 };
    int rep = m->mpd ? m->dash_video[k] : 0;
    if (segment_playlist(m, m->vars[k].url, rep, &nm) < 0 || !nm.nseg) {
        hls_media_free(&nm);
        return -1;
    }
    int next = nm.nseg;
    if (manual && !m->info.live) {
        next = hls_segment_at(&nm, resume_sec);
    } else if (nm.endlist && !m->info.live) {   /* VOD: by time */
        for (int i = 0; i < nm.nseg; i++) if (nm.seg[i].start + 0.1 >= resume_sec) { next = i; break; }
    } else {                             /* live: by sequence number */
        for (int i = 0; i < nm.nseg; i++) if (nm.seg[i].seq > m->last_seq) { next = i; break; }
    }
    hls_media_free(&m->pl);
    m->pl = nm;
    m->seg = next;
    free(m->media_url);
    m->media_url = xstrdup(m->vars[k].url);
    vn_plog("hls: quality %dp %d kbit/s -> %dp %d kbit/s (measured %d kbit/s)", m->vars[m->cur_var].height,
            m->vars[m->cur_var].bandwidth / 1000, m->vars[k].height, m->vars[k].bandwidth / 1000, m->bw_kbps);
    pthread_mutex_lock(&m->mu);
    m->cur_var = k;
    pthread_mutex_unlock(&m->mu);
    m->steady = 0;
    m->need_idr = 1;   /* the new variant starts at its own keyframe */
    set_variant_info(m);
    return 0;
}

/* after each segment (automatic quality): the best variant under ~70 % of the measured speed;
 * down at once, up only after a few steady segments so one lucky download doesn't cause a stall */
static void adapt(MediaSrc *m, double resume_sec) {
    if (!m->abr || m->ncand < 2 || m->bw_kbps <= 0) return;
    int want = hls_abr_pick(m->vars, m->cand, m->ncand, m->abr_height, m->bw_kbps * 7 / 10);
    pthread_mutex_lock(&m->mu);
    int max_idx = m->abr_max_idx;
    pthread_mutex_unlock(&m->mu);
    want = hls_abr_limit(m->cand, m->ncand, want, max_idx);
    if (want < 0 || want == m->cur_var) { m->steady = 0; return; }
    int down = m->vars[want].bandwidth < m->vars[m->cur_var].bandwidth;
    pthread_mutex_lock(&m->mu);
    int64_t reserve = m->qv.head ? m->video_until - m->qv.head->p.t_ms : 0;
    if (m->info.live && (m->info.naudio || m->alt_on)) {
        int64_t audio = m->qa.head ? m->audio_until - m->qa.head->p.t_ms : 0;
        if (audio < reserve) reserve = audio;
    }
    pthread_mutex_unlock(&m->mu);
    if (down) {
        m->steady = 0;
        if (reserve >= 15000) return;
    } else if (!hls_upgrade_ready(&m->steady, &m->upgrade_target, want,
                                  m->info.live, reserve >= 5000)) return;
    if (switch_variant(m, want, resume_sec, 0) < 0) m->steady = 0;
}

static void hls_loop(MediaSrc *m) {
    int fails = 0, skipped = 0;
    uint64_t poll_at = now_ms(), empty_since = 0;
    while (1) {
        pthread_mutex_lock(&m->mu);
        if (m->quit) { pthread_mutex_unlock(&m->mu); return; }
        int64_t seek = m->seek_req;
        int areq = m->audio_req;
        int qreq = m->quality_req;
        uint64_t qpos = m->quality_pos;
        m->seek_req = -1;
        m->audio_req = -1;
        m->quality_req = -1;
        int switch_alt = areq >= 0 && m->alt_on && areq != m->info.audio_sel;
        if (areq >= 0 && !switch_alt) {
            m->dmx.audio_sel = m->alt_on ? 0 : areq;
            m->info.audio_sel = areq;
        }
        if (seek >= 0) {
            q_clear(&m->qv);
            q_clear(&m->qa);
            m->eof = 0;
            m->failed = 0;
            m->err[0] = 0;
            m->audio_until = m->video_until = m->buffered_until = seek;
        }
        int eof = m->eof;
        pthread_mutex_unlock(&m->mu);
        if (switch_alt && load_alt(m, areq) == 0) {
            pthread_mutex_lock(&m->mu);
            m->info.audio_sel = areq;
            q_clear(&m->qa);
            pthread_mutex_unlock(&m->mu);
            if (m->mpd) {
                int i = hls_segment_at(&m->apl, (double)m->vt_last / 1000 + m->dash_origin);
                m->aseg = i < 0 ? 0 : i;
                m->alast_seq = m->apl.seg[m->aseg].seq - 1;
            }
        }
        if (qreq != -1) {
            int old_var = m->cur_var;
            int old_abr = m->abr;
            int next = qreq == -2
                ? hls_abr_pick(m->vars, m->cand, m->ncand, m->abr_height, m->bw_kbps * 7 / 10)
                : qreq;
            pthread_mutex_lock(&m->mu);
            m->abr = qreq == -2;
            int max_idx = m->abr_max_idx;
            pthread_mutex_unlock(&m->mu);
            if (qreq == -2) next = hls_abr_limit(m->cand, m->ncand, next, max_idx);
            int changed = next >= 0 && next != old_var;
            if (next < 0 || (changed && switch_variant(m, next, (double)qpos / 1000.0, 1) < 0)) {
                pthread_mutex_lock(&m->mu);
                m->abr = old_abr;
                pthread_mutex_unlock(&m->mu);
                vn_plog("hls: couldn't apply requested quality; keeping %dp", m->vars[old_var].height);
                switch_variant(m, old_var, (double)qpos / 1000.0, 1);
                set_variant_info(m);
            } else if (!changed) {
                if (!m->info.live) m->seg = hls_segment_at(&m->pl, (double)qpos / 1000.0);
                set_variant_info(m);
            }
            seg_discard(m, &m->sst[0]);
            ts_discard(&m->dmx);
            m->have_base = 0;
            if (m->seg >= 0 && m->seg < m->pl.nseg)
                m->base_ms = (int64_t)(m->pl.seg[m->seg].start * 1000);
            m->target_ms = (int64_t)qpos;
            m->need_idr = 1;
            if (m->alt_on) {
                int i = hls_segment_at(&m->apl, (double)qpos / 1000.0 + m->dash_origin);
                m->aseg = i < 0 ? 0 : i;
                m->a_started = 0;
                ts_discard(&m->adm);
                seg_discard(m, &m->sst[1]);
            }
        }
        if (seek >= 0 && m->alt_on) {
            int i = hls_segment_at(&m->apl, (double)seek / 1000.0);
            m->aseg = i < 0 ? 0 : i;
            m->a_started = 0;
            ts_discard(&m->adm);
            seg_discard(m, &m->sst[1]);
        }
        if (seek >= 0) {
            seg_discard(m, &m->sst[0]);
            int i = hls_segment_at(&m->pl, (double)seek / 1000.0);
            m->seg = i < 0 ? 0 : i;
            m->have_base = 0;
            m->base_ms = m->pl.nseg ? (int64_t)(m->pl.seg[m->seg].start * 1000) : 0;
            m->target_ms = seek;
            m->need_idr = 1;
            ts_discard(&m->dmx);
        }
        if (eof) {   /* wait for a seek or the end */
            pthread_mutex_lock(&m->mu);
            while (!m->quit && m->seek_req < 0 && m->audio_req < 0 && m->quality_req == -1) pthread_cond_wait(&m->cv, &m->mu);
            pthread_mutex_unlock(&m->mu);
            continue;
        }
        if (m->seg >= m->pl.nseg) {
            if (m->pl.endlist) {
                alt_catch_up(m, 1);
                if (interrupted(m)) continue;
                pthread_mutex_lock(&m->mu);
                m->eof = 1;
                pthread_mutex_unlock(&m->mu);
                continue;
            }
            /* live: wait about half a target duration, then look for new segments */
            int wait = (int)(m->pl.target > 0 ? m->pl.target * 500 : 3000);
            /* A long target duration can delay discovery past our remaining buffer. */
            pthread_mutex_lock(&m->mu);
            int64_t queued = m->qv.head && m->qv.tail ? m->qv.tail->p.t_ms - m->qv.head->p.t_ms : 0;
            pthread_mutex_unlock(&m->mu);
            if (queued < 3000 && wait > 1000) wait = 1000;
            while (!interrupted(m) && now_ms() - poll_at < (uint64_t)wait) nap_ms(50);
            poll_at = now_ms();
            if (interrupted(m)) { empty_since = 0; continue; }
            if (!empty_since) empty_since = poll_at;
            if (reload_live(m) < 0) ++fails;
            else fails = 0;
            /* A CDN can keep returning HTTP 200 with a frozen playlist. */
            uint64_t grace = m->pl.target > 8 ? (uint64_t)(m->pl.target * 4000) : 32000;
            if (!interrupted(m) && (fails > 5 || (m->seg >= m->pl.nseg &&
                !m->pl.endlist && now_ms() - empty_since >= grace))) {
                vn_plog("live playlist stopped advancing");
                fail_wait(m);
                fails = 0;
                empty_since = 0;
                continue;
            }
            if (m->alt_on && !interrupted(m)) reload_alt(m);
            continue;
        }
        empty_since = 0;
        HlsSegment *sg = &m->pl.seg[m->seg];
        uint64_t t0 = now_ms(), b0 = m->blocked_ms, f0 = m->fetched;
        m->video_started = t0;
        m->fetch_error_status = 0;
        int rc = play_segment(m, sg, &m->sst[0]);
        if (rc == 0) {
            skipped = 0;
            uint64_t video_bytes = m->fetched - f0;
            if (sg->duration > 0 && (!m->nvars || !m->vars[m->cur_var].bandwidth)) {
                pthread_mutex_lock(&m->mu);
                m->info.bitrate_kbps = (int)(video_bytes * 8.0 / (sg->duration * 1000));
                pthread_mutex_unlock(&m->mu);
            }
            if (!m->info.live) measure(m, video_bytes, now_ms() - t0, m->blocked_ms - b0);
            double end = sg->start + sg->duration;
            m->last_seq = sg->seq;
            m->seg++;
            fails = 0;
            alt_catch_up(m, 0);
            /* Include prefetch time and audio waits, so a cache hit cannot
             * masquerade as a sudden increase in network throughput. */
            if (m->info.live)
                measure(m, video_bytes, now_ms() - m->video_started, m->blocked_ms - b0);
            if (!interrupted(m)) adapt(m, end);
        }
        else if (rc < 0) {
            if (interrupted(m)) continue;
            /* Move past a bad live segment after fetch has exhausted its retries. */
            if (m->info.live && !m->mpd && (m->fetch_error_status == 502 || m->fetch_error_status == 503 || m->fetch_error_status == 504 || m->fetch_error_status == 410 || m->fetch_error_status == 404) && skipped < 2) {
                vn_plog("live HLS: skipping segment %lld after HTTP %d", (long long)sg->seq, m->fetch_error_status);
                m->last_seq = sg->seq;
                m->seg++;
                skipped++;
                m->need_idr = 1;
                ts_discard(&m->dmx);
                continue;
            }
            if ((m->err[0] && strstr(m->err, "DRM")) || ++fails > 4) { fail_wait(m); fails = 0; }
            else nap_ms(1000);
        }
    }
}

/* ------------------------------------------------------------------ plain TS */

static void ts_loop(MediaSrc *m) {
    int fails = 0;
    m->have_base = 1;
    m->base_pts = m->first_pts;
    m->base_ms = 0;
    while (1) {
        pthread_mutex_lock(&m->mu);
        if (m->quit) { pthread_mutex_unlock(&m->mu); return; }
        int64_t seek = m->seek_req;
        int areq = m->audio_req;
        m->seek_req = -1;
        m->audio_req = -1;
        if (areq >= 0) { m->dmx.audio_sel = areq; m->info.audio_sel = areq; }
        if (seek >= 0) {
            q_clear(&m->qv);
            q_clear(&m->qa);
            m->eof = 0;
            m->failed = 0;
            m->err[0] = 0;
            m->audio_until = m->video_until = m->buffered_until = seek;
        }
        int eof = m->eof;
        pthread_mutex_unlock(&m->mu);
        if (seek >= 0) {
            uint64_t off = 0;
            if (m->dur_ms && m->total) off = (uint64_t)((double)m->total * (double)seek / (double)m->dur_ms);
            /* land a little early so the keyframe before the target is included */
            uint64_t back = m->dur_ms ? (uint64_t)((double)m->total * 6000.0 / (double)m->dur_ms) : 0;
            off = off > back ? off - back : 0;
            m->ts_off = off / 188 * 188;
            m->target_ms = seek;
            m->need_idr = 1;
            ts_discard(&m->dmx);
        }
        if (eof) {
            pthread_mutex_lock(&m->mu);
            while (!m->quit && m->seek_req < 0 && m->audio_req < 0) pthread_cond_wait(&m->cv, &m->mu);
            pthread_mutex_unlock(&m->mu);
            continue;
        }
        if (m->total && m->ts_off >= m->total) {
            ts_flush(&m->dmx);
            pthread_mutex_lock(&m->mu);
            m->eof = 1;
            pthread_mutex_unlock(&m->mu);
            continue;
        }
        uint64_t f0 = m->fetched;
        int rc = fetch(m, m->url, m->ts_off, -1, sink_ts, NULL, NULL);
        if (rc != 1 && !m->total) {
            /* a live channel (the server gave no length): IPTV servers drop the connection now and then, or end the
             * response early. Reconnect and carry on from what's queued, a few times in a row. */
            if (m->fetched - f0 > 256 * 1024) fails = 0;
            if (++fails > 6) { fail_wait(m); fails = 0; continue; }
            vn_plog("ts: the channel %s, reconnecting (%d)", rc == 0 ? "ended the response" : "dropped", fails);
            pthread_mutex_lock(&m->mu);
            m->err[0] = 0;
            pthread_mutex_unlock(&m->mu);
            for (int t = 0; t < 500 * fails && !interrupted(m); t += 50) nap_ms(50);
            ts_discard(&m->dmx);   /* the new connection starts mid-stream */
            m->need_idr = 1;
            m->ts_off = 0;
            continue;
        }
        if (rc == 0) {
            ts_flush(&m->dmx);
            pthread_mutex_lock(&m->mu);
            m->eof = 1;
            pthread_mutex_unlock(&m->mu);
        } else if (rc < 0) {
            if (++fails > 4) { fail_wait(m); fails = 0; }
            else {
                /* resume where playback is: restart from the last queued time */
                pthread_mutex_lock(&m->mu);
                int64_t at = m->buffered_until;
                pthread_mutex_unlock(&m->mu);
                nap_ms(1000);
                pthread_mutex_lock(&m->mu);
                if (m->seek_req < 0) m->seek_req = at > 0 ? at : 0;
                pthread_mutex_unlock(&m->mu);
            }
        }
    }
}

static void *worker(void *arg) {
    MediaSrc *m = arg;
#ifdef __vita__
    /* downloading, decrypting and demuxing: off the UI's core 0, behind the decoder and audio
     * threads (player_es.c) but ahead of the UI, so segments keep arriving while the screen is busy */
    sceKernelChangeThreadPriority(sceKernelGetThreadId(), 128);
    sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(), SCE_KERNEL_CPU_MASK_USER_1 | SCE_KERNEL_CPU_MASK_USER_2);
#endif
    if (m->info.kind == MS_TS) ts_loop(m); else hls_loop(m);
    return NULL;
}

/* ------------------------------------------------------------------ open */

typedef struct { int64_t first, last; } PtsProbe;

static void probe_cb(void *ud, int is_video, int track, int64_t pts, int64_t dts, const uint8_t *d, size_t n) {
    (void)is_video; (void)track; (void)d; (void)n; (void)dts;
    PtsProbe *p = ud;
    if (pts == TS_NO_PTS) return;
    if (p->first == TS_NO_PTS) p->first = pts;
    p->last = pts;
}

/* reads up to max bytes from an open stream */
static size_t read_some(HttpStream *s, uint8_t *buf, size_t max) {
    size_t got = 0;
    while (got < max) {
        int n = hs_read(s, buf + got, max - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    return got;
}

int ms_url_is_manifest(const char *url) {
    if (!url) return 0;
    const char *q = url + strcspn(url, "?#");
    if (q - url >= 5 && !strncasecmp(q - 5, ".m3u8", 5)) return 1;
    if (q - url >= 4 && (!strncasecmp(q - 4, ".m3u", 4) || !strncasecmp(q - 4, ".mpd", 4))) return 1;
    if (str_icontains(url, "format=mpd")) return 1;
    return str_icontains(url, ".m3u8?") || str_icontains(url, "format=m3u8") || str_icontains(url, "/hls/") ? 1 : 0;
}

static int open_hls(MediaSrc *m, char *text, int max_h, char *err, int errlen) {
    char *url = xstrdup(m->url);
    int strict_height = max_h < 0 ? -max_h : 0;
    if (strict_height && !hls_is_master(text)) {
        snprintf(err, errlen, "This feed does not publish selectable resolutions. Try Auto.");
        free(url);
        return -1;
    }
    if (hls_is_master(text)) {
        HlsVariant *v = NULL;
        int nv = hls_parse_master(text, url, &v);
        m->abr = max_h == 0;
        int pick = hls_pick_variant(v, nv, m->abr ? ABR_MAX_H : strict_height ? strict_height : max_h);
        if (strict_height && (pick < 0 || v[pick].height <= 0 || v[pick].height > strict_height)) {
            snprintf(err, errlen, "No compatible stream at or below %dp", strict_height);
            hls_variants_free(v, nv);
            free(url);
            return -1;
        }
        if (pick >= 0) {
            m->ncand = hls_abr_candidates(v, nv, pick, m->cand, ABR_MAX_CAND);
            if (m->abr) {
                int k = hls_abr_start(v, m->cand, m->ncand, ABR_MAX_H, ABR_START_KBPS);
                if (k >= 0) pick = k;
            }
        }
        if (pick < 0) {
            snprintf(err, errlen, nv ? "This stream only comes in HEVC or other formats the Vita can't decode" : "The HLS playlist lists no streams");
            hls_variants_free(v, nv);
            free(url);
            return -1;
        }
        /* audio in separate playlists for this variant's group (all of them: one without a URI means
         * the sound is in the variant itself) */
        if (v[pick].audio_group) {
            HlsRendition *r = NULL;
            int nr = hls_parse_audio(text, url, &r), muxed = 0, k = 0;
            for (int i = 0; i < nr; i++) if (r[i].group && !strcmp(r[i].group, v[pick].audio_group) && !r[i].uri) muxed = 1;
            if (!muxed) {
                m->rend = calloc(TS_MAX_AUDIO, sizeof *m->rend);
                for (int i = 0; m->rend && i < nr && k < TS_MAX_AUDIO; i++) {
                    if (!r[i].group || strcmp(r[i].group, v[pick].audio_group)) continue;
                    m->rend[k] = r[i];
                    memset(&r[i], 0, sizeof r[i]);
                    k++;
                }
                m->nrend = k;
            }
            hls_renditions_free(r, nr);
        }
        m->vars = v;
        m->nvars = nv;
        m->cur_var = pick;
        set_variant_info(m);
        vn_plog("hls: %d variant(s), %d to switch between, starting at %dp %d kbit/s (%s)", nv, m->ncand,
                v[pick].height, v[pick].bandwidth / 1000, m->abr ? "automatic" : "fixed");
        free(url);
        url = xstrdup(v[pick].url);
        int st = 0;
        free(text);
        text = get_text(m, url, &st);
        if (!text) { snprintf(err, errlen, "Couldn't load the stream's playlist (HTTP %d)", st); free(url); return -1; }
    }
    int ok = hls_parse_media(text, url, &m->pl) == 0;
    free(text);
    if (!ok) { snprintf(err, errlen, "The HLS playlist couldn't be read"); free(url); return -1; }
    for (int i = 0; i < m->pl.nseg; i++)
        if (m->pl.seg[i].key_method == HLS_KEY_OTHER) { snprintf(err, errlen, "This stream is DRM-protected, which VitaNuvio can't play"); free(url); return -1; }
    m->media_url = url;
    m->info.kind = MS_HLS;
    m->info.live = !m->pl.endlist;
    if (m->info.live && m->ncand > 1 && max_h != 0) {
        /* A startup preference caps live ABR. An explicit in-player choice
         * still locks a rendition until Auto is selected again. */
        m->abr_height = strict_height ? strict_height : max_h;
        m->abr = 1;
        set_variant_info(m);
        vn_plog("live: adaptive quality up to %dp", m->abr_height);
    }
    m->seg = m->info.live ? (m->pl.nseg > 4 ? m->pl.nseg - 4 : 0) : 0;   /* live: start near the edge */
    m->base_ms = m->pl.nseg ? (int64_t)(m->pl.seg[m->seg].start * 1000) : 0;
    m->dur_ms = m->info.live ? 0 : (uint64_t)(m->pl.total * 1000);
    if (m->nrend > 0) {
        int def = 0;
        for (int i = 0; i < m->nrend; i++) if (m->rend[i].is_default) { def = i; break; }
        m->alt_on = 1;
        m->info.naudio = m->nrend;
        for (int i = 0; i < m->nrend; i++) {
            m->info.audio[i].kind = TS_ES_AAC;   /* until its segments say otherwise */
            const char *l = m->rend[i].lang ? m->rend[i].lang : "";
            size_t ln = strcspn(l, "-_");
            snprintf(m->info.audio[i].lang, sizeof m->info.audio[i].lang, "%.*s", (int)(ln < 3 ? ln : 3), l);
        }
        m->info.audio_sel = def;
        if (load_alt(m, def) < 0) { m->alt_on = 0; m->info.naudio = 0; }   /* picture without sound beats nothing */
        else if (m->info.live) {
            /* line up with the video near the live edge */
            int i = hls_segment_at(&m->apl, m->apl.total - (m->pl.total - m->pl.seg[m->seg].start));
            m->aseg = i < 0 ? 0 : i;
        }
    }
    return 0;
}

static int open_dash(MediaSrc *m, const char *text, size_t len, int max_h, char *err, int errlen) {
    m->mpd = dash_parse(text, len, m->url, (double)time(NULL));
    if (!m->mpd) {
        snprintf(err, errlen, "The DASH manifest couldn't be read");
        return -1;
    }
    DashMpd *mpd = m->mpd;
    m->vars = calloc((size_t)mpd->nreps, sizeof *m->vars);
    m->dash_video = calloc((size_t)mpd->nreps, sizeof *m->dash_video);
    m->rend = calloc(TS_MAX_AUDIO, sizeof *m->rend);
    if (!m->vars || !m->dash_video || !m->rend) {
        snprintf(err, errlen, "Out of memory");
        return -1;
    }
    int protected_video = 0, default_audio = 0;
    for (int i = 0; i < mpd->nreps; i++) {
        const DashRep *r = &mpd->reps[i];
        if (r->drm) { protected_video |= r->kind == 'v'; continue; }
        if (r->kind == 'v' && (!r->mime[0] || !strcmp(r->mime, "video/mp4")) &&
            (!r->codecs[0] || !strncasecmp(r->codecs, "avc", 3))) {
            int k = m->nvars++;
            m->dash_video[k] = i;
            m->vars[k] = (HlsVariant){ xstrdup(r->base), r->bw, r->w, r->h, xstrdup(r->codecs), NULL };
        } else if (r->kind == 'a' && m->nrend < TS_MAX_AUDIO &&
                   (!r->mime[0] || !strcmp(r->mime, "audio/mp4")) &&
                   (!r->codecs[0] || !strncasecmp(r->codecs, "mp4a", 4) || !strcasecmp(r->codecs, "ac-3"))) {
            int k = m->nrend++;
            m->dash_audio[k] = i;
            m->rend[k].uri = xstrdup(r->base);
            m->info.audio[k].kind = !strcasecmp(r->codecs, "ac-3") ? TS_ES_AC3 : TS_ES_AAC;
            snprintf(m->info.audio[k].lang, sizeof m->info.audio[k].lang, "%.3s", r->lang);
            if (r->main_role) default_audio = k;
        }
    }
    m->abr = max_h <= 0;
    int pick = hls_pick_variant(m->vars, m->nvars, m->abr ? ABR_MAX_H : max_h);
    if (pick < 0) {
        snprintf(err, errlen, "%s", protected_video ? "This stream is DRM-protected, which VitaNuvio can't play" :
                 "The DASH manifest has no compatible H.264 video");
        return -1;
    }
    m->ncand = hls_abr_candidates(m->vars, m->nvars, pick, m->cand, ABR_MAX_CAND);
    if (m->abr) {
        int start = hls_abr_pick(m->vars, m->cand, m->ncand, ABR_MAX_H, ABR_START_KBPS);
        if (start >= 0) pick = start;
    }
    m->cur_var = pick;
    m->info.kind = MS_DASH;
    m->info.live = mpd->live;
    m->media_url = xstrdup(m->vars[pick].url);
    if (dash_playlist(m, m->dash_video[pick], &m->pl) < 0) {
        snprintf(err, errlen, "The DASH video segment list couldn't be read");
        return -1;
    }
    if (mpd->live) {
        double delay = mpd->spd > 0 ? mpd->spd : 3 * m->pl.seg[m->pl.nseg - 1].duration;
        m->seg = hls_segment_at(&m->pl, m->pl.total - delay);
        if (m->seg < 0) m->seg = 0;
        m->dash_origin = m->pl.seg[m->seg].start;
        for (int i = 0; i < m->pl.nseg; i++)
            m->pl.seg[i].pts_offset -= (int64_t)(m->dash_origin * 90000);
    } else {
        double duration = mpd->duration > 0 ? mpd->duration : m->pl.total;
        m->dur_ms = (uint64_t)(duration * 1000);
    }
    m->last_seq = m->pl.seg[m->seg].seq - 1;
    m->info.audio_sel = default_audio;
    if (m->nrend && load_alt(m, default_audio) == 0) {
        m->alt_on = 1;
        m->info.naudio = m->nrend;
        m->aseg = hls_segment_at(&m->apl, m->pl.seg[m->seg].start);
        if (m->aseg < 0) m->aseg = 0;
        m->alast_seq = m->apl.seg[m->aseg].seq - 1;
    }
    set_variant_info(m);
    return 0;
}

static int open_ts(MediaSrc *m, const uint8_t *head, size_t hn, uint64_t total, char *err, int errlen) {
    m->info.kind = MS_TS;
    m->total = total;
    PtsProbe pp = { TS_NO_PTS, TS_NO_PTS };
    ts_init(&m->dmx, probe_cb, &pp);
    ts_feed(&m->dmx, head, hn);
    m->first_pts = pp.first;
    if (pp.first == TS_NO_PTS) { snprintf(err, errlen, "No audio or video found in the stream"); return -1; }
    /* the length from the timestamps near the end */
    if (total > hn + 188 * 100) {
        uint64_t off = total > 2 * 1024 * 1024 ? (total - 2 * 1024 * 1024) / 188 * 188 : 0;
        int st = 0;
        uint64_t t2 = 0, s2 = 0;
        HttpStream *s = hs_open(m->url, m->hdr, m->nhdr, off, &st, &t2, &s2);
        if (s) {
            uint8_t *buf = malloc(2 * 1024 * 1024);
            if (buf && s2 == off) {
                size_t n = read_some(s, buf, 2 * 1024 * 1024);
                ts_discard(&m->dmx);
                pp.last = TS_NO_PTS;
                int64_t keep_first = pp.first;
                pp.first = TS_NO_PTS;
                ts_feed(&m->dmx, buf, n);
                ts_flush(&m->dmx);
                if (pp.last != TS_NO_PTS) { int64_t d = ts_diff(pp.last, keep_first) / 90; m->dur_ms = d > 0 ? (uint64_t)d : 0; }
                pp.first = keep_first;
            }
            free(buf);
            hs_close(s);
        }
    }
    TsDemux fresh;
    ts_init(&fresh, on_pes, m);
    ts_free(&m->dmx);
    m->dmx = fresh;
    m->ts_off = 0;
    return 0;
}

MediaSrc *ms_open(const char *url, char **hn, char **hv, int nh, int max_h, char *err, int errlen, int *not_media) {
    if (not_media) *not_media = 0;
    MediaSrc *m = calloc(1, sizeof *m);
    if (!m) { snprintf(err, errlen, "Out of memory"); return NULL; }
    m->fetch_buf = malloc(CHUNK + 32);
    if (!m->fetch_buf) { free(m); snprintf(err, errlen, "Out of memory"); return NULL; }
    pthread_mutex_init(&m->mu, NULL);
    pthread_cond_init(&m->cv, NULL);
    m->url = xstrdup(url);
    for (int i = 0; i < nh && m->nhdr < MAX_HDR; i++) {
        m->hdr[m->nhdr].name = xstrdup(hn[i]);
        m->hdr[m->nhdr].value = xstrdup(hv[i]);
        m->nhdr++;
    }
    m->seek_req = -1;
    m->audio_req = -1;
    m->quality_req = -1;
    m->abr_height = ABR_MAX_H;
    m->abr_max_idx = -1;
    m->first_pts = TS_NO_PTS;
    ts_init(&m->dmx, on_pes, m);
    ts_init(&m->adm, on_alt_pes, m);
    m->sst[0].m = m;
    m->sst[1].m = m;
    m->sst[1].alt = 1;

    int st = 0;
    uint64_t total = 0, start = 0;
    HttpStream *s = hs_open(url, m->hdr, m->nhdr, 0, &st, &total, &start);
    if (!s) {
        if (st > 0) snprintf(err, errlen, "Server returned HTTP %d", st);
        else snprintf(err, errlen, "Could not connect (error 0x%08X)", (unsigned)st);
        ms_close(m);
        return NULL;
    }
    const size_t HEAD = 512 * 1024;
    uint8_t *head = malloc(HEAD + 1);
    size_t got = head ? read_some(s, head, 4096) : 0;
    int rc = -1;
    if (head && got) {
        head[got] = 0;
        int dash = dash_looks_mpd((const char *)head, got);
        if (dash || hls_is_playlist((const char *)head)) {
            /* read the rest of the playlist */
            size_t cap = 64 * 1024;
            char *text = malloc(cap + 1);
            if (text) {
                memcpy(text, head, got);
                size_t len = got;
                while (len < PLAYLIST_MAX) {
                    if (len == cap) { char *g = realloc(text, cap * 2 + 1); if (!g) break; text = g; cap *= 2; }
                    int n = hs_read(s, text + len, cap - len);
                    if (n <= 0) break;
                    len += (size_t)n;
                }
                text[len] = 0;
                hs_close(s);
                s = NULL;
                if (dash) {
                    rc = open_dash(m, text, len, max_h, err, errlen);
                    free(text);
                } else {
                    rc = open_hls(m, text, max_h, err, errlen);   /* takes text */
                }
            }
        } else {
            got += read_some(s, head + got, HEAD - got);
            if (ts_probe(head, got)) rc = open_ts(m, head, got, total, err, errlen);
            else { if (not_media) *not_media = 1; snprintf(err, errlen, "Not an HLS, DASH or MPEG-TS stream"); }
        }
    } else snprintf(err, errlen, "The stream sent no data");
    if (s) hs_close(s);
    free(head);
    if (rc < 0) { ms_close(m); return NULL; }
    if (!m->alt_on) m->info.audio_sel = 0;
    m->need_idr = 1;
    if (pthread_create(&m->thr, NULL, worker, m) != 0) { snprintf(err, errlen, "Could not start the download thread"); ms_close(m); return NULL; }
    m->thr_ok = 1;
    return m;
}

/* ------------------------------------------------------------------ consumer side */

void ms_info(MediaSrc *m, MsInfo *out) {
    pthread_mutex_lock(&m->mu);
    *out = m->info;
    pthread_mutex_unlock(&m->mu);
}

uint64_t ms_duration_ms(MediaSrc *m) { return m->dur_ms; }

int ms_gen(MediaSrc *m) {
    pthread_mutex_lock(&m->mu);
    int g = m->gen;
    pthread_mutex_unlock(&m->mu);
    return g;
}

int ms_quality_count(MediaSrc *m) {
    return m && m->ncand > 1 ? m->ncand + 1 : 0;
}

int ms_quality_current(MediaSrc *m) {
    if (!m || ms_quality_count(m) == 0) return -1;
    pthread_mutex_lock(&m->mu);
    int current = m->quality_sel;
    if (m->quality_req == -2) current = 0;
    else if (m->quality_req >= 0) {
        for (int i = 0; i < m->ncand; i++)
            if (m->cand[i] == m->quality_req) { current = i + 1; break; }
    }
    pthread_mutex_unlock(&m->mu);
    return current;
}

int ms_quality_label(MediaSrc *m, int choice, char *out, size_t outlen) {
    if (!m || !out || !outlen || choice < 0 || choice >= ms_quality_count(m)) return -1;
    if (choice == 0) {
        snprintf(out, outlen, "Auto (up to 480p)");
        return 0;
    }
    const HlsVariant *v = &m->vars[m->cand[choice - 1]];
    if (v->height && v->bandwidth)
        snprintf(out, outlen, "%dp - %.1f Mbps", v->height, v->bandwidth / 1e6);
    else if (v->height)
        snprintf(out, outlen, "%dp", v->height);
    else if (v->bandwidth)
        snprintf(out, outlen, "%.1f Mbps", v->bandwidth / 1e6);
    else
        snprintf(out, outlen, "Variant %d", choice);
    return 0;
}

int ms_quality_select(MediaSrc *m, int choice, uint64_t position_ms) {
    int count = ms_quality_count(m);
    if (choice < 0 || choice >= count) return -1;
    int current = ms_quality_current(m);
    pthread_mutex_lock(&m->mu);
    if (choice == current && !(choice == 0 && m->abr_max_idx >= 0)) {
        pthread_mutex_unlock(&m->mu);
        return 1;
    }
    m->abr_max_idx = -1;
    m->quality_req = choice == 0 ? -2 : m->cand[choice - 1];
    m->quality_pos = position_ms;
    q_clear(&m->qv);
    q_clear(&m->qa);
    m->eof = 0;
    m->failed = 0;
    m->err[0] = 0;
    m->audio_until = m->video_until = m->buffered_until = (int64_t)position_ms;
    m->gen++;
    abort_cur(m);
    pthread_cond_broadcast(&m->cv);
    pthread_mutex_unlock(&m->mu);
    return 0;
}

int ms_quality_auto_step_down(MediaSrc *m, uint64_t position_ms) {
    if (!m) return 0;
    pthread_mutex_lock(&m->mu);
    if (!m->abr || m->ncand < 2 || m->quality_req != -1) {
        pthread_mutex_unlock(&m->mu);
        return 0;
    }
    int current = -1;
    for (int i = 0; i < m->ncand; i++)
        if (m->cand[i] == m->cur_var) { current = i; break; }
    if (current <= 0 || (m->abr_max_idx >= 0 && current > m->abr_max_idx)) {
        pthread_mutex_unlock(&m->mu);
        return 0;
    }
    m->abr_max_idx = current - 1;
    m->quality_req = -2;
    m->quality_pos = position_ms;
    q_clear(&m->qv);
    q_clear(&m->qa);
    m->eof = 0;
    m->failed = 0;
    m->err[0] = 0;
    m->audio_until = m->video_until = m->buffered_until = (int64_t)position_ms;
    m->gen++;
    abort_cur(m);
    pthread_cond_broadcast(&m->cv);
    pthread_mutex_unlock(&m->mu);
    return 1;
}

static int pop(MediaSrc *m, Queue *q, MPacket *out, int wait_ms) {
    for (int waited = 0;; waited += 2) {
        pthread_mutex_lock(&m->mu);
        QNode *n = q_pop(q);
        int eof = m->eof, failed = m->failed;
        if (n) pthread_cond_broadcast(&m->cv);   /* room for the worker */
        pthread_mutex_unlock(&m->mu);
        if (n) { *out = n->p; free(n); return 1; }
        if (failed) return -2;
        if (eof) return -1;
        if (waited >= wait_ms) return 0;
        nap_ms(2);
    }
}

int ms_pop_video(MediaSrc *m, MPacket *out, int wait_ms) { return pop(m, &m->qv, out, wait_ms); }

int ms_pop_audio(MediaSrc *m, MPacket *out, int wait_ms) {
    int r = pop(m, &m->qa, out, wait_ms);
    if (r == -2) {   /* audio may run dry while video is fine; report errors through video */
        pthread_mutex_lock(&m->mu);
        int empty = !m->qa.head;
        pthread_mutex_unlock(&m->mu);
        return empty ? -2 : 0;
    }
    return r;
}

static void abort_cur(MediaSrc *m) { if (m->cur) hs_abort(m->cur); if (m->next_stream) hs_abort(m->next_stream); }

void ms_seek(MediaSrc *m, uint64_t ms) {
    pthread_mutex_lock(&m->mu);
    if (m->info.live) { pthread_mutex_unlock(&m->mu); return; }
    m->seek_req = (int64_t)ms;
    q_clear(&m->qv);
    q_clear(&m->qa);
    m->gen++;   /* consumers drop anything older straight away */
    abort_cur(m);
    pthread_cond_broadcast(&m->cv);
    pthread_mutex_unlock(&m->mu);
}

void ms_select_audio(MediaSrc *m, int track) {
    pthread_mutex_lock(&m->mu);
    if (track >= 0 && track < m->info.naudio) { m->audio_req = track; abort_cur(m); pthread_cond_broadcast(&m->cv); }
    pthread_mutex_unlock(&m->mu);
}

/* The producer cannot add more packets while paused at a queue limit. */
int ms_queue_full(MediaSrc *m) {
    pthread_mutex_lock(&m->mu);
    int full = m->eof || m->failed || m->qv.bytes > VQ_BYTES ||
               m->qv.count > VQ_COUNT || m->qa.count > AQ_COUNT;
    pthread_mutex_unlock(&m->mu);
    return full;
}

int ms_waiting(MediaSrc *m) {
    pthread_mutex_lock(&m->mu);
    int w = !m->qv.head && !m->eof && !m->failed;
    pthread_mutex_unlock(&m->mu);
    return w;
}

int64_t ms_buffered_until(MediaSrc *m) {
    pthread_mutex_lock(&m->mu);
    /* Audio packets may lead the last available picture by hundreds of ms. */
    int64_t b = m->info.live ? m->video_until : m->buffered_until;
    if (m->info.live && m->alt_on && m->audio_until < b) b = m->audio_until;
    pthread_mutex_unlock(&m->mu);
    return b;
}

const char *ms_error(MediaSrc *m) { return m->err[0] ? m->err : "The stream failed"; }

void ms_close(MediaSrc *m) {
    if (!m) return;
    pthread_mutex_lock(&m->mu);
    m->quit = 1;
    abort_cur(m);
    pthread_cond_broadcast(&m->cv);
    pthread_mutex_unlock(&m->mu);
    if (m->thr_ok) pthread_join(m->thr, NULL);
    take_next(m, NULL);
    free(m->next_buf);
    q_clear(&m->qv);
    q_clear(&m->qa);
    ts_free(&m->dmx);
    ts_free(&m->adm);
    hls_media_free(&m->pl);
    hls_media_free(&m->apl);
    dash_free(m->mpd);
    free(m->dash_video);
    hls_renditions_free(m->rend, m->nrend);
    hls_variants_free(m->vars, m->nvars);
    free(m->amedia_url);
    for (int i = 0; i < 2; i++) { free(m->sst[i].buf); free(m->sst[i].init_url); fmp4_init_free(&m->sst[i].init); }
    for (int i = 0; i < m->nhdr; i++) { free((char *)m->hdr[i].name); free((char *)m->hdr[i].value); }
    free(m->fetch_buf);
    free(m->url);
    free(m->media_url);
    free(m->key_url);
    pthread_mutex_destroy(&m->mu);
    pthread_cond_destroy(&m->cv);
    free(m);
}
