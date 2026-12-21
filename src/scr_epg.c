#include "vn.h"
#include "jobs.h"
#include "json.h"
#include "net.h"
#include "common.h"
#include "store.h"
#include "hls.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define SB_API "https://www.sportsbite.org"

static const char sb_agent[] =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/143.0.0.0 Safari/537.36";

enum { SB_MAX_SOURCES = 4 };

typedef struct {
    char *name, *detail;
    char *logo_url;
    char *sources[SB_MAX_SOURCES];
    int nsources, browser_only;
    uint64_t utc_kickoff_ms;
} ChannelEntry;

typedef struct {
    ChannelEntry *entries;
    int count, state;
} ChannelCatalog;

typedef struct {
    VnScreen *owner;
    ChannelCatalog catalog;
    int filter_category;
    char query[128];
    int layout;  /* 0=list, 1=grid, 2=compact */
} EpgScreen;

static const char *const categories[] = {
    "All", "News", "Sports", "Entertainment", "Movies", "Music", "Kids", "Documentary", "Religious"
};

static void catalog_clear(ChannelCatalog *catalog) {
    for (int i = 0; i < catalog->count; i++) {
        ChannelEntry *entry = &catalog->entries[i];
        free(entry->name);
        free(entry->detail);
        free(entry->logo_url);
        for (int j = 0; j < entry->nsources; j++) free(entry->sources[j]);
    }
    free(catalog->entries);
    memset(catalog, 0, sizeof *catalog);
}

void vn_epg_free(void *data) {
    if (!data) return;
    EpgScreen *epg = data;
    catalog_clear(&epg->catalog);
    free(epg);
}

static int secure_url(const char *url) {
    return url && !strncmp(url, "https://", 8) && url[8] && !strpbrk(url, " \t\r\n\"<>");
}

static int direct_url(const char *url) {
    if (!secure_url(url)) return 0;
    size_t n = strcspn(url, "?#");
    return n >= 5 && !strncmp(url + n - 5, ".m3u8", 5);
}

static void add_source(ChannelEntry *entry, const char *url) {
    if (!secure_url(url) || entry->nsources >= SB_MAX_SOURCES) return;
    for (int i = 0; i < entry->nsources; i++)
        if (!strcmp(entry->sources[i], url)) return;
    char *copy = xstrdup(url);
    if (copy) entry->sources[entry->nsources++] = copy;
}

static void catalog_work(void *data) {
    EpgScreen *epg = data;
    const HttpHeader headers[] = {
        { "User-Agent", sb_agent }, { "Accept", "application/json" }, { "Referer", "https://sportsbite.org/" },
    };
    char *body = NULL;
    size_t len = 0;
    int status = http_get(SB_API "/channels", headers, AS_LEN(headers), &body, &len, 1024 * 1024);
    JNode *root = status == 200 && body ? json_parse(body, len) : NULL;
    free(body);
    const JNode *items = json_arr(root, "channels");
    epg->catalog.state = -1;
    if (!items) { json_free(root); return; }
    int limit = items->len > 500 ? 500 : items->len;
    if (limit) epg->catalog.entries = calloc((size_t)limit, sizeof(ChannelEntry));
    if (limit && !epg->catalog.entries) { json_free(root); return; }
    epg->catalog.state = 2;
    for (const JNode *item = items->child; item && epg->catalog.count < limit; item = item->next) {
        const char *name = json_str(item, "name");
        if (!name || !*name) continue;
        ChannelEntry *entry = &epg->catalog.entries[epg->catalog.count];
        entry->name = xstrdup(name);
        entry->utc_kickoff_ms = 0;
        if (!entry->name) break;
        const char *category = json_str(item, "category");
        const char *logo = json_str(item, "logo_url");
        const char *url = json_str(item, "manifest_url");
        if (!url) url = json_str(item, "url");
        const char *embed = json_str(item, "embed_url");
        if (logo) entry->logo_url = xstrdup(logo);
        if (direct_url(url)) add_source(entry, url);
        if (sports_embed(embed)) add_source(entry, embed);
        entry->browser_only = !entry->nsources && secure_url(embed);
        entry->detail = str_printf("%s%s", category ? category : "TV",
                                   entry->browser_only ? " · Browser stream" : "");
        epg->catalog.count++;
    }
    json_free(root);
}

