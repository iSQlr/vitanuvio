/* MPEG-DASH manifests. See dash.h. */
#include "dash.h"
#include "common.h"
#include "hls.h"   /* hls_resolve */
#include "xml.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define MAX_SEGS 20000

/* ------------------------------------------------------------------ helpers */

double dash_iso_duration(const char *s) {
    if (!s) return -1;
    while (*s == ' ') s++;
    if (*s != 'P') return -1;
    s++;
    double total = 0;
    int in_time = 0;
    while (*s) {
        if (*s == 'T') { in_time = 1; s++; continue; }
        char *e;
        double v = strtod(s, &e);
        if (e == s || !isfinite(v) || v < 0 || v > 1e9) return -1;
        switch (*e) {
        case 'Y': total += v * 365 * 86400; break;
        case 'M': total += in_time ? v * 60 : v * 30 * 86400; break;
        case 'W': total += v * 7 * 86400; break;
        case 'D': total += v * 86400; break;
        case 'H': total += v * 3600; break;
        case 'S': total += v; break;
        default: return -1;
        }
        s = e + 1;
    }
    return total;
}

static int64_t days_from_civil(int y, int m, int d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

double dash_iso_date(const char *s) {
    if (!s) return 0;
    int y, mo, d, h = 0, mi = 0;
    double sec = 0;
    int n = 0;
    if (sscanf(s, "%d-%d-%dT%d:%d:%lf%n", &y, &mo, &d, &h, &mi, &sec, &n) < 3) return 0;
    double t = (double)days_from_civil(y, mo, d) * 86400 + h * 3600 + mi * 60 + sec;
    /* zone: Z, +hh:mm, -hh:mm (after the seconds) */
    const char *z = s + (n ? n : (int)strlen(s));
    if (*z == '+' || *z == '-') {
        int zh = 0, zm = 0;
        sscanf(z + 1, "%d:%d", &zh, &zm);
        double off = zh * 3600 + zm * 60;
        t += *z == '+' ? -off : off;
    }
    return t;
}

int dash_looks_mpd(const char *text, size_t n) {
    size_t lim = n < 4096 ? n : 4096;
    for (size_t i = 0; i + 4 < lim; i++) {
        if (text[i] != '<') continue;
        size_t tag = i + 1;
        if (tag + 4 <= lim && !memcmp(text + tag, "mpd:", 4)) tag += 4;
        if (tag + 3 < lim && !memcmp(text + tag, "MPD", 3) &&
            strchr(" >\t\r\n/", text[tag + 3])) return 1;
    }
    return 0;
}

static const char *lname(const XNode *n) {
    if (!n || !n->name) return "";
    const char *c = strchr(n->name, ':');
    return c ? c + 1 : n->name;
}

static XNode *kid(const XNode *n, const char *name) {
    if (!n) return NULL;
    for (XNode *c = n->child; c; c = c->next) if (c->name && !strcmp(lname(c), name)) return c;
    return NULL;
}

static XNode *sib(const XNode *n, const char *name) {
    for (XNode *c = n ? n->next : NULL; c; c = c->next) if (c->name && !strcmp(lname(c), name)) return c;
    return NULL;
}

static const char *trimmed(const char *s, char *buf, size_t n) {
    if (!s) return NULL;
    while (*s == ' ' || *s == '\n' || *s == '\r' || *s == '\t') s++;
    size_t l = strlen(s);
    while (l && (s[l - 1] == ' ' || s[l - 1] == '\n' || s[l - 1] == '\r' || s[l - 1] == '\t')) l--;
    if (l >= n) l = n - 1;
    memcpy(buf, s, l);
    buf[l] = 0;
    return buf;
}

static char *with_base(char *base, const XNode *level) {
    XNode *b = kid(level, "BaseURL");
    if (!b || !b->text) return base;
    char t[2048];
    trimmed(b->text, t, sizeof t);
    if (!*t) return base;
    char *r = hls_resolve(base, t);
    free(base);
    return r;
}

static void range(const char *s, uint64_t *a, uint64_t *b) {
    *a = *b = 0;
    if (!s) return;
    unsigned long long x = 0, y = 0;
    if (sscanf(s, "%llu-%llu", &x, &y) == 2) { *a = x; *b = y; }
}

/* attribute from the nearest of the levels (rep first) */
static const char *inh(XNode *const lv[3], const char *name) {
    for (int i = 0; i < 3; i++) {
        const char *v = lv[i] ? xml_attr(lv[i], name) : NULL;
        if (v) return v;
    }
    return NULL;
}

static XNode *inh_kid(XNode *const lv[3], const char *name) {
    for (int i = 0; i < 3; i++) {
        XNode *k = lv[i] ? kid(lv[i], name) : NULL;
        if (k) return k;
    }
    return NULL;
}

static int kind_of(const char *ct, const char *mime, const char *codecs) {
    if (ct && !strcmp(ct, "video")) return 'v';
    if (ct && !strcmp(ct, "audio")) return 'a';
    if (mime && !strncmp(mime, "video/", 6)) return 'v';
    if (mime && !strncmp(mime, "audio/", 6)) return 'a';
    if (codecs && (strstr(codecs, "avc") || strstr(codecs, "hvc") || strstr(codecs, "hev"))) return 'v';
    if (codecs && (strstr(codecs, "mp4a") || strstr(codecs, "ac-3") || strstr(codecs, "ec-3"))) return 'a';
    return 0;
}

/* ------------------------------------------------------------------ parse */

static void add_rep(DashMpd *m, XNode *period, XNode *as, XNode *rep, int as_index, const char *base_in) {
    const char *ct = xml_attr(as, "contentType");
    const char *mime = xml_attr(rep, "mimeType") ? xml_attr(rep, "mimeType") : xml_attr(as, "mimeType");
    const char *codecs = xml_attr(rep, "codecs") ? xml_attr(rep, "codecs") : xml_attr(as, "codecs");
    int kind = kind_of(ct, mime, codecs);
    if (!kind) return;
    if (mime && strstr(mime, "mp2t")) return;   /* TS segments in DASH: rare; not supported */
    if (m->nreps >= 256) return;
    DashRep *reps = realloc(m->reps, sizeof *reps * (size_t)(m->nreps + 1));
    if (!reps) return;
    m->reps = reps;
    DashRep *r = &m->reps[m->nreps++];
    memset(r, 0, sizeof *r);
    r->id = xstrdup(xml_attr(rep, "id") ? xml_attr(rep, "id") : "");
    r->kind = kind;
    r->as_index = as_index;
    r->bw = xml_attr(rep, "bandwidth") ? atoi(xml_attr(rep, "bandwidth")) : 0;
    const char *w = xml_attr(rep, "width") ? xml_attr(rep, "width") : xml_attr(as, "width");
    const char *h = xml_attr(rep, "height") ? xml_attr(rep, "height") : xml_attr(as, "height");
    r->w = w ? atoi(w) : 0;
    r->h = h ? atoi(h) : 0;
    snprintf(r->codecs, sizeof r->codecs, "%s", codecs ? codecs : "");
    snprintf(r->mime, sizeof r->mime, "%s", mime ? mime : "");
    const char *lang = xml_attr(as, "lang");
    snprintf(r->lang, sizeof r->lang, "%s", lang ? lang : "");
    r->drm = kid(as, "ContentProtection") || kid(rep, "ContentProtection");
    for (XNode *ro = kid(as, "Role"); ro; ro = sib(ro, "Role")) {
        const char *v = xml_attr(ro, "value");
        if (v && !strcmp(v, "main")) r->main_role = 1;
    }
    XNode *acc = kid(rep, "AudioChannelConfiguration") ? kid(rep, "AudioChannelConfiguration") : kid(as, "AudioChannelConfiguration");
    if (acc && xml_attr(acc, "value")) r->channels = atoi(xml_attr(acc, "value"));

    char *base = xstrdup(base_in);
    base = with_base(base, as);
    base = with_base(base, rep);
    r->base = base;

    XNode *tl[3] = { kid(rep, "SegmentTemplate"), kid(as, "SegmentTemplate"), kid(period, "SegmentTemplate") };
    XNode *sl[3] = { kid(rep, "SegmentList"), kid(as, "SegmentList"), kid(period, "SegmentList") };
    XNode *sb[3] = { kid(rep, "SegmentBase"), kid(as, "SegmentBase"), kid(period, "SegmentBase") };
    XNode **lv = tl[0] || tl[1] || tl[2] ? tl : sl[0] || sl[1] || sl[2] ? sl : sb;
    r->addr = lv == tl ? DASH_TEMPLATE : lv == sl ? DASH_LIST : DASH_BASE;
    const char *v;
    r->timescale = (v = inh(lv, "timescale")) ? (uint32_t)strtoul(v, NULL, 10) : 1;
    if (!r->timescale) r->timescale = 1;
    r->pto = (v = inh(lv, "presentationTimeOffset")) ? strtoull(v, NULL, 10) : 0;
    r->dur = (v = inh(lv, "duration")) ? strtoull(v, NULL, 10) : 0;
    r->start_number = (v = inh(lv, "startNumber")) ? strtoll(v, NULL, 10) : 1;
    XNode *ini = inh_kid(lv, "Initialization");
    if (ini) {
        range(xml_attr(ini, "range"), &r->init_r0, &r->init_r1);
        if (xml_attr(ini, "sourceURL")) r->init = xstrdup(xml_attr(ini, "sourceURL"));
    }
    range(inh(lv, "indexRange"), &r->index_r0, &r->index_r1);
    if (r->addr == DASH_TEMPLATE) {
        if ((v = inh(lv, "media"))) r->media = xstrdup(v);
        if ((v = inh(lv, "initialization"))) { free(r->init); r->init = xstrdup(v); }
    }
    XNode *stl = inh_kid(lv, "SegmentTimeline");
    if (stl) {
        int cap = 0;
        for (XNode *s = kid(stl, "S"); s; s = sib(s, "S")) {
            if (r->ntl == cap) { cap = cap ? cap * 2 : 64; r->tl = realloc(r->tl, sizeof(DashS) * (size_t)cap); }
            DashS *e = &r->tl[r->ntl++];
            e->t = xml_attr(s, "t") ? strtoull(xml_attr(s, "t"), NULL, 10) : (uint64_t)-1;
            e->d = xml_attr(s, "d") ? strtoull(xml_attr(s, "d"), NULL, 10) : 0;
            e->r = xml_attr(s, "r") ? strtoll(xml_attr(s, "r"), NULL, 10) : 0;
        }
    }
    if (r->addr == DASH_LIST) {
        XNode *list = sl[0] ? sl[0] : sl[1] ? sl[1] : sl[2];
        for (XNode *su = kid(list, "SegmentURL"); su; su = sib(su, "SegmentURL")) {
            r->lurl = realloc(r->lurl, sizeof(char *) * (size_t)(r->nlist + 1));
            r->lrange = realloc(r->lrange, sizeof(uint64_t[2]) * (size_t)(r->nlist + 1));
            r->lurl[r->nlist] = xstrdup(xml_attr(su, "media") ? xml_attr(su, "media") : "");
            range(xml_attr(su, "mediaRange"), &r->lrange[r->nlist][0], &r->lrange[r->nlist][1]);
            r->nlist++;
        }
    }
}

DashMpd *dash_parse(const char *xml, size_t n, const char *url, double now) {
    XNode *root = xml_parse(xml, n);
    XNode *mpd = NULL;
    for (XNode *c = root ? root->child : NULL; c; c = c->next) if (c->name && !strcmp(lname(c), "MPD")) mpd = c;
    if (!mpd) { xml_free(root); return NULL; }
    DashMpd *m = calloc(1, sizeof *m);
    if (!m) { xml_free(root); return NULL; }
    const char *v = xml_attr(mpd, "type");
    m->live = v && !strcmp(v, "dynamic");
    m->duration = dash_iso_duration(xml_attr(mpd, "mediaPresentationDuration"));
    m->ast = dash_iso_date(xml_attr(mpd, "availabilityStartTime"));
    m->mup = dash_iso_duration(xml_attr(mpd, "minimumUpdatePeriod"));
    m->tsbd = dash_iso_duration(xml_attr(mpd, "timeShiftBufferDepth"));
    m->spd = dash_iso_duration(xml_attr(mpd, "suggestedPresentationDelay"));
    XNode *loc = kid(mpd, "Location");
    if (loc && loc->text) { char t[2048]; trimmed(loc->text, t, sizeof t); m->location = hls_resolve(url, t); }
    char *base = with_base(xstrdup(url), mpd);

    /* periods: start times, then the one to play */
    XNode *pick = NULL;
    double pick_start = 0, pick_dur = 0, prev_end = 0;
    for (XNode *p = kid(mpd, "Period"); p; p = sib(p, "Period")) {
        double st = dash_iso_duration(xml_attr(p, "start"));
        if (st < 0) st = prev_end;
        double du = dash_iso_duration(xml_attr(p, "duration"));
        XNode *np = sib(p, "Period");
        double nst = np ? dash_iso_duration(xml_attr(np, "start")) : -1;
        if (du < 0 && nst >= 0) du = nst - st;
        if (du < 0 && !m->live && m->duration > 0) du = m->duration - st;
        int has_video = 0;
        for (XNode *as = kid(p, "AdaptationSet"); as; as = sib(as, "AdaptationSet")) {
            XNode *rp = kid(as, "Representation");
            if (kind_of(xml_attr(as, "contentType"), xml_attr(as, "mimeType") ? xml_attr(as, "mimeType") : rp ? xml_attr(rp, "mimeType") : NULL,
                        xml_attr(as, "codecs") ? xml_attr(as, "codecs") : rp ? xml_attr(rp, "codecs") : NULL)) has_video = 1;
        }
        if (has_video) {
            if (m->live) { if (!pick || m->ast + st <= now) { pick = p; pick_start = st; pick_dur = du; } }
            else if (!pick || du > pick_dur) { pick = p; pick_start = st; pick_dur = du; }
        }
        prev_end = du >= 0 ? st + du : st;
    }
    if (!pick) { free(base); xml_free(root); dash_free(m); return NULL; }
    m->period_start = pick_start;
    m->period_dur = pick_dur > 0 ? pick_dur : m->duration > 0 ? m->duration : 0;
    if (!m->live && m->duration <= 0) m->duration = m->period_dur;
    base = with_base(base, pick);
    int ai = 0;
    for (XNode *as = kid(pick, "AdaptationSet"); as; as = sib(as, "AdaptationSet"), ai++)
        for (XNode *rep = kid(as, "Representation"); rep; rep = sib(rep, "Representation")) add_rep(m, pick, as, rep, ai, base);
    free(base);
    xml_free(root);
    return m;
}

void dash_free(DashMpd *m) {
    if (!m) return;
    for (int i = 0; i < m->nreps; i++) {
        DashRep *r = &m->reps[i];
        free(r->id); free(r->base); free(r->media); free(r->init); free(r->tl);
        for (int k = 0; k < r->nlist; k++) free(r->lurl[k]);
        free(r->lurl); free(r->lrange);
    }
    free(m->reps);
    free(m->location);
    free(m);
}

/* ------------------------------------------------------------------ segments */

char *dash_expand(const char *tpl, const DashRep *r, int64_t number, uint64_t time) {
    StrBuf b = { 0 };
    sb_append(&b, "");
    for (const char *p = tpl; *p;) {
        if (*p != '$') { char c[2] = { *p++, 0 }; sb_append(&b, c); continue; }
        const char *e = strchr(p + 1, '$');
        if (!e) { sb_append(&b, p); break; }
        char id[64], fmt[16] = "";
        size_t l = (size_t)(e - p - 1);
        if (l >= sizeof id) l = sizeof id - 1;
        memcpy(id, p + 1, l);
        id[l] = 0;
        char *pc = strchr(id, '%');
        if (pc) { snprintf(fmt, sizeof fmt, "%s", pc); *pc = 0; }
        int width = 0;
        if (fmt[0]) width = atoi(fmt + (fmt[1] == '0' ? 2 : 1));
        if (!id[0]) sb_append(&b, "$");
        else if (!strcmp(id, "RepresentationID")) sb_append(&b, r->id);
        else if (!strcmp(id, "Number")) sb_printf(&b, "%0*lld", width, (long long)number);
        else if (!strcmp(id, "Time")) sb_printf(&b, "%0*llu", width, (unsigned long long)time);
        else if (!strcmp(id, "Bandwidth")) sb_printf(&b, "%0*d", width, r->bw);
        else { sb_append(&b, "$"); sb_append(&b, id); sb_append(&b, "$"); }
        p = e + 1;
    }
    char *u = hls_resolve(r->base, b.s);
    sb_free(&b);
    return u;
}

DashSeg dash_init_seg(const DashRep *r) {
    DashSeg s = { 0 };
    if (r->addr == DASH_TEMPLATE && r->init) s.url = dash_expand(r->init, r, r->start_number, 0);
    else if (r->init && *r->init) s.url = hls_resolve(r->base, r->init);
    else if (r->init_r1 > 0 || r->addr == DASH_BASE) s.url = xstrdup(r->base);
    s.r0 = r->init_r0;
    s.r1 = r->init_r1;
    return s;
}

static void push_seg(DashSeg **v, int *n, int *cap, char *url, uint64_t r0, uint64_t r1, double t, double d) {
    if (*n == *cap) {
        int capacity = *cap ? *cap * 2 : 128;
        DashSeg *next = realloc(*v, sizeof *next * (size_t)capacity);
        if (!next) { free(url); return; }
        *cap = capacity;
        *v = next;
    }
    DashSeg *s = &(*v)[(*n)++];
    s->url = url; s->r0 = r0; s->r1 = r1; s->t = t; s->d = d;
}

int dash_segments(const DashMpd *m, const DashRep *r, double now, DashSeg **out) {
    DashSeg *v = NULL;
    int n = 0, cap = 0;
    *out = NULL;
    if (!r->timescale) return 0;
    double ts = (double)r->timescale;
    double pstart = m->period_start;
    /* live: media time that is available now, relative to the period */
    double live_edge = m->live ? now - m->ast - pstart : 0;
    double period_end = m->period_dur > 0 ? m->period_dur : m->live ? live_edge : 0;
    if (r->addr == DASH_LIST) {
        double d = r->dur ? r->dur / ts : 0, t = 0;
        for (int i = 0; i < r->nlist && n < MAX_SEGS; i++, t += d)
            push_seg(&v, &n, &cap, r->lurl[i][0] ? hls_resolve(r->base, r->lurl[i]) : xstrdup(r->base), r->lrange[i][0], r->lrange[i][1], pstart + t, d);
    } else if (r->addr == DASH_TEMPLATE && r->ntl && r->media) {
        uint64_t t = 0;
        int64_t num = r->start_number >= 0 ? r->start_number : 1;
        for (int i = 0; i < r->ntl && n < MAX_SEGS; i++) {
            const DashS *s = &r->tl[i];
            if (s->t != (uint64_t)-1) t = s->t;
            if (!s->d) continue;
            int64_t rep = s->r;
            if (rep < 0) {
                /* repeat until the next S, the end of the period, or (live) now */
                double until;
                if (i + 1 < r->ntl && r->tl[i + 1].t != (uint64_t)-1) until = (double)r->tl[i + 1].t;
                else until = (m->live ? live_edge : period_end) * ts + (double)r->pto;
                rep = (int64_t)ceil((until - (double)t) / (double)s->d) - 1;
                if (rep < 0) rep = 0;
            }
            /* Jump over old repeats in a rolling manifest before expanding URLs. */
            if (rep >= INT64_MAX - num || (uint64_t)rep >= (UINT64_MAX - t) / s->d) break;
            int64_t first = 0, last = rep;
            if (m->live && m->ast > 0) {
                double begin = ((double)t - (double)r->pto) / ts;
                double duration = s->d / ts;
                double edge = (live_edge + 0.5 - begin) / duration;
                double depth = m->tsbd > 0 ? m->tsbd : 60;
                if (edge < 1) break;
                if (edge <= (double)last) last = (int64_t)edge - 1;
                double expired = (live_edge - depth - begin) / duration;
                if (expired > last) first = last + 1;
                else if (expired > 0) first = (int64_t)expired;
            }
            uint64_t item_time = t + (uint64_t)first * s->d;
            for (int64_t k = first; k <= last && k - first < MAX_SEGS && n < MAX_SEGS; k++, item_time += s->d) {
                double st = ((double)item_time - (double)r->pto) / ts;
                push_seg(&v, &n, &cap, dash_expand(r->media, r, num + k, item_time), 0, 0, pstart + st, s->d / ts);
            }
            t += (uint64_t)(rep + 1) * s->d;
            num += rep + 1;
        }
        if (m->live && m->tsbd > 0) {   /* drop what fell out of the time-shift window */
            int drop = 0;
            while (drop < n - 1 && v[drop].t - pstart < live_edge - m->tsbd) drop++;
            for (int i = 0; i < drop; i++) free(v[i].url);
            memmove(v, v + drop, sizeof(DashSeg) * (size_t)(n - drop));
            n -= drop;
        }
    } else if (r->addr == DASH_TEMPLATE && r->dur && r->media) {
        double d = (double)r->dur / ts;
        int64_t first = 0, last;
        if (m->live) {
            last = (int64_t)floor(live_edge / d) - 1;   /* the last complete segment */
            double depth = m->tsbd > 0 ? m->tsbd : 60;
            first = (int64_t)ceil((live_edge - depth) / d);
            if (first < 0) first = 0;
            if (last - first > 600) first = last - 600;
        } else {
            last = period_end > 0 ? (int64_t)ceil(period_end / d - 0.001) - 1 : -1;
        }
        for (int64_t i = first; i <= last && n < MAX_SEGS; i++)
            push_seg(&v, &n, &cap, dash_expand(r->media, r, r->start_number + i, r->pto + (uint64_t)i * r->dur), 0, 0,
                     pstart + (double)i * d, d);
    } else {
        return 0;   /* SegmentBase: the caller reads the index */
    }
    *out = v;
    return n;
}

void dash_segs_free(DashSeg *s, int n) {
    for (int i = 0; i < n; i++) free(s[i].url);
    free(s);
}
