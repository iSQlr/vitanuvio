#include "store.h"
#include "common.h"
#include "json.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_PROGRESS 200

/* Nuvio profiles keep their own add-ons, progress, library, watched history and collections:
 * profile 1 (and signed out) in DATA_DIR itself, profile N in DATA_DIR/pN. settings.json is shared. */
static int g_store_profile = 1;
static char g_store_dir[300];
static char g_backend_dir[300];

void store_set_backend(const char *backend) {
    g_backend_dir[0] = g_store_dir[0] = 0;
    if (!backend || !*backend) return;
    uint64_t hash = UINT64_C(14695981039346656037);
    for (const unsigned char *c = (const unsigned char *)backend; *c; c++)
        hash = (hash ^ *c) * UINT64_C(1099511628211);
    snprintf(g_backend_dir, sizeof g_backend_dir, "%s/server-%016" PRIx64, DATA_DIR, hash);
    ensure_dir(g_backend_dir);
}

void store_set_profile(int profile) { g_store_profile = profile >= 2 && profile <= 6 ? profile : 1; g_store_dir[0] = 0; }
int store_profile(void) { return g_store_profile; }

const char *store_dir(void) {
    if (!g_store_dir[0]) {
        const char *base = g_backend_dir[0] ? g_backend_dir : DATA_DIR;
        if (g_store_profile <= 1) snprintf(g_store_dir, sizeof g_store_dir, "%s", base);
        else snprintf(g_store_dir, sizeof g_store_dir, "%s/p%d", base, g_store_profile);
    }
    return g_store_dir;
}

static void ensure_store_dir(void) {
    ensure_dir(DATA_DIR);
    if (g_backend_dir[0]) ensure_dir(g_backend_dir);
    if (g_store_profile > 1) ensure_dir(store_dir());
}

static char *data_path(const char *name) {
    if (!strcmp(name, "settings.json")) return str_printf("%s/%s", DATA_DIR, name);
    return str_printf("%s/%s", store_dir(), name);
}

int store_load_addon_urls(char ***urls_out) {
    *urls_out = NULL;
    char *path = data_path("addons.txt");
    size_t len = 0;
    char *txt = path ? file_read_all(path, &len) : NULL;
    free(path);
    if (!txt) {
        char **u = malloc(sizeof(char *));
        if (!u) return 0;
        u[0] = xstrdup(DEFAULT_ADDON_URL);
        *urls_out = u;
        return 1;
    }
    int cap = 8, n = 0;
    char **urls = malloc(sizeof(char *) * (size_t)cap);
    char *save = NULL;
    for (char *line = strtok_r(txt, "\r\n", &save); line && urls; line = strtok_r(NULL, "\r\n", &save)) {
        while (*line == ' ' || *line == '\t') line++;
        if (!*line || *line == '#') continue;
        if (n == cap) {
            cap *= 2;
            char **nu = realloc(urls, sizeof(char *) * (size_t)cap);
            if (!nu) break;
            urls = nu;
        }
        urls[n++] = xstrdup(line);
    }
    free(txt);
    *urls_out = urls;
    return n;
}

int store_save_addon_urls(char **urls, int count) {
    ensure_store_dir();
    size_t total = 1;
    for (int i = 0; i < count; i++) total += strlen(urls[i]) + 1;
    char *buf = malloc(total);
    if (!buf) return -1;
    char *o = buf;
    for (int i = 0; i < count; i++) {
        size_t l = strlen(urls[i]);
        memcpy(o, urls[i], l);
        o += l;
        *o++ = '\n';
    }
    *o = '\0';
    char *path = data_path("addons.txt");
    int r = path ? file_write_all(path, buf, (size_t)(o - buf)) : -1;
    free(path);
    free(buf);
    return r;
}

/* ------------------------------------------------------------------ */

static Progress g_prog[MAX_PROGRESS];
static int g_nprog = 0;
static uint64_t g_seq = 0;

/* newer by wall clock, falling back to local sequence */
static int newer(const Progress *a, const Progress *b) {
    if (a->last_watched != b->last_watched) return a->last_watched > b->last_watched;
    return a->updated > b->updated;
}

static void prog_free_entry(Progress *p) {
    free(p->video_id); free(p->meta_id); free(p->type); free(p->name);
    free(p->poster); free(p->episode_label);
    memset(p, 0, sizeof(*p));
}

void progress_free_all(void) {
    for (int i = 0; i < g_nprog; i++) prog_free_entry(&g_prog[i]);
    g_nprog = 0;
}

void progress_load(void) {
    progress_free_all();
    char *path = data_path("progress.json");
    size_t len = 0;
    char *txt = path ? file_read_all(path, &len) : NULL;
    free(path);
    if (!txt) return;
    JNode *root = json_parse(txt, len);
    free(txt);
    if (!root || root->type != J_ARR) { json_free(root); return; }
    for (JNode *e = root->child; e && g_nprog < MAX_PROGRESS; e = e->next) {
        const char *vid = json_str(e, "videoId");
        const char *mid = json_str(e, "metaId");
        if (!vid || !mid) continue;
        Progress *p = &g_prog[g_nprog++];
        p->video_id = xstrdup(vid);
        p->meta_id = xstrdup(mid);
        p->type = xstrdup(json_str(e, "type") ? json_str(e, "type") : "movie");
        p->name = xstrdup(json_str(e, "name") ? json_str(e, "name") : mid);
        p->poster = xstrdup(json_str(e, "poster"));
        p->episode_label = xstrdup(json_str(e, "episode"));
        p->position_ms = (uint64_t)json_num(e, "position", 0);
        p->duration_ms = (uint64_t)json_num(e, "duration", 0);
        p->updated = (uint64_t)json_num(e, "updated", 0);
        p->next_up = json_bool(e, "nextUp", 0);
        p->last_watched = (uint64_t)json_num(e, "lastWatched", 0);
        p->dirty = json_bool(e, "dirty", 0);
        p->removed = json_bool(e, "removed", 0);
        if (p->updated > g_seq) g_seq = p->updated;
    }
    json_free(root);
}

