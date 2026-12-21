/* MPEG-TS demuxer: PAT -> PMT -> PES reassembly for one video and up to 8 audio streams. */
#include "ts.h"

#include <stdlib.h>
#include <string.h>

int ts_probe(const uint8_t *p, size_t n) {
    for (size_t off = 0; off < 188 && off + 188 * 2 < n; off++) {
        if (p[off] != 0x47) continue;
        int ok = 1;
        for (int k = 1; k < 5 && off + 188 * k < n; k++) if (p[off + 188 * k] != 0x47) { ok = 0; break; }
        if (ok) return 1;
    }
    return 0;
}

int64_t ts_diff(int64_t a, int64_t b) {
    const int64_t wrap = 1LL << 33;
    int64_t d = (a - b) % wrap;
    if (d < 0) d += wrap;
    if (d >= wrap / 2) d -= wrap;
    return d;
}

void ts_init(TsDemux *d, TsPesFn cb, void *ud) {
    memset(d, 0, sizeof *d);
    d->cb = cb;
    d->ud = ud;
    d->pmt_pid = -1;
    d->video.pid = -1;
    d->pes_v.cc = -1;
    d->audio_sel = 0;
    for (int k = 0; k < TS_MAX_AUDIO; k++) d->pes_a[k].cc = -1;
}

static void pes_reset(TsPes *p) { p->len = 0; p->want = 0; p->started = 0; p->pts = p->dts = TS_NO_PTS; }

static int64_t read_ts(const uint8_t *b) {
    return ((int64_t)(b[0] & 0x0E) << 29) | ((int64_t)b[1] << 22) | ((int64_t)(b[2] & 0xFE) << 14) | ((int64_t)b[3] << 7) | (b[4] >> 1);
}

/* hand a finished PES payload to the callback */
static void pes_emit(TsDemux *d, TsPes *p, int is_video, int track) {
    if (p->started && p->len && (!p->want || p->len >= p->want) && d->cb) d->cb(d->ud, is_video, track, p->pts, p->dts, p->buf, p->len);
    pes_reset(p);
}

static void pes_append(TsPes *p, const uint8_t *data, size_t n) {
    if (p->len + n > p->cap) {
        size_t nc = p->cap ? p->cap * 2 : 64 * 1024;
        while (nc < p->len + n) nc *= 2;
        if (nc > 16 * 1024 * 1024) { p->len = 0; p->started = 0; return; }   /* runaway: drop it */
        uint8_t *g = realloc(p->buf, nc);
        if (!g) { p->len = 0; p->started = 0; return; }
        p->buf = g;
        p->cap = nc;
    }
    memcpy(p->buf + p->len, data, n);
    p->len += n;
}

static int stream_kind(int type, const uint8_t *desc, int dlen) {
    switch (type) {
    case 0x1B: return TS_ES_H264;
    case 0x24: return TS_ES_HEVC;
    case 0x01: case 0x02: return TS_ES_MPEG2V;
    case 0x0F: return TS_ES_AAC;
    case 0x03: case 0x04: return TS_ES_MP3;
    case 0x81: return TS_ES_AC3;
    case 0x87: return TS_ES_EAC3;
    case 0x06:   /* private data: AC-3 / E-AC-3 are flagged by DVB descriptors */
        for (int i = 0; i + 2 <= dlen; i += 2 + desc[i + 1]) {
            if (desc[i] == 0x6A) return TS_ES_AC3;
            if (desc[i] == 0x7A) return TS_ES_EAC3;
        }
        return TS_ES_NONE;
    default: return TS_ES_NONE;
    }
}

static int is_video_kind(int k) { return k == TS_ES_H264 || k == TS_ES_HEVC || k == TS_ES_MPEG2V; }

static void parse_pmt(TsDemux *d, const uint8_t *s, int len) {
    /* s points at table_id */
    if (len < 12 || s[0] != 0x02) return;
    int sec_len = ((s[1] & 0x0F) << 8) | s[2];
    if (sec_len + 3 > len) sec_len = len - 3;
    int pinfo = ((s[10] & 0x0F) << 8) | s[11];
    int i = 12 + pinfo, end = 3 + sec_len - 4;   /* minus CRC */
    TsStream video = { -1, TS_ES_NONE, "" };
    TsStream audio[TS_MAX_AUDIO];
    int na = 0;
    while (i + 5 <= end) {
        int type = s[i], pid = ((s[i + 1] & 0x1F) << 8) | s[i + 2], elen = ((s[i + 3] & 0x0F) << 8) | s[i + 4];
        const uint8_t *desc = s + i + 5;
        if (i + 5 + elen > end) elen = end - i - 5;
        int kind = stream_kind(type, desc, elen);
        if (is_video_kind(kind)) {
            if (video.pid < 0) { video.pid = pid; video.kind = kind; }
        } else if (kind != TS_ES_NONE && na < TS_MAX_AUDIO) {
            TsStream *a = &audio[na++];
            memset(a, 0, sizeof *a);
            a->pid = pid;
            a->kind = kind;
            for (int k = 0; k + 2 <= elen; k += 2 + desc[k + 1])
                if (desc[k] == 0x0A && desc[k + 1] >= 3) { memcpy(a->lang, desc + k + 2, 3); a->lang[3] = 0; }
        }
        i += 5 + elen;
    }
    if (video.pid < 0 && !na) return;
    /* a changed PMT (new program after a discontinuity) restarts assembly */
    int same = d->have_pmt && video.pid == d->video.pid && na == d->naudio;
    for (int k = 0; same && k < na; k++) if (audio[k].pid != d->audio[k].pid) same = 0;
    if (same) return;
    d->video = video;
    memcpy(d->audio, audio, sizeof audio);
    d->naudio = na;
    if (d->audio_sel >= na) d->audio_sel = 0;
    pes_reset(&d->pes_v);
    d->pes_v.pid = video.pid;
    d->pes_v.cc = -1;
    for (int k = 0; k < TS_MAX_AUDIO; k++) {
        pes_reset(&d->pes_a[k]);
        d->pes_a[k].pid = k < na ? audio[k].pid : -1;
        d->pes_a[k].cc = -1;
    }
    d->have_pmt = 1;
}

