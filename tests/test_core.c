/* Host-side tests for the portable core (JSON, add-on protocol, storage,
 * HTTP range reader). Networking is replaced by fixtures / an in-memory
 * "server" with fault injection. */
#include "../src/core/addon.h"
#include "../src/core/subs.h"
#include "../src/core/audio_boost.h"
#include "../src/core/common.h"
#include "../src/core/json.h"
#include "../src/core/net.h"
#include "../src/core/reader.h"
#include "../src/core/store.h"
#include "../src/core/sync.h"
#include "../src/core/aes128.h"
#include "../src/core/es.h"
#include "../src/core/fmp4.h"
#include "../src/core/dash.h"
#include "../src/core/hls.h"
#include "../src/core/ts.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) g_pass++; else { g_fail++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_STR(a, b) do { const char *a_ = (a), *b_ = (b); \
    if (a_ && b_ && strcmp(a_, b_) == 0) g_pass++; \
    else { g_fail++; printf("FAIL %s:%d: \"%s\" != \"%s\"\n", __FILE__, __LINE__, a_ ? a_ : "(null)", b_ ? b_ : "(null)"); } } while (0)

/* ------------------------------------------------------------------ */
/* stub network                                                       */

static const char *FIX = "tests/fixtures/";
static char g_last_url[1024];

int net_init(void) { return 0; }
void net_fini(void) {}
int net_is_connected(void) { return 1; }

int http_request_verified(const char *method, const char *url, const HttpHeader *hdrs, int nhdrs,
                          const char *body, size_t body_len, char **out, size_t *out_len, size_t max_len) {
    if (!strcmp(url, "https://example.net/.well-known/nuvio")) {
        const char *document = "{\"version\":1,\"service\":\"nuvio\",\"self_hosted\":true,"
                               "\"backend_url\":\"https://api.example.net/\","
                               "\"publishable_key\":\"public-test\",\"capabilities\":{\"email_password_auth\":true}}";
        *out = xstrdup(document);
        if (out_len) *out_len = strlen(document);
        return 200;
    }
    return http_request(method, url, hdrs, nhdrs, body, body_len, out, out_len, max_len);
}

int http_get(const char *url, const HttpHeader *hdrs, int nhdrs, char **out, size_t *out_len, size_t max_len) {
    (void)hdrs; (void)nhdrs; (void)max_len;
    snprintf(g_last_url, sizeof(g_last_url), "%s", url);
    struct { const char *url, *file; } map[] = {
        { "https://v3-cinemeta.strem.io/manifest.json", "manifest.json" },
        { "https://v3-cinemeta.strem.io/catalog/movie/top.json", "catalog_movie_top.json" },
        { "https://v3-cinemeta.strem.io/catalog/movie/top/search=batman.json", "search.json" },
        { "https://v3-cinemeta.strem.io/meta/series/tt0903747.json", "meta_series.json" },
        { "https://v3-cinemeta.strem.io/meta/movie/tt0111161.json", "meta_movie.json" },
        { "https://streams.example/stream/movie/tt0111161.json", "../streams_sample.json" },
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        if (strcmp(map[i].url, url) == 0) {
            char path[512];
            snprintf(path, sizeof(path), "%s%s", FIX, map[i].file);
            *out = file_read_all(path, out_len);
            return *out ? 200 : -1;
        }
    }
    *out = NULL;
    return 404;
}

/* fake Nuvio API */
static char g_last_body[8192];
static char g_last_auth[1024];
static int g_rpc_401_once = 0;
static int g_refresh_calls = 0;

int http_request(const char *method, const char *url, const HttpHeader *hdrs, int nhdrs,
                 const char *body, size_t body_len, char **out, size_t *out_len, size_t max_len) {
    if (!strcmp(method, "GET") && !strstr(url, "api.nuvio.tv")) return http_get(url, hdrs, nhdrs, out, out_len, max_len);
    snprintf(g_last_url, sizeof(g_last_url), "%s", url);
    snprintf(g_last_body, sizeof(g_last_body), "%.*s", (int)(body ? body_len : 0), body ? body : "");
    g_last_auth[0] = 0;
    int have_key = 0;
    for (int i = 0; i < nhdrs; i++) {
        if (!strcmp(hdrs[i].name, "Authorization")) snprintf(g_last_auth, sizeof(g_last_auth), "%s", hdrs[i].value);
        if (!strcmp(hdrs[i].name, "apikey") && !strcmp(hdrs[i].value, NUVIO_API_KEY)) have_key = 1;
    }
    const char *resp = "";
    int st = 404;
    if (!have_key) { st = 401; resp = "{\"message\":\"No API key\"}"; }
    else if (strstr(url, "/auth/v1/token?grant_type=password")) {
        if (strstr(body, "\"password\":\"right-pass\"")) {
            st = 200;
            resp = "{\"access_token\":\"AT1\",\"token_type\":\"bearer\",\"expires_in\":3600,"
                   "\"refresh_token\":\"RT1\",\"user\":{\"id\":\"u1\",\"email\":\"me@example.com\"}}";
        } else { st = 400; resp = "{\"error\":\"invalid_grant\",\"error_description\":\"Invalid login credentials\"}"; }
    } else if (strstr(url, "/auth/v1/token?grant_type=refresh_token")) {
        g_refresh_calls++;
        st = 200;
        resp = "{\"access_token\":\"AT2\",\"expires_in\":3600,\"refresh_token\":\"RT2\"}";
    } else if (strstr(url, "/rest/v1/")) {
        if (g_rpc_401_once) { g_rpc_401_once = 0; st = 401; resp = "{\"message\":\"JWT expired\"}"; }
        else if (strstr(url, "rpc/sync_get_watch_progress_delta_cursor")) {
            st = 200; resp = "41";
        } else if (strstr(url, "rpc/sync_pull_watch_progress_delta")) {
            st = 200;
            resp = "[{\"event_id\":42,\"operation\":\"delete\",\"content_id\":\"tt0903747\","
                   "\"content_type\":\"series\",\"season\":2,\"episode\":3}]";
        } else if (strstr(url, "rpc/sync_pull_watch_progress")) {
            st = 200;
            resp = "[{\"content_id\":\"tt0903747\",\"content_type\":\"series\",\"video_id\":\"tt0903747:2:3\","
                   "\"season\":2,\"episode\":3,\"position\":600000,\"duration\":2800000,\"last_watched\":1900000000000},"
                   "{\"content_id\":\"tt0111161\",\"content_type\":\"movie\",\"video_id\":\"tt0111161\",\"season\":null,"
                   "\"episode\":null,\"position\":5000,\"duration\":8000000,\"last_watched\":1000}]";
        } else if (strstr(url, "rest/v1/addons?")) {
            st = 200;
            resp = "[{\"url\":\"https://a.example/manifest.json\",\"name\":\"A\",\"enabled\":true,\"sort_order\":0},"
                   "{\"url\":\"https://b.example/manifest.json\",\"name\":\"B\",\"enabled\":false,\"sort_order\":1}]";
        } else if (strstr(url, "rpc/sync_pull_library_delta")) {
            st = 200;
            resp = "[{\"event_id\":482,\"operation\":\"upsert\",\"content_id\":\"tmdb:550\",\"content_type\":\"movie\",\"name\":\"Fight Club\","
                   "\"poster\":\"p550\",\"poster_shape\":\"POSTER\",\"background\":\"b550\",\"description\":\"An insomniac\",\"release_info\":\"1999\","
                   "\"imdb_rating\":8.8,\"genres\":[\"Drama\",\"Thriller\"],\"addon_base_url\":\"https://catalog.example.com\",\"added_at\":1711600000000},"
                   "{\"event_id\":483,\"operation\":\"delete\",\"content_id\":\"tt1\",\"content_type\":\"movie\",\"name\":\"One\",\"poster\":null,"
                   "\"genres\":[],\"added_at\":2}]";
        } else if (strstr(url, "rpc/sync_get_library_delta_cursor")) {
            st = 200;
            resp = "481";
        } else if (strstr(url, "rpc/sync_pull_library")) {
            st = 200;
            resp = "[{\"content_id\":\"tt1\",\"content_type\":\"movie\",\"name\":\"One\",\"poster\":\"p1\",\"added_at\":2,"
                   "\"background\":\"b1\",\"description\":\"First\",\"release_info\":\"2001\",\"imdb_rating\":7.5,"
                   "\"genres\":[\"Action\"],\"addon_base_url\":\"https://cat.example\",\"poster_shape\":\"POSTER\"}]";
        } else if (strstr(url, "rpc/sync_pull_watched_items_delta")) {
            st = 200;
            resp = "[{\"event_id\":51,\"operation\":\"delete\",\"content_id\":\"tt0903747\","
                   "\"content_type\":\"series\",\"season\":1,\"episode\":1}]";
        } else if (strstr(url, "rpc/sync_pull_home_catalog_settings")) {
            st = 200; resp = "[{\"settings_json\":{\"rows\":[\"test-catalog\"]}}]";
        } else if (strstr(url, "rpc/sync_pull_watched_items")) {
            st = 200;
            resp = "[{\"content_id\":\"tt0903747\",\"content_type\":\"series\",\"season\":1,\"episode\":1}]";
        } else if (strstr(url, "rpc/sync_pull_profiles")) {
            st = 200;
            resp = "[{\"profile_index\":1,\"name\":\"Main\",\"avatar_color_hex\":\"#1E88E5\"},{\"profile_index\":2,\"name\":\"Kids\"}]";
        } else if (strstr(url, "rpc/")) { st = 204; resp = ""; }
    }
    *out = xstrdup(resp);
    if (out_len) *out_len = strlen(resp);
    return st;
}

/* in-memory range server */
static uint8_t *g_blob;
static uint64_t g_blob_len;
static int g_honor_range = 1;
static int g_fault_every = 0;      /* fail a read every N reads (0 = never) */
static int g_read_counter = 0;
static int g_opens = 0;
static int g_slow_us = 0;
static pthread_mutex_t g_srv_mtx = PTHREAD_MUTEX_INITIALIZER;

struct HttpStream { uint64_t pos; int aborted; }; /* aborted accessed atomically */

HttpStream *hs_open(const char *url, const HttpHeader *hdrs, int nhdrs, uint64_t offset,
                    int *status_out, uint64_t *total_out, uint64_t *start_out) {
    (void)url; (void)hdrs; (void)nhdrs;
    pthread_mutex_lock(&g_srv_mtx);
    g_opens++;
    pthread_mutex_unlock(&g_srv_mtx);
    HttpStream *s = calloc(1, sizeof(*s));
    if (g_honor_range) { s->pos = offset; *status_out = 206; *start_out = offset; }
    else { s->pos = 0; *status_out = 200; *start_out = 0; }
    *total_out = g_blob_len;
    return s;
}