static void append(char **buf, size_t *len, size_t *cap, const char *s) {
    size_t l = strlen(s);
    if (*len + l + 1 > *cap) {
        size_t nc = (*cap + l + 1) * 2;
        char *nb = realloc(*buf, nc);
        if (!nb) return;
        *buf = nb;
        *cap = nc;
    }
    memcpy(*buf + *len, s, l + 1);
    *len += l;
}

void progress_save(void) {
    ensure_store_dir();
    size_t cap = 4096, len = 0;
    char *buf = malloc(cap);
    if (!buf) return;
    buf[0] = '\0';
    append(&buf, &len, &cap, "[\n");
    for (int i = 0; i < g_nprog; i++) {
        Progress *p = &g_prog[i];
        char *vid = json_escape(p->video_id), *mid = json_escape(p->meta_id);
        char *ty = json_escape(p->type), *nm = json_escape(p->name);
        char *po = p->poster ? json_escape(p->poster) : xstrdup("null");
        char *ep = p->episode_label ? json_escape(p->episode_label) : xstrdup("null");
        char *line = str_printf(
            "  {\"videoId\":%s,\"metaId\":%s,\"type\":%s,\"name\":%s,\"poster\":%s,"
            "\"episode\":%s,\"position\":%" PRIu64 ",\"duration\":%" PRIu64 ",\"updated\":%" PRIu64
            ",\"nextUp\":%s,\"lastWatched\":%" PRIu64 ",\"dirty\":%s,\"removed\":%s}%s\n",
            vid ? vid : "\"\"", mid ? mid : "\"\"", ty ? ty : "\"movie\"", nm ? nm : "\"\"",
            po ? po : "null", ep ? ep : "null", p->position_ms, p->duration_ms, p->updated,
            p->next_up ? "true" : "false", p->last_watched, p->dirty ? "true" : "false", p->removed ? "true" : "false",
            i + 1 < g_nprog ? "," : "");
        if (line) append(&buf, &len, &cap, line);
        free(line); free(vid); free(mid); free(ty); free(nm); free(po); free(ep);
    }
    append(&buf, &len, &cap, "]\n");
    char *path = data_path("progress.json");
    if (path) file_write_all(path, buf, len);
    free(path);
    free(buf);
}

const Progress *progress_get(const char *video_id) {
    if (!video_id) return NULL;
    for (int i = 0; i < g_nprog; i++)
        if (strcmp(g_prog[i].video_id, video_id) == 0) return &g_prog[i];
    return NULL;
}

const Progress *progress_latest_for_meta(const char *meta_id) {
    const Progress *best = NULL;
    if (!meta_id) return NULL;
    for (int i = 0; i < g_nprog; i++)
        if (strcmp(g_prog[i].meta_id, meta_id) == 0 && (!best || newer(&g_prog[i], best)))
            best = &g_prog[i];
    return best;
}

void progress_remove(const char *video_id) {
    for (int i = 0; i < g_nprog; i++) {
        if (strcmp(g_prog[i].video_id, video_id) == 0) {
            prog_free_entry(&g_prog[i]);
            memmove(&g_prog[i], &g_prog[i + 1], sizeof(Progress) * (size_t)(g_nprog - i - 1));
            g_nprog--;
            memset(&g_prog[g_nprog], 0, sizeof(Progress));
            return;
        }
    }
}

void progress_update(const char *video_id, const char *meta_id, const char *type,
                     const char *name, const char *poster, const char *episode_label,
                     uint64_t position_ms, uint64_t duration_ms) {
    if (!video_id || !meta_id) return;
    Progress *p = (Progress *)progress_get(video_id);
    if (!p) {
        if (g_nprog == MAX_PROGRESS) { /* drop oldest */
            int oldest = 0;
            for (int i = 1; i < g_nprog; i++)
                if (g_prog[i].updated < g_prog[oldest].updated) oldest = i;
            progress_remove(g_prog[oldest].video_id);
        }
        p = &g_prog[g_nprog++];
        memset(p, 0, sizeof(*p));
        p->video_id = xstrdup(video_id);
    }
#define SETS(field, val) do { char *t_ = xstrdup(val); free(p->field); p->field = t_; } while (0)
    SETS(meta_id, meta_id);
    SETS(type, type ? type : "movie");
    SETS(name, name ? name : meta_id);
    SETS(poster, poster);
    SETS(episode_label, episode_label);
#undef SETS
    p->position_ms = position_ms;
    p->duration_ms = duration_ms;
    p->updated = ++g_seq;
    p->next_up = 0;
    p->removed = 0;
    uint64_t now = epoch_ms();
    p->last_watched = now > p->last_watched ? now : p->last_watched + 1;
    p->dirty = 1;
}

int progress_reset(const char *video_id) {
    Progress *p = (Progress *)progress_get(video_id);
    if (!p || p->removed) return 0;
    if (p->next_up) {
        progress_remove(video_id);
    } else {
        p->position_ms = 0;
        p->duration_ms = 0;
        p->removed = 1;
        p->dirty = 1;
        uint64_t now = epoch_ms();
        p->last_watched = now > p->last_watched ? now : p->last_watched + 1;
    }
    progress_save();
    return 1;
}

void progress_remote_delete(const char *video_id, const char *meta_id, int season, int episode) {
    for (int i = g_nprog - 1; i >= 0; i--) {
        Progress *p = &g_prog[i];
        if (p->dirty || strcmp(p->meta_id, meta_id)) continue;
        int ps = -1, pe = -1;
        if (!p->episode_label || sscanf(p->episode_label, "S%dE%d", &ps, &pe) != 2)
            video_id_episode(p->video_id, &ps, &pe);
        if ((season == ps && episode == pe) || !strcmp(video_id, p->video_id))
            progress_remove(p->video_id);
    }
}

