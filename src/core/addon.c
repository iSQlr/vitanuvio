#include "addon.h"
#include "common.h"
#include "json.h"
#include "net.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* ------------------------------------------------------------------ */
/* helpers                                                            */

static char **str_array(const JNode *arr, int *count) {
    *count = 0;
    if (!arr || arr->type != J_ARR || arr->len == 0) return NULL;
    char **out = calloc((size_t)arr->len, sizeof(char *));
    if (!out) return NULL;
    int n = 0;
    for (JNode *c = arr->child; c; c = c->next)
        if (c->type == J_STR) out[n++] = xstrdup(c->str);
    *count = n;
    return out;
}

static void free_str_array(char **a, int n) {
    if (!a) return;
    for (int i = 0; i < n; i++) free(a[i]);
    free(a);
}

static int str_in(char **a, int n, const char *s) {
    for (int i = 0; i < n; i++)
        if (a[i] && s && strcmp(a[i], s) == 0) return 1;
    return 0;
}

static char *trim_dup(const char *s) {
    if (!s) return NULL;
    while (*s && isspace((unsigned char)*s)) s++;
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) n--;
    return xstrndup(s, n);
}

/* ------------------------------------------------------------------ */
/* manifest                                                           */

char *addon_normalize_url(const char *input) {
    char *s = trim_dup(input);
    if (!s || !*s) { free(s); return NULL; }
    char *url;
    if (str_starts_with(s, "stremio://")) url = str_printf("https://%s", s + 10);
    else if (str_starts_with(s, "http://") || str_starts_with(s, "https://")) url = xstrdup(s);
    else url = str_printf("https://%s", s);
    free(s);
    if (!url) return NULL;
    /* path part without query */
    char *q = strchr(url, '?');
    size_t plen = q ? (size_t)(q - url) : strlen(url);
    char *path = xstrndup(url, plen);
    if (!path) { free(url); return NULL; }
    if (!str_ends_with(path, "/manifest.json")) {
        while (plen > 0 && path[plen - 1] == '/') path[--plen] = '\0';
        char *n = str_printf("%s/manifest.json%s", path, q ? q : "");
        free(url);
        url = n;
    }
    free(path);
    return url;
}

char *addon_base_from_manifest(const char *manifest_url) {
    if (!manifest_url) return NULL;
    const char *q = strchr(manifest_url, '?');
    size_t n = q ? (size_t)(q - manifest_url) : strlen(manifest_url);
    char *b = xstrndup(manifest_url, n);
    if (!b) return NULL;
    if (str_ends_with(b, "/manifest.json")) b[n - strlen("/manifest.json")] = '\0';
    size_t bl = strlen(b);
    while (bl > 0 && b[bl - 1] == '/') b[--bl] = '\0';
    return b;
}

Addon *addon_new(const char *manifest_url) {
    Addon *a = calloc(1, sizeof(Addon));
    if (!a) return NULL;
    a->enabled = 1;
    a->manifest_url = xstrdup(manifest_url);
    a->base_url = addon_base_from_manifest(manifest_url);
    a->name = xstrdup(manifest_url);
    return a;
}

static void addon_clear_manifest(Addon *a) {
    free(a->id); free(a->name); free(a->version); free(a->description); free(a->logo);
    a->id = a->name = a->version = a->description = a->logo = NULL;
    free_str_array(a->types, a->ntypes);
    free_str_array(a->prefixes, a->nprefixes);
    a->types = a->prefixes = NULL;
    a->ntypes = a->nprefixes = 0;
    for (int i = 0; i < a->nres; i++) {
        free(a->res[i].name);
        free_str_array(a->res[i].types, a->res[i].ntypes);
        free_str_array(a->res[i].prefixes, a->res[i].nprefixes);
    }
    free(a->res);
    a->res = NULL;
    a->nres = 0;
    for (int i = 0; i < a->ncats; i++) {
        free(a->cats[i].type); free(a->cats[i].id); free(a->cats[i].name);
        for (int g = 0; g < a->cats[i].ngenres; g++) free(a->cats[i].genres[g]);
        free(a->cats[i].genres);
    }
    free(a->cats);
    a->cats = NULL;
    a->ncats = 0;
}

