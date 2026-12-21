/* Main screen: shoulder tabs Home · Search · Library · Settings.
 *
 * Home (Cinema): the focused title's artwork fills the top of the screen behind
 * its name and synopsis; below, one shelf of posters per row (Continue
 * Watching, Library, then every add-on catalog). Up / Down (or a vertical
 * swipe) moves between rows. Search shows the same rows for a query. */
#include "vn.h"
#include "account.h"
#include "net.h"
#include "jobs.h"
#include "collections.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define MAX_ROWS   40

/* Home layouts (Settings > Home screen > Layout). Search always uses Cinema's sizes. */
typedef struct {
    const char *name, *blurb;
    float pw, ph;           /* card size */
    int wide;               /* landscape cards cut from the backdrop art */
    int captions;           /* title + year under each card */
    float hero;             /* height of the text area above the rows */
    int full_art;           /* the backdrop fills the whole screen */
    int one_row;            /* only the focused row, at the foot of the screen */
    int wall;               /* one row at a time as a full poster grid */
} Layout;

static const Layout LAYOUTS[] = {
    { "Cinema", "The focused title's art and synopsis above rows of posters", 104, 156, 0, 1, AS_U(16), 0, 0, 0 },
    { "Showcase", "Full-screen artwork with one row of posters along the bottom", 96, 144, 0, 0, 0, 1, 1, 0 },
    { "Wide", "Landscape backdrop cards, like a TV streaming app", 192, 108, 1, 1, AS_U(16), 0, 0, 0 },
    { "Compact", "Small posters and a slim title bar: more rows on screen", 80, 120, 0, 0, AS_U(7), 0, 0, 0 },
    { "Grid", "Pick a row, then browse all of it as a grid of posters", 104, 156, 0, 1, 0, 0, 0, 1 },
};
#define NLAYOUTS ((int)AS_LEN(LAYOUTS))
static const Layout *L = &LAYOUTS[0];

int vn_home_layout(void) { const char *v = settings_get("home.layout"); return v ? AS_CLAMP(atoi(v), 0, NLAYOUTS - 1) : 0; }
int vn_home_layout_count(void) { return NLAYOUTS; }
const char *vn_home_layout_name(int i) { return LAYOUTS[AS_CLAMP(i, 0, NLAYOUTS - 1)].name; }
const char *vn_home_layout_blurb(int i) { return LAYOUTS[AS_CLAMP(i, 0, NLAYOUTS - 1)].blurb; }

#define POSTER_W   (L->pw)
#define POSTER_H   (L->ph)
#define POSTER_GAP AS_U(3)
#define CAPTION_H  (L->captions ? AS_U(1) + 24 + 20 : AS_U(2))
#define COVER_H    (POSTER_H + CAPTION_H)
#define ROW_H      (AS_U(4) + AS_U(1) + COVER_H + AS_U(3))
#define SHELF_VIS  (896.0f / (POSTER_W + POSTER_GAP))

enum { T_HOME = TAB_HOME, T_SEARCH = TAB_SEARCH, T_LIST = TAB_LIST, T_SETTINGS = TAB_SETTINGS, T_MOVIETV = TAB_MOVIETV, T_COUNT = TAB_COUNT };
static const char *const TABS[T_COUNT] = { "Home", "Watch Hub", "Search", "Library", "Settings" };
static const int TAB_ORDER[T_COUNT] = { T_HOME, T_MOVIETV, T_SEARCH, T_LIST, T_SETTINGS };

static int tab_position(int tab) {
    for (int i = 0; i < T_COUNT; i++) if (TAB_ORDER[i] == tab) return i;
    return 0;
}

typedef enum { ROW_LOADING, ROW_READY, ROW_FAILED } RowState;
typedef enum { ROWK_CATALOG, ROWK_CONTINUE, ROWK_LIBRARY, ROWK_COLLECTION, ROWK_RECENT, ROWK_FITS } RowKind;

typedef struct {
    char *title;
    RowKind kind;
    MetaList list;
    char **labels;          /* per item caption override (episode) */
    float *fracs;           /* per item progress */
    char **years;           /* per item caption: release year */
    RowState state;
    AsList shelf;
    char coll_id[128];      /* ROWK_COLLECTION: items are its folders (MetaPreview.id = folder id) */
    int anime_catalog;
    int shape;              /* 0 poster, 1 landscape, 2 square */
    char type[24];          /* ROWK_CATALOG: the catalog's content type */
} Row;

typedef struct {
    Row rows[MAX_ROWS];
    int nrows;
    int cur;                /* index into visible rows */
    float vtarget;
    int generation;
    char *query;
    AsId id;
    char type[24];          /* Home type tab: "" all, else only rows of this type */
} Feed;

enum { DLG_NONE, DLG_QUIT, DLG_UPDATE };

/* Discover: browse one catalog by type and genre, as in Nuvio's Search tab */
typedef struct { AddonRef ref; Addon *a; AddonCatalog *c; } DCat;
#define MAX_DTYPES 12
#define MAX_DCATS 64
typedef struct {
    int built_version;
    char *types[MAX_DTYPES];
    int ntypes, type;
    DCat cats[MAX_DCATS];
    int ncats, cat;
    int genre;              /* -1 all */
    MetaPreview *items;
    int n, cap;
    int loading, exhausted, failed, gen;
    AsGrid grid;
    float scroll_target;
    int zone;               /* 0 search field, 1 filter chips, 2 grid */
    int chip;               /* 0 type, 1 catalog, 2 genre */
} Discover;

typedef struct {
    VnScreen base;
    int tab;
    int from_launch;        /* opened from the start screen: Back returns there */
    Feed home, search;
    int built_version, local_version;
    int search_zone;        /* 0 field, 1 rows */
    /* hero cross-fade */
    char hero_key[256];
    int home_zone;          /* 0 type tabs, 1 rows (Poster wall: 1 row picker, 2 grid) */
    AsGrid wall;
    /* Library */
    AsGrid grid;
    int lib_tab;            /* 0 all, then one per content type */
    int lib_zone;           /* 0 tabs + filters, 1 grid */
    int lib_chip;
    int coll_version;
    Discover disc;
    VnChoice choice;
    int recovery_checked, offline_checked;
    AsGrid movietv;
    char *watch_menu_id;
    /* dialogs */
    int dlg, dlg_focus;
    int dlg_shown;          /* on screen for a frame: the press that opened it doesn't answer it */
} Main;

typedef struct {
    Main *m;
    Feed *f;
    int generation, row;
    AddonRef ref;
    char *type, *id, *extra;
    MetaList result;
    int ok;
} CatalogJob;

/* ------------------------------------------------------------------ data */

static void free_row(Row *r) {
    free(r->title);
    for (int i = 0; i < r->list.count; i++) {
        if (r->labels) free(r->labels[i]);
        if (r->years) free(r->years[i]);
    }
    free(r->labels);
    free(r->years);
    free(r->fracs);
    metalist_free(&r->list);
    memset(r, 0, sizeof(*r));
}

static void make_years(Row *r) {
    r->years = calloc((size_t)(r->list.count ? r->list.count : 1), sizeof(char *));
    if (!r->years) return;
    for (int i = 0; i < r->list.count; i++) {
        const char *rel = r->list.items[i].release;
        if (rel && *rel) r->years[i] = xstrndup(rel, 4);
    }
}

static void catalog_work(void *ud) {
    CatalogJob *j = ud;
    Addon stub;
    addonref_stub(&j->ref, &stub);
    AddonCatalog c;
    memset(&c, 0, sizeof(c));
    c.type = j->type;
    c.id = j->id;
    j->ok = addon_fetch_catalog(&stub, &c, j->extra, &j->result) == 0;
}

static void catalog_done(void *ud) {
    CatalogJob *j = ud;
    if (vn_screen_release(&j->m->base) && j->generation == j->f->generation && j->row < j->f->nrows) {
        Row *r = &j->f->rows[j->row];
        r->list = j->result;
        r->state = j->ok && r->list.count > 0 ? ROW_READY : ROW_FAILED;
        j->result.items = NULL;
        j->result.count = 0;
        make_years(r);
        as_list_set(&r->shelf, r->list.count, 0);
    }
    metalist_free(&j->result);
    addonref_free(&j->ref);
    free(j->type);
    free(j->id);
    free(j->extra);
    free(j);
}

static const char *g_row_type;   /* Home's type tab, for the Continue Watching and Library rows */
static int type_ok(const char *t) { return !g_row_type || !*g_row_type || (t && !strcmp(t, g_row_type)); }

static void build_progress_row(Row *r, int minutes) {
    const Progress *items[200];
    int n = progress_continue_list(items, 200);
    memset(r, 0, sizeof(*r));
    r->title = minutes ? str_printf("What fits in %d minutes?", minutes) : xstrdup("Continue Watching");
    r->kind = minutes ? ROWK_FITS : ROWK_CONTINUE;
    r->state = ROW_READY;
    if (n == 0 && !minutes) return;
    r->list.items = calloc(20, sizeof(MetaPreview));
    r->labels = calloc(20, sizeof(char *));
    r->fracs = calloc(20, sizeof(float));
    if (!r->list.items || !r->labels || !r->fracs) return;
    for (int i = 0; i < n && r->list.count < 20; i++) {
        if (!type_ok(items[i]->type)) continue;
        if (minutes && (items[i]->duration_ms <= items[i]->position_ms ||
                        items[i]->duration_ms - items[i]->position_ms > (uint64_t)minutes * 60000)) continue;
        MetaPreview *p = &r->list.items[r->list.count];
        int j = r->list.count;
        p->id = xstrdup(items[i]->meta_id);
        p->type = xstrdup(items[i]->type);
        p->name = xstrdup(items[i]->name);
        p->poster = xstrdup(items[i]->poster);
        if (items[i]->next_up && items[i]->episode_label) r->labels[j] = str_printf("Up next %s", items[i]->episode_label);
        else if (items[i]->episode_label) r->labels[j] = xstrdup(items[i]->episode_label);
        else {
            uint64_t left = items[i]->duration_ms > items[i]->position_ms ? items[i]->duration_ms - items[i]->position_ms : 0;
            r->labels[j] = items[i]->duration_ms ? str_printf("%d min left", (int)(left / 60000)) : xstrdup("In progress");
        }
        r->fracs[j] = items[i]->duration_ms ? (float)items[i]->position_ms / (float)items[i]->duration_ms : 0.0f;
        r->list.count++;
    }
    if (minutes && r->list.count < 20 && type_ok("movie")) {
        const LibraryItem *library[60];
        int saved = library_list(library, 60);
        for (int i = 0; i < saved && r->list.count < 20; i++) {
            const LibraryItem *item = library[i];
            int runtime = item->meta.runtime_minutes;
            if (!item->type || strcmp(item->type, "movie") || runtime <= 0 || runtime > minutes ||
                watched_has(item->id, -1, -1) || progress_get(item->id)) continue;
            int j = r->list.count++;
            r->list.items[j] = (MetaPreview){ .id = xstrdup(item->id), .type = xstrdup(item->type),
                .name = xstrdup(item->name), .poster = xstrdup(item->poster) };
            r->labels[j] = str_printf("%d min", runtime);
        }
    }
    as_list_set(&r->shelf, r->list.count, 0);
}

