/* H.264 SPS parsing (ITU-T H.264 7.3.2.1.1), ADTS and MPEG audio headers. */
#include "es.h"

#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ bit reader */

typedef struct { const uint8_t *p; size_t n, bit; int bad; } Bits;

static unsigned u1(Bits *b) {
    if (b->bit >= b->n * 8) { b->bad = 1; return 0; }
    unsigned v = (b->p[b->bit >> 3] >> (7 - (b->bit & 7))) & 1;
    b->bit++;
    return v;
}

static unsigned un(Bits *b, int k) { unsigned v = 0; while (k--) v = (v << 1) | u1(b); return v; }

static unsigned ue(Bits *b) {
    int zeros = 0;
    while (!u1(b)) { if (++zeros > 31 || b->bad) { b->bad = 1; return 0; } }
    return zeros ? ((1u << zeros) - 1 + un(b, zeros)) : 0;
}

static int se(Bits *b) { unsigned v = ue(b); return (v & 1) ? (int)((v + 1) / 2) : -(int)(v / 2); }

static void skip_scaling_list(Bits *b, int size) {
    int last = 8, next = 8;
    for (int j = 0; j < size && !b->bad; j++) {
        if (next) next = (last + se(b) + 256) % 256;
        last = next ? next : last;
    }
}

/* ------------------------------------------------------------------ H.264 */

int h264_parse_sps(const uint8_t *nal, size_t n, H264Sps *o) {
    if (n < 4 || (nal[0] & 0x1F) != 7) return -1;
    /* strip emulation-prevention bytes (00 00 03 -> 00 00) */
    size_t m = n < 512 ? n : 512;
    uint8_t rbsp[512];
    size_t r = 0;
    for (size_t i = 1; i < m; i++) {
        if (i + 2 < m && nal[i] == 0 && nal[i + 1] == 0 && nal[i + 2] == 3) { rbsp[r++] = 0; rbsp[r++] = 0; i += 2; continue; }
        rbsp[r++] = nal[i];
    }
    Bits b = { rbsp, r, 0, 0 };
    memset(o, 0, sizeof *o);
    o->profile = (int)un(&b, 8);
    un(&b, 8);   /* constraint flags */
    o->level = (int)un(&b, 8);
    ue(&b);      /* sps id */
    o->chroma = 1;
    o->bit_depth = 8;
    int sep_colour = 0;
    int p = o->profile;
    if (p == 100 || p == 110 || p == 122 || p == 244 || p == 44 || p == 83 || p == 86 || p == 118 || p == 128 ||
        p == 138 || p == 139 || p == 134 || p == 135) {
        o->chroma = (int)ue(&b);
        if (o->chroma == 3) sep_colour = (int)u1(&b);
        o->bit_depth = 8 + (int)ue(&b);
        ue(&b);      /* chroma bit depth */
        u1(&b);      /* qpprime_y_zero_transform_bypass */
        if (u1(&b))  /* seq_scaling_matrix_present */
            for (int i = 0; i < (o->chroma != 3 ? 8 : 12); i++)
                if (u1(&b)) skip_scaling_list(&b, i < 6 ? 16 : 64);
    }
    ue(&b);          /* log2_max_frame_num_minus4 */
    unsigned poc = ue(&b);
    if (poc == 0) ue(&b);
    else if (poc == 1) {
        u1(&b);
        se(&b);
        se(&b);
        unsigned cyc = ue(&b);
        if (cyc > 255) return -1;
        for (unsigned i = 0; i < cyc; i++) se(&b);
    }
    o->ref_frames = (int)ue(&b);
    u1(&b);          /* gaps_in_frame_num_allowed */
    unsigned wmb = ue(&b) + 1, hmu = ue(&b) + 1;
    unsigned frame_mbs_only = u1(&b);
    if (!frame_mbs_only) u1(&b);
    u1(&b);          /* direct_8x8_inference */
    unsigned cl = 0, cr = 0, ct = 0, cb = 0;
    if (u1(&b)) { cl = ue(&b); cr = ue(&b); ct = ue(&b); cb = ue(&b); }
    if (b.bad || wmb > 512 || hmu > 512) return -1;
    o->coded_w = (int)wmb * 16;
    o->coded_h = (int)((2 - frame_mbs_only) * hmu * 16);
    int cx = 1, cy = 2 - (int)frame_mbs_only;
    if (o->chroma == 1 && !sep_colour) { cx = 2; cy *= 2; }
    else if (o->chroma == 2 && !sep_colour) { cx = 2; }
    o->width = o->coded_w - (int)(cl + cr) * cx;
    o->height = o->coded_h - (int)(ct + cb) * cy;
    if (o->width <= 0 || o->height <= 0) return -1;
    return 0;
}

