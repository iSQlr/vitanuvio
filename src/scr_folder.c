/* A collection folder: every catalog in it merged into one poster grid. */
#include "vn.h"
#include "account.h"
#include "collections.h"
#include "jobs.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int vn_poster_grid(AsId id, AsRect area, const MetaPreview *items, int n, AsGrid *g, bool input, int cols, int *long_press) {
    if (long_press) *long_press = -1;
    if (n <= 0) return -1;
    const float gap = AS_U(3);
    const float cw = floorf((area.w - gap * (cols - 1)) / cols);
    const int pw = (int)cw, ph = (int)roundf(cw * 1.5f);
    const float rh = ph + AS_U(1) + 24 + 20 + AS_U(3);
    g->cols = cols;
    g->count = n;
    g->index = AS_CLAMP(g->index, 0, n - 1);
    float vis = area.h / rh;
    int chosen = -1;
    if (input) {
        as_grid_nav(g, vis);
        if (as_pressed(AS_CONFIRM)) chosen = g->index;
        if (as_pressed(AS_SQUARE) && long_press) *long_press = g->index;
    }
    int rows = (n + cols - 1) / cols;
    float maxs = AS_MAX(0.f, rows - vis);
    g->scroll_target = AS_CLAMP(g->scroll_target, 0, maxs);
    float pos = as_touch_scroll(as_idx(id, 0x52), area, false, &g->scroll_target, rh, maxs);
    as_clip_push(as_rect(0, area.y - AS_U(1), AS_SCREEN_W, area.h + AS_U(1)));
    for (int i = 0; i < n; i++) {
        int r = i / cols, c = i % cols;
        float y = roundf(area.y + (r - pos) * rh);
        if (y > as_bottom(area) || y + rh < area.y) continue;
        const MetaPreview *it = &items[i];
        char year[8] = "";
        if (it->release) snprintf(year, sizeof year, "%.4s", it->release);
        AsArt a = vn_cover_art(it->poster, pw, ph, it->name, year[0] ? year : vn_type_label(it->type));
        if (input && i == g->index) as_ambient(as_art_color(&a));
        AsGesture ge = as_cover(as_idx(id, i), as_rect(area.x + c * (cw + gap), y, cw, rh), (float)pw / ph, &a, input && i == g->index);
        if (ge == AS_G_TAP) {
            if (i == g->index) chosen = i;
            else as_grid_focus(g, i, vis);
        } else if (ge == AS_G_LONG_PRESS && long_press) *long_press = i;
    }
    as_clip_pop();
    return chosen;
}

/* ------------------------------------------------------------------ folder screen */

typedef struct {
    VnScreen base;
    char coll_id[128], folder_id[128];
    char title[128], coll_title[128];
    MetaPreview *items;
    int n, cap;
    int pending, gen;
    AsGrid grid;
    char type[24];          /* type tab: "" all */
    int zone;               /* 0 tabs, 1 grid */
} Folder;

typedef struct {
    Folder *f;
    int gen;
    AddonRef ref;
    char *type, *id;
    MetaList result;
    int ok;
} FJob;

static void fjob_work(void *ud) {
    FJob *j = ud;
    Addon stub;
    addonref_stub(&j->ref, &stub);
    AddonCatalog c;
    memset(&c, 0, sizeof c);
    c.type = j->type;
    c.id = j->id;
    j->ok = addon_fetch_catalog(&stub, &c, NULL, &j->result) == 0;
}

static int has_id(Folder *f, const char *id) {
    for (int i = 0; id && i < f->n; i++) if (f->items[i].id && !strcmp(f->items[i].id, id)) return 1;
    return 0;
}

static void fjob_done(void *ud) {
    FJob *j = ud;
    Folder *f = j->f;
    if (vn_screen_release(&f->base) && j->gen == f->gen) {
        f->pending--;
        /* merge, skipping titles another catalog already brought */
        for (int i = 0; i < j->result.count; i++) {
            MetaPreview *m = &j->result.items[i];
            if (!m->id || has_id(f, m->id)) continue;
            if (f->n == f->cap) {
                int nc = f->cap ? f->cap * 2 : 64;
                MetaPreview *g = realloc(f->items, sizeof(MetaPreview) * (size_t)nc);
                if (!g) break;
                f->items = g;
                f->cap = nc;
            }
            f->items[f->n++] = *m;
            memset(m, 0, sizeof *m);   /* moved */
        }
    }
    metalist_free(&j->result);
    addonref_free(&j->ref);
    free(j->type);
    free(j->id);
    free(j);
}