int hs_read(HttpStream *s, void *buf, size_t len) {
    if (__atomic_load_n(&s->aborted, __ATOMIC_ACQUIRE)) return -1;
    if (g_slow_us) usleep(g_slow_us);
    pthread_mutex_lock(&g_srv_mtx);
    int n = ++g_read_counter;
    pthread_mutex_unlock(&g_srv_mtx);
    if (g_fault_every && n % g_fault_every == 0) return -1;
    if (s->pos >= g_blob_len) return 0;
    size_t chunk = 7000 + (size_t)(n % 13) * 1000; /* uneven short reads */
    if (len > chunk) len = chunk;
    if (len > g_blob_len - s->pos) len = (size_t)(g_blob_len - s->pos);
    memcpy(buf, g_blob + s->pos, len);
    s->pos += len;
    return (int)len;
}

void hs_abort(HttpStream *s) { if (s) __atomic_store_n(&s->aborted, 1, __ATOMIC_RELEASE); }
void hs_close(HttpStream *s) { free(s); }

/* ------------------------------------------------------------------ */

static void test_json(void) {
    const char *t = "{\"a\":1.5,\"b\":\"x\\n\\u00e9\\ud83d\\ude00\\\"\",\"c\":[true,false,null,{}],\"d\":-2e3}";
    JNode *r = json_parse(t, strlen(t));
    CHECK(r != NULL);
    CHECK(json_num(r, "a", 0) == 1.5);
    CHECK_STR(json_str(r, "b"), "x\n\xc3\xa9\xf0\x9f\x98\x80\"");
    CHECK(json_arr(r, "c") && json_arr(r, "c")->len == 4);
    CHECK(json_num(r, "d", 0) == -2000);
    CHECK(json_str(r, "missing") == NULL);
    json_free(r);
    const char *bad[] = { "{", "{\"a\":}", "[1,2", "\"abc", "{\"a\" 1}", "tru", "[1,]x", "{\"a\":\"\\q\"}", "" };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        JNode *b = json_parse(bad[i], strlen(bad[i]));
        CHECK(b == NULL);
        json_free(b);
    }
    /* deep nesting must not overflow the stack */
    char deep[4001];
    memset(deep, '[', 2000);
    memset(deep + 2000, ']', 2000);
    deep[4000] = 0;
    JNode *d = json_parse(deep, 4000);
    CHECK(d == NULL);
    json_free(d);
    char *e = json_escape("a\"b\\c\n\x01");
    CHECK_STR(e, "\"a\\\"b\\\\c\\n\\u0001\"");
    free(e);
}

static void test_urls(void) {
    char *u;
    u = addon_normalize_url("  stremio://torrentio.strem.fun/manifest.json ");
    CHECK_STR(u, "https://torrentio.strem.fun/manifest.json"); free(u);
    u = addon_normalize_url("example.com/addon/");
    CHECK_STR(u, "https://example.com/addon/manifest.json"); free(u);
    u = addon_normalize_url("http://x.y/cfg=abc/manifest.json?key=1");
    CHECK_STR(u, "http://x.y/cfg=abc/manifest.json?key=1"); free(u);
    u = addon_normalize_url("https://x.y/a?k=1");
    CHECK_STR(u, "https://x.y/a/manifest.json?k=1"); free(u);
    u = addon_normalize_url("   ");
    CHECK(u == NULL);
    u = addon_base_from_manifest("https://x.y/cfg/manifest.json?key=1");
    CHECK_STR(u, "https://x.y/cfg"); free(u);
    u = url_encode_component("tt123:1:2 a/b", 1);
    CHECK_STR(u, "tt123:1:2%20a%2Fb"); free(u);
}

static Addon *load_cinemeta(void) {
    Addon *a = addon_new("https://v3-cinemeta.strem.io/manifest.json");
    CHECK(addon_fetch_manifest(a) == 0);
    return a;
}

static void test_manifest_catalog_meta(void) {
    Addon *a = load_cinemeta();
    CHECK(a->loaded);
    CHECK(a->enabled);
    CHECK_STR(a->name, "Cinemeta");
    CHECK_STR(a->base_url, "https://v3-cinemeta.strem.io");
    CHECK(a->nres > 0 && a->ncats > 0);
    CHECK(addon_supports(a, "meta", "series", "tt0903747"));
    a->enabled = 0;
    CHECK(!addon_supports(a, "meta", "series", "tt0903747"));
    a->enabled = 1;
    CHECK(addon_supports(a, "meta", "series", "tt0903747"));
    CHECK(addon_supports(a, "meta", "movie", "tt0111161"));
    CHECK(!addon_supports(a, "meta", "movie", "kitsu:1"));
    CHECK(!addon_supports(a, "stream", "movie", "tt0111161"));
    CHECK(!addon_supports(a, "meta", "channel", "tt1"));
    int home = 0, search = 0;
    for (int i = 0; i < a->ncats; i++) {
        AddonCatalog *c = &a->cats[i];
        if (!c->requires_other_extra && !c->search_required) home++;
        if (c->supports_search && !c->requires_other_extra) search++;
        if (!strcmp(c->id, "year")) CHECK(c->requires_other_extra);
        if (!strcmp(c->id, "year")) CHECK(c->genre_required && c->ngenres == (strcmp(c->type, "movie") ? 67 : 107) && !c->other_required);
        if (!strcmp(c->id, "top")) CHECK(c->supports_genre && !c->genre_required && c->supports_skip && c->ngenres > 10);
        if (!strcmp(c->id, "last-videos")) CHECK(c->other_required && !c->supports_genre);
        if (!strcmp(c->id, "top")) CHECK(c->supports_search && !c->search_required);
    }
    printf("  cinemeta: %d catalogs, %d on home, %d searchable\n", a->ncats, home, search);
    CHECK(home == 4);
    CHECK(search == 2);

    char *u = addon_resource_url(a, "stream", "series", "tt0903747:1:2", NULL);
    CHECK_STR(u, "https://v3-cinemeta.strem.io/stream/series/tt0903747:1:2.json"); free(u);

    AddonCatalog *top = NULL;
    for (int i = 0; i < a->ncats; i++)
        if (!strcmp(a->cats[i].id, "top") && !strcmp(a->cats[i].type, "movie")) top = &a->cats[i];
    CHECK(top != NULL);
    MetaList ml;
    CHECK(addon_fetch_catalog(a, top, NULL, &ml) == 0);
    CHECK(ml.count > 10);
    printf("  top movies: %d items, first \"%s\" poster=%s\n", ml.count, ml.items[0].name,
           ml.items[0].poster ? "yes" : "no");
    for (int i = 0; i < ml.count; i++) CHECK(ml.items[i].id && ml.items[i].name);
    metalist_free(&ml);
    CHECK(addon_fetch_catalog(a, top, "search=batman", &ml) == 0);
    CHECK(ml.count > 0);
    metalist_free(&ml);

    Meta *m = addon_fetch_meta(a, "series", "tt0903747");
    CHECK(m != NULL);
    if (m) {
        printf("  series: %s, %d videos, release=%s rating=%s\n", m->name, m->nvideos, m->release, m->rating);
        CHECK(m->nvideos > 50);
        int sorted = 1, specials_last = 1, seen_special = 0;
        for (int i = 1; i < m->nvideos; i++) {
            Video *p = &m->videos[i - 1], *c = &m->videos[i];
            if (p->season == 0) seen_special = 1;
            if (seen_special && c->season != 0) specials_last = 0;
            if (p->season != 0 && c->season != 0 &&
                (c->season < p->season || (c->season == p->season && c->episode < p->episode))) sorted = 0;
        }
        CHECK(sorted);
        CHECK(specials_last);
        CHECK(m->videos[0].id && strchr(m->videos[0].id, ':'));
        meta_free(m);
    }
    m = addon_fetch_meta(a, "movie", "tt0111161");
    CHECK(m && m->name && m->nvideos == 0 && m->description);
    CHECK(m && m->trailer_id && !strcmp(m->trailer_id, "PLl99DlL6b4"));
    CHECK(m && m->cast && strstr(m->cast, "Tim Robbins"));
    if (m) printf("  movie: %s (%s) genres=%s\n", m->name, m->release, m->genres);
    meta_free(m);
    CHECK(addon_fetch_meta(a, "movie", "tt0000000") == NULL);
    addon_free(a);

    CHECK(addon_parse_manifest(addon_new("x"), "{bad", 4) != 0); /* leak acceptable in test */
}

static void test_streams(void) {
    Addon a;
    memset(&a, 0, sizeof(a));
    a.base_url = "https://streams.example";
    a.name = "Sample";
    a.loaded = 1;
    StreamList l;
    CHECK(addon_fetch_streams(&a, "movie", "tt0111161", &l) == 0);
    CHECK(l.count == 4);
    CHECK(l.hidden_unsupported == 3);
    StreamList all;
    memset(&all, 0, sizeof(all));
    streams_append(&all, &l);
    streams_sort(&all);
    CHECK(all.count == 4);
    /* 720p x264 mp4 first, 480p mp4 second, unknown, then x265 mkv last */
    CHECK(all.items[0].compat == COMPAT_LIKELY && all.items[0].quality == 720);
    CHECK(all.items[1].compat == COMPAT_UNKNOWN && all.items[1].quality == 480);
    CHECK(all.items[2].compat == COMPAT_UNKNOWN);
    CHECK(all.items[3].compat == COMPAT_UNLIKELY);
    CHECK(all.items[0].nhdr == 2);
    CHECK_STR(all.items[0].hdr_names[0], "Referer");
    CHECK_STR(all.items[2].title, "Some stream");
    for (int i = 0; i < all.count; i++) printf("  stream[%d] compat=%d q=%d %s\n", i, all.items[i].compat,
                                               all.items[i].quality, all.items[i].url);
    streamlist_free(&all);
}

static void test_store(void) {
    char cmd[600];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", DATA_DIR);
    system(cmd);
    char **urls;
    int n = store_load_addon_urls(&urls);
    CHECK(n == 1 && strcmp(urls[0], DEFAULT_ADDON_URL) == 0);
    for (int i = 0; i < n; i++) free(urls[i]);
    free(urls);
    char *save[] = { "https://a/manifest.json", "!https://b/manifest.json" };
    CHECK(store_save_addon_urls(save, 2) == 0);
    n = store_load_addon_urls(&urls);
    CHECK(n == 2 && !strcmp(urls[1], "!https://b/manifest.json"));
    for (int i = 0; i < n; i++) free(urls[i]);
    free(urls);

    progress_load();
    progress_update("tt1", "tt1", "movie", "Movie \"One\"", "http://p/1.jpg", NULL, 120000, 6000000);
    progress_update("tt2:1:1", "tt2", "series", "Show", NULL, "S1E1", 5000000, 5100000);  /* finished */
    progress_update("tt2:1:2", "tt2", "series", "Show", NULL, "S1E2", 60000, 5100000);
    progress_update("tt3", "tt3", "movie", "Short", NULL, NULL, 1000, 6000000);          /* < 5s */
    progress_save();
    progress_free_all();
    progress_load();
    const Progress *p = progress_get("tt1");
    CHECK(p && p->position_ms == 120000 && !strcmp(p->name, "Movie \"One\""));
    const Progress *list[10];
    int c = progress_continue_list(list, 10);
    CHECK(c == 2);
    if (c == 2) {
        CHECK_STR(list[0]->video_id, "tt2:1:2"); /* newest first */
        CHECK_STR(list[1]->video_id, "tt1");
    }
    progress_update("short", "short", "movie", "In progress", NULL, NULL, 6000, 0);
    c = progress_continue_list(list, 10);
    CHECK(c == 3 && progress_is_resumable(progress_get("short")));
    progress_remove("short");
    CHECK(progress_latest_for_meta("tt2") && !strcmp(progress_latest_for_meta("tt2")->video_id, "tt2:1:2"));
    /* update existing with its own strings (aliasing) */
    p = progress_get("tt1");
    progress_update(p->video_id, p->meta_id, p->type, p->name, p->poster, p->episode_label, 130000, 6000000);
    CHECK(progress_get("tt1")->position_ms == 130000);
    for (int i = 0; i < 250; i++) {
        char id[32];
        snprintf(id, sizeof(id), "x%d", i);
        progress_update(id, id, "movie", "n", NULL, NULL, 40000, 100000);
    }
    CHECK(progress_get("x249") != NULL);
    CHECK(progress_get("tt1") == NULL); /* oldest evicted */
    progress_free_all();
}