void progress_set_next_up(const char *video_id, const char *meta_id, const char *type,
                          const char *name, const char *poster, const char *episode_label) {
    const Progress *ex = progress_get(video_id);
    /* don't clobber real progress on that episode */
    if (ex && ex->removed) return;
    if (ex && !ex->next_up && ex->position_ms > 0) {
        progress_update(ex->video_id, ex->meta_id, ex->type, ex->name, ex->poster, ex->episode_label,
                        ex->position_ms, ex->duration_ms);
        return;
    }
    progress_update(video_id, meta_id, type, name, poster, episode_label, 0, 0);
    Progress *p = (Progress *)progress_get(video_id);
    if (p) { p->next_up = 1; p->dirty = 0; } /* local hint only, not synced */
}

int video_id_episode(const char *video_id, int *season, int *episode) {
    if (!video_id) return 0;
    const char *last = strrchr(video_id, ':');
    if (!last || last == video_id) return 0;
    const char *prev = last - 1;
    while (prev > video_id && *prev != ':') prev--;
    if (*prev != ':') return 0;
    char *e1, *e2;
    long s = strtol(prev + 1, &e1, 10);
    long e = strtol(last + 1, &e2, 10);
    if (e1 != last || *e2 != '\0' || e1 == prev + 1 || e2 == last + 1) return 0;
    *season = (int)s;
    *episode = (int)e;
    return 1;
}

int progress_dirty_list(const Progress **out, int max) {
    int n = 0;
    for (int i = 0; i < g_nprog && n < max; i++)
        if (g_prog[i].dirty && !g_prog[i].next_up) { if (out) out[n] = &g_prog[i]; n++; }
    return n;
}

void progress_mark_clean(const char *video_id, uint64_t last_watched) {
    Progress *p = (Progress *)progress_get(video_id);
    /* only if not modified again after the snapshot that was pushed */
    if (p && p->last_watched == last_watched) p->dirty = 0;
}

int progress_merge_remote(const char *video_id, const char *meta_id, const char *type,
                          int season, int episode, uint64_t position, uint64_t duration,
                          uint64_t last_watched) {
    if (!video_id || !meta_id) return 0;
    Progress *p = (Progress *)progress_get(video_id);
    if (p && !p->next_up && (p->dirty || p->last_watched >= last_watched)) return 0;
    char label[32];
    int has_ep = season >= 0 && episode >= 0;
    if (has_ep) snprintf(label, sizeof(label), "S%dE%d", season, episode);
    const char *name = p ? p->name : meta_id;
    const char *poster = p ? p->poster : NULL;
    progress_update(video_id, meta_id, type, name, poster, has_ep ? label : NULL, position, duration);
    p = (Progress *)progress_get(video_id);
    if (p) {
        p->last_watched = last_watched;
        p->dirty = 0;
    }
    return 1;
}

void progress_set_info(const char *meta_id, const char *name, const char *poster) {
    for (int i = 0; i < g_nprog; i++) {
        Progress *p = &g_prog[i];
        if (strcmp(p->meta_id, meta_id) != 0) continue;
        if (name) { char *t = xstrdup(name); free(p->name); p->name = t; }
        if (poster) { char *t = xstrdup(poster); free(p->poster); p->poster = t; }
    }
}

int progress_is_resumable(const Progress *p) {
    return p && p->position_ms >= 5000 &&
           (!p->duration_ms || p->position_ms < p->duration_ms * 95 / 100);
}

int progress_is_current_episode(const char *meta_id, const char *video_id) {
    const Progress *p = progress_latest_for_meta(meta_id);
    return p && video_id && p->video_id && !strcmp(p->video_id, video_id) &&
           !p->removed && !p->next_up && progress_is_resumable(p);
}

static int is_unfinished(const Progress *p) {
    int season = -1, episode = -1;
    if (p->type && !strcmp(p->type, "series")) {
        if (!p->episode_label || sscanf(p->episode_label, "S%dE%d", &season, &episode) != 2)
            video_id_episode(p->video_id, &season, &episode);
    }
    return (p->next_up || progress_is_resumable(p)) && !watched_has(p->meta_id, season, episode);
}

int progress_continue_list(const Progress **out, int max) {
    int n = 0;
    /* collect newest-first, one per meta */
    int used[MAX_PROGRESS] = { 0 };
    while (n < max) {
        int best = -1;
        for (int i = 0; i < g_nprog; i++) {
            if (used[i]) continue;
            if (best < 0 || newer(&g_prog[i], &g_prog[best])) best = i;
        }
        if (best < 0) break;
        used[best] = 1;
        /* skip if this meta already listed */
        int dup = 0;
        for (int k = 0; k < n; k++)
            if (strcmp(out[k]->meta_id, g_prog[best].meta_id) == 0) { dup = 1; break; }
        /* mark all entries of this meta as considered (newest decides) */
        for (int i = 0; i < g_nprog; i++)
            if (strcmp(g_prog[i].meta_id, g_prog[best].meta_id) == 0) used[i] = 1;
        if (dup) continue;
        if (is_unfinished(&g_prog[best])) out[n++] = &g_prog[best];
    }
    return n;
}

/* ------------------------------------------------------------------ */
/* library                                                            */

#define MAX_LIBRARY 500
static LibraryItem g_lib[MAX_LIBRARY];
static int g_nlib = 0;
static uint64_t g_lib_seq = 0;
static void ops_load(void);

void libmeta_init(LibMeta *m) { memset(m, 0, sizeof(*m)); m->imdb_rating = -1; }

void libmeta_copy(LibMeta *d, const LibMeta *s) {
    libmeta_init(d);
    if (!s) return;
    d->background = xstrdup(s->background);
    d->description = xstrdup(s->description);
    d->release_info = xstrdup(s->release_info);
    d->addon_base_url = xstrdup(s->addon_base_url);
    d->poster_shape = xstrdup(s->poster_shape);
    d->genres_json = xstrdup(s->genres_json);
    d->imdb_rating = s->imdb_rating;
    d->added_at = s->added_at;
    d->runtime_minutes = s->runtime_minutes;
}