static JNode *find_folder(Folder *f, JNode **coll) {
    for (int i = 0; i < coll_count(); i++) {
        JNode *c = coll_at(i);
        const char *cid = json_str(c, "id");
        if (!cid || strcmp(cid, f->coll_id)) continue;
        for (int k = 0; k < coll_folder_count(c); k++) {
            JNode *fo = coll_folder(c, k);
            const char *fid = json_str(fo, "id");
            if (fid && !strcmp(fid, f->folder_id)) { if (coll) *coll = c; return fo; }
        }
    }
    return NULL;
}

static void load(Folder *f) {
    for (int i = 0; i < f->n; i++) {
        MetaPreview *m = &f->items[i];
        free(m->id); free(m->type); free(m->name); free(m->poster); free(m->release);
        free(m->background); free(m->logo); free(m->description); free(m->genres);
    }
    f->n = 0;
    f->gen++;
    f->pending = 0;
    JNode *c = NULL, *fo = find_folder(f, &c);
    if (!fo) return;
    snprintf(f->title, sizeof f->title, "%s", json_str(fo, "title") ? json_str(fo, "title") : "Folder");
    snprintf(f->coll_title, sizeof f->coll_title, "%s", coll_title(c));
    int ns = folder_source_count(fo);
    for (int s = 0; s < ns; s++) {
        const char *aid, *type, *cat;
        if (!folder_source(fo, s, &aid, &type, &cat)) continue;
        for (int a = 0; a < g_naddons; a++) {
            Addon *ad = g_addons[a];
            if (!ad->enabled || !ad->loaded || !ad->id || strcmp(ad->id, aid)) continue;
            FJob *j = calloc(1, sizeof(FJob));
            if (!j) break;
            j->f = f;
            j->gen = f->gen;
            j->ref = addonref_make(ad);
            j->type = xstrdup(type);
            j->id = xstrdup(cat);
            f->pending++;
            vn_screen_retain(&f->base);
            jobs_submit_urgent(fjob_work, fjob_done, j);   /* ahead of poster downloads */
            break;
        }
    }
}

/* type tabs, as in the Nuvio app: All, Movies, Series, then any other type in the folder */
#define MAX_FTYPES 8
static int folder_types(Folder *f, const char **out, int *counts) {
    static const char *const PREF[] = { "movie", "series" };
    int n = 0;
    for (int k = 0; k < 2; k++)
        for (int i = 0; i < f->n; i++)
            if (f->items[i].type && !strcmp(f->items[i].type, PREF[k])) { out[n++] = PREF[k]; break; }
    for (int i = 0; i < f->n && n < MAX_FTYPES; i++) {
        const char *t = f->items[i].type;
        if (!t || !*t) continue;
        int dup = 0;
        for (int k = 0; k < n; k++) if (!strcmp(out[k], t)) dup = 1;
        if (!dup) out[n++] = t;
    }
    counts[0] = f->n;
    for (int k = 0; k < n; k++) {
        counts[k + 1] = 0;
        for (int i = 0; i < f->n; i++) if (f->items[i].type && !strcmp(f->items[i].type, out[k])) counts[k + 1]++;
    }
    return n;
}

static void folder_set_type(Folder *f, const char *t) {
    if (!strcmp(f->type, t ? t : "")) return;
    snprintf(f->type, sizeof f->type, "%s", t ? t : "");
    memset(&f->grid, 0, sizeof f->grid);
}