static int sports_embed(const char *url) {
    return url && (!strncmp(url, "https://sportsbite.org/selfhost/", 32) ||
                   !strncmp(url, "https://www.sportsbite.org/selfhost/", 36) ||
                   !strncmp(url, "https://embed.sportsbite.org/selfhost/", 38));
}

static void catalog_done(void *data) {
    EpgScreen *epg = data;
    if (vn_screen_release(epg->owner)) {
        if (epg->catalog.state == 2) {
            /* Catalog already populated in work thread */
        } else {
            epg->catalog.state = -1;
        }
    }
}

static void request_catalog(EpgScreen *epg) {
    if (epg->catalog.state == 1) return;
    epg->catalog.state = 1;
    vn_screen_retain(epg->owner);
    jobs_submit_urgent(catalog_work, catalog_done, epg);
}

static void play_live(const char *name, const char *url, const char *provider, const char *referer) {
    char *names[] = { "Referer", "User-Agent" };
    char *values[] = { (char *)referer, (char *)sb_agent };
    Stream stream = {
        .addon_name = (char *)provider, .name = (char *)name, .url = (char *)url,
        .compat = COMPAT_LIKELY, .hdr_names = names, .hdr_values = values, .nhdr = referer ? 2 : 0,
    };
    StreamList streams = { .items = &stream, .count = 1 };
    PlayCtx ctx = { .name = (char *)name, .direct_provider = 1 };
    vn_push(scr_player_create(&streams, 0, &ctx));
}

static void epg_search(const char *query, void *data) {
    EpgScreen *epg = data;
    if (!query) return;
    snprintf(epg->query, sizeof epg->query, "%s", query);
}

static void epg_layout_picker(EpgScreen *epg, bool input) {
    static const char *const labels[] = { "List", "Grid", "Compact" };
    int selected = as_seg(as_id("epg.layout"), labels, AS_LEN(labels), epg->layout);
    if (input && selected >= 0 && selected != epg->layout) {
        epg->layout = selected;
    }
}