static int fits_minutes(void) {
    const char *value = settings_get("home.fits_minutes");
    return value ? atoi(value) : 30;
}

static void build_recent_row(Row *r) {
    const char *keys[200];
    int count = watched_recent(keys, 200);
    memset(r, 0, sizeof *r);
    r->title = xstrdup("Recently Watched");
    r->kind = ROWK_RECENT;
    r->state = ROW_READY;
    r->list.items = calloc(20, sizeof *r->list.items);
    r->labels = calloc(20, sizeof *r->labels);
    if (!r->list.items || !r->labels) return;
    for (int i = 0; i < count && r->list.count < 20; i++) {
        int season, episode, parsed = 0;
        const char *tail = strrchr(keys[i], '_');
        int series = tail && sscanf(tail, "_s%de%d%n", &season, &episode, &parsed) == 2 && !tail[parsed];
        char *id = series ? xstrndup(keys[i], (size_t)(tail - keys[i])) : xstrdup(keys[i]);
        if (!id) continue;
        const Progress *progress = progress_latest_for_meta(id);
        const LibraryItem *library = library_get(id);
        const char *type = series ? "series" : progress ? progress->type : library ? library->type : "movie";
        if (!type_ok(type)) { free(id); continue; }
        int index = r->list.count++;
        MetaPreview *item = &r->list.items[index];
        item->id = id;
        item->type = xstrdup(type);
        const char *history_title = watched_recent_title(keys[i]);
        item->name = xstrdup(history_title ? history_title : progress ? progress->name : library ? library->name : id);
        item->poster = xstrdup(progress ? progress->poster : library ? library->poster : NULL);
        if (series) r->labels[index] = str_printf("S%dE%d", season, episode);
    }
    as_list_set(&r->shelf, r->list.count, 0);
}

static void build_library_row(Row *r) {
    const LibraryItem *items[60];
    int n = library_list(items, 60);
    memset(r, 0, sizeof(*r));
    r->title = xstrdup("Library");
    r->kind = ROWK_LIBRARY;
    r->state = ROW_READY;
    if (n == 0) return;
    r->list.items = calloc((size_t)n, sizeof(MetaPreview));
    if (!r->list.items) return;
    for (int i = 0; i < n; i++) {
        if (!type_ok(items[i]->type)) continue;
        MetaPreview *p = &r->list.items[r->list.count];
        p->id = xstrdup(items[i]->id);
        p->type = xstrdup(items[i]->type);
        p->name = xstrdup(items[i]->name);
        p->poster = xstrdup(items[i]->poster);
        p->background = xstrdup(items[i]->meta.background);
        p->description = xstrdup(items[i]->meta.description);
        r->list.count++;
    }
    as_list_set(&r->shelf, r->list.count, 0);
}

static void feed_clear(Feed *f) {
    for (int i = 0; i < f->nrows; i++) free_row(&f->rows[i]);
    f->nrows = 0;
    f->generation++;
    f->cur = 0;
    f->vtarget = 0;
}

/* a collection becomes a row of its folders */
static void build_collection_row(Row *r, JNode *c) {
    memset(r, 0, sizeof(*r));
    r->title = xstrdup(coll_title(c));
    r->kind = ROWK_COLLECTION;
    r->state = ROW_READY;
    snprintf(r->coll_id, sizeof r->coll_id, "%s", json_str(c, "id") ? json_str(c, "id") : "");
    int n = coll_folder_count(c);
    if (n == 0) return;
    r->list.items = calloc((size_t)n, sizeof(MetaPreview));
    r->labels = calloc((size_t)n, sizeof(char *));
    if (!r->list.items || !r->labels) return;
    for (int i = 0; i < n; i++) {
        JNode *f = coll_folder(c, i);
        MetaPreview *p = &r->list.items[i];
        p->id = xstrdup(json_str(f, "id"));
        p->type = xstrdup("folder");
        p->name = xstrdup(json_str(f, "title") ? json_str(f, "title") : "Folder");
        p->poster = xstrdup(json_str(f, "coverImageUrl"));
        int ns = folder_source_count(f);
        r->labels[i] = json_bool(f, "hideTitle", 0) ? NULL : str_printf("%d catalog%s", ns, ns == 1 ? "" : "s");
        if (i == 0) {
            const char *sh = json_str(f, "tileShape");
            r->shape = sh && !strcmp(sh, "LANDSCAPE") ? 1 : sh && !strcmp(sh, "SQUARE") ? 2 : 0;
        }
        r->list.count++;
    }
    as_list_set(&r->shelf, r->list.count, 0);
}

static void add_collections(Feed *f, int pinned) {
    if (!vn_setting_on("home.collections", 1)) return;
    for (int i = 0; i < coll_count() && f->nrows < MAX_ROWS; i++)
        if (coll_pinned(coll_at(i)) == pinned) build_collection_row(&f->rows[f->nrows++], coll_at(i));
}

static void feed_build(Main *m, Feed *f) {
    feed_clear(f);
    g_row_type = f->type;
    if (!f->query) {
        if (vn_setting_on("home.cw", 1)) build_progress_row(&f->rows[f->nrows++], 0);
        if (fits_minutes()) build_progress_row(&f->rows[f->nrows++], fits_minutes());
        if (vn_setting_on("home.recent", 1)) build_recent_row(&f->rows[f->nrows++]);
        add_collections(f, 1);
        if (f->nrows < MAX_ROWS && vn_setting_on("home.mylist", 1)) build_library_row(&f->rows[f->nrows++]);
        add_collections(f, 0);
    }
    char *equery = f->query ? url_encode_component(f->query, 0) : NULL;
    /* Home: the catalogs in the user's order, hidden ones left out. Search: every searchable catalog. */
    HomeCat hc[MAX_HOME_CATS];
    int nh = 0;
    if (!f->query) nh = vn_home_catalogs(hc, MAX_HOME_CATS);
    else {
        for (int a = 0; a < g_naddons && nh < MAX_HOME_CATS; a++) {
            if (!g_addons[a]->enabled) continue;
            for (int c = 0; g_addons[a]->loaded && c < g_addons[a]->ncats && nh < MAX_HOME_CATS; c++) {
                hc[nh].a = g_addons[a];
                hc[nh].c = &g_addons[a]->cats[c];
                hc[nh].visible = 1;
                nh++;
            }
        }
    }
    {
        for (int h = 0; h < nh && f->nrows < MAX_ROWS; h++) {
            if (!hc[h].visible) continue;
            Addon *ad = hc[h].a;
            AddonCatalog *cat = hc[h].c;
            if (cat->requires_other_extra) continue;
            if (f->query ? !cat->supports_search : cat->search_required) continue;
            Row *r = &f->rows[f->nrows];
            memset(r, 0, sizeof(*r));
            if (f->query) r->title = str_printf("%s  \xC2\xB7  %s", vn_type_label(cat->type), ad->name ? ad->name : "");
            else r->title = str_printf("%s  \xC2\xB7  %s", cat->name ? cat->name : cat->id, vn_type_label(cat->type));
            r->state = ROW_LOADING;
            r->anime_catalog = str_icontains(cat->type, "anime") || str_icontains(cat->name, "anime") ||
                               str_icontains(cat->id, "anime");
            snprintf(r->type, sizeof r->type, "%s", cat->type ? cat->type : "");
            CatalogJob *j = calloc(1, sizeof(CatalogJob));
            if (!j) { free_row(r); continue; }
            j->m = m;
            j->f = f;
            j->generation = f->generation;
            j->row = f->nrows;
            j->ref = addonref_make(ad);
            j->type = xstrdup(cat->type);
            j->id = xstrdup(cat->id);
            j->extra = equery ? str_printf("search=%s", equery) : NULL;
            f->nrows++;
            vn_screen_retain(&m->base);
            jobs_submit(catalog_work, catalog_done, j);
        }
    }
    free(equery);
}

static int feed_visible(Feed *f, int *vis);

static void refresh_local_rows(Main *m) {
    m->local_version = g_local_version;
    Feed *f = &m->home;
    g_row_type = f->type;
    /* keep the cursor on the same row when My List / Continue Watching appear or vanish */
    int vis[MAX_ROWS], nvis = feed_visible(f, vis);
    int cur_row = nvis ? vis[AS_CLAMP(f->cur, 0, nvis - 1)] : -1;
    for (int i = 0; i < f->nrows; i++) {
        Row *r = &f->rows[i];
        if (r->kind != ROWK_CONTINUE && r->kind != ROWK_LIBRARY && r->kind != ROWK_RECENT && r->kind != ROWK_FITS) continue;
        int sel = r->shelf.index;
        RowKind k = r->kind;
        free_row(r);
        if (k == ROWK_CONTINUE || k == ROWK_FITS) build_progress_row(r, k == ROWK_FITS ? fits_minutes() : 0);
        else if (k == ROWK_RECENT) build_recent_row(r);
        else build_library_row(r);
        if (r->list.count) as_list_set(&r->shelf, r->list.count, AS_CLAMP(sel, 0, r->list.count - 1));
    }
    nvis = feed_visible(f, vis);
    for (int k = 0; k < nvis && cur_row >= 0; k++)
        if (vis[k] == cur_row) {
            if (k != f->cur) {
                f->cur = k;
                f->vtarget = (float)k;
                as_spring_set(as_idx(as_idx(f->id, 9999), 0x5c), (float)k);   /* as_touch_scroll's spring: jump, don't slide */
            }
            break;
        }
}

/* rows worth showing: loading (skeleton) or with items */
static int feed_visible(Feed *f, int *vis) {
    int n = 0;
    for (int i = 0; i < f->nrows; i++) {
        Row *r = &f->rows[i];
        if (f->type[0] && r->kind == ROWK_COLLECTION) continue;   /* folders mix types */
        if (f->type[0] && r->kind == ROWK_CATALOG && strcmp(r->type, f->type) &&
            (strcmp(f->type, "anime") || !r->anime_catalog)) continue;
        if (r->state == ROW_LOADING || r->list.count > 0) vis[n++] = i;
    }
    return n;
}

static int feed_loading(Feed *f) {
    for (int i = 0; i < f->nrows; i++) if (f->rows[i].state == ROW_LOADING) return 1;
    return 0;
}

static MetaPreview *feed_focused(Feed *f) {
    int vis[MAX_ROWS], n = feed_visible(f, vis);
    if (!n) return NULL;
    Row *r = &f->rows[vis[AS_CLAMP(f->cur, 0, n - 1)]];
    if (!r->list.count) return NULL;
    return &r->list.items[AS_CLAMP(r->shelf.index, 0, r->list.count - 1)];
}

static const char *g_open_coll;   /* collection of the folder being opened from a row */

static void open_preview(const MetaPreview *p) {
    if (!p || !p->id) return;
    if (p->type && !strcmp(p->type, "folder")) { vn_push(scr_folder_create(g_open_coll, p->id)); return; }
    vn_push(scr_details_create(p->type, p->id, p->name, p->poster));
}

