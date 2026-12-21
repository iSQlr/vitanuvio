/* Fragmented MP4 demuxer for HLS (see fmp4.h). */
#include "fmp4.h"
#include "ts.h"

#include <stdlib.h>
#include <string.h>

static uint32_t rd16(const uint8_t *p) { return (uint32_t)p[0] << 8 | p[1]; }
static uint32_t rd24(const uint8_t *p) { return (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2]; }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) << 32 | rd32(p + 4); }

#define FCC(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

typedef struct { uint32_t type; const uint8_t *body; size_t len; size_t total; } Box;

/* the box at p (n bytes left); 0 ok */
static int box_at(const uint8_t *p, size_t n, Box *b) {
    if (n < 8) return -1;
    uint64_t size = rd32(p);
    size_t hdr = 8;
    b->type = rd32(p + 4);
    if (size == 1) {
        if (n < 16) return -1;
        size = rd64(p + 8);
        hdr = 16;
    } else if (size == 0) size = n;
    if (size < hdr || size > n) return -1;
    b->body = p + hdr;
    b->len = (size_t)size - hdr;
    b->total = (size_t)size;
    return 0;
}

/* first child box of type t inside [p, p+n) */
static int find(const uint8_t *p, size_t n, uint32_t t, Box *out) {
    Box b;
    while (n >= 8 && box_at(p, n, &b) == 0) {
        if (b.type == t) { *out = b; return 0; }
        p += b.total;
        n -= b.total;
    }
    return -1;
}

/* Accept only a recognizable MP4/QuickTime header before invoking SceAvPlayer. */
int fmp4_can_open_file(const uint8_t *p, size_t n, uint64_t total) {
    while (n >= 8 && total >= 8) {
        uint64_t size = rd32(p);
        uint32_t type = rd32(p + 4);
        size_t header = 8;
        if (size == 1) {
            if (n < 16) return 0;
            size = rd64(p + 8);
            header = 16;
        } else if (!size) {
            size = total;
        }
        if (size < header || size > total) return 0;
        if (type == FCC('f','t','y','p')) return size >= header + 8 && n >= header + 8;
        if (type == FCC('m','o','o','v') || type == FCC('m','d','a','t')) return size > header;
        if (type != FCC('f','r','e','e') && type != FCC('w','i','d','e') &&
            type != FCC('s','k','i','p')) return 0;
        if (size > n) return 0;
        p += (size_t)size;
        n -= (size_t)size;
        total -= size;
    }
    return 0;
}

int fmp4_is_mp4(const uint8_t *p, size_t n) {
    if (n < 8) return 0;
    uint32_t t = rd32(p + 4);
    return t == FCC('f', 't', 'y', 'p') || t == FCC('s', 't', 'y', 'p') || t == FCC('m', 'o', 'o', 'f') ||
           t == FCC('s', 'i', 'd', 'x') || t == FCC('m', 'o', 'o', 'v') || t == FCC('e', 'm', 's', 'g') ||
           t == FCC('p', 'r', 'f', 't') || t == FCC('f', 'r', 'e', 'e');
}

/* ------------------------------------------------------------------ init segment */

static int sr_index_of(int rate) {
    static const int R[13] = { 96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350 };
    int best = 4, bd = 1 << 30;
    for (int i = 0; i < 13; i++) { int d = abs(R[i] - rate); if (d < bd) { bd = d; best = i; } }
    return best;
}

static size_t desc_len(const uint8_t **p, const uint8_t *end) {
    size_t len = 0;
    for (int i = 0; i < 4 && *p < end; i++) {
        uint8_t c = *(*p)++;
        len = len << 7 | (c & 0x7F);
        if (!(c & 0x80)) break;
    }
    return len;
}