void vn_epg_tab(void *slot, VnScreen *owner, bool input) {
    EpgScreen **p = slot;
    if (!*p) *p = calloc(1, sizeof **p);
    EpgScreen *epg = *p;
    if (!epg) return;

    AsRect area = as_frame_body();
    AsRect bar = as_cut_top(&area, AS_H_CHIP);

    /* Category filter tabs */
    int cat_selected = as_tabs(as_id("epg.category"), bar, categories, AS_LEN(categories), epg->filter_category);
    if (input && as_nav(AS_LEFT)) cat_selected = 0;
    if (input && as_nav(AS_RIGHT)) cat_selected = AS_LEN(categories) - 1;
    if (input && cat_selected >= 0 && cat_selected != epg->filter_category) {
        epg->filter_category = cat_selected;
    }

    AsRect toolbar = as_cut_top(&area, AS_H_CHIP);
    if (input && as_pressed(AS_TRIANGLE)) vn_text_open("Search Channels", epg->query, 0, epg_search, epg);
    if (input && as_pressed(AS_SQUARE)) { epg->query[0] = 0; request_catalog(epg); }

    /* Layout selector on the right */
    AsRect layout_area = { toolbar.x + toolbar.w - AS_U(18), toolbar.y, AS_U(18), toolbar.h };
    epg_layout_picker(epg, input);

    if (epg->catalog.state == 0 || (input && as_pressed(AS_SQUARE))) request_catalog(epg);

    AsRect info = as_cut_top(&area, AS_U(4));
    if (epg->catalog.state == 1) {
        as_txt_fit(AS_T_META, "Loading channels…", info.x, as_cy(info), info.w, TH->text2, AS_AL_LEFT);
    } else if (epg->catalog.state < 0) {
        as_txt_fit(AS_T_META, "Channels unavailable · Square to retry", info.x, as_cy(info), info.w, TH->text2, AS_AL_LEFT);
    } else if (epg->query[0]) {
        as_txt_fit(AS_T_META, epg->query, info.x, as_cy(info), info.w, TH->text2, AS_AL_LEFT);
    }

    int n = 0;
    ChannelEntry **filtered = malloc((size_t)epg->catalog.count * sizeof(ChannelEntry*));
    for (int i = 0; i < epg->catalog.count; i++) {
        ChannelEntry *e = &epg->catalog.entries[i];
        if (epg->filter_category > 0) {
            const char *cat = categories[epg->filter_category];
            if (!e->detail || !str_icontains(e->detail, cat)) continue;
        }
        if (epg->query[0] && !str_icontains(e->name, epg->query) && !str_icontains(e->detail, epg->query)) continue;
        filtered[n++] = e;
    }

    if (!n) {
        as_empty(area, as_icon_film, "No matching channels", NULL, AS_NO_BTN, NULL);
        free(filtered);
        return;
    }

    if (epg->layout == 1) {  /* Grid layout */
        int cols = 3;
        int tile_w = (area.w - AS_U(2) * (cols - 1)) / cols;
        int tile_h = AS_U(18);
        int row_idx = 0, col_idx = 0;
        int selected = -1;

        for (int i = 0; i < n; i++) {
            ChannelEntry *e = filtered[i];
            AsRect tile = {
                area.x + col_idx * (tile_w + AS_U(2)),
                area.y + row_idx * (tile_h + AS_U(2)),
                tile_w, tile_h
            };
            if (tile.y + tile_h > area.y + area.h) break;

            AsRect img_rect = { tile.x, tile.y, tile_w, tile_w };
            if (e->logo_url) {
                as_img(as_id_ptr(e), img_rect, e->logo_url, AS_IMG_COVER);
            } else {
                as_rect(img_rect, as_hexa(0x111111FF));
                as_txt_fit(AS_T_META, e->name, img_rect.x + AS_U(2), as_cy(img_rect), img_rect.w - AS_U(4), TH->text2, AS_AL_CENTER);
            }

            AsRect text_rect = { tile.x, tile.y + tile_w + AS_U(1), tile_w, tile_h - tile_w - AS_U(1) };
            as_txt_fit(AS_T_BODY, e->name, text_rect.x + AS_U(2), as_cy(text_rect), text_rect.w - AS_U(4), TH->text2, AS_AL_CENTER);
            if (e->detail) {
                AsRect det_rect = { tile.x, text_rect.y + text_rect.h - TH->text2 - AS_U(1), tile_w, TH->text2 };
                as_txt_fit(AS_T_META, e->detail, det_rect.x + AS_U(2), as_cy(det_rect), det_rect.w - AS_U(4), TH->text2, AS_AL_CENTER);
            }

            if (input && as_hover(tile) && as_pressed(AS_CROSS)) {
                selected = i;
            }

            col_idx++;
            if (col_idx >= cols) { col_idx = 0; row_idx++; }
        }

        if (selected >= 0 && !epg->catalog.state == 1) {
            ChannelEntry *e = filtered[selected];
            if (e->nsources) {
                play_live(e->name, e->sources[0], "SportsBite", "https://sportsbite.org/");
            } else if (e->browser_only) {
                vn_toast("This channel uses a browser player");
            } else {
                vn_toast("No live stream for this channel yet");
            }
        }
    } else if (epg->layout == 2) {  /* Compact layout */
        AsRowSpec *rows = calloc(n, sizeof *rows);
        int row = -1;
        for (int i = 0; i < n; i++) {
            ChannelEntry *e = filtered[i];
            rows[i] = (AsRowSpec){ as_icon_film, e->name, e->detail, "SportsBite", e->nsources ? AS_ACC_CHEVRON : AS_ACC_NONE };
        }
        row = vn_list(as_id("epg.channels.compact"), area, rows, n, NULL, input, NULL);
        if (row >= 0) {
            ChannelEntry *e = filtered[row];
            if (e->nsources) play_live(e->name, e->sources[0], "SportsBite", "https://sportsbite.org/");
            else if (e->browser_only) vn_toast("This channel uses a browser player");
            else vn_toast("No live stream for this channel yet");
        }
        free(rows);
    } else {  /* Default list layout */
        AsRowSpec *rows = calloc(n, sizeof *rows);
        int row = -1;
        for (int i = 0; i < n; i++) {
            ChannelEntry *e = filtered[i];
            rows[i] = (AsRowSpec){ as_icon_film, e->name, e->detail, "SportsBite", e->nsources ? AS_ACC_CHEVRON : AS_ACC_NONE };
        }
        row = vn_list(as_id("epg.channels.list"), area, rows, n, NULL, input, NULL);
        if (row >= 0) {
            ChannelEntry *e = filtered[row];
            if (e->nsources) play_live(e->name, e->sources[0], "SportsBite", "https://sportsbite.org/");
            else if (e->browser_only) vn_toast("This channel uses a browser player");
            else vn_toast("No live stream for this channel yet");
        }
        free(rows);
    }

    free(filtered);
}