static void toggle_list(const MetaPreview *p) {
    if (!p || !p->id || (p->type && !strcmp(p->type, "folder"))) return;
    int on = vn_library_toggle_preview(p);
    account_changed();
    g_local_version++;
    char msg[300];
    snprintf(msg, sizeof(msg), on ? "Saved %s to Library" : "Removed %s from Library", p->name ? p->name : "it");
    if (on) vn_toast_ok(msg);
    else vn_toast(msg);
}

/* ------------------------------------------------------------------ feed drawing */

typedef struct { Row *row; AsId id; } ShelfCtx;

static AsGesture poster_item(int i, AsRect r, bool focused, void *user) {
    ShelfCtx *c = user;
    Row *row = c->row;
    MetaPreview *p = &row->list.items[i];
    const char *meta = row->labels && row->labels[i] ? row->labels[i] : row->years && row->years[i] ? row->years[i] :
                       row->kind == ROWK_COLLECTION ? NULL : vn_type_label(p->type);
    int w = (int)POSTER_W, h = (int)POSTER_H;
    const char *url = p->poster;
    if (row->kind == ROWK_COLLECTION && row->shape == 1) { w = 192; h = 108; }
    else if (row->kind == ROWK_COLLECTION && row->shape == 2) { w = 144; h = 144; }
    else if (L->wide && p->background && *p->background) url = p->background;
    AsArt a = vn_cover_art(url, w, h, p->name, meta);
    if (!L->captions) { a.meta = NULL; if (a.image) a.title = NULL; }   /* the hero names the focused one */
    if (row->kind == ROWK_COLLECTION) a.mark = as_icon_folder;
    if (row->fracs && row->fracs[i] > 0.01f) a.progress = row->fracs[i];
    return as_cover(as_idx(c->id, i), r, (float)w / h, &a, focused);
}

static void skeleton_row(AsRect r) {
    for (float x = r.x; x + POSTER_W <= as_right(r) + POSTER_W; x += POSTER_W + POSTER_GAP) {
        AsArt a;
        memset(&a, 0, sizeof(a));
        a.quiet = true;
        as_art(as_rect(x, r.y, POSTER_W, POSTER_H), AS_R_MD, &a);
        if (L->captions) as_fill(as_rect(x, r.y + POSTER_H + AS_U(1) + 8, POSTER_W * 0.7f, 8), 4, TH->surface1);
    }
}

static void home_card_action(Main *m, Row *row, const MetaPreview *preview) {
    if (!preview) return;
    if (row->kind == ROWK_RECENT) {
        ptrdiff_t index = preview - row->list.items;
        WatchedItem item = { -1, -1 };
        if (row->labels && row->labels[index])
            sscanf(row->labels[index], "S%dE%d", &item.season, &item.episode);
        watched_queue(preview->id, preview->type, preview->name, &item, 1, 0);
        account_changed();
        g_local_version++;
        vn_toast_ok("Marked as unwatched");
        return;
    }
    if (row->kind != ROWK_CONTINUE && row->kind != ROWK_FITS) {
        toggle_list(preview);
        return;
    }
    const Progress *p = progress_latest_for_meta(preview->id);
    if (!p) { toggle_list(preview); return; }
    static const char *const options[] = { "Choose source", "Title details", "Start over", "Remove from Continue Watching" };
    free(m->watch_menu_id);
    m->watch_menu_id = xstrdup(p->video_id);
    vn_choice_open(&m->choice, preview->name, options, 4, 0, 6);
}

static void open_feed_card(const Row *row, const MetaPreview *preview) {
    const Progress *progress = preview && (row->kind == ROWK_CONTINUE || row->kind == ROWK_FITS)
        ? progress_latest_for_meta(preview->id) : NULL;
    if (!progress || !progress->video_id || !progress->type) {
        open_preview(preview);
        return;
    }
    PlayCtx ctx = { .type = progress->type, .meta_id = progress->meta_id, .video_id = progress->video_id,
                    .name = progress->name, .poster = progress->poster, .ep_label = progress->episode_label,
                    .fast_resume = 1 };
    vn_push(scr_streams_create(&ctx, NULL, NULL, 1));
}

/* Input for a feed's rows (focused = the rows have focus). Returns 1 if Up left the top row. */
static int feed_input(Main *m, Feed *f, int nvis, int *vis) {
    if (!nvis) return as_nav(AS_UP);
    f->cur = AS_CLAMP(f->cur, 0, nvis - 1);
    Row *r = &f->rows[vis[f->cur]];
    if (as_nav(AS_UP)) {
        if (f->cur == 0) return 1;
        f->cur--;
        f->vtarget = (float)f->cur;
    }
    if (as_nav(AS_DOWN) && f->cur < nvis - 1) { f->cur++; f->vtarget = (float)f->cur; }
    r = &f->rows[vis[f->cur]];
    as_list_nav(&r->shelf, true, SHELF_VIS);
    MetaPreview *p = feed_focused(f);
    g_open_coll = r->coll_id;
    if (as_pressed(AS_CONFIRM)) open_feed_card(r, p);
    if (as_pressed(AS_SQUARE)) home_card_action(m, r, p);
    return 0;
}

static void feed_draw(Main *m, Feed *f, AsRect area, bool focused) {
    int vis[MAX_ROWS], nvis = feed_visible(f, vis);
    if (!nvis) return;
    f->cur = AS_CLAMP(f->cur, 0, nvis - 1);
    AsId sid = as_idx(f->id, 9999);
    float pos = as_touch_scroll(sid, area, false, &f->vtarget, ROW_H, (float)(nvis - 1));
    if (!as_touch_scrolling(sid)) {
        int c = AS_CLAMP((int)lroundf(f->vtarget), 0, nvis - 1);
        f->cur = c;
        f->vtarget = (float)c;
    } else {
        f->cur = AS_CLAMP((int)lroundf(pos), 0, nvis - 1);
    }
    as_clip_push(as_rect(0, area.y - AS_U(1), AS_SCREEN_W, area.h + AS_U(1)));
    for (int k = 0; k < nvis; k++) {
        float y = roundf(area.y + (k - pos) * ROW_H);
        if (y > as_bottom(area) || y + ROW_H < area.y - ROW_H) continue;
        Row *r = &f->rows[vis[k]];
        bool cur = focused && k == f->cur;
        char count[32] = "";
        if (r->list.count) snprintf(count, sizeof(count), "%d of %d", r->shelf.index + 1, r->list.count);
        float dim = k == f->cur ? 1.f : 0.55f;
        as_alpha_push(dim);
        as_section(as_rect(area.x, y, area.w, AS_U(4)), r->title ? r->title : "", k == f->cur ? count : "");
        AsRect sr = as_rect(area.x, y + AS_U(5), area.w, COVER_H);
        if (r->state == ROW_LOADING) skeleton_row(sr);
        else {
            ShelfCtx c = { r, as_idx(f->id, vis[k] + f->generation * 64) };
            float iw = r->kind == ROWK_COLLECTION && r->shape == 1 ? 192 : r->kind == ROWK_COLLECTION && r->shape == 2 ? 144 : POSTER_W;
            AsHit hit = as_shelf(as_idx(c.id, 7777), sr, &r->shelf, iw, POSTER_GAP, cur, poster_item, &c);
            if (hit.gesture != AS_G_NONE) g_open_coll = r->coll_id;
            if (hit.gesture == AS_G_TAP) {
                if (k == f->cur && hit.index == r->shelf.index) open_feed_card(r, &r->list.items[hit.index]);
                else { f->cur = k; f->vtarget = (float)k; as_list_focus(&r->shelf, hit.index, SHELF_VIS); }
            } else if (hit.gesture == AS_G_LONG_PRESS) {
                f->cur = k;
                f->vtarget = (float)k;
                as_list_focus(&r->shelf, hit.index, SHELF_VIS);
                home_card_action(m, r, &r->list.items[hit.index]);
            }
        }
        as_alpha_pop();
    }
    as_clip_pop();
}

/* The focused title's art behind the top of the screen, fading into the room. */
static void hero_backdrop(Main *m, const MetaPreview *p, int full, float strength) {
    if (!p) { m->hero_key[0] = 0; return; }
    const char *url = p->background && *p->background ? p->background : p->poster;
    AsId fid = as_id("vn.hero.fade");
    char key[256];
    snprintf(key, sizeof(key), "%s", p->id ? p->id : "");
    if (strcmp(key, m->hero_key)) { snprintf(m->hero_key, sizeof(m->hero_key), "%s", key); as_spring_set(fid, 0); }
    const AsImage *img = img_get(url, 640);
    float k = as_spring(fid, img ? 1.f : 0.f, AS_SPRING_GLIDE);
    if (img && full) {   /* Showcase: the art fills the screen, darkened where the text and row sit */
        as_ambient(as_image_color(img));
        vn_image_cover(img, as_screen(), strength * k);
        AsColor g0 = TH->bg_top, g1 = TH->bg_bottom;
        as_fill_4(as_rect(0, 0, 560, AS_SCREEN_H), 0, as_alpha(g0, 0.92f), as_alpha(g0, 0), as_alpha(g1, 0.92f), as_alpha(g1, 0));
        as_fill_v(as_rect(0, AS_SCREEN_H - 300, AS_SCREEN_W, 300), 0, as_alpha(g1, 0), as_alpha(g1, 0.96f));
        as_fill_v(as_rect(0, 0, AS_SCREEN_W, 96), 0, as_alpha(g0, 0.85f), as_alpha(g0, 0));
    } else if (img) {
        as_ambient(as_image_color(img));
        AsRect hr = as_rect(320, 0, AS_SCREEN_W - 320, 360);
        vn_image_cover(img, hr, strength * k);
        /* fade to the room on the left and at the foot so text stays readable */
        AsColor g0 = as_mix(TH->bg_top, TH->bg_bottom, 0.0f), g1 = as_mix(TH->bg_top, TH->bg_bottom, 0.66f);
        as_fill_4(as_rect(320, 0, 280, 360), 0, g0, as_alpha(g0, 0), as_mix(g0, g1, 1.f), as_alpha(g1, 0));
        as_fill_v(as_rect(320, 200, AS_SCREEN_W - 320, 160), 0, as_alpha(g1, 0), g1);
        as_fill_v(as_rect(320, 0, AS_SCREEN_W - 320, 96), 0, as_alpha(g0, 0.9f), as_alpha(g0, 0));
    }
}

static void hero_text(const MetaPreview *p, AsRect r) {
    if (!p) return;
    float y = r.y;
    as_txt_fit(AS_T_DISPLAY, p->name ? p->name : "", r.x, y, r.w, TH->text, AS_AL_LEFT);
    y += as_txt_h(AS_T_DISPLAY);
    char meta[160];
    if (p->type && !strcmp(p->type, "folder")) {
        as_txt_fit(AS_T_CALLOUT, "Collection folder  \xC2\xB7  open it to browse", r.x, y, r.w, TH->text2, AS_AL_LEFT);
        return;
    }
    int n = snprintf(meta, sizeof(meta), "%s", p->type && !strcmp(p->type, "series") ? "Series" : p->type && !strcmp(p->type, "movie") ? "Movie" : vn_type_label(p->type));
    if (p->release && *p->release && n < (int)sizeof(meta)) n += snprintf(meta + n, sizeof(meta) - n, "  \xC2\xB7  %.4s", p->release);
    if (p->rating > 0 && n < (int)sizeof(meta)) n += snprintf(meta + n, sizeof(meta) - n, "  \xC2\xB7  %.1f", p->rating);
    if (p->genres && *p->genres && n < (int)sizeof(meta)) snprintf(meta + n, sizeof(meta) - n, "  \xC2\xB7  %s", p->genres);
    as_txt_fit(AS_T_CALLOUT, meta, r.x, y, r.w, TH->text2, AS_AL_LEFT);
    y += as_txt_h(AS_T_CALLOUT) + AS_HALF;
    if (p->description && *p->description)
        as_txt_wrap(AS_T_CALLOUT, p->description, r.x, y, AS_MIN(r.w, 520), TH->text3, AS_AL_LEFT, 2);
}