int addon_parse_manifest(Addon *a, const char *json, unsigned long len) {
    JNode *root = json_parse(json, len);
    if (!root || root->type != J_OBJ || !json_str(root, "id")) {
        json_free(root);
        return -1;
    }
    addon_clear_manifest(a);
    a->id = xstrdup(json_str(root, "id"));
    a->name = xstrdup(json_str(root, "name") ? json_str(root, "name") : a->id);
    a->version = xstrdup(json_str(root, "version"));
    a->description = xstrdup(json_str(root, "description"));
    a->logo = xstrdup(json_str(root, "logo"));
    a->types = str_array(json_arr(root, "types"), &a->ntypes);
    a->prefixes = str_array(json_arr(root, "idPrefixes"), &a->nprefixes);

    JNode *res = json_arr(root, "resources");
    if (res && res->len > 0) {
        a->res = calloc((size_t)res->len, sizeof(AddonResource));
        for (JNode *r = res->child; r && a->res; r = r->next) {
            AddonResource *ar = &a->res[a->nres];
            if (r->type == J_STR) {
                ar->name = xstrdup(r->str);
            } else if (r->type == J_OBJ && json_str(r, "name")) {
                ar->name = xstrdup(json_str(r, "name"));
                JNode *t = json_arr(r, "types");
                JNode *p = json_arr(r, "idPrefixes");
                if (t) { ar->has_types = 1; ar->types = str_array(t, &ar->ntypes); }
                if (p) { ar->has_prefixes = 1; ar->prefixes = str_array(p, &ar->nprefixes); }
            } else continue;
            a->nres++;
        }
    }

    JNode *cats = json_arr(root, "catalogs");
    if (cats && cats->len > 0) {
        a->cats = calloc((size_t)cats->len, sizeof(AddonCatalog));
        for (JNode *c = cats->child; c && a->cats; c = c->next) {
            if (c->type != J_OBJ || !json_str(c, "type") || !json_str(c, "id")) continue;
            AddonCatalog *ac = &a->cats[a->ncats++];
            ac->type = xstrdup(json_str(c, "type"));
            ac->id = xstrdup(json_str(c, "id"));
            ac->name = xstrdup(json_str(c, "name") ? json_str(c, "name") : ac->id);
            /* new-style extra */
            JNode *extra = json_arr(c, "extra");
            if (extra) {
                for (JNode *e = extra->child; e; e = e->next) {
                    const char *en = json_str(e, "name");
                    if (!en) continue;
                    int req = json_bool(e, "isRequired", 0);
                    if (strcmp(en, "search") == 0) {
                        ac->supports_search = 1;
                        if (req) ac->search_required = 1;
                    } else if (req) {
                        ac->requires_other_extra = 1;
                    }
                    if (strcmp(en, "genre") == 0) {
                        ac->supports_genre = 1;
                        if (req) ac->genre_required = 1;
                        JNode *opts = json_arr(e, "options");
                        if (opts && opts->len > 0 && !ac->genres) {
                            ac->genres = calloc((size_t)opts->len, sizeof(char *));
                            for (JNode *o = opts->child; o && ac->genres; o = o->next)
                                if (o->type == J_STR && o->str[0]) ac->genres[ac->ngenres++] = xstrdup(o->str);
                        }
                    } else if (strcmp(en, "skip") == 0) {
                        ac->supports_skip = 1;
                    } else if (req && strcmp(en, "search") != 0) {
                        ac->other_required = 1;
                    }
                }
            }
            /* legacy catalog-level genre list */
            JNode *lg = json_arr(c, "genres");
            if (lg && lg->len > 0 && !ac->genres) {
                ac->genres = calloc((size_t)lg->len, sizeof(char *));
                for (JNode *o = lg->child; o && ac->genres; o = o->next)
                    if (o->type == J_STR && o->str[0]) ac->genres[ac->ngenres++] = xstrdup(o->str);
            }
            /* legacy extraSupported / extraRequired */
            JNode *es = json_arr(c, "extraSupported");
            if (es)
                for (JNode *e = es->child; e; e = e->next) {
                    if (e->type != J_STR) continue;
                    if (strcmp(e->str, "search") == 0) ac->supports_search = 1;
                    else if (strcmp(e->str, "genre") == 0) ac->supports_genre = 1;
                    else if (strcmp(e->str, "skip") == 0) ac->supports_skip = 1;
                }
            JNode *er = json_arr(c, "extraRequired");
            if (er)
                for (JNode *e = er->child; e; e = e->next) {
                    if (e->type != J_STR) continue;
                    if (strcmp(e->str, "search") == 0) ac->search_required = 1;
                    else ac->requires_other_extra = 1;
                    if (strcmp(e->str, "genre") == 0) ac->genre_required = ac->supports_genre = 1;
                    else if (strcmp(e->str, "search") != 0) ac->other_required = 1;
                }
            if (ac->ngenres) ac->supports_genre = 1;
        }
    }
    a->loaded = 1;
    a->failed = 0;
    json_free(root);
    return 0;
}