/* esds (after its full-box header): object type and AudioSpecificConfig */
static void parse_esds(Fmp4Track *t, const uint8_t *p, size_t n) {
    const uint8_t *end = p + n;
    while (p + 2 <= end) {
        uint8_t tag = *p++;
        size_t len = desc_len(&p, end);
        const uint8_t *body = p;
        if (body + len > end) len = (size_t)(end - body);
        if (tag == 0x03) {   /* ES_Descriptor: id, flags, then sub-descriptors */
            if (len < 3) return;
            uint8_t fl = body[2];
            const uint8_t *q = body + 3;
            if (fl & 0x80) q += 2;
            if (fl & 0x40) { if (q < end) q += 1 + *q; }
            if (fl & 0x20) q += 2;
            if (q > end) return;
            p = q;
            continue;
        }
        if (tag == 0x04) {   /* DecoderConfigDescriptor */
            if (len < 13) return;
            uint8_t oti = body[0];
            if (oti == 0x69 || oti == 0x6B) t->kind = TS_ES_MP3;
            else if (oti == 0x40 || oti == 0x66 || oti == 0x67 || oti == 0x68) t->kind = TS_ES_AAC;
            else t->kind = TS_ES_OTHER;
            p = body + 13;
            continue;
        }
        if (tag == 0x05 && len >= 2) {   /* AudioSpecificConfig */
            uint32_t bits = rd16(body);
            int aot = (int)(bits >> 11);
            int k = 5;
            uint32_t v = len >= 4 ? rd32(body) : bits << 16;
            if (aot == 31) { aot = 32 + (int)((v >> (32 - 11)) & 0x3F); k = 11; }
            int sri = (int)((v >> (32 - k - 4)) & 0xF);
            k += 4;
            if (sri == 15) {
                int rate = (int)((v >> (32 - k - 24)) & 0xFFFFFF);
                sri = sr_index_of(rate);
                k += 24;
            }
            int ch = k + 4 <= 32 ? (int)((v >> (32 - k - 4)) & 0xF) : 2;
            /* HE-AAC (SBR / PS) signalled explicitly: ADTS carries the AAC-LC core, the decoder finds SBR */
            if (aot == 5 || aot == 29) aot = 2;
            t->aot = aot;
            t->sr_index = sri;
            t->channels = ch ? ch : 2;
            return;
        }
        p = body + len;
    }
}

static void parse_avcc(Fmp4Track *t, const uint8_t *p, size_t n) {
    if (n < 7) return;
    t->nal_len = (p[4] & 3) + 1;
    size_t cap = n * 2 + 16, len = 0;
    uint8_t *ps = malloc(cap);
    if (!ps) return;
    const uint8_t *q = p + 5, *end = p + n;
    for (int pass = 0; pass < 2; pass++) {
        if (q >= end) break;
        int cnt = pass == 0 ? (*q++ & 0x1F) : *q++;
        for (int i = 0; i < cnt && q + 2 <= end; i++) {
            size_t l = rd16(q);
            q += 2;
            if (q + l > end || len + 4 + l > cap) break;
            memcpy(ps + len, "\0\0\0\1", 4);
            memcpy(ps + len + 4, q, l);
            len += 4 + l;
            q += l;
        }
    }
    free(t->ps);
    t->ps = ps;
    t->nps = len;
}

static void parse_stsd(Fmp4Track *t, const uint8_t *p, size_t n) {
    if (n < 8) return;
    p += 8; n -= 8;   /* full box + entry_count */
    Box e;
    if (box_at(p, n, &e) != 0) return;
    uint32_t ty = e.type;
    if (ty == FCC('e', 'n', 'c', 'v') || ty == FCC('e', 'n', 'c', 'a')) {
        t->encrypted = 1;
        Box sinf, frma;   /* the original format, so the error can say which */
        if (e.len > 28 && find(e.body + (ty == FCC('e', 'n', 'c', 'v') ? 78 : 28), e.len - (ty == FCC('e', 'n', 'c', 'v') ? 78 : 28), FCC('s', 'i', 'n', 'f'), &sinf) == 0 &&
            find(sinf.body, sinf.len, FCC('f', 'r', 'm', 'a'), &frma) == 0 && frma.len >= 4)
            ty = rd32(frma.body);
    }
    if (ty == FCC('a', 'v', 'c', '1') || ty == FCC('a', 'v', 'c', '3')) {
        t->video = 1;
        t->kind = TS_ES_H264;
        if (e.len >= 78) {
            t->width = (int)rd16(e.body + 24);
            t->height = (int)rd16(e.body + 26);
            Box c;
            if (find(e.body + 78, e.len - 78, FCC('a', 'v', 'c', 'C'), &c) == 0) parse_avcc(t, c.body, c.len);
        }
    } else if (ty == FCC('h', 'v', 'c', '1') || ty == FCC('h', 'e', 'v', '1') || ty == FCC('d', 'v', 'h', '1') || ty == FCC('d', 'v', 'h', 'e')) {
        t->video = 1;
        t->kind = TS_ES_HEVC;
    } else if (ty == FCC('m', 'p', '4', 'a')) {
        t->video = 0;
        t->kind = TS_ES_AAC;
        if (e.len >= 28) {
            t->channels = (int)rd16(e.body + 16);
            t->sample_rate = (int)(rd32(e.body + 24) >> 16);
            t->sr_index = sr_index_of(t->sample_rate);
            t->aot = 2;
            Box es;
            if (find(e.body + 28, e.len - 28, FCC('e', 's', 'd', 's'), &es) == 0 && es.len > 4) parse_esds(t, es.body + 4, es.len - 4);
        }
    } else if (ty == FCC('a', 'c', '-', '3')) { t->video = 0; t->kind = TS_ES_AC3; }
    else if (ty == FCC('e', 'c', '-', '3')) { t->video = 0; t->kind = TS_ES_EAC3; }
    else if (ty == FCC('.', 'm', 'p', '3')) { t->video = 0; t->kind = TS_ES_MP3; }
    else { t->video = -1; t->kind = TS_ES_OTHER; }
}

