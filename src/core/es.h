#ifndef NUVIO_ES_H
#define NUVIO_ES_H

/* Elementary-stream helpers: H.264 (Annex B) and AAC in ADTS. */
#include <stddef.h>
#include <stdint.h>

typedef struct {
    int width, height;      /* displayed size (after cropping) */
    int coded_w, coded_h;   /* macroblock-aligned */
    int profile, level;
    int ref_frames;
    int bit_depth;          /* 8 for normal video; the Vita can't decode 10-bit */
    int chroma;             /* 1 = 4:2:0 */
} H264Sps;

/* Finds and parses the first SPS in an Annex B buffer. 0 ok, -1 none / unparsable. */
int h264_find_sps(const uint8_t *p, size_t n, H264Sps *out);
int h264_parse_sps(const uint8_t *nal, size_t n, H264Sps *out);   /* nal: starts at the NAL header */
int h264_has_idr(const uint8_t *p, size_t n);                     /* contains an IDR slice (type 5) */

typedef struct {
    int sample_rate, channels;
    int frame_len;          /* bytes, header included */
    int header_len;         /* 7 or 9 (with CRC) */
    int object_type;        /* 2 = AAC-LC */
} AdtsHeader;

/* Parses an ADTS header at p. 0 ok, -1 not ADTS / truncated. */
int adts_parse(const uint8_t *p, size_t n, AdtsHeader *h);

typedef struct {
    int version;            /* 1, 2 or 25 (MPEG-2.5) */
    int layer;              /* 3 for MP3 */
    int sample_rate, channels, bitrate;
    int frame_len;
    int samples;            /* per frame */
} MpaHeader;
int mpa_parse(const uint8_t *p, size_t n, MpaHeader *h);

#endif
