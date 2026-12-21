/* HLS playlist parsing (RFC 8216), just what playback needs. */
#include "hls.h"
#include "common.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

int hls_is_playlist(const char *t) {
    if (!t) return 0;
    if ((unsigned char)t[0] == 0xEF && (unsigned char)t[1] == 0xBB && (unsigned char)t[2] == 0xBF) t += 3;   /* BOM */
    while (*t == ' ' || *t == '\t' || *t == '\r' || *t == '\n') t++;
    return strncmp(t, "#EXTM3U", 7) == 0;
}

int hls_is_master(const char *t) { return t && strstr(t, "#EXT-X-STREAM-INF") != NULL; }

/* ------------------------------------------------------------------ URLs */

char *hls_resolve(const char *base, const char *ref) {
    if (!ref) return NULL;
    if (strstr(ref, "://")) return xstrdup(ref);
    if (!base) return xstrdup(ref);
    const char *sch = strstr(base, "://");
    if (!sch) return xstrdup(ref);
    if (ref[0] == '/' && ref[1] == '/') return str_printf("%.*s%s", (int)(sch - base + 1), base, ref);   /* "https:" + //host/x */
    const char *host = sch + 3;
    const char *path = host + strcspn(host, "/?#");
    if (ref[0] == '/') return str_printf("%.*s%s", (int)(path - base), base, ref);
    /* relative: the base's directory (drop the query and the last path segment) */
    size_t end = (size_t)(path - base) + strcspn(path, "?#");
    size_t dir = end;
    while (dir > (size_t)(path - base) && base[dir - 1] != '/') dir--;
    if (dir == (size_t)(path - base)) return str_printf("%.*s/%s", (int)dir, base, ref);
    /* fold leading "../" and "./" */
    while (1) {
        if (!strncmp(ref, "./", 2)) { ref += 2; continue; }
        if (!strncmp(ref, "../", 3)) {
            ref += 3;
            if (dir > (size_t)(path - base) + 1) {
                dir--;   /* past the trailing '/' */
                while (dir > (size_t)(path - base) && base[dir - 1] != '/') dir--;
            }
            continue;
        }
        break;
    }
    return str_printf("%.*s%s", (int)dir, base, ref);
}

/* ------------------------------------------------------------------ attribute lists */

/* value of KEY in an attribute list (KEY=VALUE,KEY="VA,LUE"), unquoted; NULL if missing */
static char *attr(const char *list, const char *key) {
    size_t kl = strlen(key);
    const char *p = list;
    while (p && *p) {
        while (*p == ' ' || *p == ',') p++;
        const char *eq = strchr(p, '=');
        if (!eq) return NULL;
        int match = (size_t)(eq - p) == kl && !strncasecmp(p, key, kl);
        const char *v = eq + 1, *ve;
        if (*v == '"') {
            v++;
            ve = strchr(v, '"');
            if (!ve) ve = v + strlen(v);
            p = *ve ? ve + 1 : ve;
        } else {
            ve = v + strcspn(v, ",\r\n");
            p = ve;
        }
        if (match) return xstrndup(v, (size_t)(ve - v));
    }
    return NULL;
}