/* ------------------------------------------------------------------ */

static int verify_reads(Reader *r, int iterations, unsigned seed) {
    uint8_t *buf = malloc(300000);
    int ok = 1;
    for (int i = 0; i < iterations && ok; i++) {
        seed = seed * 1103515245u + 12345u;
        uint64_t pos;
        uint32_t len;
        if (i % 4 == 0) { /* random jump */
            pos = ((uint64_t)seed * 7919u) % g_blob_len;
        } else {          /* mostly sequential like a demuxer */
            static uint64_t seq = 0;
            seq = (seq + 50000) % g_blob_len;
            pos = seq;
        }
        len = 1 + (seed >> 8) % 299999;
        int n = reader_read(r, buf, pos, len);
        uint32_t expect = (pos + len > g_blob_len) ? (uint32_t)(g_blob_len - pos) : len;
        if (n != (int)expect || memcmp(buf, g_blob + pos, expect) != 0) {
            printf("  mismatch at pos=%llu len=%u got=%d expect=%u\n", (unsigned long long)pos, len, n, expect);
            ok = 0;
        }
    }
    free(buf);
    return ok;
}

static void *quit_later(void *arg) {
    usleep(200000);
    reader_signal_quit((Reader *)arg);
    return NULL;
}

static void test_reader(void) {
    const char *path = DATA_DIR "/local-video-test.bin";
    const unsigned char local_data[] = { 0, 4, 6, 9, 10, 2 };
    char local_error[128];
    uint8_t local_result[8];
    CHECK(file_write_all(path, local_data, sizeof local_data) == 0);
    Reader *local = reader_open_file(path, local_error, sizeof local_error);
    CHECK(local && reader_size(local) == sizeof local_data);
    if (local) {
        CHECK(reader_read(local, local_result, 2, sizeof local_result) == 4);
        CHECK(!memcmp(local_result, local_data + 2, 4));
        CHECK(reader_read(local, local_result, sizeof local_data, 1) == 0);
        CHECK(reader_read(local, local_result, 1, 2) == 2 && local_result[0] == 4 && local_result[1] == 6);
        CHECK(reader_buffered_frac(local) == 1.0f);
        reader_release(local);
    }
    remove(path);

    g_blob_len = 20 * 1024 * 1024 + 12345;
    g_blob = malloc(g_blob_len);
    for (uint64_t i = 0; i < g_blob_len; i++) g_blob[i] = (uint8_t)((i * 2654435761u) >> 13);
    char err[256];

    g_honor_range = 1; g_fault_every = 0;
    Reader *r = reader_open("http://x/v.mp4", NULL, NULL, 0, err, sizeof(err));
    CHECK(r != NULL);
    CHECK(reader_size(r) == g_blob_len);
    CHECK(verify_reads(r, 400, 1));
    uint8_t b[16];
    CHECK(reader_read(r, b, g_blob_len, 16) == 0);         /* EOF */
    CHECK(reader_read(r, b, g_blob_len - 4, 16) == 4);     /* tail */
    reader_release(r);
    usleep(300000);
    printf("  range server: %d opens\n", g_opens);

    g_opens = 0;
    g_fault_every = 37; /* transient network errors -> retries */
    r = reader_open("http://x/v.mp4", NULL, NULL, 0, err, sizeof(err));
    CHECK(r != NULL);
    CHECK(verify_reads(r, 200, 7));
    reader_release(r);
    usleep(300000);
    printf("  faulty server: %d opens (reconnects)\n", g_opens);

    g_fault_every = 0;
    g_honor_range = 0; /* server ignores Range: reader must skip forward */
    r = reader_open("http://x/v.mp4", NULL, NULL, 0, err, sizeof(err));
    CHECK(r != NULL);
    CHECK(verify_reads(r, 40, 3));
    reader_release(r);
    usleep(300000);
    g_honor_range = 1;

    /* quit while a read is blocked on a slow network */
    g_slow_us = 20000;
    r = reader_open("http://x/v.mp4", NULL, NULL, 0, err, sizeof(err));
    pthread_t t;
    pthread_create(&t, NULL, quit_later, r);
    uint8_t *big = malloc(4 * 1024 * 1024);
    int n = reader_read(r, big, 15 * 1024 * 1024, 4 * 1024 * 1024);
    pthread_join(t, NULL);
    CHECK(n < 4 * 1024 * 1024); /* returned early instead of hanging */
    free(big);
    reader_release(r);
    g_slow_us = 0;
    usleep(300000); /* let detached fetchers exit before freeing the blob */
    free(g_blob);
}

static void test_sync(void) {
    char err[200] = "";
    Session s;
    memset(&s, 0, sizeof(s));
    CHECK(api_sign_in("me@example.com", "wrong", 0, &s, err, sizeof(err)) != 0);
    CHECK_STR(err, "Invalid login credentials");
    CHECK(api_sign_in("me@example.com", "right-pass", 0, &s, err, sizeof(err)) == 0);
    CHECK_STR(s.access_token, "AT1");
    CHECK_STR(s.refresh_token, "RT1");
    CHECK_STR(s.user_id, "u1");
    CHECK(s.profile == 1);
    CHECK(strstr(g_last_body, "\"email\":\"me@example.com\"") != NULL);

    ApiAddon *ad; int nad;
    CHECK(api_pull_addons(&s, &ad, &nad) == 0);
    CHECK(nad == 2 && !strcmp(ad[0].url, "https://a.example/manifest.json") && ad[1].enabled == 0);
    CHECK(strstr(g_last_url, "addons?select=*&profile_id=eq.1&order=sort_order") != NULL);
    CHECK_STR(g_last_auth, "Bearer AT1");
    CHECK(api_push_addons(&s, ad, nad) == 0);
    JNode *b = json_parse(g_last_body, strlen(g_last_body));
    CHECK(b && json_num(b, "p_profile_id", 0) == 1 && json_arr(b, "p_addons") && json_arr(b, "p_addons")->len == 2);
    json_free(b);
    api_addons_free(ad, nad);

    /* expired token -> transparent refresh + retry */
    g_rpc_401_once = 1;
    ApiProgress *pr; int np;
    CHECK(api_pull_progress(&s, &pr, &np) == 0);
    CHECK(g_refresh_calls == 1);
    CHECK_STR(s.access_token, "AT2");
    CHECK(s.refreshed);
    CHECK(np == 2 && pr[0].season == 2 && pr[0].episode == 3 && pr[1].season == -1);
    CHECK(api_push_progress(&s, pr, np) == 0);
    b = json_parse(g_last_body, strlen(g_last_body));
    JNode *ents = json_arr(b, "p_entries");
    CHECK(ents && ents->len == 2);
    if (ents) {
        CHECK(json_num(ents->child, "season", -1) == 2);
        CHECK(json_get(ents->child->next, "season") == NULL); /* movies omit season */
        CHECK(json_num(ents->child, "last_watched", 0) == 1900000000000.0);
    }
    json_free(b);
    CHECK(strstr(g_last_url, "rpc/sync_push_watch_progress") != NULL);

    ApiProgress remove = { .content_id = "tt0903747", .video_id = "tt0903747:2:3", .season = 2, .episode = 3, .removed = 1 };
    CHECK(api_push_progress(&s, &remove, 1) == 0);
    CHECK(strstr(g_last_url, "/sync_delete_watch_progress") && strstr(g_last_body, "tt0903747_s2e3"));
    uint64_t cursor = 0;
    CHECK(api_watch_cursor(&s, 0, &cursor) == 0 && cursor == 41);
    ApiProgress *delta = NULL;
    int changes = 0;
    CHECK(api_pull_progress_delta(&s, cursor, &delta, &changes) == 0 && changes == 1);
    CHECK(changes == 1 && delta[0].removed && delta[0].event_id == 42 && !strcmp(delta[0].video_id, "tt0903747:2:3"));
    api_progress_free(delta, changes);
    ApiWatched *history = NULL;
    CHECK(api_pull_watched_delta(&s, 50, &history, &changes) == 0 && changes == 1);
    CHECK(changes == 1 && history[0].removed && history[0].event_id == 51);
    api_watched_free(history, changes);
    char *tv_home = api_pull_tv_home(&s);
    CHECK(tv_home && strstr(tv_home, "test-catalog"));
    free(tv_home);
    Session custom = { 0 };
    CHECK(api_discover_server("example.net", &custom, err, sizeof err) == 0);
    CHECK_STR(custom.backend_url, "https://api.example.net");
    CHECK_STR(custom.publishable_key, "public-test");
    session_clear(&custom);
    CHECK(api_discover_server("http://example.net", &custom, err, sizeof err) < 0);

    ApiLibraryItem *li; int nl;
    CHECK(api_pull_library(&s, &li, &nl) == 0 && nl == 1 && !strcmp(li[0].name, "One"));
    CHECK(nl == 1 && li[0].meta.background && !strcmp(li[0].meta.background, "b1") && li[0].meta.imdb_rating == 7.5);
    CHECK(nl == 1 && li[0].meta.genres_json && !strcmp(li[0].meta.genres_json, "[\"Action\"]"));
    CHECK(nl == 1 && li[0].meta.addon_base_url && !strcmp(li[0].meta.addon_base_url, "https://cat.example"));
    api_set_client_id("vitanuvio-test1");
    CHECK(api_delete_library(&s, li, nl) == 0);
    b = json_parse(g_last_body, strlen(g_last_body));
    CHECK(b && json_arr(b, "p_keys") && !strcmp(json_str(b, "p_origin_client_id") ? json_str(b, "p_origin_client_id") : "", "vitanuvio-test1"));
    CHECK(b && json_arr(b, "p_keys") && !json_get(json_arr(b, "p_keys")->child, "name"));   /* keys only */
    json_free(b);
    /* upserts carry every field and only movies / series */
    ApiLibraryItem up[2];
    memset(up, 0, sizeof up);
    up[0] = li[0];
    up[1].content_id = "chan1"; up[1].content_type = "channel"; up[1].name = "A channel";
    libmeta_init(&up[1].meta);
    CHECK(api_upsert_library(&s, up, 2) == 0);
    b = json_parse(g_last_body, strlen(g_last_body));
    JNode *items = b ? json_arr(b, "p_items") : NULL;
    CHECK(items && items->len == 1);
    CHECK(items && json_str(items->child, "background") && !strcmp(json_str(items->child, "background"), "b1"));
    CHECK(items && json_arr(items->child, "genres") && json_num(items->child, "imdb_rating", 0) == 7.5);
    CHECK(items && json_str(items->child, "addon_base_url") && json_str(items->child, "release_info") && json_str(items->child, "description"));
    json_free(b);
    CHECK(strstr(g_last_url, "rpc/sync_push_library_items") != NULL);
    api_library_free(li, nl);
    long cur = 0;
    CHECK(api_library_cursor(&s, &cur) == 0 && cur == 481);
    ApiLibraryEvent *ev; int nev; long maxev = 0;
    CHECK(api_pull_library_delta(&s, 481, &ev, &nev, &maxev) == 0 && nev == 2 && maxev == 483);
    CHECK(nev == 2 && !ev[0].remove && ev[1].remove && !strcmp(ev[0].item.content_id, "tmdb:550"));
    CHECK(nev == 2 && ev[0].item.meta.genres_json && strstr(ev[0].item.meta.genres_json, "Thriller"));
    api_library_events_free(ev, nev);

    ApiWatched *w; int nw;
    CHECK(api_pull_watched(&s, &w, &nw) == 0 && nw == 1 && w[0].episode == 1);
    api_watched_free(w, nw);
    WatchedChange change = { "tt0903747", "series", "Breaking Bad", 1, 3, 1, 1700000000000ULL };
    CHECK(api_push_watched(&s, &change, 1, 1) == 0);
    CHECK(strstr(g_last_body, "\"p_items\":[") && strstr(g_last_body, "\"episode\":3") &&
          strstr(g_last_body, "\"watched_at\":1700000000000"));
    change.watched = 0;
    CHECK(api_push_watched(&s, &change, 1, 0) == 0);
    CHECK(strstr(g_last_body, "\"p_keys\":[") && strstr(g_last_body, "\"season\":1"));

    ApiProfile *pf; int npf;
    CHECK(api_pull_profiles(&s, &pf, &npf) == 0 && npf == 2 && !strcmp(pf[1].name, "Kids"));
    api_profiles_free(pf, npf);
    api_progress_free(pr, np);

    /* ownership moved out but count left behind must not crash (post-login crash) */
    api_profiles_free(NULL, 3);
    api_addons_free(NULL, 2);
    api_progress_free(NULL, 2);
    api_library_free(NULL, 2);
    api_watched_free(NULL, 2);
    g_pass++;

    char *m = api_error_message(NULL, -5);
    CHECK(m && strstr(m, "Wi-Fi"));
    free(m);
    session_clear(&s);
}