/* ------------------------------------------------------------------ tabs */

/* Compact: one slim line with the focused title, then its facts */
static void hero_line(const MetaPreview *p, AsRect r) {
    if (!p) return;
    as_txt_fit(AS_T_HEADING, p->name ? p->name : "", r.x, r.y, r.w, TH->text, AS_AL_LEFT);
    char meta[200];
    int n = snprintf(meta, sizeof meta, "%s", p->type && !strcmp(p->type, "folder") ? "Collection folder" :
                     p->type && !strcmp(p->type, "series") ? "Series" : p->type && !strcmp(p->type, "movie") ? "Movie" : vn_type_label(p->type));
    if (p->release && *p->release && n < (int)sizeof meta) n += snprintf(meta + n, sizeof meta - n, "  \xC2\xB7  %.4s", p->release);
    if (p->rating > 0 && n < (int)sizeof meta) n += snprintf(meta + n, sizeof meta - n, "  \xC2\xB7  %.1f", p->rating);
    if (p->genres && *p->genres && n < (int)sizeof meta) snprintf(meta + n, sizeof meta - n, "  \xC2\xB7  %s", p->genres);
    as_txt_fit(AS_T_META, meta, r.x, r.y + as_txt_h(AS_T_HEADING), r.w, TH->text2, AS_AL_LEFT);
}

/* ------------------------------------------------------------------ home type tabs
 * All · Movies · Series (and any other type the catalogs have), as in the Nuvio app. */

#define MAX_HTYPES 8

static int home_types(Feed *f, const char **out) {
    static const char *const PREF[] = { "movie", "series" };
    int n = 0;
    for (int k = 0; k < 2; k++)
        for (int i = 0; i < f->nrows; i++)
            if (f->rows[i].kind == ROWK_CATALOG && !strcmp(f->rows[i].type, PREF[k])) { out[n++] = PREF[k]; break; }
    for (int i = 0; i < f->nrows && n < MAX_HTYPES; i++) {
        Row *r = &f->rows[i];
        if (r->kind != ROWK_CATALOG || !r->type[0]) continue;
        int dup = 0;
        for (int k = 0; k < n; k++) if (!strcmp(out[k], r->type)) dup = 1;
        if (!dup) out[n++] = r->type;
    }
    return n;
}

static int home_type_index(Feed *f, const char **types, int nt) {
    for (int k = 0; k < nt; k++) if (!strcmp(types[k], f->type)) return k + 1;
    return 0;
}

static void apply_home_type(Main *m, const char *t, int remember) {
    Feed *f = &m->home;
    if (!t) t = "";
    if (!strcmp(f->type, t)) return;
    snprintf(f->type, sizeof f->type, "%s", t);
    if (remember) settings_set("home.type", f->type);
    refresh_local_rows(m);   /* Continue Watching and Library keep only this type */
    f->cur = 0;
    f->vtarget = 0;
    as_spring_set(as_idx(as_idx(f->id, 9999), 0x5c), 0);
    memset(&m->wall, 0, sizeof m->wall);
}

static void set_home_type(Main *m, const char *type) {
    apply_home_type(m, type, 1);
}

static void select_main_tab(Main *m, int tab) {
    if (m->tab == tab) return;
    m->tab = tab;
    if (tab == T_HOME) {
        apply_home_type(m, settings_get("home.type"), 0);
        m->home_zone = 1;
    }
}

/* the chips, right-aligned at (right, y); returns their left edge */
static float home_tabs_draw(Main *m, const char **types, int nt, float right, float y, bool focused) {
    const char *lab[MAX_HTYPES + 1];
    float w[MAX_HTYPES + 1], total = 0;
    for (int k = 0; k <= nt; k++) {
        lab[k] = k ? vn_type_label(types[k - 1]) : "All";
        w[k] = as_chip_w(lab[k]);
        total += w[k] + (k ? AS_U(1) : 0);
    }
    int cur = home_type_index(&m->home, types, nt);
    float x = right - total;
    for (int k = 0; k <= nt; k++) {
        if (as_chip(as_idx(as_id("vn.home.type"), k), as_rect(x, y, w[k], AS_H_CHIP), lab[k], k == cur, focused && k == cur) == AS_G_TAP) {
            set_home_type(m, k ? types[k - 1] : "");
            m->home_zone = 0;
        }
        x += w[k] + AS_U(1);
    }
    return right - total;
}

/* type-tab input; returns true while the tabs have focus (the rows then get no input) */
static bool home_tabs_input(Main *m, const char **types, int nt) {
    if (nt < 2) { if (m->home_zone == 0) m->home_zone = 1; return false; }
    int cur = home_type_index(&m->home, types, nt);
    if (as_pressed(AS_TRIANGLE)) {   /* cycle from anywhere on Home */
        cur = (cur + 1) % (nt + 1);
        set_home_type(m, cur ? types[cur - 1] : "");
    }
    if (m->home_zone != 0) return false;
    if (as_nav(AS_LEFT) && cur > 0) set_home_type(m, cur - 1 ? types[cur - 2] : "");
    if (as_nav(AS_RIGHT) && cur < nt) set_home_type(m, types[cur]);
    if (as_nav(AS_DOWN) || as_pressed(AS_CONFIRM)) { m->home_zone = 1; as_input_consume(); }
    return true;
}

/* ------------------------------------------------------------------ home layouts */

/* Grid: a row picker on top, the whole row as a poster grid below */
static void home_wall(Main *m, bool input, const char **types, int nt, AsRect body) {
    Feed *f = &m->home;
    const int cols = 8;
    int vis[MAX_ROWS], nvis = feed_visible(f, vis);
    f->cur = nvis ? AS_CLAMP(f->cur, 0, nvis - 1) : 0;
    Row *r = nvis ? &f->rows[vis[f->cur]] : NULL;
    if (input && m->home_zone == 1) {
        int d = as_nav(AS_LEFT) ? -1 : as_nav(AS_RIGHT) ? 1 : 0;
        if (d && nvis) { f->cur = (f->cur + d + nvis) % nvis; memset(&m->wall, 0, sizeof m->wall); r = &f->rows[vis[f->cur]]; }
        if (as_nav(AS_UP) && nt > 1) m->home_zone = 0;
        else if ((as_nav(AS_DOWN) || as_pressed(AS_CONFIRM)) && r && r->list.count) { m->home_zone = 2; input = false; }
    } else if (input && m->home_zone == 2) {
        if (!r || !r->list.count) m->home_zone = 1;
        else if (as_nav(AS_UP) && m->wall.index < cols) { m->home_zone = 1; input = false; }
    }

    /* header: < row title >  row 2 of 9  ·  tabs on the right */
    AsRect hdr = as_cut_top(&body, AS_H_CHIP);
    as_cut_top(&body, AS_U(2));
    float tabs_x = nt > 1 ? home_tabs_draw(m, types, nt, as_right(hdr), hdr.y, m->home_zone == 0) : as_right(hdr);
    if (r) {
        const char *title = r->title ? r->title : "";
        float cw = AS_MIN(as_chip_w(title), tabs_x - hdr.x - AS_U(24));
        AsRect chip = as_rect(hdr.x + AS_U(3), hdr.y, cw, AS_H_CHIP);
        AsColor ic = m->home_zone == 1 ? TH->text : TH->text3;
        as_icon_chevron_left(hdr.x + AS_U(1), as_cy(hdr), AS_U(2), ic);
        if (as_chip(as_id("vn.home.wall.row"), chip, title, true, m->home_zone == 1) == AS_G_TAP && nvis) {
            f->cur = (f->cur + 1) % nvis;
            memset(&m->wall, 0, sizeof m->wall);
            m->home_zone = 1;
        }
        as_icon_chevron_right(as_right(chip) + AS_U(2), as_cy(hdr), AS_U(2), ic);
        char where[64];
        if (r->list.count) snprintf(where, sizeof where, "Row %d of %d  \xC2\xB7  %d titles", f->cur + 1, nvis, r->list.count);
        else snprintf(where, sizeof where, "Row %d of %d", f->cur + 1, nvis);
        as_txt_mid(AS_T_META, where, as_rect(as_right(chip) + AS_U(4), hdr.y, tabs_x - as_right(chip) - AS_U(5), hdr.h), TH->text3, AS_AL_LEFT);
    }
    if (!r) {
        if (g_manifests_pending > 0 || feed_loading(f)) as_spinner(as_cx(body), as_cy(body), AS_U(4), TH->text2);
        else as_empty(body, as_icon_grid, "Nothing to show yet", "Install an add-on with catalogs in Settings \xE2\x80\xBA Add-ons, or turn rows on in Settings \xE2\x80\xBA Home screen", AS_NO_BTN, NULL);
        return;
    }
    if (r->state == ROW_LOADING) { as_spinner(as_cx(body), body.y + AS_U(10), AS_U(4), TH->text2); return; }
    int lp = -1;
    int c = vn_poster_grid(as_idx(as_id("vn.home.wall"), vis[f->cur] + f->generation * 64), body, r->list.items, r->list.count, &m->wall, input && m->home_zone == 2, cols, &lp);
    g_open_coll = r->coll_id;
    if (c >= 0) { m->home_zone = 2; open_feed_card(r, &r->list.items[c]); }
    if (lp >= 0) home_card_action(m, r, &r->list.items[lp]);
}