/* calls fn for each NAL in an Annex B buffer; stops when fn returns nonzero */
static int each_nal(const uint8_t *p, size_t n, int (*fn)(const uint8_t *, size_t, void *), void *ud) {
    size_t i = 0;
    while (i + 3 <= n) {
        /* find a start code */
        if (!(p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1)) { i++; continue; }
        size_t s = i + 3, e = s;
        while (e + 3 <= n && !(p[e] == 0 && p[e + 1] == 0 && (p[e + 2] == 1 || (p[e + 2] == 0 && e + 3 < n && p[e + 3] == 1)))) e++;
        if (e + 3 > n) e = n;
        if (e > s) { int r = fn(p + s, e - s, ud); if (r) return r; }
        i = e;
    }
    return 0;
}

static int sps_cb(const uint8_t *nal, size_t n, void *ud) {
    if ((nal[0] & 0x1F) != 7) return 0;
    return h264_parse_sps(nal, n, ud) == 0 ? 1 : 0;
}

int h264_find_sps(const uint8_t *p, size_t n, H264Sps *out) { return each_nal(p, n, sps_cb, out) == 1 ? 0 : -1; }

static int idr_cb(const uint8_t *nal, size_t n, void *ud) { (void)n; (void)ud; return (nal[0] & 0x1F) == 5; }
int h264_has_idr(const uint8_t *p, size_t n) { return each_nal(p, n, idr_cb, NULL) == 1; }

/* ------------------------------------------------------------------ ADTS */

static const int AAC_RATES[16] = { 96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350, 0, 0, 0 };

int adts_parse(const uint8_t *p, size_t n, AdtsHeader *h) {
    if (n < 7 || p[0] != 0xFF || (p[1] & 0xF6) != 0xF0) return -1;
    int prot_absent = p[1] & 1;
    h->object_type = ((p[2] >> 6) & 3) + 1;
    h->sample_rate = AAC_RATES[(p[2] >> 2) & 0xF];
    h->channels = ((p[2] & 1) << 2) | ((p[3] >> 6) & 3);
    h->frame_len = ((p[3] & 3) << 11) | (p[4] << 3) | (p[5] >> 5);
    h->header_len = prot_absent ? 7 : 9;
    if (!h->sample_rate || h->frame_len < h->header_len) return -1;
    if (!h->channels) h->channels = 2;   /* channel config in a PCE: assume stereo */
    return 0;
}

/* ------------------------------------------------------------------ MPEG audio (MP3) */

int mpa_parse(const uint8_t *p, size_t n, MpaHeader *h) {
    static const int BR[2][16] = {   /* layer III: MPEG-1, MPEG-2/2.5 (kbit/s) */
        { 0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0 },
        { 0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0 } };
    static const int SR[3] = { 44100, 48000, 32000 };
    if (n < 4 || p[0] != 0xFF || (p[1] & 0xE0) != 0xE0) return -1;
    int ver = (p[1] >> 3) & 3, layer = (p[1] >> 1) & 3;
    if (ver == 1 || layer != 1) return -1;   /* reserved version, or not layer III */
    int bri = (p[2] >> 4) & 0xF, sri = (p[2] >> 2) & 3, pad = (p[2] >> 1) & 1;
    if (bri == 0 || bri == 15 || sri == 3) return -1;
    h->version = ver == 3 ? 1 : ver == 2 ? 2 : 25;
    h->layer = 3;
    h->bitrate = BR[h->version == 1 ? 0 : 1][bri] * 1000;
    h->sample_rate = SR[sri] / (h->version == 1 ? 1 : h->version == 2 ? 2 : 4);
    h->channels = ((p[3] >> 6) & 3) == 3 ? 1 : 2;
    h->samples = h->version == 1 ? 1152 : 576;
    h->frame_len = (h->samples / 8) * h->bitrate / h->sample_rate + pad;
    return h->frame_len > 4 ? 0 : -1;
}