static void test_store_sync(void) {
    int se = 0, ep = 0;
    CHECK(video_id_episode("tt0903747:2:13", &se, &ep) && se == 2 && ep == 13);
    CHECK(!video_id_episode("tt0903747", &se, &ep));
    CHECK(!video_id_episode("kitsu:123", &se, &ep));
    CHECK(video_id_episode("kitsu:123:1:4", &se, &ep) && se == 1 && ep == 4);

    progress_free_all();
    progress_update("tt9:1:1", "tt9", "series", "Nine", NULL, "S1E1", 100000, 200000);
    const Progress *d[10];
    CHECK(progress_is_current_episode("tt9", "tt9:1:1"));
    CHECK(!progress_is_current_episode("tt9", "tt9:1:2"));
    CHECK(!progress_is_current_episode("tt10", "tt9:1:1"));
    CHECK(progress_dirty_list(d, 10) == 1);
    uint64_t lw = progress_get("tt9:1:1")->last_watched;
    progress_mark_clean("tt9:1:1", lw);
    CHECK(progress_dirty_list(d, 10) == 0);
    /* older remote entry must not overwrite newer local one */
    CHECK(progress_merge_remote("tt9:1:1", "tt9", "series", 1, 1, 5000, 200000, 1) == 0);
    CHECK(progress_get("tt9:1:1")->position_ms == 100000);
    progress_update("tt9:1:1", "tt9", "series", "Nine", NULL, "S1E1", 100000, 200000);
    lw = progress_get("tt9:1:1")->last_watched;
    CHECK(progress_merge_remote("tt9:1:1", "tt9", "series", 1, 1, 150000, 200000, lw + 1000) == 0);
    progress_mark_clean("tt9:1:1", lw);
    CHECK(progress_merge_remote("tt9:1:1", "tt9", "series", 1, 1, 150000, 200000, lw + 1000) == 1);
    CHECK(progress_get("tt9:1:1")->position_ms == 150000 && !progress_get("tt9:1:1")->dirty);
    CHECK(progress_merge_remote("tt8", "tt8", "movie", -1, -1, 60000, 900000, lw + 5000) == 1);
    CHECK(progress_get("tt8")->episode_label == NULL);
    progress_set_info("tt8", "Eight", "http://p/8.jpg");
    CHECK_STR(progress_get("tt8")->name, "Eight");
    progress_set_next_up("tt9:1:2", "tt9", "series", "Nine", NULL, "S1E2");
    CHECK(progress_get("tt9:1:2")->next_up && progress_dirty_list(d, 10) == 0);
    CHECK(!progress_is_current_episode("tt9", "tt9:1:2"));
    CHECK(progress_is_current_episode("tt9", "tt9:1:1"));
    CHECK(progress_reset("tt8"));
    progress_free_all();
    progress_load();
    const Progress *removed = progress_get("tt8");
    CHECK(removed && removed->removed && removed->dirty && !progress_is_resumable(removed));
    CHECK(progress_merge_remote("tt8", "tt8", "movie", -1, -1, 60000, 900000, lw + 10000) == 0);
    if (removed) progress_mark_clean("tt8", removed->last_watched);
    progress_remote_delete("tt8", "tt8", -1, -1);
    CHECK(!progress_get("tt8"));
    progress_free_all();

    library_load();
    library_toggle("tt100", "movie", "Hundred", NULL);
    library_toggle("tt101", "movie", "HundredOne", NULL);
    library_toggle("tt100", "movie", "Hundred", NULL); /* remove -> op collapses */
    const LibraryOp *ops;
    int n = library_pending(&ops);
    CHECK(n == 2);
    LibraryItem snap[2];
    memset(snap, 0, sizeof snap);
    snap[0].id = "srv1"; snap[0].type = "movie"; snap[0].name = "S";
    libmeta_init(&snap[0].meta);
    snap[0].meta.background = "bg1"; snap[0].meta.genres_json = "[\"Drama\"]"; snap[0].meta.imdb_rating = 6.5;
    snap[0].meta.addon_base_url = "https://cat.example"; snap[0].meta.added_at = 1700000000000ULL;
    snap[1].id = "tt100"; snap[1].type = "movie"; snap[1].name = "H";
    libmeta_init(&snap[1].meta);
    library_replace_items(snap, 2);
    CHECK(library_has("srv1") && library_has("tt101") && !library_has("tt100")); /* pending ops re-applied */
    /* a server event for an item with an unpushed local change is ignored */
    LibraryItem evi = { "tt101", "movie", "Changed", NULL, 0, { 0 } };
    libmeta_init(&evi.meta);
    library_apply(&evi, 1);
    CHECK(library_has("tt101"));
    library_pending_drop(n);
    CHECK(library_pending(&ops) == 0);
    library_apply(&evi, 1);
    CHECK(!library_has("tt101"));
    library_save();
    library_load();
    const LibraryItem *g1 = library_get("srv1");
    CHECK(g1 && g1->meta.background && !strcmp(g1->meta.background, "bg1") && g1->meta.imdb_rating == 6.5);
    CHECK(g1 && g1->meta.genres_json && !strcmp(g1->meta.genres_json, "[\"Drama\"]") && g1->meta.added_at == 1700000000000ULL);
    CHECK(g1 && g1->meta.addon_base_url && !strcmp(g1->meta.addon_base_url, "https://cat.example"));
    char *gj = genres_csv_to_json("Drama, Sci-Fi ,Thriller");
    CHECK(gj && !strcmp(gj, "[\"Drama\",\"Sci-Fi\",\"Thriller\"]"));
    free(gj);
    library_free_all();

    watched_load();
    watched_add("tt5", 1, 2);
    CHECK(watched_has("tt5", 1, 2) && !watched_has("tt5", 1, 3));
    char *keys[] = { "tt6" };
    watched_replace(keys, 1);
    CHECK(watched_has("tt6", -1, -1) && watched_has("tt5", 1, 2));
    WatchedItem items[] = { { 1, 2 }, { 1, 3 } };
    watched_set_many("tt5", items, 2, 1);
    CHECK(watched_has("tt5", 1, 2) && watched_has("tt5", 1, 3));
    watched_set_many("tt5", items, 1, 0);
    CHECK(!watched_has("tt5", 1, 2) && watched_has("tt5", 1, 3));
    watched_load();
    CHECK(!watched_has("tt5", 1, 2) && watched_has("tt5", 1, 3));
    WatchedItem previous;
    CHECK(watched_recent_episode("tt5", &previous) && previous.season == 1 && previous.episode == 3);
    CHECK(!watched_recent_episode("tt6", &previous));
    CHECK(!watched_recent_episode("tt", &previous));
    WatchedItem remote_episode = { 1, 3 };
    watched_queue("tt5", "series", "Show", &remote_episode, 1, 1);
    watched_load();
    WatchedChange pending[2];
    CHECK(watched_pending(pending, 2) == 1);
    CHECK(pending[0].watched && pending[0].season == 1 && pending[0].episode == 3);
    watched_set_many("tt5", &remote_episode, 1, 0);
    watched_queue("tt5", "series", "Show", &remote_episode, 1, 0);
    watched_ack(pending, 1);
    free(pending[0].meta_id); free(pending[0].type); free(pending[0].title);
    char *stale_remote[] = { "tt5_s1e3" };
    watched_replace(stale_remote, 1);
    CHECK(!watched_has("tt5", 1, 3));
    CHECK(watched_pending(pending, 2) == 1 && !pending[0].watched);
    const WatchedChange *queued = watched_pending_at(0);
    CHECK(queued && !queued->watched && queued->episode == 3);
    CHECK(watched_pending_at(-1) == NULL && watched_pending_at(1) == NULL);
    CHECK(!watched_recent_episode("tt5", &previous));
    watched_ack(pending, 1);
    CHECK(watched_pending_at(0) == NULL);
    free(pending[0].meta_id); free(pending[0].type); free(pending[0].title);


    settings_load();
    settings_set("a", "1");
    settings_set("b", "two \"quoted\"");
    settings_set("a", "3");
    settings_free_all();
    settings_load();
    CHECK_STR(settings_get("a"), "3");
    CHECK_STR(settings_get("b"), "two \"quoted\"");
    settings_free_all();
}