int addon_fetch_manifest(Addon *a) {
    char *body = NULL;
    size_t len = 0;
    int st = http_get(a->manifest_url, NULL, 0, &body, &len, 2 * 1024 * 1024);
    int ok = -1;
    if (st == 200 && body) ok = addon_parse_manifest(a, body, len);
    free(body);
    if (ok != 0) a->failed = 1;
    return ok;
}

void addon_free(Addon *a) {
    if (!a) return;
    addon_clear_manifest(a);
    free(a->manifest_url);
    free(a->base_url);
    free(a);
}

int addon_supports(const Addon *a, const char *resource, const char *type, const char *id) {
    if (!a || !a->enabled || !a->loaded) return 0;
    for (int i = 0; i < a->nres; i++) {
        const AddonResource *r = &a->res[i];
        if (!r->name || strcmp(r->name, resource) != 0) continue;
        char **types = r->has_types ? r->types : a->types;
        int ntypes = r->has_types ? r->ntypes : a->ntypes;
        if (type && ntypes > 0 && !str_in(types, ntypes, type)) continue;
        char **pre = r->has_prefixes ? r->prefixes : a->prefixes;
        int npre = r->has_prefixes ? r->nprefixes : a->nprefixes;
        if (id && npre > 0) {
            int match = 0;
            for (int k = 0; k < npre; k++)
                if (pre[k] && str_starts_with(id, pre[k])) { match = 1; break; }
            if (!match) continue;
        }
        return 1;
    }
    return 0;
}

char *addon_resource_url(const Addon *a, const char *resource, const char *type,
                         const char *id, const char *extra) {
    char *eid = url_encode_component(id, 1);
    char *etype = url_encode_component(type, 0);
    char *url;
    if (extra && *extra)
        url = str_printf("%s/%s/%s/%s/%s.json", a->base_url, resource, etype, eid, extra);
    else
        url = str_printf("%s/%s/%s/%s.json", a->base_url, resource, etype, eid);
    free(eid);
    free(etype);
    return url;
}

static char *join_strings(const JNode *arr, int max_items) {
    if (!arr || arr->type != J_ARR) return NULL;
    size_t total = 1;
    int n = 0;
    for (JNode *c = arr->child; c && n < max_items; c = c->next)
        if (c->type == J_STR && c->str) { total += strlen(c->str) + 2; n++; }
    if (n == 0) return NULL;
    char *out = malloc(total);
    if (!out) return NULL;
    out[0] = '\0';
    n = 0;
    for (JNode *c = arr->child; c && n < max_items; c = c->next) {
        if (c->type != J_STR || !c->str) continue;
        if (n++) strcat(out, ", ");
        strcat(out, c->str);
    }
    return out;
}

