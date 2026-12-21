/* Details (Aurora): the title's artwork fills the screen behind poster, name,
 * facts and synopsis, with Play and Library. Series add a season picker and an
 * episode shelf; moving down slides the page up to them. */
#include "vn.h"
#include "account.h"
#include "jobs.h"
#include "json.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_SEASONS 128
#define POSTER_W 152
#define POSTER_H 228
#define THUMB_W  192
#define THUMB_H  108
#define EP_GAP   AS_U(3)
#define EP_VIS   (896.0f / (THUMB_W + EP_GAP))
#define PAGE_UP  (POSTER_H + AS_U(3))

typedef enum { ST_LOADING, ST_READY, ST_FAILED } State;
enum { Z_ACTIONS, Z_SEASONS, Z_EPISODES };
enum { WATCH_MOVIE, WATCH_SERIES, WATCH_SEASON, WATCH_EPISODE };

typedef struct {
    VnScreen base;
    char *type, *id, *name, *poster;
    Meta *meta;
    State state;
    int seasons[MAX_SEASONS];
    int nseasons, season_idx;
    int zone, action;
    AsList eps;
    VnChoice watch_choice;
    int watch_video, watch_season, watch_has_previous;
    int revealed_video;
    int *ep_index;        /* indexes into meta->videos for the current season */
    char **ep_titles, **ep_metas;
    int nep;
    int local_version;
    char previously[96];
} Details;

typedef struct {
    Details *d;
    char *type, *id;
    AddonRef refs[MAX_ADDONS];
    int nrefs;
    Meta *result;
} MetaJob;

static void meta_work(void *ud) {
    MetaJob *j = ud;
    for (int i = 0; i < j->nrefs && !j->result; i++) {
        Addon stub;
        addonref_stub(&j->refs[i], &stub);
        j->result = addon_fetch_meta(&stub, j->type, j->id);
    }
}

static int episodic(Details *d) { return d->meta && d->meta->nvideos > 0; }
static const char *cur_name(Details *d) { return d->meta && d->meta->name ? d->meta->name : d->name; }
static const char *cur_poster(Details *d) { return d->meta && d->meta->poster ? d->meta->poster : d->poster; }

static void ep_label(const Video *v, char *out, size_t n) {
    if (v->season > 0) snprintf(out, n, "S%dE%d", v->season, v->episode);
    else snprintf(out, n, "Special %d", v->episode);
}

static void update_previously(Details *d) {
    d->previously[0] = 0;
    if (!episodic(d)) return;
    WatchedItem previous;
    if (!watched_recent_episode(d->id, &previous)) return;
    if (previous.season)
        snprintf(d->previously, sizeof d->previously, "Previously watched · S%dE%d", previous.season, previous.episode);
    else snprintf(d->previously, sizeof d->previously, "Previously watched · Special %d", previous.episode);
}

static int episode_revealed(Details *d, const Video *v) {
    return (d->revealed_video >= 0 && v == &d->meta->videos[d->revealed_video]) ||
           vn_episode_watched(d->id, v->id, v->season, v->episode) || progress_is_current_episode(d->id, v->id);
}

static void free_season(Details *d) {
    for (int i = 0; i < d->nep; i++) { free(d->ep_titles[i]); free(d->ep_metas[i]); }
    free(d->ep_index); free(d->ep_titles); free(d->ep_metas);
    d->ep_index = NULL; d->ep_titles = d->ep_metas = NULL;
    d->nep = 0;
}

static void load_season(Details *d, int sel) {
    free_season(d);
    if (!episodic(d) || !d->nseasons) return;
    int s = d->seasons[d->season_idx], n = 0;
    for (int i = 0; i < d->meta->nvideos; i++) if (d->meta->videos[i].season == s) n++;
    d->ep_index = calloc((size_t)n + 1, sizeof(int));
    d->ep_titles = calloc((size_t)n + 1, sizeof(char *));
    d->ep_metas = calloc((size_t)n + 1, sizeof(char *));
    if (!d->ep_index || !d->ep_titles || !d->ep_metas) return;
    for (int i = 0; i < d->meta->nvideos; i++) {
        Video *v = &d->meta->videos[i];
        if (v->season != s) continue;
        d->ep_index[d->nep] = i;
        int watched = vn_episode_watched(d->id, v->id, v->season, v->episode);
        d->ep_titles[d->nep] = episode_revealed(d, v) && v->title && *v->title
            ? str_printf("%d. %s", v->episode, v->title) : str_printf("Episode %d", v->episode);
        char lab[32];
        ep_label(v, lab, sizeof(lab));
        const Progress *p = progress_get(v->id);
        if (watched) d->ep_metas[d->nep] = str_printf("%s  \xC2\xB7  Watched", lab);
        else if (p && p->duration_ms && p->position_ms > 30000) {
            uint64_t left = p->duration_ms > p->position_ms ? p->duration_ms - p->position_ms : 0;
            d->ep_metas[d->nep] = str_printf("%s  \xC2\xB7  %d min left", lab, (int)(left / 60000));
        } else if (v->released && *v->released) d->ep_metas[d->nep] = str_printf("%s  \xC2\xB7  %.10s", lab, v->released);
        else d->ep_metas[d->nep] = xstrdup(lab);
        d->nep++;
    }
    as_list_set(&d->eps, d->nep, AS_CLAMP(sel, 0, d->nep ? d->nep - 1 : 0));
    d->eps.scroll_target = AS_MAX(0.f, d->eps.index - 1.f);
}