void libmeta_free(LibMeta *m) {
    free(m->background); free(m->description); free(m->release_info);
    free(m->addon_base_url); free(m->poster_shape); free(m->genres_json);
    libmeta_init(m);
}

char *genres_csv_to_json(const char *csv) {
    if (!csv || !*csv) return NULL;
    StrBuf b = { 0 };
    sb_append(&b, "[");
    int n = 0;
    const char *p = csv;
    while (*p) {
        while (*p == ' ' || *p == ',') p++;
        if (!*p) break;
        const char *e = strchr(p, ',');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        while (len && p[len - 1] == ' ') len--;
        char *g = xstrndup(p, len), *q = json_escape(g);
        sb_printf(&b, "%s%s", n++ ? "," : "", q ? q : "\"\"");
        free(g);
        free(q);
        p = e ? e + 1 : p + strlen(p);
    }
    sb_append(&b, "]");
    return b.s;
}

/* JSON object fields <-> LibMeta (same names as the Nuvio API) */
static void meta_read(const JNode *e, LibMeta *m) {
    libmeta_init(m);
    m->background = xstrdup(json_str(e, "background"));
    m->description = xstrdup(json_str(e, "description"));
    m->release_info = xstrdup(json_str(e, "release_info"));
    m->addon_base_url = xstrdup(json_str(e, "addon_base_url"));
    m->poster_shape = xstrdup(json_str(e, "poster_shape"));
    JNode *g = json_get(e, "genres");
    if (g && g->type == J_ARR) m->genres_json = json_dump(g);
    JNode *r = json_get(e, "imdb_rating");
    m->imdb_rating = r && r->type == J_NUM ? r->num : -1;
    m->added_at = (uint64_t)json_num(e, "added_at", 0);
    m->runtime_minutes = (int)json_num(e, "runtime_minutes", 0);
}

static void meta_write(StrBuf *b, const LibMeta *m) {
    const char *keys[] = { "background", "description", "release_info", "addon_base_url", "poster_shape" };
    const char *vals[] = { m->background, m->description, m->release_info, m->addon_base_url, m->poster_shape };
    for (int i = 0; i < 5; i++) {
        if (!vals[i]) continue;
        char *v = json_escape(vals[i]);
        sb_printf(b, ",\"%s\":%s", keys[i], v ? v : "\"\"");
        free(v);
    }
    if (m->genres_json && m->genres_json[0] == '[') sb_printf(b, ",\"genres\":%s", m->genres_json);
    if (m->imdb_rating >= 0) sb_printf(b, ",\"imdb_rating\":%.1f", m->imdb_rating);
    if (m->added_at) sb_printf(b, ",\"added_at\":%" PRIu64, m->added_at);
    if (m->runtime_minutes > 0) sb_printf(b, ",\"runtime_minutes\":%d", m->runtime_minutes);
}
void library_meta_json(StrBuf *b, const LibMeta *m) { meta_write(b, m); }

static void item_free(LibraryItem *it) {
    free(it->id); free(it->type); free(it->name); free(it->poster);
    libmeta_free(&it->meta);
    memset(it, 0, sizeof(*it));
}

void library_free_all(void) {
    for (int i = 0; i < g_nlib; i++) item_free(&g_lib[i]);
    memset(g_lib, 0, sizeof(g_lib));
    g_nlib = 0;
}

int library_has(const char *id) { return library_get(id) != NULL; }

const LibraryItem *library_get(const char *id) {
    if (!id) return NULL;
    for (int i = 0; i < g_nlib; i++)
        if (strcmp(g_lib[i].id, id) == 0) return &g_lib[i];
    return NULL;
}

void library_load(void) {
    library_free_all();
    ops_load();
    char *path = data_path("library.json");
    size_t len = 0;
    char *txt = path ? file_read_all(path, &len) : NULL;
    free(path);
    if (!txt) return;
    JNode *root = json_parse(txt, len);
    free(txt);
    if (!root || root->type != J_ARR) { json_free(root); return; }
    for (JNode *e = root->child; e && g_nlib < MAX_LIBRARY; e = e->next) {
        const char *id = json_str(e, "id");
        if (!id || library_has(id)) continue;
        LibraryItem *it = &g_lib[g_nlib++];
        it->id = xstrdup(id);
        it->type = xstrdup(json_str(e, "type") ? json_str(e, "type") : "movie");
        it->name = xstrdup(json_str(e, "name") ? json_str(e, "name") : id);
        it->poster = xstrdup(json_str(e, "poster"));
        it->added = (uint64_t)json_num(e, "added", 0);
        meta_read(e, &it->meta);
        if (it->added > g_lib_seq) g_lib_seq = it->added;
    }
    json_free(root);
}

void library_save(void) {
    ensure_store_dir();
    StrBuf b = { 0 };
    sb_append(&b, "[\n");
    for (int i = 0; i < g_nlib; i++) {
        LibraryItem *it = &g_lib[i];
        char *id = json_escape(it->id), *ty = json_escape(it->type), *nm = json_escape(it->name);
        char *po = it->poster ? json_escape(it->poster) : xstrdup("null");
        sb_printf(&b, "  {\"id\":%s,\"type\":%s,\"name\":%s,\"poster\":%s,\"added\":%" PRIu64,
                  id ? id : "\"\"", ty ? ty : "\"movie\"", nm ? nm : "\"\"", po ? po : "null", it->added);
        meta_write(&b, &it->meta);
        sb_printf(&b, "}%s\n", i + 1 < g_nlib ? "," : "");
        free(id); free(ty); free(nm); free(po);
    }
    sb_append(&b, "]\n");
    char *path = data_path("library.json");
    if (path && b.s) file_write_all(path, b.s, b.len);
    free(path);
    sb_free(&b);
}