/* ------------------------------------------------------------------ */
/* catalog                                                            */

static char *rating_str(const JNode *o) {
    JNode *r = json_get(o, "imdbRating");
    if (!r) return NULL;
    if (r->type == J_STR && r->str && *r->str) return xstrdup(r->str);
    if (r->type == J_NUM) return str_printf("%.1f", r->num);
    return NULL;
}

int metalist_parse(MetaList *out, const char *json, unsigned long len) {
    out->items = NULL;
    out->count = 0;
    JNode *root = json_parse(json, len);
    JNode *metas = json_arr(root, "metas");
    if (!metas) { json_free(root); return -1; }
    if (metas->len > 0) out->items = calloc((size_t)metas->len, sizeof(MetaPreview));
    for (JNode *m = metas ? metas->child : NULL; m && out->items; m = m->next) {
        const char *id = json_str(m, "id");
        if (!id) continue;
        MetaPreview *p = &out->items[out->count++];
        p->id = xstrdup(id);
        p->type = xstrdup(json_str(m, "type") ? json_str(m, "type") : "movie");
        p->name = xstrdup(json_str(m, "name") ? json_str(m, "name") : id);
        p->poster = xstrdup(json_str(m, "poster"));
        p->release = xstrdup(json_str(m, "releaseInfo"));
        p->background = xstrdup(json_str(m, "background"));
        p->logo = xstrdup(json_str(m, "logo"));
        p->description = xstrdup(json_str(m, "description"));
        p->genres = join_strings(json_arr(m, "genres"), 3);
        if (!p->genres) p->genres = join_strings(json_arr(m, "genre"), 3);
        char *r = rating_str(m);
        p->rating = r ? (float)atof(r) : 0.0f;
        free(r);
    }
    json_free(root);
    return 0;
}

void metalist_free(MetaList *l) {
    if (!l) return;
    for (int i = 0; i < l->count; i++) {
        MetaPreview *p = &l->items[i];
        free(p->id); free(p->type); free(p->name); free(p->poster); free(p->release);
        free(p->background); free(p->logo); free(p->description); free(p->genres);
    }
    free(l->items);
    l->items = NULL;
    l->count = 0;
}

/* ------------------------------------------------------------------ */
/* meta                                                               */

static int video_cmp(const void *a, const void *b) {
    const Video *x = a, *y = b;
    /* specials (season 0) go last */
    int sx = x->season == 0 ? 100000 : x->season;
    int sy = y->season == 0 ? 100000 : y->season;
    if (sx != sy) return sx < sy ? -1 : 1;
    if (x->episode != y->episode) return x->episode < y->episode ? -1 : 1;
    return 0;
}

static int valid_youtube_id(const char *id) {
    if (!id || !*id || strlen(id) > 64) return 0;
    for (const char *p = id; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
              (*p >= '0' && *p <= '9') || *p == '_' || *p == '-')) return 0;
    return 1;
}