static void compute_seasons(Details *d) {
    update_previously(d);
    d->nseasons = 0;
    if (!d->meta) return;
    for (int i = 0; i < d->meta->nvideos && d->nseasons < MAX_SEASONS; i++) {
        int s = d->meta->videos[i].season, found = 0;
        for (int k = 0; k < d->nseasons; k++) if (d->seasons[k] == s) { found = 1; break; }
        if (!found) d->seasons[d->nseasons++] = s;
    }
    /* specials last */
    if (d->nseasons > 1 && d->seasons[0] == 0) {
        memmove(d->seasons, d->seasons + 1, sizeof(int) * (size_t)(d->nseasons - 1));
        d->seasons[d->nseasons - 1] = 0;
    }
    d->season_idx = 0;
    int sel = 0;
    const Progress *p = progress_latest_for_meta(d->id);
    if (p) {
        for (int i = 0; i < d->meta->nvideos; i++) {
            if (strcmp(d->meta->videos[i].id, p->video_id) != 0) continue;
            int s = d->meta->videos[i].season;
            for (int k = 0; k < d->nseasons; k++) if (d->seasons[k] == s) d->season_idx = k;
            for (int v = 0; v < i; v++) if (d->meta->videos[v].season == s) sel++;
            break;
        }
    }
    load_season(d, sel);
}

/* A Meta built from a Nuvio library item's saved fields (no episodes). */
static Meta *meta_from_library(const char *id) {
    const LibraryItem *li = library_get(id);
    if (!li || !(li->meta.description || li->meta.background || li->meta.release_info)) return NULL;
    Meta *m = calloc(1, sizeof(Meta));
    if (!m) return NULL;
    m->id = xstrdup(li->id);
    m->type = xstrdup(li->type);
    m->name = xstrdup(li->name);
    m->poster = xstrdup(li->poster);
    m->background = xstrdup(li->meta.background);
    m->description = xstrdup(li->meta.description);
    m->release = xstrdup(li->meta.release_info);
    if (li->meta.imdb_rating >= 0) m->rating = str_printf("%.1f", li->meta.imdb_rating);
    if (li->meta.genres_json) {   /* ["A","B"] -> "A, B" */
        JNode *g = json_parse(li->meta.genres_json, strlen(li->meta.genres_json));
        StrBuf b = { 0 };
        for (JNode *c = g && g->type == J_ARR ? g->child : NULL; c; c = c->next)
            if (c->type == J_STR) sb_printf(&b, "%s%s", b.s ? ", " : "", c->str);
        m->genres = b.s;
        json_free(g);
    }
    return m;
}

static void meta_done(void *ud) {
    MetaJob *j = ud;
    Details *d = j->d;
    if (vn_screen_release(&d->base)) {
        if (j->result) {
            d->meta = j->result;
            j->result = NULL;
            d->state = ST_READY;
            compute_seasons(d);
        } else if ((d->meta = meta_from_library(d->id)) != NULL) {
            d->state = ST_READY;   /* no add-on answered: show what the library knows */
        } else d->state = ST_FAILED;
    }
    meta_free(j->result);
    for (int i = 0; i < j->nrefs; i++) addonref_free(&j->refs[i]);
    free(j->type);
    free(j->id);
    free(j);
}

/* ------------------------------------------------------------------ actions */

static void base_ctx(Details *d, PlayCtx *c) {
    memset(c, 0, sizeof(*c));
    c->type = xstrdup(d->type);
    c->meta_id = xstrdup(d->id);
    c->name = xstrdup(cur_name(d));
    c->poster = xstrdup(cur_poster(d));
    if (d->meta && d->meta->release) c->release_year = atoi(d->meta->release);
}

static void play_movie(Details *d) {
    PlayCtx c;
    base_ctx(d, &c);
    c.video_id = xstrdup(d->id);
    vn_push(scr_streams_create(&c, NULL, NULL, 0));
    playctx_clear(&c);
}