static void tab_home(Main *m, bool input) {
    Feed *f = &m->home;
    L = &LAYOUTS[vn_home_layout()];
    const char *types[MAX_HTYPES];
    int nt = m->tab == T_HOME ? home_types(f, types) : 0;
    /* a saved tab whose type is gone (add-on removed): back to All */
    if (m->tab == T_HOME && f->type[0] && f->nrows && g_manifests_pending == 0 && !home_type_index(f, types, nt)) set_home_type(m, "");
    if (input && home_tabs_input(m, types, nt)) input = false;

    if (L->wall) {
        if (m->home_zone > 2) m->home_zone = 2;
        int vis[MAX_ROWS], nvis = feed_visible(f, vis);
        Row *r = nvis ? &f->rows[vis[AS_CLAMP(f->cur, 0, nvis - 1)]] : NULL;
        if (r && r->list.count) {   /* soft wash of the focused title's colour */
            MetaPreview *p = &r->list.items[AS_CLAMP(m->home_zone == 2 ? m->wall.index : 0, 0, r->list.count - 1)];
            as_ambient(as_art_color(&(AsArt){ .title = p->name }));
        }
        home_wall(m, input, types, nt, as_frame_body());
        return;
    }
    if (m->home_zone > 1) m->home_zone = 1;
    int vis[MAX_ROWS], nvis = feed_visible(f, vis);
    if (input && feed_input(m, f, nvis, vis) && nt > 1) m->home_zone = 0;
    MetaPreview *p = feed_focused(f);
    hero_backdrop(m, p, L->full_art, L->full_art ? 0.9f : L->hero < AS_U(10) ? 0.45f : 0.85f);
    AsRect body = as_frame_body();
    bool rows_focus = m->home_zone != 0;
    float tabs_x = as_right(body);
    if (nt > 1) tabs_x = home_tabs_draw(m, types, nt, as_right(body), body.y, m->home_zone == 0) - AS_U(2);

    if (L->one_row) {   /* Showcase: title and synopsis just above a single row at the foot */
        AsRect rows = as_rect(body.x, as_bottom(body) - ROW_H, body.w, ROW_H);
        float th = as_txt_h(AS_T_DISPLAY) + as_txt_h(AS_T_CALLOUT) + AS_HALF + 2 * as_txt_h(AS_T_CALLOUT);
        hero_text(p, as_rect(body.x, rows.y - th - AS_U(1), AS_MIN(body.w, 600), th));
        if (nvis) feed_draw(m, f, rows, rows_focus);
        else if (g_manifests_pending > 0 || feed_loading(f)) as_spinner(as_cx(body), as_cy(body), AS_U(4), TH->text2);
        else as_empty(as_frame_body(), as_icon_grid, "Nothing to show yet", "Install an add-on with catalogs in Settings \xE2\x80\xBA Add-ons, or turn rows on in Settings \xE2\x80\xBA Home screen", AS_NO_BTN, NULL);
        return;
    }
    AsRect hero = as_cut_top(&body, L->hero);
    AsRect name_r = hero;
    name_r.w = tabs_x - hero.x;   /* keep the title clear of the tabs */
    if (L->hero < AS_U(10)) hero_line(p, name_r);
    else {
        /* the name line is narrowed for the tabs; the rest of the hero keeps its full width */
        hero_text(p, as_rect(hero.x, hero.y, nt > 1 ? name_r.w : hero.w, hero.h));
    }
    as_cut_top(&body, AS_U(1));
    if (nvis) feed_draw(m, f, body, rows_focus);
    else if (g_manifests_pending > 0 || feed_loading(f)) as_spinner(as_cx(body), as_cy(body), AS_U(4), TH->text2);
    else if (f->type[0]) as_empty(body, as_icon_grid, "No catalogs in this tab",
                                 "Enable a catalog for this category in Settings.", AS_NO_BTN, NULL);
    else as_empty(as_frame_body(), as_icon_grid, "Nothing to show yet", "Install an add-on with catalogs in Settings \xE2\x80\xBA Add-ons, or turn rows on in Settings \xE2\x80\xBA Home screen", AS_NO_BTN, NULL);
}

/* ------------------------------------------------------------------ search + discover */

static void search_cb(const char *text, void *ud) {
    Main *m = ud;
    if (!text || !*text) return;
    free(m->search.query);
    m->search.query = xstrdup(text);
    feed_build(m, &m->search);
    m->search_zone = 1;
}

typedef struct {
    Main *m;
    int gen;
    AddonRef ref;
    char *type, *id, *extra;
    MetaList result;
    int ok;
} DiscJob;

static void disc_work(void *ud) {
    DiscJob *j = ud;
    Addon stub;
    addonref_stub(&j->ref, &stub);
    AddonCatalog c;
    memset(&c, 0, sizeof c);
    c.type = j->type;
    c.id = j->id;
    j->ok = addon_fetch_catalog(&stub, &c, j->extra, &j->result) == 0;
}

static int disc_has(Discover *d, const char *id) {
    for (int i = 0; id && i < d->n; i++) if (d->items[i].id && !strcmp(d->items[i].id, id)) return 1;
    return 0;
}

static void disc_done(void *ud) {
    DiscJob *j = ud;
    Main *m = j->m;
    if (vn_screen_release(&m->base) && j->gen == m->disc.gen) {
        Discover *d = &m->disc;
        d->loading = 0;
        if (!j->ok && !d->n) d->failed = 1;
        int added = 0;
        for (int i = 0; i < j->result.count; i++) {
            MetaPreview *p = &j->result.items[i];
            if (!p->id || disc_has(d, p->id)) continue;
            if (d->n == d->cap) {
                int nc = d->cap ? d->cap * 2 : 100;
                MetaPreview *g = realloc(d->items, sizeof(MetaPreview) * (size_t)nc);
                if (!g) break;
                d->items = g;
                d->cap = nc;
            }
            d->items[d->n++] = *p;
            memset(p, 0, sizeof *p);
            added++;
        }
        if (!added) d->exhausted = 1;
    }
    metalist_free(&j->result);
    addonref_free(&j->ref);
    free(j->type);
    free(j->id);
    free(j->extra);
    free(j);
}

static void disc_clear_items(Discover *d) {
    MetaList l = { d->items, d->n };
    metalist_free(&l);
    d->items = NULL;
    d->n = d->cap = 0;
    d->exhausted = d->failed = d->loading = 0;
    d->gen++;
    memset(&d->grid, 0, sizeof d->grid);
}

static DCat *disc_cat(Discover *d) { return d->ncats ? &d->cats[AS_CLAMP(d->cat, 0, d->ncats - 1)] : NULL; }

static void disc_fetch(Main *m) {
    Discover *d = &m->disc;
    DCat *c = disc_cat(d);
    if (!c || d->loading || d->exhausted) return;
    if (d->n && !c->c->supports_skip) { d->exhausted = 1; return; }
    DiscJob *j = calloc(1, sizeof(DiscJob));
    if (!j) return;
    StrBuf e = { 0 };
    if (d->genre >= 0 && d->genre < c->c->ngenres) {
        char *g = url_encode_component(c->c->genres[d->genre], 0);
        sb_printf(&e, "genre=%s", g ? g : "");
        free(g);
    }
    if (d->n) sb_printf(&e, "%sskip=%d", e.s ? "&" : "", d->n);
    j->m = m;
    j->gen = d->gen;
    j->ref = addonref_make(c->a);
    j->type = xstrdup(c->c->type);
    j->id = xstrdup(c->c->id);
    j->extra = e.s;
    d->loading = 1;
    vn_screen_retain(&m->base);
    jobs_submit(disc_work, disc_done, j);
}

static int browsable(const AddonCatalog *c) { return !c->search_required && !c->other_required; }

static void disc_build_cats(Discover *d) {
    for (int i = 0; i < d->ncats; i++) addonref_free(&d->cats[i].ref);
    d->ncats = 0;
    if (!d->ntypes) return;
    const char *type = d->types[AS_CLAMP(d->type, 0, d->ntypes - 1)];
    for (int a = 0; a < g_naddons; a++) {
        Addon *ad = g_addons[a];
        if (!ad->enabled || !ad->loaded) continue;
        for (int k = 0; k < ad->ncats && d->ncats < MAX_DCATS; k++)
            if (browsable(&ad->cats[k]) && !strcmp(ad->cats[k].type, type))
                d->cats[d->ncats++] = (DCat){ addonref_make(ad), ad, &ad->cats[k] };
    }
}

static void disc_save(Discover *d) {
    DCat *c = disc_cat(d);
    if (d->ntypes) settings_set("discover.type", d->types[d->type]);
    if (c) {
        char k[600];
        snprintf(k, sizeof k, "%s|%s", c->a->manifest_url, c->c->id);
        settings_set("discover.cat", k);
        settings_set("discover.genre", d->genre >= 0 && d->genre < c->c->ngenres ? c->c->genres[d->genre] : "");
    }
}

static void disc_pick_genre(Discover *d, const char *want) {
    DCat *c = disc_cat(d);
    d->genre = -1;
    if (!c) return;
    for (int g = 0; want && *want && g < c->c->ngenres; g++) if (!strcmp(c->c->genres[g], want)) d->genre = g;
    if (d->genre < 0 && c->c->genre_required && c->c->ngenres) d->genre = 0;   /* e.g. Cinemeta "New" needs a year */
}

static void disc_rebuild(Main *m) {
    Discover *d = &m->disc;
    d->built_version = g_addons_version;
    for (int i = 0; i < d->ntypes; i++) free(d->types[i]);
    d->ntypes = 0;
    /* movie and series first, then other types in add-on order */
    static const char *const PREF[] = { "movie", "series" };
    for (int pass = 0; pass < 2; pass++)
        for (int a = 0; a < g_naddons; a++)
            for (int k = 0; g_addons[a]->enabled && g_addons[a]->loaded && k < g_addons[a]->ncats; k++) {
                AddonCatalog *c = &g_addons[a]->cats[k];
                if (!browsable(c)) continue;
                int pref = !strcmp(c->type, PREF[0]) || !strcmp(c->type, PREF[1]);
                if ((pass == 0) != pref) continue;
                int dup = 0;
                for (int t = 0; t < d->ntypes; t++) if (!strcmp(d->types[t], c->type)) dup = 1;
                if (!dup && d->ntypes < MAX_DTYPES) d->types[d->ntypes++] = xstrdup(c->type);
            }
    if (d->ntypes > 1 && !strcmp(d->types[0], "series") && !strcmp(d->types[1], "movie")) { char *t = d->types[0]; d->types[0] = d->types[1]; d->types[1] = t; }
    const char *st = settings_get("discover.type");
    d->type = 0;
    for (int t = 0; st && t < d->ntypes; t++) if (!strcmp(d->types[t], st)) d->type = t;
    disc_build_cats(d);
    const char *sc = settings_get("discover.cat");
    d->cat = 0;
    for (int i = 0; sc && i < d->ncats; i++) {
        char k[600];
        snprintf(k, sizeof k, "%s|%s", d->cats[i].a->manifest_url, d->cats[i].c->id);
        if (!strcmp(k, sc)) d->cat = i;
    }
    disc_pick_genre(d, settings_get("discover.genre"));
    disc_clear_items(d);
    disc_fetch(m);
}

static void disc_choose(Main *m, int tag, int idx) {
    Discover *d = &m->disc;
    if (tag == 1 && idx != d->type) { d->type = idx; disc_build_cats(d); d->cat = 0; disc_pick_genre(d, NULL); }
    else if (tag == 2 && idx != d->cat) { d->cat = idx; disc_pick_genre(d, NULL); }
    else if (tag == 3) { DCat *c = disc_cat(d); int g = c && c->c->genre_required ? idx : idx - 1; if (g == d->genre) return; d->genre = g; }
    else return;
    disc_save(d);
    disc_clear_items(d);
    disc_fetch(m);
}