static void folder_frame(VnScreen *s) {
    Folder *f = (Folder *)s;
    bool input = !vn_text_active();
    as_backdrop();
    vn_back_title(as_frame_top(), f->title, f->coll_title);
    AsRect body = as_frame_body();
    const int cols = 7;

    const char *types[MAX_FTYPES];
    int counts[MAX_FTYPES + 1];
    int nt = folder_types(f, types, counts);
    int cur = 0;
    for (int k = 0; k < nt; k++) if (!strcmp(types[k], f->type)) cur = k + 1;
    if (f->type[0] && !cur && !f->pending) f->type[0] = 0;   /* that type is gone */
    bool tabs = nt > 1;
    if (!tabs) f->zone = 1;

    if (input && tabs) {
        int nc = cur;
        if (as_pressed(AS_TRIANGLE)) nc = (cur + 1) % (nt + 1);
        if (f->zone == 0) {
            if (as_nav(AS_LEFT) && cur > 0) nc = cur - 1;
            if (as_nav(AS_RIGHT) && cur < nt) nc = cur + 1;
            if (as_nav(AS_DOWN) || as_pressed(AS_CONFIRM)) { f->zone = 1; as_input_consume(); }
            input = false;
        } else if (as_nav(AS_UP) && f->grid.index < cols) { f->zone = 0; input = false; }
        if (nc != cur) { folder_set_type(f, nc ? types[nc - 1] : ""); cur = nc; }
    }

    if (tabs) {
        AsRect row = as_cut_top(&body, AS_H_CHIP);
        as_cut_top(&body, AS_U(2));
        float x = row.x;
        for (int k = 0; k <= nt; k++) {
            char lab[48];
            snprintf(lab, sizeof lab, "%s  %d", k ? vn_type_label(types[k - 1]) : "All", counts[k]);
            float w = as_chip_w(lab);
            if (as_chip(as_idx(as_id("vn.folder.tab"), k), as_rect(x, row.y, w, AS_H_CHIP), lab, k == cur, f->zone == 0 && k == cur) == AS_G_TAP) {
                folder_set_type(f, k ? types[k - 1] : "");
                f->zone = 0;
                cur = k;
            }
            x += w + AS_U(1);
        }
        if (f->pending) as_spinner(as_right(row) - AS_U(2), as_cy(row), AS_U(2), TH->text3);
    }

    /* this tab's titles (shallow copies: the strings stay in f->items) */
    MetaPreview *view = f->items;
    int *map = NULL, nv = f->n;
    if (f->type[0] && f->n) {
        view = calloc((size_t)f->n, sizeof(MetaPreview));
        map = calloc((size_t)f->n, sizeof(int));
        nv = 0;
        for (int i = 0; view && map && i < f->n; i++)
            if (f->items[i].type && !strcmp(f->items[i].type, f->type)) { map[nv] = i; view[nv++] = f->items[i]; }
        if (!view || !map) { free(view); free(map); view = f->items; map = NULL; nv = f->n; }
    }
    if (!nv && f->zone == 1 && tabs) f->zone = 0;
    int lp = -1;
    int r = vn_poster_grid(as_id("vn.folder.grid"), body, view, nv, &f->grid, input && f->zone == 1, cols, &lp);
    if (r >= 0) r = map ? map[r] : r;
    if (lp >= 0) lp = map ? map[lp] : lp;
    if (view != f->items) free(view);
    free(map);
    if (r >= 0) { f->zone = 1; vn_push(scr_details_create(f->items[r].type, f->items[r].id, f->items[r].name, f->items[r].poster)); }
    if (lp >= 0) {
        MetaPreview *m = &f->items[lp];
        int on = vn_library_toggle_preview(m);
        account_changed();
        g_local_version++;
        if (on) vn_toast_ok("Saved to Library"); else vn_toast("Removed from Library");
    }
    if (!nv) {
        if (f->pending) as_spinner(as_cx(body), as_cy(body), AS_U(4), TH->text2);
        else if (f->n) as_empty(body, as_icon_folder, "Nothing of this type", "Pick another tab", AS_NO_BTN, NULL);
        else as_empty(body, as_icon_folder, "This folder is empty", "Add catalogs to it in Settings \xE2\x80\xBA Collections", AS_NO_BTN, NULL);
    }
    if (!vn_text_active() && as_pressed(AS_BACK)) vn_pop();
    AsHint h[5];
    int nh = 0;
    if (tabs && f->zone == 0) h[nh++] = (AsHint){ AS_LEFT, AS_RIGHT, "Type" };
    else if (nv) { h[nh++] = (AsHint){ AS_CONFIRM, 0, "Open" }; h[nh++] = (AsHint){ AS_SQUARE, 0, "Save" }; }
    if (tabs && f->zone != 0) h[nh++] = (AsHint){ AS_TRIANGLE, 0, "Type" };
    h[nh++] = (AsHint){ AS_BACK, 0, "Back" };
    as_hints(as_frame_hints(), h, nh);
}

static void folder_destroy(VnScreen *s) {
    Folder *f = (Folder *)s;
    MetaList l = { f->items, f->n };
    metalist_free(&l);
}

VnScreen *scr_folder_create(const char *coll_id, const char *folder_id) {
    Folder *f = calloc(1, sizeof(Folder));
    if (!f) return NULL;
    f->base.frame = folder_frame;
    f->base.destroy = folder_destroy;
    snprintf(f->coll_id, sizeof f->coll_id, "%s", coll_id ? coll_id : "");
    snprintf(f->folder_id, sizeof f->folder_id, "%s", folder_id ? folder_id : "");
    f->zone = 1;
    load(f);
    return &f->base;
}