static void play_episode(Details *d, Video *v) {
    PlayCtx c;
    base_ctx(d, &c);
    char label[32];
    ep_label(v, label, sizeof(label));
    c.video_id = xstrdup(v->id);
    c.ep_label = xstrdup(label);
    c.ep_title = xstrdup(v->title);
    int start = (int)(v - d->meta->videos);
    for (int i = start + 1; i < d->meta->nvideos && c.nq < PLAYCTX_MAX_QUEUE; i++) {
        Video *nv = &d->meta->videos[i];
        if (nv->season == 0 && v->season != 0) break;
        char nl[32];
        ep_label(nv, nl, sizeof(nl));
        playctx_queue_add(&c, nv->id, nl, nv->title);
    }
    vn_push(scr_streams_create(&c, NULL, NULL, 0));
    playctx_clear(&c);
}

static Video *primary_episode(Details *d, int *resume) {
    *resume = 0;
    if (!episodic(d)) return NULL;
    const Progress *p = progress_latest_for_meta(d->id);
    if (p) {
        for (int i = 0; i < d->meta->nvideos; i++) {
            if (strcmp(d->meta->videos[i].id, p->video_id) != 0) continue;
            Video *v = &d->meta->videos[i];
            if (watched_has(d->id, v->season, v->episode)) break;
            int finished = p->duration_ms && p->position_ms >= p->duration_ms * 95 / 100;
            if (!finished) { *resume = progress_is_resumable(p); return &d->meta->videos[i]; }
            for (int j = i + 1; j < d->meta->nvideos; j++)
                if (!watched_has(d->id, d->meta->videos[j].season, d->meta->videos[j].episode))
                    return &d->meta->videos[j];
            break;
        }
    }
    for (int i = 0; i < d->meta->nvideos; i++)
        if (d->meta->videos[i].season > 0 &&
            !watched_has(d->id, d->meta->videos[i].season, d->meta->videos[i].episode))
            return &d->meta->videos[i];
    return &d->meta->videos[0];
}

static void do_primary(Details *d) {
    if (d->state == ST_LOADING && strcmp(d->type, "movie") != 0) return;
    if (episodic(d)) {
        int resume;
        Video *v = primary_episode(d, &resume);
        if (v) play_episode(d, v);
    } else play_movie(d);
}

static void toggle_library(Details *d) {
    int on = vn_library_toggle_meta(d->type, d->id, cur_name(d), cur_poster(d), d->meta);
    account_changed();
    g_local_version++;
    if (on) vn_toast_ok("Saved to Library");
    else vn_toast("Removed from Library");
}

static void primary_label(Details *d, char *out, size_t n) {
    if (episodic(d)) {
        int resume;
        Video *v = primary_episode(d, &resume);
        char lab[32] = "";
        if (v) ep_label(v, lab, sizeof(lab));
        snprintf(out, n, "%s %s", watched_has(d->id, -1, -1) ? "Play again" : resume ? "Resume" : "Play", lab);
        return;
    }
    if (watched_has(d->id, -1, -1)) { snprintf(out, n, "Play again"); return; }
    const Progress *p = progress_get(d->id);
    if (progress_is_resumable(p)) {
        char t[16];
        format_time(t, sizeof(t), p->position_ms);
        snprintf(out, n, "Resume from %s", t);
    } else snprintf(out, n, "Play");
}

static void set_watched(Details *d, const WatchedItem *items, int count, int watched) {
    watched_queue(d->id, d->type, cur_name(d), items, count, watched);
    account_changed();
    if (episodic(d)) {
        int all_watched = d->meta->nvideos > 0;
        for (int i = 0; i < d->meta->nvideos; i++)
            if (!watched_has(d->id, d->meta->videos[i].season, d->meta->videos[i].episode)) {
                all_watched = 0;
                break;
            }
        WatchedItem series = { -1, -1 };
        watched_set_many(d->id, &series, 1, all_watched);
    }
    g_local_version++;
    if (episodic(d)) load_season(d, d->eps.index);
    vn_toast_ok(watched ? "Marked as watched" : "Marked as unwatched");
}

static void set_series_watched(Details *d, int watched) {
    int n = d->meta ? d->meta->nvideos : 0;
    WatchedItem *items = calloc((size_t)(n ? n : 1), sizeof(*items));
    if (!items) { vn_toast_err("Couldn't update watched status"); return; }
    int count = 0;
    for (int i = 0; i < n; i++)
        items[count++] = (WatchedItem){ d->meta->videos[i].season, d->meta->videos[i].episode };
    if (n) set_watched(d, items, count, watched);
    else {
        WatchedItem series = { -1, -1 };
        set_watched(d, &series, 1, watched);
    }
    free(items);
}