static void disc_open_chip(Main *m, int chip) {
    Discover *d = &m->disc;
    DCat *c = disc_cat(d);
    const char *opts[MAX_DCATS + 160];
    char labels[MAX_DCATS][160];
    int n = 0, sel = 0;
    if (chip == 0) {
        for (int t = 0; t < d->ntypes; t++) opts[n++] = vn_type_label(d->types[t]);
        sel = d->type;
        vn_choice_open(&m->choice, "Type", opts, n, sel, 1);
    } else if (chip == 1) {
        for (int i = 0; i < d->ncats; i++) {
            snprintf(labels[i], sizeof labels[i], "%s  \xC2\xB7  %s", d->cats[i].c->name ? d->cats[i].c->name : d->cats[i].c->id, d->cats[i].a->name ? d->cats[i].a->name : "");
            opts[n++] = labels[i];
        }
        vn_choice_open(&m->choice, "Catalog", opts, n, d->cat, 2);
    } else if (c) {
        if (!c->c->genre_required) opts[n++] = "All genres";
        for (int g = 0; g < c->c->ngenres && n < (int)AS_LEN(opts); g++) opts[n++] = c->c->genres[g];
        sel = c->c->genre_required ? AS_MAX(d->genre, 0) : d->genre + 1;
        if (n > 1 || c->c->genre_required) vn_choice_open(&m->choice, "Genre", opts, n, sel, 3);
        else vn_toast("This catalog has no genres");
    }
}

static void tab_discover(Main *m, AsRect body, bool input) {
    Discover *d = &m->disc;
    if (d->built_version != g_addons_version && g_manifests_pending == 0) disc_rebuild(m);
    DCat *c = disc_cat(d);
    const int cols = 8;
    float hide = as_spring(as_id("vn.disc.hdr"), d->zone == 2 ? 1.f : 0.f, AS_SPRING_GLIDE);
    const float hdr = AS_H_ROW + AS_U(2) + AS_H_CHIP + AS_U(1) + 24 + AS_U(2);
    float off = -hdr * hide;

    if (input) {
        if (d->zone == 0) {
            if (as_nav(AS_DOWN) && d->ntypes) { d->zone = 1; input = false; }
            else if (as_pressed(AS_CONFIRM)) vn_text_open("Search movies and series", NULL, 0, search_cb, m);
        } else if (d->zone == 1) {
            if (as_nav(AS_LEFT) && d->chip > 0) d->chip--;
            if (as_nav(AS_RIGHT) && d->chip < 2) d->chip++;
            if (as_nav(AS_UP)) d->zone = 0;
            if (as_nav(AS_DOWN) && d->n) { d->zone = 2; input = false; }   /* the press only moves focus into the grid */
            else if (as_pressed(AS_CONFIRM)) disc_open_chip(m, d->chip);
        } else if (as_nav(AS_UP) && d->grid.index < cols) { d->zone = 1; input = false; }
    }

    /* search field + filter chips (slide away while browsing the grid) */
    as_clip_push(as_rect(0, body.y - AS_U(1), AS_SCREEN_W, body.h + AS_U(1)));
    AsRect fr = as_rect(body.x, body.y + off, body.w, AS_H_ROW);
    as_surface(fr, AS_R_LG, AS_SUNKEN, 0);
    AsRowSpec field = { as_icon_search, "Search movies and series", NULL, NULL, AS_ACC_NONE };
    if (as_row(as_id("vn.search.field"), fr, &field, d->zone == 0) == AS_G_TAP) { d->zone = 0; vn_text_open("Search movies and series", NULL, 0, search_cb, m); }
    float y = as_bottom(fr) + AS_U(2);
    as_txt(AS_T_HEADING, "Discover", body.x, y + (AS_H_CHIP - as_txt_h(AS_T_HEADING)) / 2 - AS_U(1), TH->text, AS_AL_LEFT);
    char l0[64], l1[160], l2[96];
    snprintf(l0, sizeof l0, "%s", d->ntypes ? vn_type_label(d->types[d->type]) : "Type");
    snprintf(l1, sizeof l1, "%s", c ? (c->c->name ? c->c->name : c->c->id) : "Catalog");
    snprintf(l2, sizeof l2, "%s", c && d->genre >= 0 && d->genre < c->c->ngenres ? c->c->genres[d->genre] : "All genres");
    const char *labels[3] = { l0, l1, l2 };
    float cx = body.x + AS_U(16);
    for (int i = 0; i < 3; i++) {
        float w = as_chip_w(labels[i]) + AS_U(3);
        AsRect r = as_rect(cx, y - AS_U(1), w, AS_H_CHIP);
        if (as_chip(as_idx(as_id("vn.disc.chip"), i), r, labels[i], true, d->zone == 1 && d->chip == i) == AS_G_TAP) { d->zone = 1; d->chip = i; disc_open_chip(m, i); }
        as_icon_chevron_down(as_right(r) - AS_U(2), as_cy(r), AS_U(2), TH->text2);
        cx += w + AS_U(1);
    }
    y += AS_H_CHIP;
    if (c) {
        char ctx[200];
        snprintf(ctx, sizeof ctx, "%s  \xC2\xB7  %s", c->a->name ? c->a->name : "", vn_type_label(c->c->type));
        as_txt(AS_T_META, ctx, body.x, y, TH->text3, AS_AL_LEFT);
    }
    y += 24 + AS_U(2);
    AsRect ga = as_rect(body.x, y, body.w, as_bottom(body) - y);
    as_clip_pop();

    if (!d->ntypes && !g_manifests_pending)
        as_empty(ga, as_icon_grid, "Nothing to discover yet", "Install an add-on with catalogs in Settings \xE2\x80\xBA Add-ons", AS_NO_BTN, NULL);
    else if (!d->n) {
        if (d->loading || g_manifests_pending) as_spinner(as_cx(ga), ga.y + AS_U(8), AS_U(4), TH->text2);
        else if (d->failed) as_empty(ga, as_icon_warning, "Couldn't load this catalog", "Check your connection, or pick another catalog", AS_NO_BTN, NULL);
        else as_empty(ga, as_icon_search, "Nothing here", "Try another genre or catalog", AS_NO_BTN, NULL);
    } else {
        int lp = -1;
        int r = vn_poster_grid(as_id("vn.disc.grid"), ga, d->items, d->n, &d->grid, input && d->zone == 2, cols, &lp);
        if (r >= 0) { d->zone = 2; open_preview(&d->items[r]); }
        if (lp >= 0) toggle_list(&d->items[lp]);
        /* endless scroll: fetch the next page near the end */
        int rows = (d->n + cols - 1) / cols;
        if (!d->loading && !d->exhausted && (d->grid.index / cols >= rows - 2 || d->grid.scroll_target >= rows - 2.5f)) disc_fetch(m);
        if (d->loading) as_spinner(as_cx(ga), as_bottom(ga) - AS_U(2), AS_U(2), TH->text2);
    }
}

static void tab_search(Main *m, bool input) {
    Feed *f = &m->search;
    L = &LAYOUTS[0];
    AsRect body = as_frame_body();
    if (!f->query) { tab_discover(m, body, input); return; }
    int vis[MAX_ROWS], nvis = feed_visible(f, vis);
    if (input) {
        if (m->search_zone == 0 || !nvis) {
            m->search_zone = 0;
            if (as_nav(AS_DOWN) && nvis) m->search_zone = 1;
            if (as_pressed(AS_CONFIRM)) vn_text_open("Search movies and series", f->query, 0, search_cb, m);
        } else if (feed_input(m, f, nvis, vis)) m->search_zone = 0;
        if (as_pressed(AS_TRIANGLE)) vn_text_open("Search movies and series", f->query, 0, search_cb, m);
    }
    MetaPreview *p = m->search_zone == 1 ? feed_focused(f) : NULL;
    if (p) as_ambient(as_art_color(&(AsArt){ .title = p->name }));
    AsRowSpec field = { as_icon_search, f->query, "Back returns to Discover", NULL, AS_ACC_NONE };
    AsRect fr = as_cut_top(&body, AS_H_ROW);
    as_surface(fr, AS_R_LG, AS_SUNKEN, 0);
    if (as_row(as_id("vn.search.field"), fr, &field, m->search_zone == 0) == AS_G_TAP) {
        m->search_zone = 0;
        vn_text_open("Search movies and series", f->query, 0, search_cb, m);
    }
    as_cut_top(&body, AS_U(3));
    if (nvis) feed_draw(m, f, body, m->search_zone == 1);
    else if (feed_loading(f)) as_spinner(as_cx(body), as_cy(body), AS_U(4), TH->text2);
    else {
        char line[300];
        snprintf(line, sizeof(line), "Nothing matched \xE2\x80\x9C%s\xE2\x80\x9D. Try another title.", f->query);
        as_empty(body, as_icon_search, "No results", line, AS_TRIANGLE, "Search again");
    }
}

/* ------------------------------------------------------------------ library
 * Saved titles (synced with the Nuvio library when signed in), split into tabs by type as
 * in the Nuvio app, with sorting and a watched filter. */

static const char *const LIB_SORT[] = { "Newest first", "Oldest first", "Title A\xE2\x80\x93Z", "Title Z\xE2\x80\x93" "A" };
static const char *const LIB_FILTER[] = { "All", "Unwatched", "Watched" };
#define MAX_LIB_TYPES 8

static int lib_setting(const char *k, int n) { const char *v = settings_get(k); return v ? AS_CLAMP(atoi(v), 0, n - 1) : 0; }

static int lib_title_cmp(const void *a, const void *b) {
    const LibraryItem *x = *(const LibraryItem *const *)a, *y = *(const LibraryItem *const *)b;
    return strcasecmp(x->name ? x->name : "", y->name ? y->name : "");
}