Meta *meta_parse(const char *json, unsigned long len) {
    JNode *root = json_parse(json, len);
    JNode *m = json_get(root, "meta");
    if (!m || m->type != J_OBJ || !json_str(m, "id")) { json_free(root); return NULL; }
    Meta *meta = calloc(1, sizeof(Meta));
    if (!meta) { json_free(root); return NULL; }
    meta->id = xstrdup(json_str(m, "id"));
    meta->type = xstrdup(json_str(m, "type") ? json_str(m, "type") : "movie");
    meta->name = xstrdup(json_str(m, "name") ? json_str(m, "name") : meta->id);
    meta->poster = xstrdup(json_str(m, "poster"));
    meta->background = xstrdup(json_str(m, "background"));
    meta->logo = xstrdup(json_str(m, "logo"));
    meta->description = xstrdup(json_str(m, "description"));
    const char *rel = json_str(m, "releaseInfo");
    if (rel) meta->release = xstrdup(rel);
    else if (json_get(m, "year")) {
        JNode *y = json_get(m, "year");
        if (y->type == J_STR) meta->release = xstrdup(y->str);
        else if (y->type == J_NUM) meta->release = str_printf("%d", (int)y->num);
    }
    meta->runtime = xstrdup(json_str(m, "runtime"));
    meta->genres = join_strings(json_arr(m, "genres"), 4);
    if (!meta->genres) meta->genres = join_strings(json_arr(m, "genre"), 4);
    meta->rating = rating_str(m);
    meta->cast = join_strings(json_arr(m, "cast"), 4);
    JNode *trailers = json_arr(m, "trailerStreams");
    const char *trailer_id = NULL;
    for (JNode *t = trailers ? trailers->child : NULL; t; t = t->next) {
        const char *id = json_str(t, "ytId");
        if (valid_youtube_id(id)) { trailer_id = id; break; }
    }
    if (!trailer_id) {
        trailers = json_arr(m, "trailers");
        for (JNode *t = trailers ? trailers->child : NULL; t; t = t->next) {
            const char *id = json_str(t, "source");
            if (valid_youtube_id(id)) { trailer_id = id; break; }
        }
    }
    if (trailer_id) meta->trailer_id = xstrdup(trailer_id);

    JNode *vids = json_arr(m, "videos");
    if (vids && vids->len > 0) {
        meta->videos = calloc((size_t)vids->len, sizeof(Video));
        for (JNode *v = vids->child; v && meta->videos; v = v->next) {
            const char *vid = json_str(v, "id");
            if (!vid) continue;
            Video *dv = &meta->videos[meta->nvideos++];
            dv->id = xstrdup(vid);
            const char *t = json_str(v, "title");
            if (!t) t = json_str(v, "name");
            dv->title = xstrdup(t);
            const char *ov = json_str(v, "overview");
            if (!ov) ov = json_str(v, "description");
            dv->overview = xstrdup(ov);
            dv->released = xstrdup(json_str(v, "released"));
            dv->thumbnail = xstrdup(json_str(v, "thumbnail"));
            dv->season = (int)json_num(v, "season", 0);
            double ep = json_num(v, "episode", -1);
            if (ep < 0) ep = json_num(v, "number", 0);
            dv->episode = (int)ep;
        }
        if (meta->nvideos > 1) qsort(meta->videos, (size_t)meta->nvideos, sizeof(Video), video_cmp);
    }
    json_free(root);
    return meta;
}

void meta_free(Meta *m) {
    if (!m) return;
    free(m->id); free(m->type); free(m->name); free(m->poster); free(m->background);
    free(m->description); free(m->release); free(m->runtime); free(m->genres);
    free(m->rating); free(m->cast); free(m->logo);
    free(m->trailer_id);
    for (int i = 0; i < m->nvideos; i++) {
        Video *v = &m->videos[i];
        free(v->id); free(v->title); free(v->overview); free(v->released); free(v->thumbnail);
    }
    free(m->videos);
    free(m);
}

/* ------------------------------------------------------------------ */
/* streams                                                            */

static int str_ends_with_ci(const char *s, const char *suf) {
    size_t a = strlen(s), b = strlen(suf);
    return a >= b && strcasecmp(s + a - b, suf) == 0;
}

int stream_label_quality(const char *text) {
    int q = 0;
    if (str_icontains(text, "2160p") || str_icontains(text, "4k")) q = 2160;
    else if (str_icontains(text, "1080p")) q = 1080;
    else if (str_icontains(text, "720p")) q = 720;
    else if (str_icontains(text, "576p")) q = 576;
    else if (str_icontains(text, "480p")) q = 480;
    else if (str_icontains(text, "360p")) q = 360;
    return q;
}