static void set_season_watched(Details *d, int season, int watched) {
    int n = 0;
    for (int i = 0; i < d->meta->nvideos; i++)
        if (d->meta->videos[i].season == season) n++;
    WatchedItem *items = calloc((size_t)n, sizeof(*items));
    if (!items && n) { vn_toast_err("Couldn't update watched status"); return; }
    int count = 0;
    for (int i = 0; i < d->meta->nvideos; i++) {
        Video *v = &d->meta->videos[i];
        if (v->season == season) items[count++] = (WatchedItem){ v->season, v->episode };
    }
    set_watched(d, items, count, watched);
    free(items);
}

static void open_watch_options(Details *d) {
    static const char *movie_opts[] = { "Mark as watched", "Mark as unwatched", "Start over", "Remove from Continue Watching", "Add to Tonight’s queue" };
    static const char *series_opts[] = { "Mark series as watched", "Mark series as unwatched" };
    static const char *season_opts[] = { "Mark season as watched", "Mark season as unwatched" };
    static const char *episode_opts[] = { "Mark as watched", "Mark previous as watched", "Mark as unwatched", "Start over", "Remove from Continue Watching", "Add to Tonight’s queue", "Reveal this episode" };
    static const char *first_episode_opts[] = { "Mark as watched", "Mark as unwatched", "Start over", "Remove from Continue Watching", "Add to Tonight’s queue", "Reveal this episode" };
    if (!d->meta) return;
    if (!strcmp(d->type, "movie")) {
        vn_choice_open(&d->watch_choice, "Movie", movie_opts, 5, 0, WATCH_MOVIE);
    } else if (d->zone == Z_EPISODES && d->nep) {
        d->watch_video = d->ep_index[d->eps.index];
        d->watch_has_previous = d->watch_video > 0;
        if (d->watch_has_previous)
            vn_choice_open(&d->watch_choice, "Episode", episode_opts, AS_LEN(episode_opts), 0, WATCH_EPISODE);
        else
            vn_choice_open(&d->watch_choice, "Episode", first_episode_opts, AS_LEN(first_episode_opts), 0, WATCH_EPISODE);
    } else if (d->zone == Z_SEASONS && episodic(d)) {
        d->watch_season = d->seasons[d->season_idx];
        char title[32];
        if (d->watch_season == 0) snprintf(title, sizeof(title), "Specials");
        else snprintf(title, sizeof(title), "Season %d", d->watch_season);
        vn_choice_open(&d->watch_choice, title, season_opts, 2, 0, WATCH_SEASON);
    } else {
        vn_choice_open(&d->watch_choice, "Series", series_opts, 2, 0, WATCH_SERIES);
    }
}

static void apply_watch_choice(Details *d, int choice) {
    int tag = d->watch_choice.tag;
    int start_over = tag == WATCH_EPISODE ? 2 + d->watch_has_previous : 2;
    if (tag == WATCH_EPISODE && choice == start_over + 3) {
        d->revealed_video = d->watch_video;
        load_season(d, d->eps.index);
        return;
    }
    if ((tag == WATCH_MOVIE || tag == WATCH_EPISODE) && choice >= start_over) {
        Video *episode = tag == WATCH_EPISODE ? &d->meta->videos[d->watch_video] : NULL;
        if (choice == start_over + 2) {
            PlayCtx ctx;
            base_ctx(d, &ctx);
            ctx.video_id = xstrdup(episode ? episode->id : d->id);
            if (episode) {
                char label[32];
                ep_label(episode, label, sizeof label);
                ctx.ep_label = xstrdup(label);
            }
            int result = tonight_add(&ctx);
            playctx_clear(&ctx);
            if (result > 0) vn_toast_ok("Added to Tonight’s queue");
            else if (result == 0) vn_toast("Already queued");
            else vn_toast_err("Tonight’s queue is full");
            return;
        }
        if (progress_reset(episode ? episode->id : d->id)) {
            g_local_version++;
            account_changed();
        }
        if (choice == start_over) {
            if (episode) play_episode(d, episode);
            else play_movie(d);
        } else vn_toast_ok("Removed from Continue Watching");
        return;
    }
    int watched = 0;
    switch (d->watch_choice.tag) {
    case WATCH_MOVIE: {
        WatchedItem item = { -1, -1 };
        set_watched(d, &item, 1, choice == 0);
        break;
    }
    case WATCH_SERIES:
        set_series_watched(d, choice == 0);
        break;
    case WATCH_SEASON:
        set_season_watched(d, d->watch_season, choice == 0);
        break;
    case WATCH_EPISODE:
        if (d->watch_has_previous && choice == 1) {
            WatchedItem *items = calloc((size_t)d->watch_video, sizeof(*items));
            if (!items) { vn_toast_err("Couldn't update watched status"); break; }
            for (int i = 0; i < d->watch_video; i++)
                items[i] = (WatchedItem){ d->meta->videos[i].season, d->meta->videos[i].episode };
            set_watched(d, items, d->watch_video, 1);
            free(items);
        } else {
            watched = choice == 0;
            Video *v = &d->meta->videos[d->watch_video];
            WatchedItem item = { v->season, v->episode };
            set_watched(d, &item, 1, watched);
        }
        break;
    }
}