static void parse_trak(Fmp4Init *in, const uint8_t *p, size_t n) {
    if (in->ntrk >= FMP4_MAX_TRACKS) return;
    Fmp4Track *t = &in->trk[in->ntrk];
    memset(t, 0, sizeof *t);
    t->video = -1;
    Box b, mdia, x, minf, stbl;
    if (find(p, n, FCC('t', 'k', 'h', 'd'), &b) == 0 && b.len >= 24)
        t->id = rd32(b.body + (b.body[0] == 1 ? 20 : 12));
    if (find(p, n, FCC('m', 'd', 'i', 'a'), &mdia) != 0) return;
    if (find(mdia.body, mdia.len, FCC('m', 'd', 'h', 'd'), &x) == 0 && x.len >= 24) {
        int v1 = x.body[0] == 1;
        t->timescale = rd32(x.body + (v1 ? 20 : 12));
        const uint8_t *lp = x.body + (v1 ? 32 : 20);
        if (lp + 2 <= x.body + x.len) {
            uint32_t l = rd16(lp);
            t->lang[0] = (char)(((l >> 10) & 31) + 0x60);
            t->lang[1] = (char)(((l >> 5) & 31) + 0x60);
            t->lang[2] = (char)((l & 31) + 0x60);
            if (!strcmp(t->lang, "und") || t->lang[0] < 'a' || t->lang[0] > 'z') t->lang[0] = 0;
        }
    }
    if (find(mdia.body, mdia.len, FCC('m', 'i', 'n', 'f'), &minf) == 0 &&
        find(minf.body, minf.len, FCC('s', 't', 'b', 'l'), &stbl) == 0 &&
        find(stbl.body, stbl.len, FCC('s', 't', 's', 'd'), &x) == 0)
        parse_stsd(t, x.body, x.len);
    if (!t->timescale) t->timescale = 90000;
    in->ntrk++;
}

int fmp4_parse_init(Fmp4Init *in, const uint8_t *p, size_t n) {
    memset(in, 0, sizeof *in);
    Box moov, b;
    if (find(p, n, FCC('m', 'o', 'o', 'v'), &moov) != 0) return -1;
    const uint8_t *q = moov.body;
    size_t left = moov.len;
    while (left >= 8 && box_at(q, left, &b) == 0) {
        if (b.type == FCC('t', 'r', 'a', 'k')) parse_trak(in, b.body, b.len);
        q += b.total;
        left -= b.total;
    }
    Box mvex;
    if (find(moov.body, moov.len, FCC('m', 'v', 'e', 'x'), &mvex) == 0) {
        q = mvex.body;
        left = mvex.len;
        while (left >= 8 && box_at(q, left, &b) == 0) {
            if (b.type == FCC('t', 'r', 'e', 'x') && b.len >= 24) {
                uint32_t id = rd32(b.body + 4);
                for (int i = 0; i < in->ntrk; i++)
                    if (in->trk[i].id == id) {
                        in->trk[i].def_dur = rd32(b.body + 12);
                        in->trk[i].def_size = rd32(b.body + 16);
                        in->trk[i].def_flags = rd32(b.body + 20);
                    }
            }
            q += b.total;
            left -= b.total;
        }
    }
    return in->ntrk > 0 ? 0 : -1;
}

void fmp4_init_free(Fmp4Init *in) {
    for (int i = 0; i < in->ntrk; i++) free(in->trk[i].ps);
    memset(in, 0, sizeof *in);
}

/* ------------------------------------------------------------------ media segments */