#define MAX_OPS 500
static LibraryOp g_ops[MAX_OPS];
static int g_nops = 0;

static void op_free(LibraryOp *o) {
    free(o->id); free(o->type); free(o->name); free(o->poster);
    libmeta_free(&o->meta);
    memset(o, 0, sizeof(*o));
}

static void ops_save(void) {
    StrBuf b = { 0 };
    sb_append(&b, "[");
    for (int i = 0; i < g_nops; i++) {
        char *id = json_escape(g_ops[i].id), *ty = json_escape(g_ops[i].type), *nm = json_escape(g_ops[i].name);
        char *po = g_ops[i].poster ? json_escape(g_ops[i].poster) : xstrdup("null");
        sb_printf(&b, "%s{\"id\":%s,\"type\":%s,\"name\":%s,\"poster\":%s,\"add\":%s,\"at\":%" PRIu64,
                  i ? "," : "", id, ty, nm, po, g_ops[i].add ? "true" : "false", g_ops[i].at);
        meta_write(&b, &g_ops[i].meta);
        sb_append(&b, "}");
        free(id); free(ty); free(nm); free(po);
    }
    sb_append(&b, "]\n");
    char *path = data_path("library_pending.json");
    if (path && b.s) { ensure_store_dir(); file_write_all(path, b.s, b.len); }
    free(path);
    sb_free(&b);
}

static void ops_load(void) {
    for (int i = 0; i < g_nops; i++) op_free(&g_ops[i]);
    g_nops = 0;
    char *path = data_path("library_pending.json");
    size_t len = 0;
    char *txt = path ? file_read_all(path, &len) : NULL;
    free(path);
    if (!txt) return;
    JNode *root = json_parse(txt, len);
    free(txt);
    for (JNode *e = root && root->type == J_ARR ? root->child : NULL; e && g_nops < MAX_OPS; e = e->next) {
        if (!json_str(e, "id")) continue;
        LibraryOp *o = &g_ops[g_nops++];
        o->id = xstrdup(json_str(e, "id"));
        o->type = xstrdup(json_str(e, "type") ? json_str(e, "type") : "movie");
        o->name = xstrdup(json_str(e, "name"));
        o->poster = xstrdup(json_str(e, "poster"));
        o->add = json_bool(e, "add", 1);
        o->at = (uint64_t)json_num(e, "at", 0);
        meta_read(e, &o->meta);
    }
    json_free(root);
}

static void ops_record(const LibraryItem *it, int add) {
    /* collapse with an earlier op on the same id */
    for (int i = 0; i < g_nops; i++) {
        if (strcmp(g_ops[i].id, it->id) == 0) {
            op_free(&g_ops[i]);
            memmove(&g_ops[i], &g_ops[i + 1], sizeof(LibraryOp) * (size_t)(g_nops - i - 1));
            g_nops--;
            memset(&g_ops[g_nops], 0, sizeof(LibraryOp));
            break;
        }
    }
    if (g_nops == MAX_OPS) {
        op_free(&g_ops[0]);
        memmove(&g_ops[0], &g_ops[1], sizeof(LibraryOp) * (size_t)(MAX_OPS - 1));
        g_nops--;
        memset(&g_ops[g_nops], 0, sizeof(LibraryOp));
    }
    LibraryOp *o = &g_ops[g_nops++];
    o->id = xstrdup(it->id);
    o->type = xstrdup(it->type ? it->type : "movie");
    o->name = xstrdup(it->name);
    o->poster = xstrdup(it->poster);
    o->add = add;
    o->at = epoch_ms();
    libmeta_copy(&o->meta, &it->meta);
    if (add && !o->meta.added_at) o->meta.added_at = o->at;
    ops_save();
}

int library_pending(const LibraryOp **out) {
    *out = g_ops;
    return g_nops;
}

void library_pending_drop(int n) {
    if (n <= 0) return;
    if (n > g_nops) n = g_nops;
    for (int i = 0; i < n; i++) op_free(&g_ops[i]);
    memmove(&g_ops[0], &g_ops[n], sizeof(LibraryOp) * (size_t)(g_nops - n));
    g_nops -= n;
    memset(&g_ops[g_nops], 0, sizeof(LibraryOp) * (size_t)n);
    ops_save();
}

/* add (or refresh, keeping its place) an item */
static void lib_put(const char *id, const char *type, const char *name, const char *poster, const LibMeta *meta) {
    for (int i = 0; i < g_nlib; i++) {
        if (strcmp(g_lib[i].id, id) != 0) continue;
        LibraryItem *it = &g_lib[i];
        free(it->type); free(it->name); free(it->poster);
        it->type = xstrdup(type ? type : "movie");
        it->name = xstrdup(name ? name : id);
        it->poster = xstrdup(poster);
        int runtime = it->meta.runtime_minutes;
        libmeta_free(&it->meta);
        libmeta_copy(&it->meta, meta);
        if (!it->meta.runtime_minutes) it->meta.runtime_minutes = runtime;
        return;
    }
    if (g_nlib == MAX_LIBRARY) return;
    LibraryItem *it = &g_lib[g_nlib++];
    it->id = xstrdup(id);
    it->type = xstrdup(type ? type : "movie");
    it->name = xstrdup(name ? name : id);
    it->poster = xstrdup(poster);
    it->added = ++g_lib_seq;
    libmeta_copy(&it->meta, meta);
}

static void lib_remove(const char *id) {
    for (int i = 0; i < g_nlib; i++) {
        if (strcmp(g_lib[i].id, id) == 0) {
            item_free(&g_lib[i]);
            memmove(&g_lib[i], &g_lib[i + 1], sizeof(LibraryItem) * (size_t)(g_nlib - i - 1));
            g_nlib--;
            memset(&g_lib[g_nlib], 0, sizeof(LibraryItem));
            return;
        }
    }
}