static void open_trailer(Details *d) {
    if (!d->meta || !d->meta->trailer_id) return;
    char url[160];
    snprintf(url, sizeof(url), "https://www.youtube.com/watch?v=%s", d->meta->trailer_id);
    vn_open_url(url);
}

/* ------------------------------------------------------------------ drawing */

static AsGesture ep_item(int i, AsRect r, bool focused, void *user) {
    Details *d = user;
    Video *v = &d->meta->videos[d->ep_index[i]];
    int watched = vn_episode_watched(d->id, v->id, v->season, v->episode);
    AsArt a = episode_revealed(d, v) ? vn_cover_art(v->thumbnail, THUMB_W, THUMB_H, d->ep_titles[i], d->ep_metas[i])
                      : vn_art(v->thumbnail, 8, d->ep_titles[i], d->ep_metas[i]);
    const Progress *p = progress_get(v->id);
    if (!watched && p && p->duration_ms && p->position_ms > 30000)
        a.progress = (float)p->position_ms / (float)p->duration_ms;
    AsGesture g = as_cover(as_idx(as_id("vn.det.ep"), i), r, (float)THUMB_W / THUMB_H, &a, focused);
    if (watched)
        as_badge(r.x + AS_U(1), r.y + AS_U(1) + AS_H_BADGE * 0.5f, "WATCHED", false, AS_AL_LEFT);
    return g;
}

static void facts_line(Details *d, char *out, size_t n) {
    out[0] = 0;
    const Meta *m = d->meta;
    if (!m) { snprintf(out, n, "%s", !strcmp(d->type, "series") ? "Series" : !strcmp(d->type, "movie") ? "Movie" : vn_type_label(d->type)); return; }
    size_t l = 0;
#define ADD(...) do { if (l < n) { if (l) l += (size_t)snprintf(out + l, n - l, "  \xC2\xB7  "); if (l < n) l += (size_t)snprintf(out + l, n - l, __VA_ARGS__); } } while (0)
    if (m->release && *m->release) ADD("%.4s", m->release);
    if (m->runtime && *m->runtime) ADD("%s", m->runtime);
    if (episodic(d) && d->nseasons) ADD("%d season%s", d->nseasons - (d->seasons[d->nseasons - 1] == 0 && d->nseasons > 1), d->nseasons - (d->seasons[d->nseasons - 1] == 0 && d->nseasons > 1) == 1 ? "" : "s");
    if (m->rating && *m->rating) ADD("IMDb %s", m->rating);
    if (m->genres && *m->genres) ADD("%s", m->genres);
#undef ADD
}