static void test_audio_boost(void) {
    int16_t in[] = { 0, 1000, -1000, 12000, -12000, 20000, -20000, 32767, -32768 };
    int16_t out[9];
    audio_boost_apply(in, out, 9, 100);
    CHECK(memcmp(in, out, sizeof(in)) == 0);           /* 100% is untouched */
    audio_boost_apply(in, out, 9, 200);
    CHECK(out[1] == 2000 && out[2] == -2000);           /* linear below the knee */
    CHECK(out[3] == 24000 && out[4] == -24000);
    CHECK(out[5] == 24000 + (40000 - 24000) / 4);       /* compressed above the knee */
    CHECK(out[7] <= 32767 && out[8] >= -32768);
    int mono = 1;
    for (int i = 1; i < 9; i++) /* larger input never gives smaller output magnitude */
        if (in[i] > 0 && in[i - 1] >= 0 && in[i] > in[i - 1] && out[i] < out[i - 1]) mono = 0;
    CHECK(mono);
    audio_boost_apply(in, out, 9, 300);
    for (int i = 0; i < 9; i++) CHECK(out[i] >= -32767 && out[i] <= 32767);
}


static void test_iso8601(void) {
    CHECK(iso8601_to_epoch("1970-01-01T00:00:00Z") == 0);
    CHECK(iso8601_to_epoch("2026-12-05T21:40:00Z") == 1796506800ULL);
    CHECK(iso8601_to_epoch("2026-12-05T23:40:00+02:00") == 1796506800ULL);
    CHECK(iso8601_to_epoch("2026-12-05T21:40:00.123456+00:00") == 1796506800ULL);
    CHECK(iso8601_to_epoch("nonsense") == 0);
}

static void test_subs(void) {
    const char *list = "{\"subtitles\":[{\"id\":\"1\",\"url\":\"https://s.example/1.srt\",\"lang\":\"eng\"},"
                       "{\"id\":\"2\",\"url\":\"ftp://bad\",\"lang\":\"spa\"},{\"id\":\"3\",\"url\":\"https://s.example/3.vtt\"}]}";
    SubTrack *t = NULL;
    int n = subs_parse_list(list, strlen(list), "OpenSubtitles", &t, 0);
    CHECK(n == 2);
    CHECK(n == 2 && !strcmp(t[0].lang, "eng") && !strcmp(t[1].lang, "und") && !strcmp(t[0].addon, "OpenSubtitles"));
    subs_free_list(t, n);
    CHECK(!strcmp(subs_lang_name("eng"), "English") && subs_lang_name("xx") == NULL);

    const char *srt = "\xEF\xBB\xBF" "1\r\n00:00:01,500 --> 00:00:03,000\r\n<i>Hello</i> there\r\n  second line \r\n\r\n"
                      "2\r\n00:00:05,000 --> 00:00:06,250\r\n{\\an8}Top\r\n\r\n";
    SubCue *c = NULL;
    n = subs_parse_cues(srt, strlen(srt), &c);
    CHECK(n == 2);
    CHECK(n == 2 && c[0].start_ms == 1500 && c[0].end_ms == 3000 && !strcmp(c[0].text, "Hello there\nsecond line"));
    CHECK(n == 2 && !strcmp(c[1].text, "Top") && c[1].end_ms == 6250);
    CHECK(subs_at(c, n, 2000) == &c[0] && subs_at(c, n, 4000) == NULL && subs_at(c, n, 5000) == &c[1] && subs_at(c, n, 0) == NULL);
    subs_free_cues(c, n);

    const char *vtt = "WEBVTT\n\nNOTE comment\n\n00:01.000 --> 00:02.500 align:start\nShort form\n\n01:00:00.000 --> 01:00:01.000\nLong\n";
    n = subs_parse_cues(vtt, strlen(vtt), &c);
    CHECK(n == 2 && c[0].start_ms == 1000 && c[0].end_ms == 2500 && c[1].start_ms == 3600000);
    subs_free_cues(c, n);

    const char latin[] = "1\n00:00:01,000 --> 00:00:02,000\nCaf\xE9 \x93ok\x94\n";
    n = subs_parse_cues(latin, strlen(latin), &c);
    CHECK(n == 1 && !strcmp(c[0].text, "Caf\xC3\xA9 \xE2\x80\x9Cok\xE2\x80\x9D"));
    subs_free_cues(c, n);
    CHECK(subs_parse_cues("garbage", 7, &c) == 0);
}

/* ------------------------------------------------------------------ */
/* HLS / TS / elementary streams                                      */

static void test_hls(void) {
    char *u = hls_resolve("https://a.com/x/y/master.m3u8?t=1", "v/1.m3u8");
    CHECK_STR(u, "https://a.com/x/y/v/1.m3u8"); free(u);
    u = hls_resolve("https://a.com/x/y/master.m3u8", "/abs.m3u8");
    CHECK_STR(u, "https://a.com/abs.m3u8"); free(u);
    u = hls_resolve("https://a.com/x/y/master.m3u8", "https://b.com/z.ts");
    CHECK_STR(u, "https://b.com/z.ts"); free(u);

    const char *master =
        "#EXTM3U\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=6000000,RESOLUTION=1920x1080,CODECS=\"avc1.640028,mp4a.40.2\"\n1080.m3u8\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=3000000,RESOLUTION=1280x720,CODECS=\"avc1.4d401f,mp4a.40.2\"\n720.m3u8\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=1500000,RESOLUTION=854x480,CODECS=\"hvc1.1.6.L93,mp4a.40.2\"\n480h.m3u8\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=800000,RESOLUTION=640x360,CODECS=\"avc1.42c01e,mp4a.40.2\"\n360.m3u8\n";
    CHECK(hls_is_playlist(master) && hls_is_master(master));
    HlsVariant *v = NULL;
    int n = hls_parse_master(master, "https://cdn.example/show/master.m3u8", &v);
    CHECK(n == 4);
    if (n == 4) {
        CHECK_STR(v[1].url, "https://cdn.example/show/720.m3u8");
        CHECK(v[1].width == 1280 && v[1].height == 720 && v[1].bandwidth == 3000000);
        CHECK(hls_pick_variant(v, n, 576) == 3);    /* 720p too tall, 480p is HEVC */
        CHECK(hls_pick_variant(v, n, 720) == 1);
        CHECK(hls_pick_variant(v, n, 240) == 3);    /* nothing that small: the smallest H.264 */
    }
    hls_variants_free(v, n);

    const char *media =
        "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:6\n#EXT-X-MEDIA-SEQUENCE:10\n"
        "#EXT-X-KEY:METHOD=AES-128,URI=\"key.bin\",IV=0x000102030405060708090a0b0c0d0e0f\n"
        "#EXTINF:6.0,\nseg10.ts\n#EXTINF:6.0,\nseg11.ts\n"
        "#EXT-X-KEY:METHOD=AES-128,URI=\"https://keys.example/k2\"\n"
        "#EXT-X-DISCONTINUITY\n#EXTINF:4.5,\nseg12.ts\n#EXT-X-ENDLIST\n";
    CHECK(hls_is_playlist(media) && !hls_is_master(media));
    HlsMedia m;
    CHECK(hls_parse_media(media, "https://cdn.example/show/720.m3u8", &m) == 0);
    CHECK(m.nseg == 3 && m.endlist && !m.fmp4 && m.media_seq == 10);
    if (m.nseg == 3) {
        CHECK(m.total > 16.49 && m.total < 16.51);
        CHECK(m.seg[1].start > 5.99 && m.seg[1].start < 6.01);
        CHECK_STR(m.seg[0].url, "https://cdn.example/show/seg10.ts");
        CHECK(m.seg[0].key_method == HLS_KEY_AES128);
        CHECK_STR(m.seg[0].key_url, "https://cdn.example/show/key.bin");
        CHECK(m.seg[0].iv[1] == 1 && m.seg[0].iv[15] == 15);
        CHECK_STR(m.seg[2].key_url, "https://keys.example/k2");
        CHECK(m.seg[2].seq == 12 && m.seg[2].iv[15] == 12 && m.seg[2].iv[0] == 0);   /* IV = sequence number */
        CHECK(m.seg[2].discontinuity && !m.seg[1].discontinuity);
        CHECK(hls_segment_at(&m, 0) == 0 && hls_segment_at(&m, 7.0) == 1 && hls_segment_at(&m, 15.0) == 2);
    }
    hls_media_free(&m);
    CHECK(!hls_is_playlist("<html>"));
}

static void test_aes(void) {
    /* FIPS-197 appendix C.1 */
    uint8_t key[16], pt[16], ct[16], out[16];
    static const uint8_t want[16] = { 0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30, 0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a };
    for (int i = 0; i < 16; i++) { key[i] = (uint8_t)i; pt[i] = (uint8_t)(i * 0x11); }
    uint8_t iv[16] = { 0 };
    Aes128Cbc c;
    aes128_cbc_init(&c, key, iv);
    aes128_encrypt_block(c.rk, pt, ct);
    CHECK(memcmp(ct, want, 16) == 0);
    /* CBC with a zero IV over one block is plain AES: decrypting gives the plaintext back */
    memcpy(out, ct, 16);
    aes128_cbc_decrypt(&c, out, 16);
    CHECK(memcmp(out, pt, 16) == 0);
    /* two blocks, decrypted in two calls: the IV chains across calls */
    uint8_t iv2[16], buf[32], plain[32];
    for (int i = 0; i < 16; i++) iv2[i] = (uint8_t)(0xA0 + i);
    for (int i = 0; i < 32; i++) plain[i] = (uint8_t)(i * 7 + 3);
    uint8_t x[16];
    for (int i = 0; i < 16; i++) x[i] = plain[i] ^ iv2[i];
    aes128_encrypt_block(c.rk, x, buf);
    for (int i = 0; i < 16; i++) x[i] = plain[16 + i] ^ buf[i];
    aes128_encrypt_block(c.rk, x, buf + 16);
    aes128_cbc_init(&c, key, iv2);
    aes128_cbc_decrypt(&c, buf, 16);
    aes128_cbc_decrypt(&c, buf + 16, 16);
    CHECK(memcmp(buf, plain, 32) == 0);
}

/* tiny MPEG-TS writer for the demuxer test */
static size_t ts_pkt(uint8_t *o, int pid, int pusi, int cc, const uint8_t *pl, size_t n) {
    o[0] = 0x47; o[1] = (uint8_t)((pusi ? 0x40 : 0) | (pid >> 8)); o[2] = (uint8_t)pid;
    size_t off = 4;
    if (n < 184) {
        o[3] = (uint8_t)(0x30 | (cc & 15));
        size_t af = 183 - n;
        o[4] = (uint8_t)af;
        if (af) { o[5] = 0; memset(o + 6, 0xFF, af - 1); }
        off = 5 + af;
    } else {
        o[3] = (uint8_t)(0x10 | (cc & 15));
        n = 184;
    }
    memcpy(o + off, pl, n);
    return 188;
}