Compat stream_compat(const char *text, int not_web_ready, int *quality_out) {
    static const char *bad[] = { "hevc", "x265", "h265", "h.265", "10bit", "10-bit", "hdr",
                                 "dolby vision", "dovi", "av1", ".mkv", "mkv", "2160p", "4k",
                                 "uhd", "remux", "vp9", "xvid", "divx", ".avi", ".webm" };
    static const char *good[] = { "x264", "h264", "h.264", "avc" };
    int q = stream_label_quality(text);
    if (quality_out) *quality_out = q;
    /* HLS / DASH / MPEG-TS: played by the H.264 engine, which picks a variant the Vita can take,
     * so only the codec matters (and the label's quality doesn't limit it) */
    static const char *codec_bad[] = { "hevc", "x265", "h265", "h.265", "10bit", "10-bit", "dolby vision", "dovi", "av1", "vp9", "mpeg2", "mpeg-2" };
    int manifest = str_icontains(text, ".m3u8") || str_icontains(text, "hls") ||
                   str_icontains(text, ".mpd") || str_icontains(text, "format=mpd");
    if (manifest || str_icontains(text, ".ts?") || str_ends_with_ci(text, ".ts")) {
        for (int i = 0; i < ARRAY_LEN(codec_bad); i++)
            if (str_icontains(text, codec_bad[i])) return COMPAT_UNLIKELY;
        if (manifest) {
            if (quality_out) *quality_out = 0;
            return COMPAT_LIKELY;
        }
        return q > 1080 ? COMPAT_UNLIKELY : COMPAT_LIKELY;
    }
    for (int i = 0; i < ARRAY_LEN(bad); i++)
        if (str_icontains(text, bad[i])) return COMPAT_UNLIKELY;
    for (int i = 0; i < ARRAY_LEN(good); i++)
        if (str_icontains(text, good[i])) return COMPAT_LIKELY;
    if (not_web_ready) return COMPAT_UNLIKELY;
    return COMPAT_UNKNOWN;
}

int streams_parse(StreamList *out, const char *addon_name, const char *json, unsigned long len) {
    memset(out, 0, sizeof(*out));
    JNode *root = json_parse(json, len);
    JNode *arr = json_arr(root, "streams");
    if (!arr) { json_free(root); return -1; }
    if (arr->len > 0) out->items = calloc((size_t)arr->len, sizeof(Stream));
    for (JNode *s = arr->child; s && out->items; s = s->next) {
        if (s->type != J_OBJ) continue;
        const char *url = json_str(s, "url");
        if (!url || !(str_starts_with(url, "http://") || str_starts_with(url, "https://"))) {
            out->hidden_unsupported++;
            continue;
        }
        Stream *st = &out->items[out->count++];
        st->addon_name = xstrdup(addon_name);
        st->url = xstrdup(url);
        st->name = xstrdup(json_str(s, "name") ? json_str(s, "name") : addon_name);
        const char *t = json_str(s, "title");
        if (!t) t = json_str(s, "description");
        st->title = xstrdup(t ? t : "");
        JNode *bh = json_get(s, "behaviorHints");
        int nwr = json_bool(bh, "notWebReady", 0);
        st->binge_group = xstrdup(json_str(bh, "bingeGroup"));
        st->downloadable = json_bool(bh, "downloadable", json_bool(s, "downloadable", 0));
        st->filename = xstrdup(json_str(bh, "filename"));
        JNode *ph = json_get(bh, "proxyHeaders");
        JNode *rq = json_get(ph, "request");
        if (rq && rq->type == J_OBJ && rq->len > 0) {
            st->hdr_names = calloc((size_t)rq->len, sizeof(char *));
            st->hdr_values = calloc((size_t)rq->len, sizeof(char *));
            for (JNode *h = rq->child; h && st->hdr_names && st->hdr_values; h = h->next) {
                if (h->type != J_STR || !h->key) continue;
                st->hdr_names[st->nhdr] = xstrdup(h->key);
                st->hdr_values[st->nhdr] = xstrdup(h->str);
                st->nhdr++;
            }
        }
        char *text = str_printf("%s %s %s %s", st->name ? st->name : "", st->title ? st->title : "",
                                json_str(bh, "filename") ? json_str(bh, "filename") : "", url);
        st->compat = stream_compat(text, nwr, &st->quality);
        free(text);
    }
    json_free(root);
    return 0;
}