static void tab_list(Main *m, bool input) {
    const LibraryItem *all[300];
    int n_all = library_list(all, 300);   /* newest first */
    AsRect body = as_frame_body();
    bool signed_in = account_signed_in();
    int sort = lib_setting("library.sort", 4), filter = lib_setting("library.filter", 3);

    /* tabs: All, Movies, Series, then any other types in the library */
    const char *types[MAX_LIB_TYPES];
    int counts[MAX_LIB_TYPES + 1] = { 0 }, nt = 0;
    static const char *const PREF[] = { "movie", "series" };
    for (int p = 0; p < 2; p++)
        for (int i = 0; i < n_all; i++)
            if (all[i]->type && !strcmp(all[i]->type, PREF[p])) { types[nt++] = PREF[p]; break; }
    for (int i = 0; i < n_all && nt < MAX_LIB_TYPES; i++) {
        const char *t = all[i]->type ? all[i]->type : "other";
        int dup = 0;
        for (int k = 0; k < nt; k++) if (!strcmp(types[k], t)) dup = 1;
        if (!dup) types[nt++] = t;
    }
    for (int i = 0; i < n_all; i++) {
        counts[0]++;
        for (int k = 0; k < nt; k++) if (all[i]->type && !strcmp(all[i]->type, types[k])) counts[k + 1]++;
    }
    m->lib_tab = AS_CLAMP(m->lib_tab, 0, nt);
    const char *want = m->lib_tab ? types[m->lib_tab - 1] : NULL;

    /* this tab's items, filtered and sorted */
    const LibraryItem *items[300];
    int n = 0;
    for (int i = 0; i < n_all; i++) {
        if (want && (!all[i]->type || strcmp(all[i]->type, want))) continue;
        int w = watched_has(all[i]->id, -1, -1);
        if ((filter == 1 && w) || (filter == 2 && !w)) continue;
        items[n++] = all[i];
    }
    if (sort == 1) for (int i = 0; i < n / 2; i++) { const LibraryItem *t = items[i]; items[i] = items[n - 1 - i]; items[n - 1 - i] = t; }
    else if (sort >= 2) {
        qsort(items, (size_t)n, sizeof items[0], lib_title_cmp);
        if (sort == 3) for (int i = 0; i < n / 2; i++) { const LibraryItem *t = items[i]; items[i] = items[n - 1 - i]; items[n - 1 - i] = t; }
    }

    /* input: tabs and filter chips on top, the grid below */
    int nchips = nt + 1 + 2;   /* tabs, sort, filter */
    if (input) {
        if (signed_in && as_pressed(AS_TRIANGLE)) { account_sync_now(); vn_toast("Syncing your Library with Nuvio\xE2\x80\xA6"); }
        if (m->lib_zone == 0) {
            if (as_nav(AS_LEFT) && m->lib_chip > 0) m->lib_chip--;
            if (as_nav(AS_RIGHT) && m->lib_chip < nchips - 1) m->lib_chip++;
            if (as_nav(AS_DOWN) && n) { m->lib_zone = 1; input = false; }
            else if (as_pressed(AS_CONFIRM)) {
                if (m->lib_chip <= nt) { m->lib_tab = m->lib_chip; memset(&m->grid, 0, sizeof m->grid); }
                else if (m->lib_chip == nt + 1) vn_choice_open(&m->choice, "Sort by", LIB_SORT, 4, sort, 4);
                else vn_choice_open(&m->choice, "Show", LIB_FILTER, 3, filter, 5);
            }
        } else if (as_nav(AS_UP) && m->grid.index < 7) { m->lib_zone = 0; m->lib_chip = m->lib_tab; input = false; }
    }
    if (!n && m->lib_zone == 1) m->lib_zone = 0;
    m->lib_chip = AS_CLAMP(m->lib_chip, 0, nchips - 1);

    /* chip row */
    AsRect row = as_cut_top(&body, AS_H_CHIP);
    as_cut_top(&body, AS_U(1));
    float x = row.x;
    for (int k = 0; k <= nt; k++) {
        char lab[48];
        snprintf(lab, sizeof lab, "%s  %d", k ? vn_type_label(types[k - 1]) : "All", counts[k]);
        float w = as_chip_w(lab);
        if (as_chip(as_idx(as_id("vn.lib.tab"), k), as_rect(x, row.y, w, AS_H_CHIP), lab, k == m->lib_tab, m->lib_zone == 0 && m->lib_chip == k) == AS_G_TAP) {
            m->lib_tab = k; m->lib_chip = k; m->lib_zone = 0; memset(&m->grid, 0, sizeof m->grid);
        }
        x += w + AS_U(1);
    }
    /* sort + filter, right-aligned */
    float wf = as_chip_w(LIB_FILTER[filter]) + AS_U(3), ws = as_chip_w(LIB_SORT[sort]) + AS_U(3);
    AsRect rf = as_rect(as_right(row) - wf, row.y, wf, AS_H_CHIP), rs = as_rect(rf.x - AS_U(1) - ws, row.y, ws, AS_H_CHIP);
    if (as_chip(as_id("vn.lib.sort"), rs, LIB_SORT[sort], false, m->lib_zone == 0 && m->lib_chip == nt + 1) == AS_G_TAP) { m->lib_chip = nt + 1; vn_choice_open(&m->choice, "Sort by", LIB_SORT, 4, sort, 4); }
    if (as_chip(as_id("vn.lib.filter"), rf, LIB_FILTER[filter], filter != 0, m->lib_zone == 0 && m->lib_chip == nt + 2) == AS_G_TAP) { m->lib_chip = nt + 2; vn_choice_open(&m->choice, "Show", LIB_FILTER, 3, filter, 5); }
    as_icon_chevron_down(as_right(rs) - AS_U(2), as_cy(rs), AS_U(2), TH->text2);
    as_icon_chevron_down(as_right(rf) - AS_U(2), as_cy(rf), AS_U(2), TH->text2);

    /* where it comes from */
    if (signed_in) {
        AsRect st = as_cut_top(&body, AS_U(3));
        char line[200];
        SyncState ss = account_sync_state();
        snprintf(line, sizeof line, "Synced with your Nuvio library (%s)%s", account_profile_name() ? account_profile_name() : "Main",
                 ss == SYNC_RUNNING ? "  \xC2\xB7  syncing\xE2\x80\xA6" : ss == SYNC_ERROR ? "  \xC2\xB7  last sync failed" : "");
        as_icon_refresh(st.x + AS_U(1), as_cy(st), AS_U(2), ss == SYNC_ERROR ? TH->danger : TH->text3);
        as_txt_mid(AS_T_META, line, as_rect(st.x + AS_U(3), st.y, st.w, st.h), TH->text2, AS_AL_LEFT);
        as_cut_top(&body, AS_U(1));
    }
    if (!n) {
        if (signed_in && account_sync_state() == SYNC_RUNNING) as_spinner(as_cx(body), as_cy(body), AS_U(4), TH->text2);
        else if (n_all) as_empty(body, as_icon_list, "Nothing here", "Try another tab or filter", AS_NO_BTN, NULL);
        else as_empty(body, as_icon_heart, "Your Library is empty",
                      signed_in ? "Titles you save in Nuvio or here show up in your Library. Press Square on any title to save it."
                                : "Press Square on any title to save it. Sign in under Settings \xE2\x80\xBA Account to bring your Nuvio library.",
                      AS_NO_BTN, NULL);
        return;
    }
    MetaPreview *mp = calloc((size_t)n, sizeof(MetaPreview));
    if (!mp) return;
    for (int i = 0; i < n; i++) mp[i] = (MetaPreview){ .id = items[i]->id, .type = items[i]->type, .name = items[i]->name, .poster = items[i]->poster };
    int lp = -1;
    int r = vn_poster_grid(as_id("vn.list.grid"), body, mp, n, &m->grid, input && m->lib_zone == 1, 7, &lp);
    if (r >= 0) { m->lib_zone = 1; open_preview(&mp[r]); }
    else if (lp >= 0) toggle_list(&mp[lp]);
    free(mp);   /* the strings belong to the library */
}

/* ------------------------------------------------------------------ profile switcher
 * The signed-in profile's avatar at the top left; touch it (or press Start) to switch profile. */

static void open_profiles(Main *m) {
    if (!account_signed_in()) {
        vn_toast("Sign in under Settings \xE2\x80\xBA Account to use your Nuvio profiles");
        m->tab = T_SETTINGS;
        return;
    }
    if (account_profile_count() < 1) { vn_toast("Loading your profiles\xE2\x80\xA6"); account_sync_now(); return; }
    vn_push(scr_profiles_create(0));
}

/* draws the avatar at the left of the top bar; returns the width it takes */
static float profile_button(Main *m, AsRect bar, bool modal) {
    const float rad = 16, cx = bar.x + rad, cy = as_cy(bar);
    AsId id = as_id("vn.profile");
    AsRect hit = as_rect(cx - rad - 4, cy - rad - 4, rad * 2 + 8, rad * 2 + 8);
    AsGesture g = as_touch_item(id, hit, 0);
    if (account_signed_in() && account_profile_count() > 0) {
        vn_profile_avatar(account_profile_pos(), cx, cy, rad, 1.f);
    } else {
        as_circle(cx, cy, rad, TH->surface2);
        as_icon_user(cx, cy, AS_U(2), TH->text2);
    }
    if (g == AS_G_TAP && !modal) open_profiles(m);
    return rad * 2 + AS_U(2);
}

/* ------------------------------------------------------------------ dialogs + frame */

static void run_dialog(Main *m) {
    static int last = DLG_QUIT;
    if (m->dlg != DLG_NONE) last = m->dlg;
    float open = as_spring_from(as_id("vn.main.dlg"), 0.f, m->dlg != DLG_NONE ? 1.f : 0.f, AS_SPRING_GLIDE);
    if (m->dlg == DLG_NONE) m->dlg_shown = 0;
    if (open < 0.01f && m->dlg == DLG_NONE) return;
    char title[96], body[300];
    AsDialog d = { "Quit VitaNuvio?", NULL, "Stay", "Quit", false, m->dlg_focus };
    if (last == DLG_UPDATE) {
        snprintf(title, sizeof title, "VitaNuvio %s is available", up_latest());
        snprintf(body, sizeof body, "You have version %s. Get the update now? VitaNuvio downloads it, then opens VitaShell so you can install it.", VN_VERSION);
        d = (AsDialog){ title, body, "Later", "Get update", false, m->dlg_focus };
    }
    int res = -1;
    bool fresh = m->dlg != DLG_NONE && !m->dlg_shown;
    if (m->dlg != DLG_NONE) {
        m->dlg_shown = 1;
        if (!fresh) {
            if (as_nav(AS_LEFT)) m->dlg_focus = 0;
            if (as_nav(AS_RIGHT)) m->dlg_focus = 1;
            if (as_pressed(AS_CONFIRM)) res = m->dlg_focus;
            if (as_pressed(AS_BACK)) res = 0;
        }
        d.focus = m->dlg_focus;
        as_input_consume();
    }
    int t = as_dialog(as_id("vn.main.dialog"), &d, open);
    if (t >= 0 && m->dlg != DLG_NONE && !fresh) res = t;
    if (res < 0 || m->dlg == DLG_NONE) return;
    int which = m->dlg;
    m->dlg = DLG_NONE;
    m->dlg_shown = 0;
    if (which == DLG_QUIT && res == 1) vn_request_exit();
    else if (which == DLG_UPDATE) {
        settings_set("update.prompted", up_latest());   /* ask once per version */
        if (res == 1) { up_download(); vn_push(scr_updates_create()); }
    }
}