static void put_pts(uint8_t *b, int64_t pts) {
    b[0] = (uint8_t)(0x21 | ((pts >> 29) & 0x0E)); b[1] = (uint8_t)(pts >> 22);
    b[2] = (uint8_t)(((pts >> 14) & 0xFE) | 1); b[3] = (uint8_t)(pts >> 7); b[4] = (uint8_t)(((pts << 1) & 0xFE) | 1);
}

static struct { int nv, na, track; int64_t vpts[4], apts[4]; size_t vlen[4], alen[4]; uint8_t v0; } g_ts;

static void ts_cb(void *ud, int is_video, int track, int64_t pts, int64_t dts, const uint8_t *data, size_t len) {
    (void)ud; (void)dts;
    if (is_video && g_ts.nv < 4) { if (!g_ts.nv) g_ts.v0 = data[4]; g_ts.vpts[g_ts.nv] = pts; g_ts.vlen[g_ts.nv++] = len; }
    if (!is_video && g_ts.na < 4) { g_ts.track = track; g_ts.apts[g_ts.na] = pts; g_ts.alen[g_ts.na++] = len; }
}

static void test_ts(void) {
    uint8_t ts[188 * 8], pl[184];
    size_t n = 0;
    /* PAT: program 1 -> PMT on PID 0x1000 */
    static const uint8_t pat[] = { 0, 0x00, 0xB0, 13, 0, 1, 0xC1, 0, 0, 0, 1, 0xF0, 0x00, 0, 0, 0, 0 };
    n += ts_pkt(ts + n, 0, 1, 0, pat, sizeof pat);
    /* PMT: H.264 on 0x100, AAC on 0x101 (English) */
    static const uint8_t pmt[] = { 0, 0x02, 0xB0, 29, 0, 1, 0xC1, 0, 0, 0xE1, 0x00, 0xF0, 0,
                                   0x1B, 0xE1, 0x00, 0xF0, 0,
                                   0x0F, 0xE1, 0x01, 0xF0, 6, 0x0A, 4, 'e', 'n', 'g', 0,
                                   0, 0, 0, 0 };
    n += ts_pkt(ts + n, 0x1000, 1, 0, pmt, sizeof pmt);
    /* video PES (unbounded) split over two packets, PTS 90000 */
    memset(pl, 0xAB, sizeof pl);
    static const uint8_t vh[] = { 0, 0, 1, 0xE0, 0, 0, 0x80, 0x80, 5 };
    memcpy(pl, vh, sizeof vh);
    put_pts(pl + 9, 90000);
    pl[14] = 0; pl[15] = 0; pl[16] = 0; pl[17] = 1; pl[18] = 0x09;   /* access unit delimiter */
    n += ts_pkt(ts + n, 0x100, 1, 0, pl, 184);
    memset(pl, 0xCD, sizeof pl);
    n += ts_pkt(ts + n, 0x100, 0, 1, pl, 100);
    /* audio PES with a known length: 7-byte ADTS-ish payload, PTS 93000 */
    uint8_t ap[21] = { 0, 0, 1, 0xC0, 0, 15, 0x80, 0x80, 5 };
    put_pts(ap + 9, 93000);
    memset(ap + 14, 0x5A, 7);
    n += ts_pkt(ts + n, 0x101, 1, 0, ap, sizeof ap);
    /* second video PES ends the first; PTS near the 33-bit wrap */
    memset(pl, 0xEE, sizeof pl);
    memcpy(pl, vh, sizeof vh);
    put_pts(pl + 9, (1LL << 33) - 1000);
    n += ts_pkt(ts + n, 0x100, 1, 2, pl, 60);

    CHECK(ts_probe(ts, n));
    CHECK(!ts_probe((const uint8_t *)"#EXTM3U\n#EXTINF:1,\nhello.ts\n", 27));

    memset(&g_ts, 0, sizeof g_ts);
    TsDemux d;
    ts_init(&d, ts_cb, NULL);
    for (size_t i = 0; i < n; i += 7) ts_feed(&d, ts + i, n - i < 7 ? n - i : 7);   /* odd chunk sizes */
    ts_flush(&d);
    CHECK(d.have_pmt && d.video.kind == TS_ES_H264 && d.naudio == 1 && d.audio[0].kind == TS_ES_AAC);
    CHECK(!strcmp(d.audio[0].lang, "eng"));
    CHECK(g_ts.nv == 2 && g_ts.na == 1);
    CHECK(g_ts.vpts[0] == 90000 && g_ts.vlen[0] == 184 - 14 + 100 && g_ts.v0 == 0x09);
    CHECK(g_ts.vpts[1] == (1LL << 33) - 1000 && g_ts.vlen[1] == 60 - 14);
    CHECK(g_ts.apts[0] == 93000 && g_ts.alen[0] == 7 && g_ts.track == 0);
    ts_free(&d);

    /* A continuity gap must discard the unfinished PES even when the next packet starts a PES. */
    memset(&g_ts, 0, sizeof g_ts);
    ts_init(&d, ts_cb, NULL);
    n = 0;
    n += ts_pkt(ts + n, 0, 1, 0, pat, sizeof pat);
    n += ts_pkt(ts + n, 0x1000, 1, 0, pmt, sizeof pmt);
    const uint8_t markers[] = { 0xA1, 0xB2, 0xC3 };
    const int counters[] = { 0, 2, 3 };
    for (int i = 0; i < 3; i++) {
        memset(pl, 0xFF, sizeof pl);
        memcpy(pl, vh, sizeof vh);
        put_pts(pl + 9, (int64_t)i * 90000);
        pl[14] = 0; pl[15] = 0; pl[16] = 1; pl[17] = 0x65; pl[18] = markers[i];
        n += ts_pkt(ts + n, 0x100, 1, counters[i], pl, 19);
    }
    ts_feed(&d, ts, n);
    CHECK(g_ts.nv == 1 && g_ts.v0 == 0xB2);
    ts_free(&d);

    CHECK(ts_diff(1000, (1LL << 33) - 1000) == 2000);    /* across the wrap */
    CHECK(ts_diff(5000, 2000) == 3000 && ts_diff(2000, 5000) == -3000);
}

/* bit writer for building an SPS */
typedef struct { uint8_t b[64]; int bit; } BitW;
static void bw_u(BitW *w, unsigned v, int k) { while (k--) { if ((v >> k) & 1) w->b[w->bit >> 3] |= (uint8_t)(0x80 >> (w->bit & 7)); w->bit++; } }
static void bw_ue(BitW *w, unsigned v) { unsigned x = v + 1; int len = 0; while ((x >> len) > 1) len++; bw_u(w, 0, len); bw_u(w, x, len + 1); }

static size_t make_sps(uint8_t *out, int profile, unsigned wmb, unsigned hmu, unsigned crop_bottom) {
    BitW w; memset(&w, 0, sizeof w);
    bw_u(&w, 0x67, 8); bw_u(&w, (unsigned)profile, 8); bw_u(&w, 0, 8); bw_u(&w, 31, 8);
    bw_ue(&w, 0);                                   /* sps id */
    if (profile == 100) { bw_ue(&w, 1); bw_ue(&w, 0); bw_ue(&w, 0); bw_u(&w, 0, 1); bw_u(&w, 0, 1); }
    bw_ue(&w, 0);                                   /* log2_max_frame_num - 4 */
    bw_ue(&w, 2);                                   /* poc type 2 */
    bw_ue(&w, 3);                                   /* ref frames */
    bw_u(&w, 0, 1);
    bw_ue(&w, wmb - 1); bw_ue(&w, hmu - 1);
    bw_u(&w, 1, 1); bw_u(&w, 1, 1);                 /* frame_mbs_only, direct_8x8 */
    if (crop_bottom) { bw_u(&w, 1, 1); bw_ue(&w, 0); bw_ue(&w, 0); bw_ue(&w, 0); bw_ue(&w, crop_bottom); }
    else bw_u(&w, 0, 1);
    bw_u(&w, 0, 1); bw_u(&w, 1, 1);                 /* no VUI, stop bit */
    size_t n = (size_t)(w.bit + 7) / 8;
    out[0] = 0; out[1] = 0; out[2] = 0; out[3] = 1;
    memcpy(out + 4, w.b, n);
    return n + 4;
}

static void test_es(void) {
    uint8_t buf[80];
    H264Sps s;
    size_t n = make_sps(buf, 66, 80, 45, 0);
    CHECK(h264_find_sps(buf, n, &s) == 0);
    CHECK(s.width == 1280 && s.height == 720 && s.profile == 66 && s.ref_frames == 3 && s.bit_depth == 8);
    n = make_sps(buf, 100, 120, 68, 4);                 /* 1920x1088 cropped by 8 lines */
    CHECK(h264_find_sps(buf, n, &s) == 0);
    CHECK(s.width == 1920 && s.height == 1080 && s.coded_h == 1088 && s.profile == 100 && s.chroma == 1);
    uint8_t idr[] = { 0, 0, 0, 1, 0x09, 0xF0, 0, 0, 1, 0x65, 0x88, 0x84 };
    uint8_t non[] = { 0, 0, 0, 1, 0x09, 0xF0, 0, 0, 1, 0x41, 0x9A, 0x02 };
    CHECK(h264_has_idr(idr, sizeof idr) && !h264_has_idr(non, sizeof non));
    CHECK(h264_find_sps(non, sizeof non, &s) < 0);

    static const uint8_t adts[] = { 0xFF, 0xF1, 0x50, 0x80, 0x0C, 0x9F, 0xFC };
    AdtsHeader a;
    CHECK(adts_parse(adts, sizeof adts, &a) == 0);
    CHECK(a.object_type == 2 && a.sample_rate == 44100 && a.channels == 2 && a.frame_len == 100 && a.header_len == 7);
    CHECK(adts_parse((const uint8_t *)"ID3\x03\x00\x00\x00", 7, &a) < 0);

    static const uint8_t mp3[] = { 0xFF, 0xFB, 0x90, 0x64 };
    MpaHeader m;
    CHECK(mpa_parse(mp3, sizeof mp3, &m) == 0);
    CHECK(m.version == 1 && m.bitrate == 128000 && m.sample_rate == 44100 && m.channels == 2 && m.frame_len == 417 && m.samples == 1152);
}

static void test_hls_compat(void) {
    int q = -1;
    CHECK(stream_compat("1080p https://x.example/master.m3u8", 0, &q) == COMPAT_LIKELY && q == 0);
    CHECK(stream_compat("HEVC https://x.example/master.m3u8", 0, &q) == COMPAT_UNLIKELY);
    CHECK(stream_compat("720p https://x.example/live/ch1.ts", 0, &q) == COMPAT_LIKELY);
    CHECK(stream_compat("Movie 1080p x265 https://x.example/a.mkv", 0, &q) == COMPAT_UNLIKELY);
    CHECK(stream_compat("Movie 720p https://x.example/a.mp4", 0, &q) == COMPAT_UNKNOWN);
    CHECK(stream_compat("Movie 720p H.264 https://x.example/a.mp4", 0, &q) == COMPAT_LIKELY);
}