static void details_frame(VnScreen *s) {
    Details *d = (Details *)s;
    if (d->local_version != g_local_version) {
        d->local_version = g_local_version;
        update_previously(d);
        if (d->nep) load_season(d, d->eps.index);
    }
    bool has_eps = episodic(d) && d->nep > 0;
    bool choice_open = d->watch_choice.open;
    bool input = !vn_text_active() && !choice_open;
    if (input) {
        if (as_pressed(AS_BACK)) { vn_pop(); input = false; }
        if (as_pressed(AS_SQUARE)) toggle_library(d);
        if (as_pressed(AS_TRIANGLE) && d->state == ST_READY) { open_watch_options(d); input = false; }
    }
    choice_open = d->watch_choice.open;
    if (input) {
        if (d->zone == Z_ACTIONS) {
            int max_action = d->meta && d->meta->trailer_id ? 2 : 1;
            if (as_nav(AS_LEFT) && d->action > 0) d->action--;
            if (as_nav(AS_RIGHT) && d->action < max_action) d->action++;
            if (as_nav(AS_DOWN) && has_eps) d->zone = Z_SEASONS;
            if (as_pressed(AS_CONFIRM)) {
                if (d->action == 0) do_primary(d);
                else if (d->meta && d->meta->trailer_id && d->action == 1) open_trailer(d);
                else toggle_library(d);
            }
        } else if (d->zone == Z_SEASONS) {
            int old = d->season_idx;
            if (as_nav(AS_LEFT) && d->season_idx > 0) d->season_idx--;
            if (as_nav(AS_RIGHT) && d->season_idx < d->nseasons - 1) d->season_idx++;
            if (old != d->season_idx) load_season(d, 0);
            if (as_nav(AS_UP)) d->zone = Z_ACTIONS;
            if (as_nav(AS_DOWN) || as_pressed(AS_CONFIRM)) d->zone = Z_EPISODES;
        } else {
            as_list_nav(&d->eps, true, EP_VIS);
            if (as_nav(AS_UP)) d->zone = Z_SEASONS;
            if (as_pressed(AS_CONFIRM) && d->nep) play_episode(d, &d->meta->videos[d->ep_index[d->eps.index]]);
            /* L / R jump between seasons */
            int dir = as_nav(AS_L) ? -1 : as_nav(AS_R) ? 1 : 0;
            if (dir && d->season_idx + dir >= 0 && d->season_idx + dir < d->nseasons) { d->season_idx += dir; load_season(d, 0); }
        }
    }
    if (!has_eps) d->zone = Z_ACTIONS;

    /* backdrop */
    const char *bg = d->meta && d->meta->background ? d->meta->background : cur_poster(d);
    const AsImage *img = img_get(bg, 640);
    float fade = as_spring(as_id("vn.det.fade"), img ? 1.f : 0.f, AS_SPRING_GLIDE);
    AsArt pa = vn_cover_art(cur_poster(d), POSTER_W, POSTER_H, cur_name(d), NULL);
    as_ambient(img ? as_image_color(img) : as_art_color(&pa));
    as_backdrop();
    if (img) {
        vn_image_cover(img, as_screen(), 0.55f * fade);
        AsColor top = TH->bg_top, bot = TH->bg_bottom;
        as_fill_4(as_rect(0, 0, 640, AS_SCREEN_H), 0, as_alpha(top, 0.85f), as_alpha(top, 0), as_alpha(bot, 0.9f), as_alpha(bot, 0));
        as_fill_v(as_rect(0, 280, AS_SCREEN_W, AS_SCREEN_H - 280), 0, as_alpha(bot, 0), as_alpha(bot, 0.95f));
        as_fill_v(as_rect(0, 0, AS_SCREEN_W, 96), 0, as_alpha(top, 0.85f), as_alpha(top, 0));
    }

    float page = as_spring(as_id("vn.det.page"), d->zone == Z_ACTIONS ? 0.f : -PAGE_UP, AS_SPRING_GLIDE);
    AsRect body = as_frame_body();
    as_clip_push(as_rect(0, AS_U(10), AS_SCREEN_W, as_bottom(body) - AS_U(10)));

    /* poster + info */
    float top = roundf(body.y + page);
    AsRect pr = as_rect(body.x, top, POSTER_W, POSTER_H);
    as_elevation(pr, AS_R_MD, AS_ELEV_3);
    as_art(pr, AS_R_MD, &pa);
    float x = as_right(pr) + AS_U(4), w = as_right(body) - x;
    float y = top;
    as_txt_fit(AS_T_DISPLAY, cur_name(d) ? cur_name(d) : "", x, y, w, TH->text, AS_AL_LEFT);
    y += as_txt_h(AS_T_DISPLAY);
    char facts[300];
    facts_line(d, facts, sizeof(facts));
    as_txt_fit(AS_T_CALLOUT, facts, x, y, w, TH->text2, AS_AL_LEFT);
    y += as_txt_h(AS_T_CALLOUT) + AS_U(1);
    if (d->state == ST_LOADING) {
        as_spinner(x + AS_U(3), y + AS_U(2), AS_U(3), TH->text2);
    } else if (d->state == ST_FAILED) {
        as_txt_wrap(AS_T_CALLOUT, "Details aren't available from your add-ons right now. You can still look for streams.", x, y, w, TH->text3, AS_AL_LEFT, 2);
    } else if (d->meta) {
        const Video *current = NULL;
        int resume = 0;
        if (has_eps) {
            Video *candidate = primary_episode(d, &resume);
            if (candidate && progress_is_current_episode(d->id, candidate->id)) current = candidate;
        }
        if (current) {
            char episode[256], label[32];
            ep_label(current, label, sizeof label);
            snprintf(episode, sizeof episode, "%s%s%s", label,
                     current->title && *current->title ? " · " : "", current->title ? current->title : "");
            as_txt_fit(AS_T_HEADING, episode, x, y, w, TH->text, AS_AL_LEFT);
            y += as_txt_h(AS_T_HEADING);
            if (current->overview && *current->overview)
                as_txt_wrap(AS_T_CALLOUT, current->overview, x, y, w, TH->text2, AS_AL_LEFT, 2);
        } else if (d->meta->description) {
            bool cast = d->meta->cast && *d->meta->cast;
            as_txt_wrap(AS_T_CALLOUT, d->meta->description, x, y, w, TH->text2, AS_AL_LEFT, cast ? 2 : 3);
        }
    }
    y = top + POSTER_H - AS_H_BUTTON;
    if (episodic(d) && d->previously[0]) {
        char history[144], next_label[32];
        int resume;
        Video *next = primary_episode(d, &resume);
        if (next && !vn_episode_watched(d->id, next->id, next->season, next->episode)) {
            ep_label(next, next_label, sizeof next_label);
            snprintf(history, sizeof history, "%s  ·  %s %s",
                     d->previously, resume ? "Resume" : "Up next", next_label);
        } else snprintf(history, sizeof history, "%s", d->previously);
        AsRect history_card = as_rect(x, y - AS_U(5), w, AS_U(4));
        as_fill(history_card, AS_R_SM, TH->surface1);
        as_txt_fit(AS_T_META, history, x + AS_U(1), history_card.y + AS_U(1),
                   w - AS_U(2), TH->text, AS_AL_LEFT);
    } else if (d->meta && d->meta->cast && *d->meta->cast) {
        char cast[320];
        snprintf(cast, sizeof(cast), "Cast: %s", d->meta->cast);
        as_txt_fit(AS_T_META, cast, x, y - as_txt_h(AS_T_META) - AS_U(2), w, TH->text3, AS_AL_LEFT);
    }
    char plabel[64];
    primary_label(d, plabel, sizeof(plabel));
    int inlib = library_has(d->id);
    AsButtonSpec play = { plabel, as_icon_play, AS_NO_BTN, AS_BTN_PRIMARY, d->state == ST_LOADING && strcmp(d->type, "movie") != 0, false };
    AsButtonSpec lib = { inlib ? "In Library" : "Add to Library", inlib ? as_icon_heart_fill : as_icon_heart, AS_NO_BTN, AS_BTN_SECONDARY, false, false };
    AsRect b1 = as_rect(x, y, as_button_w(&play), AS_H_BUTTON);
    AsRect b2;
    if (d->meta && d->meta->trailer_id) {
        AsButtonSpec trailer = { "Trailer", as_icon_film, AS_NO_BTN, AS_BTN_SECONDARY, false, false };
        AsRect bt = as_rect(as_right(b1) + AS_U(2), y, as_button_w(&trailer), AS_H_BUTTON);
        if (as_button(as_id("vn.det.trailer"), bt, &trailer, d->zone == Z_ACTIONS && d->action == 1) == AS_G_TAP && !choice_open) {
            d->zone = Z_ACTIONS; d->action = 1; open_trailer(d);
        }
        b2 = as_rect(as_right(bt) + AS_U(2), y, as_button_w(&lib), AS_H_BUTTON);
    } else {
        b2 = as_rect(as_right(b1) + AS_U(2), y, as_button_w(&lib), AS_H_BUTTON);
    }
    int lib_action = d->meta && d->meta->trailer_id ? 2 : 1;
    if (as_button(as_id("vn.det.play"), b1, &play, d->zone == Z_ACTIONS && d->action == 0) == AS_G_TAP && !choice_open) { d->zone = Z_ACTIONS; d->action = 0; do_primary(d); }
    if (as_button(as_id("vn.det.lib"), b2, &lib, d->zone == Z_ACTIONS && d->action == lib_action) == AS_G_TAP && !choice_open) { d->zone = Z_ACTIONS; d->action = lib_action; toggle_library(d); }

    /* seasons + episodes */
    if (has_eps) {
        float sy = top + POSTER_H + AS_U(3);
        AsRect cr = as_rect(body.x, sy, body.w, AS_H_CHIP);
        float cx = cr.x;
        float chip_scroll = 0;
        {   /* keep the current season's chip in view */
            float acc = 0, want = 0;
            for (int k = 0; k < d->nseasons; k++) {
                char t[32];
                if (d->seasons[k] == 0) snprintf(t, sizeof(t), "Specials"); else snprintf(t, sizeof(t), "Season %d", d->seasons[k]);
                float cw = as_chip_w(t);
                if (k == d->season_idx) want = acc + cw;
                acc += cw + AS_U(1);
            }
            chip_scroll = as_spring(as_id("vn.det.chips"), AS_MAX(0.f, want - cr.w + AS_U(2)), AS_SPRING_GLIDE);
        }
        for (int k = 0; k < d->nseasons; k++) {
            char t[32];
            if (d->seasons[k] == 0) snprintf(t, sizeof(t), "Specials"); else snprintf(t, sizeof(t), "Season %d", d->seasons[k]);
            float cw = as_chip_w(t);
            AsRect r = as_rect(roundf(cx - chip_scroll), sy, cw, AS_H_CHIP);
            cx += cw + AS_U(1);
            if (as_right(r) < 0 || r.x > AS_SCREEN_W) continue;
            if (as_chip(as_idx(as_id("vn.det.chip"), k), r, t, k == d->season_idx, d->zone == Z_SEASONS && k == d->season_idx) == AS_G_TAP && !choice_open) {
                d->zone = Z_SEASONS;
                if (k != d->season_idx) { d->season_idx = k; load_season(d, 0); }
            }
        }
        float ey = sy + AS_H_CHIP + AS_U(2);
        float eh = THUMB_H + AS_U(1) + 24 + 20;
        if (d->nep) {
            AsHit hit = as_shelf(as_id("vn.det.shelf"), as_rect(body.x, ey, body.w, eh), &d->eps, THUMB_W, EP_GAP, d->zone == Z_EPISODES && !choice_open, ep_item, d);
            if (hit.gesture == AS_G_TAP && !choice_open) {
                if (d->zone == Z_EPISODES && hit.index == d->eps.index) play_episode(d, &d->meta->videos[d->ep_index[hit.index]]);
                else { d->zone = Z_EPISODES; as_list_focus(&d->eps, hit.index, EP_VIS); }
            }
            Video *v = &d->meta->videos[d->ep_index[AS_CLAMP(d->eps.index, 0, d->nep - 1)]];
            if (v->overview && *v->overview && d->zone == Z_EPISODES &&
                episode_revealed(d, v))
                as_txt_wrap(AS_T_CALLOUT, v->overview, body.x, ey + eh + AS_U(1), body.w, TH->text2, AS_AL_LEFT, 2);
        }
    }
    as_clip_pop();

    AsRect bar = as_frame_top();
    vn_back_title(bar, d->zone == Z_ACTIONS ? "" : cur_name(d), NULL);

    AsHint h[6];
    int nh = 0;
    if (d->zone == Z_EPISODES) { h[nh++] = (AsHint){ AS_L, AS_R, "Season" }; h[nh++] = (AsHint){ AS_CONFIRM, 0, "Play episode" }; }
    else if (d->zone == Z_SEASONS) h[nh++] = (AsHint){ AS_CONFIRM, 0, "Episodes" };
    else {
        const char *label = d->action == 0 ? "Play" :
                            d->meta && d->meta->trailer_id && d->action == 1 ? "Trailer" : "Select";
        h[nh++] = (AsHint){ AS_CONFIRM, 0, label };
    }
    if (d->state == ST_READY && d->meta) h[nh++] = (AsHint){ AS_TRIANGLE, 0, "Watch options" };
    h[nh++] = (AsHint){ AS_SQUARE, 0, inlib ? "Remove from Library" : "Add to Library" };
    h[nh++] = (AsHint){ AS_BACK, 0, "Back" };
    as_hints(as_frame_hints(), h, nh);
    int watch_choice = vn_choice_frame(&d->watch_choice);
    if (watch_choice >= 0) apply_watch_choice(d, watch_choice);
}