void library_replace_items(const LibraryItem *items, int n) {
    int runtimes[MAX_LIBRARY] = { 0 };
    if (n > MAX_LIBRARY) n = MAX_LIBRARY;
    for (int i = 0; i < n; i++) {
        const LibraryItem *existing = items[i].id ? library_get(items[i].id) : NULL;
        if (existing) runtimes[i] = existing->meta.runtime_minutes;
    }
    library_free_all();
    for (int i = n - 1; i >= 0; i--) { /* input newest first; storage oldest first */
        if (!items[i].id) continue;
        LibMeta meta = items[i].meta;
        if (!meta.runtime_minutes) meta.runtime_minutes = runtimes[i];
        lib_put(items[i].id, items[i].type, items[i].name, items[i].poster, &meta);
    }
    for (int i = 0; i < g_nops; i++) {
        if (g_ops[i].add) lib_put(g_ops[i].id, g_ops[i].type, g_ops[i].name, g_ops[i].poster, &g_ops[i].meta);
        else lib_remove(g_ops[i].id);
    }
    library_save();
}

void library_apply(const LibraryItem *it, int remove) {
    if (!it || !it->id) return;
    /* a local change not yet pushed wins over the server's older event */
    for (int i = 0; i < g_nops; i++) if (strcmp(g_ops[i].id, it->id) == 0) return;
    if (remove) lib_remove(it->id);
    else lib_put(it->id, it->type, it->name, it->poster, &it->meta);
}

int library_toggle_item(const LibraryItem *proto) {
    if (!proto || !proto->id) return 0;
    int add = !library_has(proto->id);
    ops_record(proto, add);
    if (!add) lib_remove(proto->id);
    else {
        LibMeta m;
        libmeta_copy(&m, &proto->meta);
        if (!m.added_at) m.added_at = epoch_ms();
        lib_put(proto->id, proto->type, proto->name, proto->poster, &m);
        libmeta_free(&m);
    }
    library_save();
    return add;
}

int library_toggle(const char *id, const char *type, const char *name, const char *poster) {
    LibraryItem p;
    memset(&p, 0, sizeof p);
    p.id = (char *)id;
    p.type = (char *)type;
    p.name = (char *)name;
    p.poster = (char *)poster;
    libmeta_init(&p.meta);
    return library_toggle_item(&p);
}

int library_list(const LibraryItem **out, int max) {
    int n = 0;
    /* items are appended in order, so newest are at the end */
    for (int i = g_nlib - 1; i >= 0 && n < max; i--) out[n++] = &g_lib[i];
    return n;
}

/* ------------------------------------------------------------------ */
/* settings                                                           */

#define MAX_SETTINGS 96
static char *g_set_keys[MAX_SETTINGS], *g_set_vals[MAX_SETTINGS];
static int g_nset = 0;

void settings_free_all(void) {
    for (int i = 0; i < g_nset; i++) { free(g_set_keys[i]); free(g_set_vals[i]); }
    g_nset = 0;
}

void settings_load(void) {
    settings_free_all();
    char *path = data_path("settings.json");
    size_t len = 0;
    char *txt = path ? file_read_all(path, &len) : NULL;
    free(path);
    if (!txt) return;
    JNode *root = json_parse(txt, len);
    free(txt);
    if (root && root->type == J_OBJ)
        for (JNode *c = root->child; c && g_nset < MAX_SETTINGS; c = c->next)
            if (c->key && c->type == J_STR) {
                g_set_keys[g_nset] = xstrdup(c->key);
                g_set_vals[g_nset] = xstrdup(c->str);
                g_nset++;
            }
    json_free(root);
}

const char *settings_get(const char *key) {
    for (int i = 0; i < g_nset; i++)
        if (strcmp(g_set_keys[i], key) == 0) return g_set_vals[i];
    return NULL;
}

void settings_set(const char *key, const char *value) {
    int idx = -1;
    for (int i = 0; i < g_nset; i++)
        if (strcmp(g_set_keys[i], key) == 0) idx = i;
    if (idx < 0) {
        if (g_nset == MAX_SETTINGS) return;
        idx = g_nset++;
        g_set_keys[idx] = xstrdup(key);
        g_set_vals[idx] = NULL;
    }
    char *v = xstrdup(value ? value : "");
    free(g_set_vals[idx]);
    g_set_vals[idx] = v;

    ensure_dir(DATA_DIR);
    size_t cap = 1024, len = 0;
    char *buf = malloc(cap);
    if (!buf) return;
    buf[0] = '\0';
    append(&buf, &len, &cap, "{");
    for (int i = 0; i < g_nset; i++) {
        char *k = json_escape(g_set_keys[i]), *vv = json_escape(g_set_vals[i]);
        char *line = str_printf("%s%s:%s", i ? "," : "", k ? k : "\"\"", vv ? vv : "\"\"");
        if (line) append(&buf, &len, &cap, line);
        free(line); free(k); free(vv);
    }
    append(&buf, &len, &cap, "}\n");
    char *path = data_path("settings.json");
    if (path) file_write_all(path, buf, len);
    free(path);
    free(buf);
}

/* ------------------------------------------------------------------ */
/* watched history                                                    */

#define MAX_WATCHED 4000
static char *g_watched[MAX_WATCHED];
static int g_nwatched = 0;
static char *g_watch_titles[MAX_WATCHED];
static char *g_watch_title_keys[MAX_WATCHED];
static int g_nwatch_titles;
static int g_watch_titles_dirty, g_watch_changes_dirty;
static WatchedChange g_watch_changes[MAX_WATCHED];
static int g_nwatch_changes;
static void watched_save(void);
static char *watched_key(const char *meta_id, int season, int episode);
static int watched_apply(const char *meta_id, const WatchedItem *items, int count, int watched);

static void watched_change_clear(WatchedChange *change) {
    free(change->meta_id);
    free(change->type);
    free(change->title);
}

static int same_watch(const WatchedChange *a, const WatchedChange *b) {
    return a->season == b->season && a->episode == b->episode && !strcmp(a->meta_id, b->meta_id);
}