static void test_download_hints(void) {
    const char *json = "{\"streams\":["
        "{\"url\":\"https://x.example/allowed.mp4\",\"behaviorHints\":{\"downloadable\":true,\"filename\":\"allowed.mp4\"}},"
        "{\"url\":\"https://x.example/ordinary.mp4\"},"
        "{\"url\":\"https://x.example/legacy.mp4\",\"downloadable\":true}]}";
    StreamList list;
    CHECK(streams_parse(&list, "fixture", json, (unsigned long)strlen(json)) == 0);
    CHECK(list.count == 3);
    CHECK(list.items[0].downloadable && strcmp(list.items[0].filename, "allowed.mp4") == 0);
    CHECK(!list.items[1].downloadable);
    CHECK(list.items[2].downloadable);
    streamlist_free(&list);
}

/* ---- fMP4: a tiny init segment (H.264 + AAC) and one fragment */
typedef struct { uint8_t b[2048]; size_t n; } MB;
static void mb_u8(MB *m, unsigned v) { m->b[m->n++] = (uint8_t)v; }
static void mb_u16(MB *m, unsigned v) { mb_u8(m, v >> 8); mb_u8(m, v); }
static void mb_u32(MB *m, uint32_t v) { mb_u16(m, v >> 16); mb_u16(m, v & 0xFFFF); }
static void mb_raw(MB *m, const void *p, size_t n) { memcpy(m->b + m->n, p, n); m->n += n; }
static size_t mb_open(MB *m, const char *type) { size_t at = m->n; mb_u32(m, 0); mb_raw(m, type, 4); return at; }
static void mb_close(MB *m, size_t at) { uint32_t sz = (uint32_t)(m->n - at); m->b[at] = (uint8_t)(sz >> 24); m->b[at + 1] = (uint8_t)(sz >> 16); m->b[at + 2] = (uint8_t)(sz >> 8); m->b[at + 3] = (uint8_t)sz; }
static void mb_zero(MB *m, size_t n) { memset(m->b + m->n, 0, n); m->n += n; }

static void mb_trak(MB *m, uint32_t id, int video, uint32_t timescale) {
    size_t trak = mb_open(m, "trak");
    size_t tkhd = mb_open(m, "tkhd"); mb_u32(m, 0); mb_u32(m, 0); mb_u32(m, 0); mb_u32(m, id); mb_zero(m, 64); mb_close(m, tkhd);
    size_t mdia = mb_open(m, "mdia");
    size_t mdhd = mb_open(m, "mdhd"); mb_u32(m, 0); mb_u32(m, 0); mb_u32(m, 0); mb_u32(m, timescale); mb_u32(m, 0);
    mb_u16(m, ((('e' - 0x60) << 10) | (('n' - 0x60) << 5) | ('g' - 0x60))); mb_u16(m, 0); mb_close(m, mdhd);
    size_t hdlr = mb_open(m, "hdlr"); mb_u32(m, 0); mb_u32(m, 0); mb_raw(m, video ? "vide" : "soun", 4); mb_zero(m, 13); mb_close(m, hdlr);
    size_t minf = mb_open(m, "minf"), stbl = mb_open(m, "stbl"), stsd = mb_open(m, "stsd");
    mb_u32(m, 0); mb_u32(m, 1);
    if (video) {
        size_t avc1 = mb_open(m, "avc1");
        mb_zero(m, 6); mb_u16(m, 1); mb_zero(m, 16); mb_u16(m, 640); mb_u16(m, 360); mb_zero(m, 50);
        size_t avcc = mb_open(m, "avcC");
        static const uint8_t sps[] = { 0x67, 0x42, 0xC0, 0x1E, 0xDA }, pps[] = { 0x68, 0xCE, 0x3C, 0x80 };
        mb_u8(m, 1); mb_u8(m, 0x42); mb_u8(m, 0xC0); mb_u8(m, 0x1E); mb_u8(m, 0xFF); mb_u8(m, 0xE1);
        mb_u16(m, sizeof sps); mb_raw(m, sps, sizeof sps); mb_u8(m, 1); mb_u16(m, sizeof pps); mb_raw(m, pps, sizeof pps);
        mb_close(m, avcc);
        mb_close(m, avc1);
    } else {
        size_t mp4a = mb_open(m, "mp4a");
        mb_zero(m, 6); mb_u16(m, 1); mb_zero(m, 8); mb_u16(m, 2); mb_u16(m, 16); mb_u32(m, 0); mb_u32(m, 48000u << 16);
        size_t esds = mb_open(m, "esds"); mb_u32(m, 0);
        /* ES_Descriptor > DecoderConfig (AAC) > AudioSpecificConfig: LC, 48 kHz, stereo */
        static const uint8_t d[] = { 0x03, 25, 0, 1, 0, 0x04, 17, 0x40, 0x15, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x05, 2, 0x11, 0x90, 0x06, 1, 2 };
        mb_raw(m, d, sizeof d);
        mb_close(m, esds);
        mb_close(m, mp4a);
    }
    mb_close(m, stsd); mb_close(m, stbl); mb_close(m, minf); mb_close(m, mdia); mb_close(m, trak);
}

static struct { int nv, na, keys; int64_t vpts[4], apts[4]; size_t vlen[4], alen[4]; uint8_t v[64], a[16]; } g_f;
static void fmp4_cb(void *ud, int track, int64_t pts, int64_t dts, const uint8_t *d, size_t n, int key) {
    const Fmp4Init *in = ud;
    (void)dts;
    if (in->trk[track].video == 1 && g_f.nv < 4) { if (!g_f.nv) memcpy(g_f.v, d, n < 64 ? n : 64); g_f.vpts[g_f.nv] = pts; g_f.vlen[g_f.nv++] = n; g_f.keys += key; }
    if (in->trk[track].video == 0 && g_f.na < 4) { if (!g_f.na) memcpy(g_f.a, d, n < 16 ? n : 16); g_f.apts[g_f.na] = pts; g_f.alen[g_f.na++] = n; }
}

static void test_fmp4(void) {
    const uint8_t mp4_header[] = { 0, 0, 0, 16, 'f', 't', 'y', 'p', 'i', 's', 'o', 'm', 0, 0, 0, 0 };
    const char *error_page = "<html>Access denied</html>";
    CHECK(fmp4_can_open_file(mp4_header, sizeof mp4_header, 10000));
    CHECK(!fmp4_can_open_file(mp4_header, 8, 10000));
    CHECK(!fmp4_can_open_file((const uint8_t *)error_page, strlen(error_page), strlen(error_page)));

    MB m = { .n = 0 };
    size_t ftyp = mb_open(&m, "ftyp"); mb_raw(&m, "iso6", 4); mb_u32(&m, 0); mb_close(&m, ftyp);
    size_t moov = mb_open(&m, "moov");
    mb_trak(&m, 1, 1, 90000);
    mb_trak(&m, 2, 0, 48000);
    size_t mvex = mb_open(&m, "mvex");
    size_t trex = mb_open(&m, "trex"); mb_u32(&m, 0); mb_u32(&m, 2); mb_u32(&m, 1); mb_u32(&m, 1024); mb_u32(&m, 0); mb_u32(&m, 0); mb_close(&m, trex);
    mb_close(&m, mvex);
    mb_close(&m, moov);
    CHECK(fmp4_is_mp4(m.b, m.n));
    Fmp4Init in;
    CHECK(fmp4_parse_init(&in, m.b, m.n) == 0);
    CHECK(in.ntrk == 2);
    if (in.ntrk == 2) {
        CHECK(in.trk[0].video == 1 && in.trk[0].kind == TS_ES_H264 && in.trk[0].nal_len == 4 && in.trk[0].width == 640 && in.trk[0].height == 360);
        CHECK(in.trk[0].nps == 4 + 5 + 4 + 4 && !strcmp(in.trk[0].lang, "eng"));
        CHECK(in.trk[1].video == 0 && in.trk[1].kind == TS_ES_AAC && in.trk[1].aot == 2 && in.trk[1].sr_index == 3 && in.trk[1].channels == 2);
        CHECK(in.trk[1].timescale == 48000 && in.trk[1].def_dur == 1024);
    }

    /* fragment: video (2 samples, the first a keyframe; tfdt 900000 = 10 s; cto 3000) + audio (2 frames) */
    MB f = { .n = 0 };
    size_t moof = mb_open(&f, "moof");
    size_t traf = mb_open(&f, "traf");
    size_t tfhd = mb_open(&f, "tfhd"); mb_u32(&f, 0x020000); mb_u32(&f, 1); mb_close(&f, tfhd);
    size_t tfdt = mb_open(&f, "tfdt"); mb_u32(&f, 0x01000000); mb_u32(&f, 0); mb_u32(&f, 900000); mb_close(&f, tfdt);
    size_t trun = mb_open(&f, "trun"); mb_u32(&f, 0x000F01); mb_u32(&f, 2);
    size_t vofs = f.n; mb_u32(&f, 0);
    mb_u32(&f, 3000); mb_u32(&f, 9); mb_u32(&f, 0x02000000); mb_u32(&f, 3000);
    mb_u32(&f, 3000); mb_u32(&f, 7); mb_u32(&f, 0x01010000); mb_u32(&f, 3000);
    mb_close(&f, trun); mb_close(&f, traf);
    size_t traf2 = mb_open(&f, "traf");
    size_t tfhd2 = mb_open(&f, "tfhd"); mb_u32(&f, 0x020000); mb_u32(&f, 2); mb_close(&f, tfhd2);
    size_t tfdt2 = mb_open(&f, "tfdt"); mb_u32(&f, 0); mb_u32(&f, 480000); mb_close(&f, tfdt2);
    size_t trun2 = mb_open(&f, "trun"); mb_u32(&f, 0x000201); mb_u32(&f, 2);
    size_t aofs = f.n; mb_u32(&f, 0);
    mb_u32(&f, 6); mb_u32(&f, 5);
    mb_close(&f, trun2); mb_close(&f, traf2);
    mb_close(&f, moof);
    size_t mdat = mb_open(&f, "mdat");
    size_t vdata = f.n;
    static const uint8_t s1[9] = { 0, 0, 0, 5, 0x65, 0x88, 0x84, 0x00, 0x33 }, s2[7] = { 0, 0, 0, 3, 0x41, 0x9A, 0x02 };
    mb_raw(&f, s1, 9); mb_raw(&f, s2, 7);
    size_t adata = f.n;
    mb_raw(&f, "\x21\x10\x05\x00\xA0\x20\x10\x05\x00\xA0\x20", 11);
    mb_close(&f, mdat);
    uint32_t vo = (uint32_t)(vdata - moof), ao = (uint32_t)(adata - moof);
    f.b[vofs] = (uint8_t)(vo >> 24); f.b[vofs + 1] = (uint8_t)(vo >> 16); f.b[vofs + 2] = (uint8_t)(vo >> 8); f.b[vofs + 3] = (uint8_t)vo;
    f.b[aofs] = (uint8_t)(ao >> 24); f.b[aofs + 1] = (uint8_t)(ao >> 16); f.b[aofs + 2] = (uint8_t)(ao >> 8); f.b[aofs + 3] = (uint8_t)ao;

    memset(&g_f, 0, sizeof g_f);
    CHECK(fmp4_parse_segment(&in, f.b, f.n, fmp4_cb, &in) == 4);
    CHECK(g_f.nv == 2 && g_f.na == 2 && g_f.keys == 1);
    CHECK(g_f.vpts[0] == 903000 && g_f.vpts[1] == 906000);
    /* keyframe: SPS + PPS in front, then the slice with a start code */
    CHECK(g_f.vlen[0] == in.trk[0].nps + 4 + 5 && !memcmp(g_f.v, "\0\0\0\1\x67", 5));
    CHECK(!memcmp(g_f.v + in.trk[0].nps, "\0\0\0\1\x65\x88", 6));
    CHECK(g_f.vlen[1] == 4 + 3);
    CHECK(g_f.apts[0] == 900000 && g_f.apts[1] == 900000 + 1024 * 90000 / 48000);
    AdtsHeader ah;
    CHECK(g_f.alen[0] == 6 + 7 && adts_parse(g_f.a, g_f.alen[0], &ah) == 0 && ah.sample_rate == 48000 && ah.channels == 2 && ah.frame_len == 13);
    fmp4_init_free(&in);
}