void stream_free_fields(Stream *s) {
    free(s->addon_name); free(s->name); free(s->title); free(s->url); free(s->binge_group); free(s->filename);
    for (int i = 0; i < s->nhdr; i++) { free(s->hdr_names[i]); free(s->hdr_values[i]); }
    free(s->hdr_names);
    free(s->hdr_values);
    memset(s, 0, sizeof(*s));
}

void streams_append(StreamList *dst, StreamList *src) {
    dst->hidden_unsupported += src->hidden_unsupported;
    if (src->count > 0) {
        Stream *n = realloc(dst->items, sizeof(Stream) * (size_t)(dst->count + src->count));
        if (n) {
            memcpy(n + dst->count, src->items, sizeof(Stream) * (size_t)src->count);
            dst->items = n;
            dst->count += src->count;
        } else {
            for (int i = 0; i < src->count; i++) stream_free_fields(&src->items[i]);
        }
    }
    free(src->items);
    src->items = NULL;
    src->count = 0;
    src->hidden_unsupported = 0;
}

static int quality_rank(int q) {
    switch (q) {
        case 720: return 0;
        case 576: return 1;
        case 480: return 2;
        case 1080: return 3;
        case 0: return 4;
        case 360: return 5;
        default: return 6;
    }
}

void streams_sort(StreamList *l) {
    /* stable insertion sort: keeps add-on order within equal ranks */
    for (int i = 1; i < l->count; i++) {
        Stream key = l->items[i];
        int kr = (int)key.compat * 10 + quality_rank(key.quality);
        int j = i - 1;
        while (j >= 0 && (int)l->items[j].compat * 10 + quality_rank(l->items[j].quality) > kr) {
            l->items[j + 1] = l->items[j];
            j--;
        }
        l->items[j + 1] = key;
    }
}

void streamlist_free(StreamList *l) {
    if (!l) return;
    for (int i = 0; i < l->count; i++) stream_free_fields(&l->items[i]);
    free(l->items);
    memset(l, 0, sizeof(*l));
}

/* ------------------------------------------------------------------ */
/* fetches                                                            */

int addon_fetch_catalog(const Addon *a, const AddonCatalog *c, const char *extra, MetaList *out) {
    out->items = NULL;
    out->count = 0;
    char *url = addon_resource_url(a, "catalog", c->type, c->id, extra);
    if (!url) return -1;
    char *body = NULL;
    size_t len = 0;
    int st = http_get(url, NULL, 0, &body, &len, 6 * 1024 * 1024);
    free(url);
    int r = -1;
    if (st == 200 && body) r = metalist_parse(out, body, len);
    free(body);
    return r;
}

Meta *addon_fetch_meta(const Addon *a, const char *type, const char *id) {
    char *url = addon_resource_url(a, "meta", type, id, NULL);
    if (!url) return NULL;
    char *body = NULL;
    size_t len = 0;
    int st = http_get(url, NULL, 0, &body, &len, 12 * 1024 * 1024);
    free(url);
    Meta *m = NULL;
    if (st == 200 && body) m = meta_parse(body, len);
    free(body);
    return m;
}

int addon_fetch_streams(const Addon *a, const char *type, const char *id, StreamList *out) {
    memset(out, 0, sizeof(*out));
    char *url = addon_resource_url(a, "stream", type, id, NULL);
    if (!url) return -1;
    char *body = NULL;
    size_t len = 0;
    const HttpHeader fresh = { "Cache-Control", "no-cache" };
    int st = http_get(url, &fresh, 1, &body, &len, 6 * 1024 * 1024);
    free(url);
    int r = -1;
    if (st == 200 && body) r = streams_parse(out, a->name, body, len);
    free(body);
    return r;
}