static void on_pes_payload(TsDemux *d, TsPes *p, int is_video, int track, int pusi, const uint8_t *pl, int n) {
    if (pusi) {
        pes_emit(d, p, is_video, track);
        if (n < 9 || pl[0] != 0 || pl[1] != 0 || pl[2] != 1) return;
        int plen = (pl[4] << 8) | pl[5];
        int flags = pl[7], hlen = pl[8];
        if (9 + hlen > n) return;
        if ((flags & 0x80) && hlen >= 5) p->pts = read_ts(pl + 9);
        if ((flags & 0x40) && hlen >= 10) p->dts = read_ts(pl + 14);
        else p->dts = p->pts;
        p->want = plen ? (size_t)(plen - 3 - hlen) : 0;
        p->started = 1;
        pes_append(p, pl + 9 + hlen, (size_t)(n - 9 - hlen));
    } else if (p->started) {
        pes_append(p, pl, (size_t)n);
    }
    if (p->started && p->want && p->len >= p->want) {   /* known length: done now, no need to wait for the next one */
        p->len = p->want;
        pes_emit(d, p, is_video, track);
    }
}

static void packet(TsDemux *d, const uint8_t *pk) {
    d->packets++;
    int pusi = (pk[1] & 0x40) != 0;
    int pid = ((pk[1] & 0x1F) << 8) | pk[2];
    int afc = (pk[3] >> 4) & 3;
    if (pk[1] & 0x80) return;   /* transport error */
    if (!(afc & 1)) return;     /* no payload */
    int off = 4;
    if (afc & 2) off += 1 + pk[4];
    if (off >= 188) return;
    const uint8_t *pl = pk + off;
    int n = 188 - off;
    if (pid == 0) {
        if (!pusi) return;
        int ptr = pl[0];
        const uint8_t *s = pl + 1 + ptr;
        int len = n - 1 - ptr;
        if (len < 12 || s[0] != 0x00) return;
        int sec_len = ((s[1] & 0x0F) << 8) | s[2];
        for (int i = 8; i + 4 <= 3 + sec_len - 4 && i + 4 <= len; i += 4) {
            int prog = (s[i] << 8) | s[i + 1];
            if (prog == 0) continue;   /* network PID */
            d->pmt_pid = ((s[i + 2] & 0x1F) << 8) | s[i + 3];
            break;
        }
        return;
    }
    if (pid == d->pmt_pid) {
        if (!pusi) return;
        int ptr = pl[0];
        if (1 + ptr < n) parse_pmt(d, pl + 1 + ptr, n - 1 - ptr);
        return;
    }
    if (!d->have_pmt) return;
    TsPes *p = NULL;
    int video = 0, track = 0;
    if (pid == d->video.pid) {
        p = &d->pes_v;
        video = 1;
    }
    for (int k = 0; k < d->naudio; k++)
        if (pid == d->audio[k].pid) {
            if (d->audio_sel >= 0 && k != d->audio_sel) return;
            p = &d->pes_a[k];
            track = k;
            break;
        }
    if (!p) return;
    int cc = pk[3] & 15;
    if (p->cc >= 0 && ((p->cc + 1) & 15) != cc && p->cc != cc) pes_reset(p);
    p->cc = cc;
    on_pes_payload(d, p, video, track, pusi, pl, n);
}

void ts_feed(TsDemux *d, const uint8_t *p, size_t n) {
    /* finish a packet split across calls */
    if (d->ncarry) {
        size_t need = 188 - d->ncarry, c = n < need ? n : need;
        memcpy(d->carry + d->ncarry, p, c);
        d->ncarry += c;
        p += c;
        n -= c;
        if (d->ncarry < 188) return;
        if (d->carry[0] == 0x47) packet(d, d->carry);
        d->ncarry = 0;
    }
    while (n >= 188) {
        if (p[0] != 0x47) {   /* lost sync: find the next sync byte */
            p++;
            n--;
            continue;
        }
        packet(d, p);
        p += 188;
        n -= 188;
    }
    if (n) {
        /* keep the tail only if it starts a packet */
        while (n && p[0] != 0x47) { p++; n--; }
        memcpy(d->carry, p, n);
        d->ncarry = n;
    }
}

void ts_flush(TsDemux *d) {
    pes_emit(d, &d->pes_v, 1, 0);
    for (int k = 0; k < d->naudio; k++) pes_emit(d, &d->pes_a[k], 0, k);
}

void ts_discard(TsDemux *d) {
    d->ncarry = 0;
    pes_reset(&d->pes_v);
    for (int k = 0; k < TS_MAX_AUDIO; k++) pes_reset(&d->pes_a[k]);
}

void ts_free(TsDemux *d) {
    free(d->pes_v.buf);
    for (int k = 0; k < TS_MAX_AUDIO; k++) free(d->pes_a[k].buf);
    memset(d, 0, sizeof *d);
}