static void test_hls_abr(void) {
    const char *master =
        "#EXTM3U\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=4500000,RESOLUTION=1920x1080,CODECS=\"avc1.640028,mp4a.40.2\"\n1080.m3u8\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=800000,RESOLUTION=640x360,CODECS=\"avc1.4d401e,mp4a.40.2\"\n360.m3u8\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=2800000,RESOLUTION=1280x720,CODECS=\"avc1.4d401f,mp4a.40.2\"\n720.m3u8\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=1400000,RESOLUTION=854x480,CODECS=\"avc1.4d401e,mp4a.40.2\"\n480.m3u8\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=6000000,RESOLUTION=1920x1080,CODECS=\"hvc1.1.6.L120,mp4a.40.2\"\nhevc.m3u8\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=64000,CODECS=\"mp4a.40.2\"\naudio.m3u8\n";
    HlsVariant *v = NULL;
    int n = hls_parse_master(master, "http://h/m.m3u8", &v);
    CHECK(n == 6);
    int start = hls_pick_variant(v, n, 720);
    CHECK(start >= 0 && v[start].height == 720);
    int idx[16];
    int k = hls_abr_candidates(v, n, start, idx, 16);
    CHECK(k == 4);   /* no HEVC, no audio-only */
    CHECK(k == 4 && v[idx[0]].height == 360 && v[idx[3]].height == 1080);
    int votes = 0, target = -1;
    for (int i = 0; i < 4; i++) CHECK(!hls_upgrade_ready(&votes, &target, 2, 1, 1));
    CHECK(!hls_upgrade_ready(&votes, &target, 2, 1, 0) && !votes);
    CHECK(!hls_upgrade_ready(&votes, &target, 2, 1, 1));
    for (int i = 0; i < 4; i++) CHECK(!hls_upgrade_ready(&votes, &target, 1, 1, 1));
    CHECK(hls_upgrade_ready(&votes, &target, 1, 1, 1));
    /* automatic start: up to 720p, under 2 Mbit/s */
    int a = hls_abr_pick(v, idx, k, 720, 2000);
    CHECK(a >= 0 && v[a].height == 480);
    /* plenty of speed: still no taller than 720p */
    a = hls_abr_pick(v, idx, k, 720, 50000);
    CHECK(a >= 0 && v[a].height == 720);
    /* slow: the lowest */
    a = hls_abr_pick(v, idx, k, 720, 300);
    CHECK(a >= 0 && v[a].height == 360);
    CHECK(hls_abr_limit(idx, k, idx[3], 1) == idx[1]);
    CHECK(hls_abr_limit(idx, k, idx[0], 1) == idx[0]);
    CHECK(hls_abr_limit(idx, k, idx[3], -1) == idx[3]);
    /* fixed 1080p */
    a = hls_pick_variant(v, n, 1080);
    CHECK(a >= 0 && v[a].height == 1080 && strstr(v[a].codecs, "avc1"));
    hls_variants_free(v, n);
}

static void test_hls_alt(void) {
    const char *master =
        "#EXTM3U\n"
        "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aac\",LANGUAGE=\"en\",NAME=\"English\",DEFAULT=YES,URI=\"a/en.m3u8\"\n"
        "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aac\",LANGUAGE=\"fr-FR\",NAME=\"Fran\xC3\xA7" "ais\",URI=\"a/fr.m3u8\"\n"
        "#EXT-X-MEDIA:TYPE=SUBTITLES,GROUP-ID=\"s\",NAME=\"English\",URI=\"s/en.m3u8\"\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=150000,CODECS=\"mp4a.40.2\",AUDIO=\"aac\"\naudio-only.m3u8\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=900000,RESOLUTION=1280x720,CODECS=\"avc1.4d401f,ec-3\"\nv720ec3.m3u8\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=2000000,RESOLUTION=1280x720,CODECS=\"avc1.4d401f,mp4a.40.2\",AUDIO=\"aac\"\nv720.m3u8\n";
    HlsRendition *r = NULL;
    int n = hls_parse_audio(master, "https://x.example/m/master.m3u8", &r);
    CHECK(n == 2);
    if (n == 2) {
        CHECK_STR(r[0].uri, "https://x.example/m/a/en.m3u8");
        CHECK(r[0].is_default && !r[1].is_default && !strcmp(r[1].lang, "fr-FR") && !strcmp(r[0].group, "aac"));
    }
    hls_renditions_free(r, n);
    HlsVariant *v = NULL;
    int nv = hls_parse_master(master, "https://x.example/m/master.m3u8", &v);
    CHECK(nv == 3);
    CHECK(hls_pick_variant(v, nv, 576) == 2);   /* not audio-only, not E-AC-3: the 720p fallback */
    hls_variants_free(v, nv);

    const char *media = "#EXTM3U\n#EXT-X-TARGETDURATION:4\n#EXT-X-MAP:URI=\"init.mp4\",BYTERANGE=\"720@0\"\n#EXTINF:4,\nseg1.m4s\n#EXTINF:4,\nseg2.m4s\n#EXT-X-ENDLIST\n";
    HlsMedia hm;
    CHECK(hls_parse_media(media, "https://x.example/m/v720.m3u8", &hm) == 0);
    CHECK(hm.fmp4 && hm.nseg == 2);
    if (hm.nseg == 2) {
        CHECK_STR(hm.seg[1].map_url, "https://x.example/m/init.mp4");
        CHECK(hm.seg[1].map_len == 720 && hm.seg[1].map_off == 0);
    }
    hls_media_free(&hm);
}

static void test_dash(void) {
    const char *manifest =
        "<?xml version=\"1.0\"?><MPD mediaPresentationDuration=\"PT4S\">"
        "<Period><AdaptationSet mimeType=\"video/mp4\">"
        "<Representation id=\"single\" codecs=\"avc1\"><BaseURL>media.mp4</BaseURL>"
        "<SegmentList timescale=\"1\" duration=\"2\"><Initialization range=\"0-99\"/>"
        "<SegmentURL mediaRange=\"100-199\"/><SegmentURL mediaRange=\"200-299\"/>"
        "</SegmentList></Representation></AdaptationSet></Period></MPD>";
    CHECK(dash_looks_mpd(manifest, strlen(manifest)));
    CHECK(!dash_looks_mpd("<MPDF", 5));
    DashMpd *mpd = dash_parse(manifest, strlen(manifest), "https://test.example/dir/file.mpd", 0);
    CHECK(mpd && mpd->nreps == 1 && mpd->duration == 4);
    if (mpd && mpd->nreps == 1) {
        DashSeg *segments = NULL;
        int n = dash_segments(mpd, &mpd->reps[0], 0, &segments);
        CHECK(n == 2);
        if (n == 2) {
            CHECK_STR(segments[1].url, "https://test.example/dir/media.mp4");
            CHECK(segments[1].t == 2 && segments[1].r0 == 200 && segments[1].r1 == 299);
        }
        dash_segs_free(segments, n);
        DashSeg init = dash_init_seg(&mpd->reps[0]);
        CHECK_STR(init.url, "https://test.example/dir/media.mp4");
        CHECK(init.r0 == 0 && init.r1 == 99);
        free(init.url);
    }
    dash_free(mpd);

    uint8_t sidx[] = {
        0, 0, 0, 44, 's', 'i', 'd', 'x',
        0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 100,
        0, 0, 0, 50, 0, 0, 0, 4, 0, 0, 0, 1,
        0, 0, 0, 80, 0, 0, 0, 200, 0, 0, 0, 0
    };
    Fmp4Ref *ref;
    int nrefs = fmp4_parse_sidx(sidx, sizeof sidx, 100, &ref);
    CHECK(nrefs == 1);
    if (nrefs == 1) CHECK(ref[0].offset == 148 && ref[0].size == 80 && ref[0].start == 0.5 && ref[0].duration == 2);
    free(ref);
    sidx[32] = 0x80;
    CHECK(fmp4_parse_sidx(sidx, sizeof sidx, 100, &ref) < 0 && !ref);
}

static void test_log_history(void) {
    for (int i = 0; i < 5; i++) {
        vn_plog_reset();
        vn_plog("attempt-%d", i);
    }
    const char *files[] = { DATA_DIR "/playback.log", DATA_DIR "/playback-1.log",
                            DATA_DIR "/playback-2.log", DATA_DIR "/playback-3.log" };
    for (int i = 0; i < 4; i++) {
        char *log = file_read_all(files[i], NULL);
        char marker[32];
        snprintf(marker, sizeof marker, "attempt-%d", 4 - i);
        CHECK(log && strstr(log, marker));
        free(log);
    }
}

int main(void) {
    test_log_history();
    printf("json\n");      test_json();
    printf("urls\n");      test_urls();
    printf("addon\n");     test_manifest_catalog_meta();
    printf("streams\n");   test_streams();
    printf("subs\n");      test_subs();
    printf("iso8601\n");   test_iso8601();
    printf("store\n");     test_store();
    printf("sync\n");      test_sync();
    printf("store-sync\n"); test_store_sync();
    printf("audio\n");     test_audio_boost();
    printf("reader\n");    test_reader();
    printf("hls\n");       test_hls(); test_hls_compat(); test_hls_alt(); test_hls_abr();
    test_download_hints();
    printf("dash\n");      test_dash();
    printf("fmp4\n");      test_fmp4();
    printf("aes\n");       test_aes();
    printf("ts\n");        test_ts();
    printf("es\n");        test_es();
    printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