void watched_queue(const char *meta_id, const char *type, const char *title,
                   const WatchedItem *items, int count, int watched) {
    for (int i = 0; meta_id && type && i < count; i++) {
        WatchedChange change = { .meta_id = (char *)meta_id, .season = items[i].season, .episode = items[i].episode };
        if (!strcmp(type, "series") && (change.season < 0 || change.episode < 0)) continue;
        int index = 0;
        while (index < g_nwatch_changes && !same_watch(&change, &g_watch_changes[index])) index++;
        if (index >= MAX_WATCHED) break;
        WatchedChange *existing = &g_watch_changes[index];
        change.meta_id = xstrdup(meta_id);
        change.type = xstrdup(type);
        change.title = xstrdup(title ? title : "");
        change.watched = watched;
        change.changed_at = epoch_ms();
        if (index == g_nwatch_changes) g_nwatch_changes++;
        else {
            if (change.changed_at <= existing->changed_at) change.changed_at = existing->changed_at + 1;
            watched_change_clear(existing);
        }
        *existing = change;
    }
    watched_apply(meta_id, items, count, watched);
    if (watched) for (int i = 0; i < count; i++) {
        char *key = watched_key(meta_id, items[i].season, items[i].episode);
        watched_note_title(key, title);
        free(key);
    }
    watched_save();
    watched_flush_titles();
}

int watched_pending(WatchedChange *out, int max) {
    int count = g_nwatch_changes < max ? g_nwatch_changes : max;
    if (!out) return count;
    for (int i = 0; i < count; i++) {
        out[i] = g_watch_changes[i];
        out[i].meta_id = xstrdup(g_watch_changes[i].meta_id);
        out[i].type = xstrdup(g_watch_changes[i].type);
        out[i].title = xstrdup(g_watch_changes[i].title);
    }
    return count;
}

const WatchedChange *watched_pending_at(int index) {
    return index >= 0 && index < g_nwatch_changes ? &g_watch_changes[index] : NULL;
}

void watched_ack(const WatchedChange *changes, int count) {
    for (int i = 0; i < count; i++)
        for (int j = 0; j < g_nwatch_changes; j++) {
            WatchedChange *pending = &g_watch_changes[j];
            if (!same_watch(&changes[i], pending) || changes[i].changed_at != pending->changed_at) continue;
            watched_change_clear(pending);
            *pending = g_watch_changes[--g_nwatch_changes];
            break;
        }
    if (count) watched_save();
}

void watched_changes_free(WatchedChange *changes, int count) {
    for (int i = 0; i < count; i++) watched_change_clear(&changes[i]);
    free(changes);
}

static char *watched_key(const char *meta_id, int season, int episode) {
    if (season >= 0 && episode >= 0) return str_printf("%s_s%de%d", meta_id, season, episode);
    return xstrdup(meta_id);
}

const char *watched_recent_title(const char *key) {
    for (int i = 0; i < g_nwatch_titles; i++)
        if (!strcmp(g_watch_title_keys[i], key)) return g_watch_titles[i];
    return NULL;
}

void watched_note_title(const char *key, const char *title) {
    if (!key || !title || !*title) return;
    int i = 0;
    while (i < g_nwatch_titles && strcmp(g_watch_title_keys[i], key)) i++;
    if (i == MAX_WATCHED) return;
    if (i == g_nwatch_titles) {
        char *copy = xstrdup(key);
        if (!copy) return;
        g_watch_title_keys[g_nwatch_titles++] = copy;
    }
    if (g_watch_titles[i] && !strcmp(g_watch_titles[i], title)) return;
    char *copy = xstrdup(title);
    if (!copy) return;
    free(g_watch_titles[i]);
    g_watch_titles[i] = copy;
    g_watch_titles_dirty = 1;
}

void watched_flush_titles(void) {
    if (!g_watch_titles_dirty) return;
    StrBuf out = { 0 };
    sb_append(&out, "{");
    for (int i = 0; i < g_nwatch_titles; i++) {
        char *key = json_escape(g_watch_title_keys[i]), *title = json_escape(g_watch_titles[i]);
        sb_printf(&out, "%s%s:%s", i ? "," : "", key, title);
        free(key); free(title);
    }
    sb_append(&out, "}");
    char *path = data_path("watched-titles.json");
    if (path && out.s && file_write_all(path, out.s, out.len) == 0) g_watch_titles_dirty = 0;
    free(path);
    sb_free(&out);
}

static void watched_save(void) {
    StrBuf b = { 0 };
    sb_append(&b, "[");
    for (int i = 0; i < g_nwatched; i++) {
        char *k = json_escape(g_watched[i]);
        sb_printf(&b, "%s%s", i ? "," : "", k);
        free(k);
    }
    for (int i = 0; i < g_nwatch_changes; i++) {
        const WatchedChange *change = &g_watch_changes[i];
        char *id = json_escape(change->meta_id), *type = json_escape(change->type), *title = json_escape(change->title);
        sb_printf(&b, "%s{\"id\":%s,\"type\":%s,\"title\":%s,\"season\":%d,\"episode\":%d,"
                      "\"watched\":%d,\"changed_at\":%" PRIu64 "}",
                  i || g_nwatched ? "," : "", id, type, title, change->season, change->episode,
                  change->watched, change->changed_at);
        free(id); free(type); free(title);
    }
    sb_append(&b, "]\n");
    char *path = data_path("watched.json");
    if (path && b.s) { ensure_store_dir(); file_write_all(path, b.s, b.len); }
    free(path);
    sb_free(&b);
}

static void watched_clear(void) {
    for (int i = 0; i < g_nwatched; i++) free(g_watched[i]);
    g_nwatched = 0;
}