void fmp4_adts_header(uint8_t o[7], int aot, int sr_index, int channels, size_t payload_len) {
    size_t fl = payload_len + 7;
    int prof = (aot >= 1 && aot <= 4 ? aot : 2) - 1;
    o[0] = 0xFF;
    o[1] = 0xF1;
    o[2] = (uint8_t)(prof << 6 | (sr_index & 15) << 2 | ((channels >> 2) & 1));
    o[3] = (uint8_t)((channels & 3) << 6 | ((fl >> 11) & 3));
    o[4] = (uint8_t)(fl >> 3);
    o[5] = (uint8_t)((fl & 7) << 5 | 0x1F);
    o[6] = 0xFC;
}

static int64_t to90k(int64_t t, uint32_t ts) {
    if (!ts) ts = 90000;
    int64_t q = t / (int64_t)ts, r = t % (int64_t)ts;
    return (q * 90000 + r * 90000 / (int64_t)ts) & ((1LL << 33) - 1);
}

/* one sample: convert and hand it over */
static void emit(const Fmp4Track *t, int ti, int64_t dts, int32_t cto, const uint8_t *s, size_t len, int key,
                 Fmp4SampleFn fn, void *ud) {
    int64_t pts90 = to90k(dts + cto, t->timescale), dts90 = to90k(dts, t->timescale);
    if (t->video == 1 && t->kind == TS_ES_H264 && t->nal_len) {
        /* length-prefixed NALs -> Annex B, with SPS / PPS in front of keyframes */
        size_t cap = len + len / 4 + 64 + (key ? t->nps : 0), o = 0;
        uint8_t *out = malloc(cap);
        if (!out) return;
        if (key && t->ps) { memcpy(out, t->ps, t->nps); o = t->nps; }
        size_t i = 0;
        while (i + (size_t)t->nal_len <= len) {
            size_t nl = 0;
            for (int k = 0; k < t->nal_len; k++) nl = nl << 8 | s[i + (size_t)k];
            i += (size_t)t->nal_len;
            if (nl == 0 || i + nl > len) break;
            if (o + 4 + nl > cap) {
                cap = (o + 4 + nl) * 2;
                uint8_t *g = realloc(out, cap);
                if (!g) break;
                out = g;
            }
            memcpy(out + o, "\0\0\0\1", 4);
            memcpy(out + o + 4, s + i, nl);
            o += 4 + nl;
            i += nl;
        }
        fn(ud, ti, pts90, dts90, out, o, key);
        free(out);
    } else if (t->video == 0 && t->kind == TS_ES_AAC) {
        uint8_t *out = malloc(len + 7);
        if (!out) return;
        fmp4_adts_header(out, t->aot, t->sr_index, t->channels, len);
        memcpy(out + 7, s, len);
        fn(ud, ti, pts90, dts90, out, len + 7, 1);
        free(out);
    } else {
        fn(ud, ti, pts90, dts90, s, len, key);
    }
}