static void details_resume(VnScreen *s) {
    Details *d = (Details *)s;
    if (episodic(d)) load_season(d, d->eps.index);   /* refresh progress captions */
}

static void details_destroy(VnScreen *s) {
    Details *d = (Details *)s;
    vn_choice_free(&d->watch_choice);
    free_season(d);
    meta_free(d->meta);
    free(d->type); free(d->id); free(d->name); free(d->poster);
}

VnScreen *scr_details_create(const char *type, const char *id, const char *name, const char *poster) {
    Details *d = calloc(1, sizeof(Details));
    if (!d) return NULL;
    d->base.frame = details_frame;
    d->base.resume = details_resume;
    d->revealed_video = -1;
    d->base.destroy = details_destroy;
    d->type = xstrdup(type ? type : "movie");
    d->id = xstrdup(id);
    d->name = xstrdup(name);
    d->poster = xstrdup(poster);
    d->state = ST_LOADING;
    MetaJob *j = calloc(1, sizeof(MetaJob));
    if (j) {
        j->d = d;
        j->type = xstrdup(d->type);
        j->id = xstrdup(d->id);
        for (int i = 0; i < g_naddons; i++)
            if (addon_supports(g_addons[i], "meta", d->type, d->id)) j->refs[j->nrefs++] = addonref_make(g_addons[i]);
        /* a Nuvio library item names the add-on it came from: ask it too, even if it isn't installed */
        const LibraryItem *li = library_get(d->id);
        if (li && li->meta.addon_base_url && *li->meta.addon_base_url && j->nrefs < MAX_ADDONS) {
            char *base = xstrdup(li->meta.addon_base_url);
            size_t bl = strlen(base);
            if (bl > 14 && !strcmp(base + bl - 14, "/manifest.json")) base[bl - 14] = 0;
            while ((bl = strlen(base)) > 0 && base[bl - 1] == '/') base[bl - 1] = 0;
            int dup = 0;
            for (int k = 0; k < j->nrefs; k++) if (j->refs[k].base_url && !strcmp(j->refs[k].base_url, base)) dup = 1;
            if (!dup) { j->refs[j->nrefs].base_url = base; j->refs[j->nrefs].name = xstrdup("Library add-on"); j->nrefs++; }
            else free(base);
        }
        vn_screen_retain(&d->base);
        jobs_submit_urgent(meta_work, meta_done, j);
    } else d->state = ST_FAILED;
    return &d->base;
}