static void main_frame(VnScreen *s) {
    Main *m = (Main *)s;
    if (!m->offline_checked && vn_top() == s) {
        m->offline_checked = 1;
        if (!net_is_connected()) {
            vn_push(scr_downloads_create());
            return;
        }
    }
    if ((g_addons_version != m->built_version || g_coll_version != m->coll_version) && g_manifests_pending == 0) {
        m->built_version = g_addons_version;
        m->coll_version = g_coll_version;
        m->local_version = g_local_version;
        feed_build(m, &m->home);
    } else if (g_local_version != m->local_version) refresh_local_rows(m);

    if (!m->recovery_checked && vn_top() == s && !g_manifests_pending) {
        m->recovery_checked = 1;
        PlayCtx ctx;
        char *addon;
        int started;
        if (vn_recovery_load(&ctx, &addon, &started)) {
            const char *options[] = { "Try another source", "Resume playback", "Export playback report", "Dismiss" };
            char title[128];
            snprintf(title, sizeof title, "%s: %s%s%s", started ? "Playback interrupted" : "Interrupted while opening",
                     ctx.name && *ctx.name ? ctx.name : "Video",
                     ctx.ep_label && *ctx.ep_label ? " · " : "", ctx.ep_label ? ctx.ep_label : "");
            vn_choice_open(&m->choice, title, options, AS_LEN(options), 0, 7);
            playctx_clear(&ctx);
            free(addon);
        }
    }

    /* a newer release than this one: offer it once per version */
    if (m->dlg == DLG_NONE && !m->choice.open && !vn_text_active() && up_state() == UP_AVAILABLE) {
        const char *asked = settings_get("update.prompted");
        if (!asked || strcmp(asked, up_latest())) { m->dlg = DLG_UPDATE; m->dlg_focus = 1; }
    }
    bool modal = m->dlg != DLG_NONE || m->choice.open || vn_text_active();
    bool input = !modal;
    if (input && m->tab == T_HOME && as_pressed(AS_SELECT)) {
        const char *actions[] = { "Continue last movie or episode" };
        vn_choice_open(&m->choice, "Quick resume", actions, AS_LEN(actions), 0, 9);
        modal = true;
        input = false;
    }
    if (input) {
        int position = tab_position(m->tab);
        as_tabs_nav(&position, T_COUNT, false);
        if (TAB_ORDER[position] != m->tab) {
            select_main_tab(m, TAB_ORDER[position]);
            as_input_consume();
        }
        if (as_pressed(AS_BACK)) {
            if (m->tab == T_SEARCH && m->search.query && m->search_zone == 1) m->search_zone = 0;
            else if (m->tab == T_SEARCH && m->search.query) { feed_clear(&m->search); free(m->search.query); m->search.query = NULL; m->search_zone = 0; }
            else if (m->tab == T_SEARCH && m->disc.zone > 0) m->disc.zone--;
            else if (m->tab != T_HOME && !m->from_launch) select_main_tab(m, T_HOME);
            else if (m->from_launch) { vn_pop(); return; }   /* back to the start screen */
            else { m->dlg = DLG_QUIT; m->dlg_focus = 1; }
            input = false;
        }
    }
    int browsing = m->tab == T_HOME;
    if (!browsing) as_ambient(as_hexa(0, 0));
    as_backdrop();
    if (browsing) tab_home(m, input);   /* its artwork goes under the bar */
    AsRect bar = as_frame_top();
    AsRect tbar = bar;
    float pw = profile_button(m, bar, modal);
    tbar.x += pw;
    tbar.w -= pw;
    if (input && as_pressed(AS_START)) open_profiles(m);
    int t = as_tabs(as_id("vn.tabs"), tbar, TABS, T_COUNT, tab_position(m->tab));
    if (t >= 0 && !modal) { select_main_tab(m, TAB_ORDER[t]); input = false; }
    vn_status(as_right(bar), as_cy(bar));
    switch (m->tab) {
    case T_SEARCH: tab_search(m, input); break;
    case T_LIST: tab_list(m, input); break;
    case T_SETTINGS: vn_settings_tab(input); break;
    case T_MOVIETV: vn_movietv_tab(&m->movietv, input); break;
    default: break;
    }

    AsHint h[8];
    int nh = 0;
    h[nh++] = (AsHint){ AS_L, AS_R, "Tabs" };
    if (m->tab == T_HOME && account_signed_in() && account_profile_count() > 1) h[nh++] = (AsHint){ AS_START, 0, "Profile" };
    switch (m->tab) {
    case T_MOVIETV:
        h[nh++] = (AsHint){ AS_CONFIRM, 0, "Open" };
        h[nh++] = (AsHint){ AS_SELECT, 0, "Test stream" };
        h[nh++] = (AsHint){ AS_BACK, 0, "Back" };
        break;
    case T_HOME: {
        h[nh++] = (AsHint){ AS_SELECT, 0, "Resume" };
        const char *ty[MAX_HTYPES];
        int nty = m->tab == T_HOME ? home_types(&m->home, ty) : 0;
        bool grid = !LAYOUTS[vn_home_layout()].wall || m->home_zone == 2;
        if (m->home_zone == 0 && nty > 1) h[nh++] = (AsHint){ AS_LEFT, AS_RIGHT, "Type" };
        else if (!grid) h[nh++] = (AsHint){ AS_LEFT, AS_RIGHT, "Row" };
        else {
            int vis[MAX_ROWS], count = feed_visible(&m->home, vis);
            Row *row = count ? &m->home.rows[vis[AS_CLAMP(m->home.cur, 0, count - 1)]] : NULL;
            const char *action = row && row->kind == ROWK_RECENT ? "Unwatch" :
                row && (row->kind == ROWK_CONTINUE || row->kind == ROWK_FITS) ? "Options" : "Save";
            h[nh++] = (AsHint){ AS_CONFIRM, 0, row && row->kind == ROWK_CONTINUE ? "Resume" : "Open" };
            h[nh++] = (AsHint){ AS_SQUARE, 0, action };
        }
        if (nty > 1 && m->home_zone != 0) h[nh++] = (AsHint){ AS_TRIANGLE, 0, "Type" };
        h[nh++] = (AsHint){ AS_BACK, 0, m->from_launch ? "Menu" : m->tab == T_HOME ? "Quit" : "Home" };
        break;
    }
    case T_SEARCH:
        if (!m->search.query) {
            h[nh++] = (AsHint){ AS_CONFIRM, 0, m->disc.zone == 0 ? "Type" : m->disc.zone == 1 ? "Choose" : "Open" };
            if (m->disc.zone == 2) h[nh++] = (AsHint){ AS_SQUARE, 0, "Save" };
        } else if (m->search_zone == 0) h[nh++] = (AsHint){ AS_CONFIRM, 0, "Type" };
        else { h[nh++] = (AsHint){ AS_CONFIRM, 0, "Open" }; h[nh++] = (AsHint){ AS_TRIANGLE, 0, "New search" }; }
        h[nh++] = (AsHint){ AS_BACK, 0, "Back" };
        break;
    case T_LIST:
        h[nh++] = (AsHint){ AS_CONFIRM, 0, m->lib_zone == 0 ? "Select" : "Open" };
        if (m->lib_zone == 1) h[nh++] = (AsHint){ AS_SQUARE, 0, "Remove" };
        if (account_signed_in()) h[nh++] = (AsHint){ AS_TRIANGLE, 0, "Sync" };
        h[nh++] = (AsHint){ AS_BACK, 0, "Back" };
        break;
    default:
        h[nh++] = (AsHint){ AS_CONFIRM, 0, "Open" };
        h[nh++] = (AsHint){ AS_BACK, 0, "Back" };
        break;
    }
    as_hints(as_frame_hints(), h, nh);

    int recovery_open = m->choice.open && m->choice.tag == 7;
    int c = vn_choice_frame(&m->choice);
    if (recovery_open && !m->choice.open && c < 0) vn_recovery_clear();
    if (c >= 0 && m->choice.tag <= 3) disc_choose(m, m->choice.tag, c);
    else if (c >= 0 && m->choice.tag == 9) {
        const Progress *items[200];
        int n = progress_continue_list(items, AS_LEN(items)), i = 0;
        while (i < n && !progress_is_resumable(items[i])) i++;
        if (i == n) vn_toast("No unfinished movies or episodes");
        else {
            const Progress *p = items[i];
            PlayCtx ctx = { .type = p->type, .meta_id = p->meta_id, .video_id = p->video_id,
                .name = p->name, .poster = p->poster, .ep_label = p->episode_label, .fast_resume = 1 };
            vn_push(scr_streams_create(&ctx, NULL, NULL, 1));
        }
    }
    else if (c >= 0 && m->choice.tag == 6) {
        const Progress *p = progress_get(m->watch_menu_id);
        if (p) {
            PlayCtx ctx = { .type = p->type, .meta_id = p->meta_id, .video_id = p->video_id,
                            .name = p->name, .poster = p->poster, .ep_label = p->episode_label };
            PlayCtx copy;
            playctx_copy(&copy, &ctx);
            if (c >= 2 && progress_reset(m->watch_menu_id)) {
                account_changed();
                g_local_version++;
            }
            if (c == 0 || c == 2) vn_push(scr_streams_create(&copy, NULL, NULL, 0));
            else if (c == 1) open_preview(&(MetaPreview){ .id = copy.meta_id, .type = copy.type,
                                                         .name = copy.name, .poster = copy.poster });
            else vn_toast_ok("Removed from Continue Watching");
            playctx_clear(&copy);
        }
    } else if (c == 2 && m->choice.tag == 7) {
        vn_export_playback_report();
        const char *options[] = { "Try another source", "Resume playback", "Export playback report", "Dismiss" };
        vn_choice_open(&m->choice, "Interrupted playback", options, AS_LEN(options), 0, 7);
    } else if (c >= 0 && m->choice.tag == 7) {
        PlayCtx ctx;
        char *addon;
        int started;
        if (vn_recovery_load(&ctx, &addon, &started)) {
            if (c < 2) {
                vn_push(scr_streams_create(&ctx, NULL, addon, c == 1 && started));
                if (c == 1 && !started) vn_toast("Choose a stream to resume");
            }
            vn_recovery_clear();
            playctx_clear(&ctx);
            free(addon);
        }
    } else if (c >= 0) {   /* Library sort (4) / filter (5) */
        char v[8];
        snprintf(v, sizeof v, "%d", c);
        settings_set(m->choice.tag == 4 ? "library.sort" : "library.filter", v);
        memset(&m->grid, 0, sizeof m->grid);
    }
    run_dialog(m);
}

static void main_resume(VnScreen *s) {
    Main *m = (Main *)s;
    if (g_local_version != m->local_version) refresh_local_rows(m);
}

static void main_destroy(VnScreen *s) {
    Main *m = (Main *)s;
    free(m->watch_menu_id);
    feed_clear(&m->home);
    feed_clear(&m->search);
    free(m->search.query);
    disc_clear_items(&m->disc);
    for (int i = 0; i < m->disc.ntypes; i++) free(m->disc.types[i]);
    for (int i = 0; i < m->disc.ncats; i++) addonref_free(&m->disc.cats[i].ref);
    vn_choice_free(&m->choice);
}

VnScreen *scr_main_create_at(int tab, const char *home_type) {
    Main *m = (Main *)scr_main_create();
    if (!m) return NULL;
    m->from_launch = 1;
    select_main_tab(m, AS_CLAMP(tab, 0, T_COUNT - 1));
    if (home_type && m->tab == T_HOME) {
        snprintf(m->home.type, sizeof m->home.type, "%s", home_type);
        settings_set("home.type", home_type);
    }
    return &m->base;
}

VnScreen *scr_main_create(void) {
    Main *m = calloc(1, sizeof(Main));
    if (!m) return NULL;
    m->base.frame = main_frame;
    m->base.resume = main_resume;
    m->base.destroy = main_destroy;
    m->home.id = as_id("vn.feed.home");
    const char *ht = settings_get("home.type");
    if (ht) snprintf(m->home.type, sizeof m->home.type, "%s", ht);
    g_row_type = m->home.type;
    m->home_zone = 1;
    m->search.id = as_id("vn.feed.search");
    m->built_version = -1;
    m->disc.built_version = -1;
    m->local_version = g_local_version;
    const char *tab = getenv("VN_TAB");
    if (tab) select_main_tab(m, AS_CLAMP(atoi(tab), 0, T_COUNT - 1));
    return &m->base;
}