static int hexval(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    c = tolower(c);
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static int parse_iv(const char *s, uint8_t iv[16]) {
    if (!s || (s[0] != '0') || (s[1] != 'x' && s[1] != 'X')) return 0;
    s += 2;
    size_t n = strlen(s);
    if (n > 32) return 0;
    memset(iv, 0, 16);
    /* right-aligned: a short value fills the low bytes */
    for (size_t i = 0; i < n; i++) {
        int v = hexval(s[n - 1 - i]);
        if (v < 0) return 0;
        iv[15 - i / 2] |= (uint8_t)(i & 1 ? v << 4 : v);
    }
    return 1;
}

/* next line (without CR/LF) into buf; returns pointer past it, NULL at the end */
static const char *next_line(const char *p, char *buf, size_t n) {
    if (!p || !*p) return NULL;
    size_t len = strcspn(p, "\r\n");
    size_t c = len < n - 1 ? len : n - 1;
    memcpy(buf, p, c);
    buf[c] = 0;
    p += len;
    while (*p == '\r' || *p == '\n') { if (*p == '\n') { p++; break; } p++; }
    /* trim trailing spaces */
    while (c && (buf[c - 1] == ' ' || buf[c - 1] == '\t')) buf[--c] = 0;
    return p;
}

/* ------------------------------------------------------------------ master */

int hls_parse_master(const char *text, const char *base, HlsVariant **out) {
    *out = NULL;
    int n = 0, cap = 0;
    HlsVariant *v = NULL, pending;
    int have = 0;
    memset(&pending, 0, sizeof pending);
    char line[4096];
    for (const char *p = text; (p = next_line(p, line, sizeof line));) {
        const char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        if (!*s) continue;
        if (!strncmp(s, "#EXT-X-STREAM-INF:", 18)) {
            free(pending.codecs); free(pending.audio_group);
            memset(&pending, 0, sizeof pending);
            const char *a = s + 18;
            char *bw = attr(a, "BANDWIDTH"), *res = attr(a, "RESOLUTION");
            pending.bandwidth = bw ? atoi(bw) : 0;
            if (res) sscanf(res, "%dx%d", &pending.width, &pending.height);
            pending.codecs = attr(a, "CODECS");
            pending.audio_group = attr(a, "AUDIO");
            free(bw); free(res);
            have = 1;
        } else if (*s == '#') {
            continue;
        } else if (have) {
            if (n == cap) {
                cap = cap ? cap * 2 : 8;
                HlsVariant *g = realloc(v, sizeof *v * (size_t)cap);
                if (!g) break;
                v = g;
            }
            pending.url = hls_resolve(base, s);
            v[n++] = pending;
            memset(&pending, 0, sizeof pending);
            have = 0;
        }
    }
    free(pending.codecs); free(pending.audio_group);
    *out = v;
    return n;
}

int hls_parse_audio(const char *text, const char *base, HlsRendition **out) {
    *out = NULL;
    int n = 0, cap = 0;
    HlsRendition *r = NULL;
    char line[4096];
    for (const char *p = text; (p = next_line(p, line, sizeof line));) {
        if (strncmp(line, "#EXT-X-MEDIA:", 13)) continue;
        const char *a = line + 13;
        char *type = attr(a, "TYPE");
        int audio = type && !strcasecmp(type, "AUDIO");
        free(type);
        if (!audio) continue;
        if (n == cap) {
            cap = cap ? cap * 2 : 8;
            HlsRendition *g = realloc(r, sizeof *r * (size_t)cap);
            if (!g) break;
            r = g;
        }
        HlsRendition *x = &r[n++];
        memset(x, 0, sizeof *x);
        x->group = attr(a, "GROUP-ID");
        x->name = attr(a, "NAME");
        x->lang = attr(a, "LANGUAGE");
        char *uri = attr(a, "URI"), *def = attr(a, "DEFAULT");
        if (uri) x->uri = hls_resolve(base, uri);
        x->is_default = def && !strcasecmp(def, "YES");
        free(uri);
        free(def);
    }
    *out = r;
    return n;
}

void hls_renditions_free(HlsRendition *r, int n) {
    for (int i = 0; r && i < n; i++) { free(r[i].group); free(r[i].name); free(r[i].lang); free(r[i].uri); }
    free(r);
}

void hls_variants_free(HlsVariant *v, int n) {
    for (int i = 0; v && i < n; i++) { free(v[i].url); free(v[i].codecs); free(v[i].audio_group); }
    free(v);
}

static int playable_codecs(const char *c) {
    if (!c || !*c) return 1;   /* unknown: try it */
    if (str_icontains(c, "hvc1") || str_icontains(c, "hev1") || str_icontains(c, "av01") || str_icontains(c, "vp09") ||
        str_icontains(c, "dvh1") || str_icontains(c, "dvhe")) return 0;
    return 1;
}

static int audio_ok(const char *c) {
    if (!c || !*c) return 1;
    if (str_icontains(c, "mp4a") || str_icontains(c, "mp3")) return 1;
    return !(str_icontains(c, "ec-3") || str_icontains(c, "opus") || str_icontains(c, "flac"));
}

/* CODECS lists audio only (an audio-only variant) */
static int audio_only(const char *c) {
    if (!c || !*c) return 0;
    return !(str_icontains(c, "avc") || str_icontains(c, "hvc") || str_icontains(c, "hev") || str_icontains(c, "av01") ||
             str_icontains(c, "vp0") || str_icontains(c, "dvh") || str_icontains(c, "mp4v"));
}

static int pick(const HlsVariant *v, int n, int max_h, int need_audio);

int hls_pick_variant(const HlsVariant *v, int n, int max_h) {
    int i = pick(v, n, max_h, 1);   /* sound the Vita can play, else picture only */
    if (i < 0) i = pick(v, n, max_h, 0);
    if (i < 0) i = pick(v, n, max_h, 2);   /* nothing with a picture: audio only */
    return i;
}

static int pick(const HlsVariant *v, int n, int max_h, int need_audio) {
    if (max_h <= 0) max_h = 576;
    int best = -1, smallest = -1;
    for (int i = 0; i < n; i++) {
        if (!playable_codecs(v[i].codecs) || (need_audio == 1 && !audio_ok(v[i].codecs))) continue;
        if (need_audio != 2 && audio_only(v[i].codecs)) continue;
        int h = v[i].height;
        /* without a resolution, judge by bitrate: ~2.5 Mbit/s is about what 540p needs */
        int fits = h ? h <= max_h : (v[i].bandwidth == 0 || v[i].bandwidth <= (max_h >= 540 ? 2800000 : max_h >= 480 ? 1800000 : 1000000));
        int key = h ? h : v[i].bandwidth / 5000;
        if (smallest < 0 || key < (v[smallest].height ? v[smallest].height : v[smallest].bandwidth / 5000)) smallest = i;
        if (!fits) continue;
        if (best < 0) { best = i; continue; }
        int bh = v[best].height;
        if (h > bh || (h == bh && v[i].bandwidth > v[best].bandwidth)) best = i;
    }
    return best >= 0 ? best : smallest;
}

static int same_group(const char *a, const char *b) {
    if (!a || !b) return !a && !b;
    return !strcmp(a, b);
}

int hls_abr_candidates(const HlsVariant *v, int n, int chosen, int *idx, int max) {
    if (chosen < 0 || chosen >= n) return 0;
    int need_audio = audio_ok(v[chosen].codecs), k = 0;
    for (int i = 0; i < n && k < max; i++) {
        if (i != chosen) {
            if (!playable_codecs(v[i].codecs) || audio_only(v[i].codecs)) continue;
            if (!same_group(v[i].audio_group, v[chosen].audio_group)) continue;
            if (need_audio && !audio_ok(v[i].codecs)) continue;
        }
        idx[k++] = i;
    }
    for (int i = 1; i < k; i++)   /* by bitrate, rising */
        for (int j = i; j > 0 && v[idx[j]].bandwidth < v[idx[j - 1]].bandwidth; j--) { int t = idx[j]; idx[j] = idx[j - 1]; idx[j - 1] = t; }
    return k;
}

int hls_abr_pick(const HlsVariant *v, const int *idx, int nidx, int max_h, int cap_kbps) {
    if (nidx <= 0) return -1;
    int best = -1;
    for (int i = 0; i < nidx; i++) {
        const HlsVariant *x = &v[idx[i]];
        if (max_h > 0 && x->height > max_h) continue;
        if (cap_kbps > 0 && x->bandwidth / 1000 > cap_kbps) continue;
        best = idx[i];   /* rising bitrate: the last that fits is the best */
    }
    if (best >= 0) return best;
    /* nothing fits: the lowest bitrate no taller than max_h, else the lowest of all */
    for (int i = 0; i < nidx; i++) if (max_h <= 0 || v[idx[i]].height <= max_h) return idx[i];
    return idx[0];
}

int hls_abr_limit(const int *idx, int nidx, int variant, int max_idx) {
    if (!idx || max_idx < 0 || max_idx >= nidx) return variant;
    for (int i = max_idx + 1; i < nidx; i++)
        if (idx[i] == variant) return idx[max_idx];
    return variant;
}

/* ------------------------------------------------------------------ media */

int hls_parse_media(const char *text, const char *base, HlsMedia *m) {
    memset(m, 0, sizeof *m);
    if (!hls_is_playlist(text)) return -1;
    int cap = 0;
    double dur = -1, t = 0;
    int disc = 0;
    int64_t br_len = -1, br_off = -1, next_off = 0;
    int key_method = HLS_KEY_NONE;
    char *key_url = NULL;
    uint8_t key_iv[16];
    int key_has_iv = 0;
    char *map_url = NULL;
    int64_t map_off = 0, map_len = -1;
    char line[4096];
    for (const char *p = text; (p = next_line(p, line, sizeof line));) {
        const char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        if (!*s) continue;
        if (!strncmp(s, "#EXTINF:", 8)) dur = atof(s + 8);
        else if (!strncmp(s, "#EXT-X-TARGETDURATION:", 22)) m->target = atof(s + 22);
        else if (!strncmp(s, "#EXT-X-MEDIA-SEQUENCE:", 22)) m->media_seq = atoll(s + 22);
        else if (!strncmp(s, "#EXT-X-ENDLIST", 14)) m->endlist = 1;
        else if (!strncmp(s, "#EXT-X-PLAYLIST-TYPE:VOD", 24)) m->endlist = 1;
        else if (!strncmp(s, "#EXT-X-DISCONTINUITY", 20) && strncmp(s, "#EXT-X-DISCONTINUITY-SEQUENCE", 29)) disc = 1;
        else if (!strncmp(s, "#EXT-X-MAP:", 11)) {
            char *uri = attr(s + 11, "URI"), *br = attr(s + 11, "BYTERANGE");
            m->fmp4 = 1;
            free(map_url);
            map_url = uri ? hls_resolve(base, uri) : NULL;
            map_len = -1;
            map_off = 0;
            if (br) { map_len = atoll(br); const char *at = strchr(br, '@'); map_off = at ? atoll(at + 1) : 0; }
            free(uri);
            free(br);
        }
        else if (!strncmp(s, "#EXT-X-BYTERANGE:", 17)) {
            br_len = atoll(s + 17);
            const char *at = strchr(s + 17, '@');
            br_off = at ? atoll(at + 1) : next_off;
        } else if (!strncmp(s, "#EXT-X-KEY:", 11)) {
            char *meth = attr(s + 11, "METHOD"), *uri = attr(s + 11, "URI"), *iv = attr(s + 11, "IV");
            free(key_url);
            key_url = NULL;
            key_has_iv = 0;
            if (!meth || !strcasecmp(meth, "NONE")) key_method = HLS_KEY_NONE;
            else if (!strcasecmp(meth, "AES-128") && uri) { key_method = HLS_KEY_AES128; key_url = hls_resolve(base, uri); key_has_iv = parse_iv(iv, key_iv); }
            else key_method = HLS_KEY_OTHER;   /* SAMPLE-AES, DRM: can't play */
            free(meth); free(uri); free(iv);
        } else if (*s == '#') {
            continue;
        } else {
            if (m->nseg == cap) {
                cap = cap ? cap * 2 : 64;
                HlsSegment *g = realloc(m->seg, sizeof *g * (size_t)cap);
                if (!g) break;
                m->seg = g;
            }
            HlsSegment *sg = &m->seg[m->nseg];
            memset(sg, 0, sizeof *sg);
            sg->url = hls_resolve(base, s);
            sg->duration = dur > 0 ? dur : (m->target > 0 ? m->target : 6);
            sg->start = t;
            sg->seq = m->media_seq + m->nseg;
            sg->discontinuity = disc;
            sg->br_len = br_len;
            sg->br_off = br_len >= 0 ? br_off : 0;
            if (br_len >= 0) next_off = br_off + br_len;
            sg->key_method = key_method;
            sg->key_url = xstrdup(key_url);
            sg->map_url = xstrdup(map_url);
            sg->map_off = map_off;
            sg->map_len = map_len;
            if (key_has_iv) memcpy(sg->iv, key_iv, 16);
            else for (int i = 0; i < 8; i++) sg->iv[15 - i] = (uint8_t)((uint64_t)sg->seq >> (8 * i));
            t += sg->duration;
            m->nseg++;
            dur = -1;
            disc = 0;
            br_len = -1;
        }
    }
    free(key_url);
    free(map_url);
    m->total = t;
    return m->nseg > 0 ? 0 : -1;
}

void hls_media_free(HlsMedia *m) {
    for (int i = 0; i < m->nseg; i++) { free(m->seg[i].url); free(m->seg[i].key_url); free(m->seg[i].map_url); }
    free(m->seg);
    memset(m, 0, sizeof *m);
}

int hls_segment_at(const HlsMedia *m, double sec) {
    if (!m->nseg) return -1;
    int lo = 0, hi = m->nseg - 1;
    while (lo < hi) {   /* last segment whose start <= sec */
        int mid = (lo + hi + 1) / 2;
        if (m->seg[mid].start <= sec) lo = mid; else hi = mid - 1;
    }
    return lo;
}

int hls_abr_start(const HlsVariant *v, const int *idx, int nidx, int max_h, int cap_kbps) {
    int best = -1;
    for (int i = 0; i < nidx; i++) {
        int k = idx[i];
        if (v[k].height < 480 || v[k].height > 576 || v[k].height > max_h ||
            (cap_kbps > 0 && v[k].bandwidth / 1000 > cap_kbps)) continue;
        int distance = abs(v[k].height - 540);
        if (best < 0 || distance < abs(v[best].height - 540) ||
            (distance == abs(v[best].height - 540) && v[k].bandwidth > v[best].bandwidth))
            best = k;
    }
    return best >= 0 ? best : hls_abr_pick(v, idx, nidx, max_h, cap_kbps);
}

/* Count only consecutive, adequately buffered samples for the same upgrade. */
int hls_upgrade_ready(int *votes, int *target, int want, int live, int buffered) {
    if (want < 0 || (live && !buffered)) { *votes = 0; return 0; }
    if (*target != want) { *target = want; *votes = 0; }
    return ++*votes >= (live ? 5 : 3);
}
