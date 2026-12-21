/* MPEG-DASH manifests (.mpd): representations and their segment URLs.
 * Supports SegmentTemplate ($Number$ / $Time$, with or without SegmentTimeline), SegmentList and
 * SegmentBase (an index read by byte range), BaseURL at every level, static (VOD) and dynamic
 * (live) manifests. One period is played: the longest for VOD, the current one for live. */
#ifndef NUVIO_DASH_H
#define NUVIO_DASH_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    char *url;
    uint64_t r0, r1;   /* byte range r0..r1 inclusive when r1 > 0 */
    double t, d;       /* start and duration in seconds (presentation time) */
} DashSeg;

enum { DASH_TEMPLATE, DASH_LIST, DASH_BASE };

typedef struct { uint64_t t, d; int64_t r; } DashS;

typedef struct {
    char *id;
    int kind;                  /* 'v' or 'a' */
    int bw, w, h, channels;
    char codecs[64], mime[48], lang[16];
    int drm;                   /* ContentProtection present */
    int as_index;              /* AdaptationSet it came from */
    int main_role;
    char *base;                /* BaseURL, resolved */
    int addr;
    uint32_t timescale;
    uint64_t pto;
    /* SegmentTemplate */
    char *media, *init;
    int64_t start_number;
    uint64_t dur;              /* in timescale units; 0 with a timeline */
    DashS *tl;
    int ntl;
    /* SegmentList */
    char **lurl;
    uint64_t (*lrange)[2];
    int nlist;
    /* SegmentBase / SegmentList / SegmentTemplate initialization by range */
    uint64_t init_r0, init_r1, index_r0, index_r1;
} DashRep;

typedef struct {
    int live;
    double duration;           /* VOD: seconds */
    double ast;                /* availabilityStartTime, epoch seconds */
    double mup;                /* minimumUpdatePeriod */
    double tsbd;               /* timeShiftBufferDepth */
    double spd;                /* suggestedPresentationDelay */
    double period_start, period_dur;
    char *location;            /* Location: where to reload the manifest */
    DashRep *reps;
    int nreps;
} DashMpd;

double dash_iso_duration(const char *s);   /* "PT1H2M3.5S" -> seconds, -1 if invalid */
double dash_iso_date(const char *s);       /* "2024-01-02T03:04:05Z" -> epoch seconds, 0 if invalid */
int dash_looks_mpd(const char *text, size_t n);

DashMpd *dash_parse(const char *xml, size_t n, const char *url, double now);
void dash_free(DashMpd *m);
char *dash_expand(const char *tpl, const DashRep *r, int64_t number, uint64_t time);
/* the init segment's URL and range (NULL url when the representation has none) */
DashSeg dash_init_seg(const DashRep *r);
/* segments available at 'now' (epoch seconds): all of them for VOD, the time-shift window for live.
 * Returns the count (caller frees with dash_segs_free), 0 for SegmentBase (read the index with
 * fmp4_parse_sidx from index_r0..index_r1 of r->base). */
int dash_segments(const DashMpd *m, const DashRep *r, double now, DashSeg **out);
void dash_segs_free(DashSeg *s, int n);

#endif