static int parse_traf(const Fmp4Init *in, const uint8_t *seg, size_t segn, const uint8_t *moof, const uint8_t *p, size_t n,
                      Fmp4SampleFn fn, void *ud) {
    Box tfhd, b;
    if (find(p, n, FCC('t', 'f', 'h', 'd'), &tfhd) != 0 || tfhd.len < 8) return 0;
    uint32_t fl = rd24(tfhd.body + 1), id = rd32(tfhd.body + 4);
    int ti = -1;
    for (int i = 0; i < in->ntrk; i++) if (in->trk[i].id == id) ti = i;
    if (ti < 0) return 0;
    const Fmp4Track *t = &in->trk[ti];
    const uint8_t *q = tfhd.body + 8, *qe = tfhd.body + tfhd.len;
    uint64_t base = (uint64_t)(moof - seg);
    uint32_t def_dur = t->def_dur, def_size = t->def_size, def_flags = t->def_flags;
    if ((fl & 0x1) && q + 8 <= qe) { base = rd64(q); q += 8; }
    if ((fl & 0x2) && q + 4 <= qe) q += 4;
    if ((fl & 0x8) && q + 4 <= qe) { def_dur = rd32(q); q += 4; }
    if ((fl & 0x10) && q + 4 <= qe) { def_size = rd32(q); q += 4; }
    if ((fl & 0x20) && q + 4 <= qe) { def_flags = rd32(q); q += 4; }
    int64_t dts = 0;
    Box tfdt;
    if (find(p, n, FCC('t', 'f', 'd', 't'), &tfdt) == 0 && tfdt.len >= 8)
        dts = tfdt.body[0] == 1 && tfdt.len >= 12 ? (int64_t)rd64(tfdt.body + 4) : (int64_t)rd32(tfdt.body + 4);
    int count = 0;
    uint64_t next = base;   /* a trun without a data offset continues where the last one ended */
    const uint8_t *r = p;
    size_t left = n;
    while (left >= 8 && box_at(r, left, &b) == 0) {
        if (b.type == FCC('t', 'r', 'u', 'n') && b.len >= 8) {
            int ver = b.body[0];
            uint32_t tf = rd24(b.body + 1), cnt = rd32(b.body + 4);
            const uint8_t *s = b.body + 8, *se = b.body + b.len;
            uint64_t off = next;
            if ((tf & 0x1) && s + 4 <= se) { off = base + (uint64_t)(int64_t)(int32_t)rd32(s); s += 4; }
            uint32_t first_flags = 0;
            int have_first = 0;
            if ((tf & 0x4) && s + 4 <= se) { first_flags = rd32(s); s += 4; have_first = 1; }
            for (uint32_t i = 0; i < cnt; i++) {
                uint32_t dur = def_dur, size = def_size, sfl = def_flags;
                int32_t cto = 0;
                if (tf & 0x100) { if (s + 4 > se) return -1; dur = rd32(s); s += 4; }
                if (tf & 0x200) { if (s + 4 > se) return -1; size = rd32(s); s += 4; }
                if (tf & 0x400) { if (s + 4 > se) return -1; sfl = rd32(s); s += 4; }
                else if (i == 0 && have_first) sfl = first_flags;
                if (tf & 0x800) { if (s + 4 > se) return -1; uint32_t c = rd32(s); s += 4; cto = ver ? (int32_t)c : (int32_t)(c & 0x7FFFFFFF); }
                if (off + size > segn) return count ? count : -1;
                int key = t->video != 1 || !(sfl & 0x10000);
                emit(t, ti, dts, cto, seg + off, size, key, fn, ud);
                count++;
                off += size;
                dts += dur;
            }
            next = off;
        }
        r += b.total;
        left -= b.total;
    }
    return count;
}

int fmp4_parse_segment(const Fmp4Init *in, const uint8_t *p, size_t n, Fmp4SampleFn fn, void *ud) {
    int total = 0;
    size_t off = 0;
    Box b;
    while (off + 8 <= n && box_at(p + off, n - off, &b) == 0) {
        if (b.type == FCC('m', 'o', 'o', 'f')) {
            const uint8_t *q = b.body;
            size_t left = b.len;
            Box tr;
            while (left >= 8 && box_at(q, left, &tr) == 0) {
                if (tr.type == FCC('t', 'r', 'a', 'f')) {
                    int c = parse_traf(in, p, n, p + off, tr.body, tr.len, fn, ud);
                    if (c > 0) total += c;
                }
                q += tr.total;
                left -= tr.total;
            }
        }
        off += b.total;
    }
    return total;
}

int fmp4_parse_sidx(const uint8_t *data, size_t len, uint64_t file_off, Fmp4Ref **out) {
    Box box;
    *out = NULL;
    if (find(data, len, FCC('s', 'i', 'd', 'x'), &box) < 0 || box.len < 24) return -1;
    const uint8_t *b = box.body;
    int version = b[0];
    if (version > 1 || (version == 1 && box.len < 32)) return -1;
    uint32_t scale = rd32(b + 8);
    uint64_t time = version ? rd64(b + 12) : rd32(b + 12);
    uint64_t first = version ? rd64(b + 20) : rd32(b + 16);
    size_t pos = version ? 32 : 24;
    unsigned count = rd16(b + pos - 2);
    size_t end = (size_t)(b - data) + box.len;
    if (!scale || !count || count > (box.len - pos) / 12 ||
        file_off > UINT64_MAX - end || first > UINT64_MAX - file_off - end) return -1;
    Fmp4Ref *refs = calloc(count, sizeof *refs);
    if (!refs) return -1;
    uint64_t offset = file_off + end + first;
    double start = (double)time / scale;
    for (unsigned i = 0; i < count; i++, pos += 12) {
        uint32_t size = rd32(b + pos), ticks = rd32(b + pos + 4);
        if (!size || !ticks || (size & 0x80000000u) || offset > UINT64_MAX - size) {
            free(refs);
            return -1;
        }
        refs[i] = (Fmp4Ref){ offset, size, start, (double)ticks / scale };
        offset += size;
        start += refs[i].duration;
    }
    *out = refs;
    return (int)count;
}