void watched_load(void) {
    watched_clear();
    g_watch_changes_dirty = 0;
    for (int i = 0; i < g_nwatch_titles; i++) {
        free(g_watch_title_keys[i]);
        free(g_watch_titles[i]);
        g_watch_titles[i] = NULL;
    }
    g_nwatch_titles = 0;
    char *titles_path = data_path("watched-titles.json");
    size_t titles_len = 0;
    char *titles_text = titles_path ? file_read_all(titles_path, &titles_len) : NULL;
    JNode *titles = titles_text ? json_parse(titles_text, titles_len) : NULL;
    for (JNode *entry = titles && titles->type == J_OBJ ? titles->child : NULL; entry; entry = entry->next)
        if (entry->type == J_STR) watched_note_title(entry->key, entry->str);
    json_free(titles);
    free(titles_path);
    free(titles_text);
    g_watch_titles_dirty = 0;
    for (int i = 0; i < g_nwatch_changes; i++) watched_change_clear(&g_watch_changes[i]);
    g_nwatch_changes = 0;
    char *path = data_path("watched.json");
    size_t len = 0;
    char *txt = path ? file_read_all(path, &len) : NULL;
    free(path);
    if (!txt) return;
    JNode *root = json_parse(txt, len);
    free(txt);
    for (JNode *e = root && root->type == J_ARR ? root->child : NULL; e; e = e->next) {
        if (e->type == J_STR && g_nwatched < MAX_WATCHED) g_watched[g_nwatched++] = xstrdup(e->str);
        if (e->type != J_OBJ || g_nwatch_changes == MAX_WATCHED) continue;
        const char *id = json_str(e, "id"), *type = json_str(e, "type");
        if (!id || !type) continue;
        g_watch_changes[g_nwatch_changes++] = (WatchedChange){
            xstrdup(id), xstrdup(type), xstrdup(json_str(e, "title")),
            (int)json_num(e, "season", -1), (int)json_num(e, "episode", -1),
            (int)json_num(e, "watched", 0), (uint64_t)json_num(e, "changed_at", 0)
        };
    }
    json_free(root);
}

static int watched_has_key(const char *k) {
    for (int i = 0; i < g_nwatched; i++)
        if (strcmp(g_watched[i], k) == 0) return 1;
    return 0;
}

void watched_replace(char **keys, int n) {
    /* keep local-only completions that the server hasn't confirmed yet */
    char *keep[MAX_WATCHED];
    int nk = 0;
    for (int i = 0; i < n && nk < MAX_WATCHED; i++) keep[nk++] = xstrdup(keys[i]);
    for (int i = 0; i < g_nwatched && nk < MAX_WATCHED; i++) {
        int found = 0;
        for (int k = 0; k < n; k++) if (strcmp(keys[k], g_watched[i]) == 0) { found = 1; break; }
        if (!found) keep[nk++] = xstrdup(g_watched[i]);
    }
    watched_clear();
    for (int i = 0; i < nk; i++) g_watched[g_nwatched++] = keep[i];
    for (int i = 0; i < g_nwatch_changes; i++) {
        WatchedChange *change = &g_watch_changes[i];
        WatchedItem item = { change->season, change->episode };
        watched_apply(change->meta_id, &item, 1, change->watched);
    }
    watched_save();
}

static int watched_apply(const char *meta_id, const WatchedItem *items, int count, int watched) {
    int changed = 0;
    for (int n = 0; meta_id && items && n < count; n++) {
        char *k = watched_key(meta_id, items[n].season, items[n].episode);
        if (!k) continue;
        if (watched) {
            if (!watched_has_key(k) && g_nwatched < MAX_WATCHED) {
                memmove(&g_watched[1], &g_watched[0], (size_t)g_nwatched * sizeof g_watched[0]);
                g_watched[0] = k;
                g_nwatched++;
                changed = 1;
                continue;
            }
        } else {
            for (int i = 0; i < g_nwatched;) {
                if (strcmp(g_watched[i], k) == 0) {
                    free(g_watched[i]);
                    memmove(&g_watched[i], &g_watched[i + 1],
                            sizeof(g_watched[0]) * (size_t)(g_nwatched - i - 1));
                    g_nwatched--;
                    changed = 1;
                } else i++;
            }
        }
        free(k);
    }
    return changed;
}

void watched_merge_change(const char *id, int season, int episode, int watched) {
    WatchedChange key = { .meta_id = (char *)id, .season = season, .episode = episode };
    for (int i = 0; i < g_nwatch_changes; i++)
        if (same_watch(&key, &g_watch_changes[i])) return;
    WatchedItem item = { season, episode };
    if (watched_apply(id, &item, 1, watched)) g_watch_changes_dirty = 1;
}

void watched_flush_changes(void) {
    if (g_watch_changes_dirty) {
        watched_save();
        g_watch_changes_dirty = 0;
    }
}

void watched_set_many(const char *meta_id, const WatchedItem *items, int count, int watched) {
    if (watched_apply(meta_id, items, count, watched)) watched_save();
}

void watched_add(const char *meta_id, int season, int episode) {
    WatchedItem item = { season, episode };
    watched_set_many(meta_id, &item, 1, 1);
}

int watched_recent(const char **keys, int max) {
    int count = g_nwatched < max ? g_nwatched : max;
    for (int i = 0; i < count; i++) keys[i] = g_watched[i];
    return count;
}

int watched_recent_episode(const char *meta_id, WatchedItem *episode) {
    if (!meta_id || !*meta_id || !episode) return 0;
    size_t len = strlen(meta_id);
    for (int i = 0; i < g_nwatched; i++) {
        const char *key = g_watched[i];
        WatchedItem item;
        int end = 0;
        if (!strncmp(key, meta_id, len) &&
            sscanf(key + len, "_s%de%d%n", &item.season, &item.episode, &end) == 2 &&
            !key[len + end] && item.season >= 0 && item.episode >= 0) {
            *episode = item;
            return 1;
        }
    }
    return 0;
}

int watched_has(const char *meta_id, int season, int episode) {
    char *k = watched_key(meta_id, season, episode);
    int r = k ? watched_has_key(k) : 0;
    free(k);
    return r;
}
