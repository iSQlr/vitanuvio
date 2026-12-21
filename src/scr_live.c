#include "vn.h"
#include <curl/curl.h>
#include "hls.h"
#include "jobs.h"
#include "json.h"
#include "net.h"
#include "common.h"
#include "store.h"
#include "xml.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "cricfy_channels.inc"

/* Direct HLS channels are available even when the remote listings fail. */
static const struct {
    const char *name;
    const char *url;
    int sports;
    const char *provider, *logo, *genre;
} channels[] = {
    { "1KZN TV", "https://cdn.freevisiontv.co.za/sttv/smil:1kzn.stream.smil/playlist.m3u8", 0, "Freevision", "https://admango.cdn.mangomolo.com/analytics/uploads/188/6544bebaae.jpg" },
    { "Cape Town TV", "https://cdn.freevisiontv.co.za/sttv/smil:ctv.stream.smil/playlist.m3u8", 0, "Freevision", "https://i.imgur.com/Y8FK1Kk.png" },
    { "Soweto TV", "https://cdn.freevisiontv.co.za/sttv/smil:soweto.stream.smil/playlist.m3u8", 0, "Freevision", "https://admango.cdn.mangomolo.com/analytics/uploads/188/654228e5b5.jpg" },
    { "Tshwane TV", "https://cdn.freevisiontv.co.za/sttv/smil:tshwane.stream.smil/playlist.m3u8", 0, "Freevision", "https://admango.cdn.mangomolo.com/analytics/uploads/188/654a3ec660.png" },
    { "beIN SPORTS XTRA", "https://bein-xtra-bein.amagi.tv/playlist.m3u8", 1, "beIN SPORTS XTRA", "https://i.ibb.co/HT49GPmB/XTRA-2.png" },
    { "FIFA+", "https://95cedebd.wurl.com/master/f36d25e7e52f1ba8d7e56eb859c636563214f541/Vml6aW9fRklGQVBsdXNFbmdsaXNoX0hMUw/playlist.m3u8", 1, "iptv-org", NULL },
    { "FIFA+ Women", "https://cffda8ff.wurl.com/master/f36d25e7e52f1ba8d7e56eb859c636563214f541/U2Ftc3VuZy1nYl9GSUZBUGx1c3dvbWVuX0hMUw/playlist.m3u8", 1, "iptv-org", NULL },
    { "Choppertown", "https://linear-11.frequency.stream/dist/glewedtv/11/hls/master/playlist.m3u8", 1, "International", "https://i.imgur.com/U6cu5Ms.png", "Sports" },
    { "Al Jazeera English", "https://live-hls-apps-aje-fa.getaj.net/AJE/index.m3u8", 0, "International", "https://i.imgur.com/7bRVpnu.png", "News/Politics" },
    { "DroneTV", "https://airvuz-dronetv-1-us.ohlscdn.wurl.tv/playlist.m3u8", 0, "International", "https://i.ibb.co/S71C9RJC/dronetv.webp", "Entertainment" },
    { "AWE Plus", "https://a-cdn.herringnetwork.com/affiliate/awee/playlist.m3u8", 0, "International", "https://i.imgur.com/hL8i7Ar.png", "Entertainment" },
    { "Documentary+", "https://ef79b15c8c7c46c7a9de9d33001dbd07.mediatailor.us-west-2.amazonaws.com/v1/master/ba62fe743df0fe93366eba3a257d792884136c7f/LINEAR-859-DOCUMENTARYPLUS-DOCUMENTARYPLUS/mt/documentaryplus/859/hls/master/playlist.m3u8", 0, "International", "https://i.imgur.com/x57klfS.png", "Entertainment" },
    { "Gusto TV", "https://e75fc053c0d2406fb74cdd71d77e1a7f.mediatailor.us-east-1.amazonaws.com/v1/master/f4e8c53a8367a5b58e20ce054ea3ce25a3e904d3/RakutenTV-eu_GustoTV/playlist.m3u8", 0, "International", "https://jiotvimages.cdn.jio.com/dare_images/images/Gusto_TV.png", "Entertainment" },
    { "India Today", "https://d2lk5u59tns74c.cloudfront.net/out/v1/d4435039c7d1433d9b9d0b6cdc9dd4ff/index.m3u8", 0, "International", "https://xstreamcp-assets-msp.streamready.in/assets/LIVETV/LIVECHANNEL/LIVETV_LIVETVCHANNEL_INDIA_TODAY/images/LOGO_HD/image.png", "News/Politics" },
    { "Outdoor America", "https://d1e354daam8g5r.cloudfront.net/playlist.m3u8", 1, "International", "https://i.imgur.com/UKfimFD.png", "Sports" },
    { "True History", "https://linear-188.frequency.stream/dist/glewedtv/188/hls/master/playlist.m3u8", 0, "International", "https://i.imgur.com/1BHDGXx.png", "Entertainment" },
    { "Pac-12 Insider", "https://pac12-firetv.amagi.tv/playlist.m3u8", 1, "International", "https://i.imgur.com/736QREy.png", "Sports" },
    { "Horse TV", "https://a-cdn.klowdtv.com/live2/horsetv_720p/playlist.m3u8", 1, "International", "https://i.imgur.com/nK4UUX4.png", "Sports" },
    { "Moonbug Kids", "https://moonbug-rokuus.amagi.tv/playlist.m3u8", 0, "International", "https://i.imgur.com/vZHtxQb.png", "Cartoons" },
    { "MovieSphere UK", "https://moviesphereuk-samsunguk.amagi.tv/playlist.m3u8", 0, "United Kingdom", "https://i.imgur.com/h1ejU90.png", "Movies/Cinema" },
    { "Mystery TV", "https://aenetworks-mysterytv-rakuten.amagi.tv/playlist.m3u8", 0, "United Kingdom", "https://i.imgur.com/K4gwstM.png", "Entertainment" },
    { "The Graham Norton Show", "https://amg00654-itv-amg00654c35-rakuten-gb-7598.playouts.now.amagi.tv/playlist.m3u8", 0, "United Kingdom", "https://image.tmdb.org/t/p/w500/xZkWYamzlT6nFu9MI2Rr6NkjedX.png", "Entertainment" },
};

#define ON_PLAYER "https://ondemand.st/player/hls/"
#define GEIL_SITE "https://geil.to"
#define GEIL_PLAY GEIL_SITE "/live/play/"
#define SB_SITE "https://sportsbite.org"
#define SB_API "https://www.sportsbite.org"

static const char sb_agent[] =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/143.0.0.0 Safari/537.36";

enum { SB_MAX_SOURCES = 4 };
typedef struct {
    char *name, *detail, *category, *image, *country, *network;
    int live_now, upcoming;
    char *sources[SB_MAX_SOURCES];
    int nsources, browser_only;
    uint64_t utc_kickoff_ms;  /* UTC kickoff time in milliseconds, 0 if live/unknown */
} LiveEntry;

typedef struct {
    char next_cursor[64];
    int events_only;
    LiveEntry *entries;
    int count, state;   /* 0 idle, 1 loading, 2 loaded, -1 failed */
} LiveCatalog;

struct VnLive {
    LiveCatalog catalogs[2];
    AsList list;
    AsGrid grid;
    VnChoice options;
    char category[64], country[64], network[64];
    int event_filter, guide, native_only, direct_only, shelf;
    AsRowSpec *rows;
    MetaPreview *cards;
    int *indices;
    size_t capacity;
    char *guide_url, *guide_channel, *guide_rows[24];
    int guide_count;
    uint64_t guide_expires;
    int cric_category, cric_list;
    int sports, active, opening;
    unsigned selection;
    int daddy;
    char cursor[64];
    char query[128];
};

typedef struct {
    VnLive *live;
    VnScreen *owner;
    LiveCatalog catalog;
    int sports;
    int daddy;
    char cursor[64];
    char *playlist;
} CatalogJob;

typedef struct {
    VnLive *live;
    VnScreen *owner;
    unsigned selection;
    char *name, *url, *referer;
    char *sources[SB_MAX_SOURCES];
    int nsources, status;
    int daddy;
    int tried_alternates;
} PlaybackJob;

static void catalog_clear(LiveCatalog *catalog) {
    for (int i = 0; i < catalog->count; i++) {
        LiveEntry *entry = &catalog->entries[i];
        free(entry->name);
        free(entry->detail);
        free(entry->category);
        free(entry->image);
        free(entry->country);
        free(entry->network);
        for (int j = 0; j < entry->nsources; j++) free(entry->sources[j]);
    }
    free(catalog->entries);
    memset(catalog, 0, sizeof *catalog);
}

void vn_live_free(VnLive *live) {
    if (!live) return;
    catalog_clear(&live->catalogs[0]);
    catalog_clear(&live->catalogs[1]);
    vn_choice_free(&live->options);
    free(live->guide_url); free(live->guide_channel);
    for (int i = 0; i < live->guide_count; i++) free(live->guide_rows[i]);
    free(live->cards); free(live->rows); free(live->indices);
    free(live);
}

int vn_live_direct(const VnLive *live) { return live && live->direct_only; }
int vn_live_modal(const VnLive *live) { return live && live->options.open; }

void vn_live_leave(VnLive *live) {
    if (!live) return;
    live->active = 0;
    live->selection++;
}

static int secure_url(const char *url) {
    return url && !strncmp(url, "https://", 8) && url[8] &&
        !strpbrk(url, " \t\r\n\"<>");
}

static int direct_url(const char *url) {
    if (!secure_url(url)) return 0;
    size_t n = strcspn(url, "?#");
    return n >= 5 && !strncmp(url + n - 5, ".m3u8", 5);
}

static void add_source(LiveEntry *entry, const char *url) {
    if (!secure_url(url) || entry->nsources >= SB_MAX_SOURCES) return;
    for (int i = 0; i < entry->nsources; i++)
        if (!strcmp(entry->sources[i], url)) return;
    char *copy = xstrdup(url);
    if (copy) entry->sources[entry->nsources++] = copy;
}

static int sports_embed(const char *url) {
    return url && (!strncmp(url, SB_SITE "/selfhost/", sizeof(SB_SITE "/selfhost/") - 1) ||
                   !strncmp(url, SB_API "/selfhost/", sizeof(SB_API "/selfhost/") - 1) ||
                   !strncmp(url, "https://embed.sportsbite.org/selfhost/", sizeof("https://embed.sportsbite.org/selfhost/") - 1));
}

static uint64_t parse_kickoff_utc(const char *date, const char *time) {
    if (!date || !time) return 0;
    /* Expected format: date="2024-01-15", time="20:30" (UTC) */
    int year, month, day, hour, min;
    if (sscanf(date, "%d-%d-%d", &year, &month, &day) != 3) return 0;
    if (sscanf(time, "%d:%d", &hour, &min) != 2) return 0;

    /* Calculate days since epoch (1970-01-01) manually for UTC.
     * This avoids mktime() which assumes local time. */
    static const int month_days[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    int days = 0;
    for (int y = 1970; y < year; y++) {
        days += 365 + (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0) ? 1 : 0);
    }
    for (int m = 1; m < month; m++) {
        days += month_days[m - 1];
        if (m == 2 && year % 4 == 0 && (year % 100 != 0 || year % 400 == 0)) days++;
    }
    days += day - 1;

    time_t t = (time_t)days * 86400 + hour * 3600 + min * 60;
    return (uint64_t)t * 1000ULL;
}

static void channel_key(char *out, size_t size, const char *name) {
    snprintf(out, size, "%s", name);
    size_t n = strlen(out);
    char *suffix = strrchr(out, ' ');
    if (suffix && (!strcasecmp(suffix, " HD") || !strcasecmp(suffix, " FHD") ||
                   !strcasecmp(suffix, " SD"))) *suffix = 0;
    else if (suffix && n && out[n - 1] == ')' && suffix[1] == '(' &&
             strspn(suffix + 2, "0123456789") > 0 &&
             !strcmp(suffix + 2 + strspn(suffix + 2, "0123456789"), "p)")) *suffix = 0;
}

static void playlist_matches(LiveCatalog *catalog, const char *url) {
    char *text = NULL;
    int status = http_get(url, NULL, 0, &text, NULL, 4 * 1024 * 1024);
    if (status != 200 || !text || strncmp(text, "#EXTM3U", 7)) { free(text); return; }
    char key[160] = "";
    char *save = NULL;
    for (char *line = strtok_r(text, "\r\n", &save); line; line = strtok_r(NULL, "\r\n", &save)) {
        if (!strncmp(line, "#EXTINF:", 8)) {
            const char *name = strrchr(line, ',');
            channel_key(key, sizeof key, name ? name + 1 : "");
        } else if (*line != '#') {
            if (*key && direct_url(line)) {
                for (int i = 0; i < catalog->count; i++) {
                    LiveEntry *entry = &catalog->entries[i];
                    char candidate[160];
                    channel_key(candidate, sizeof candidate, entry->name);
                    if (strcasecmp(key, candidate)) continue;
                    add_source(entry, line);
                    if (entry->nsources && entry->browser_only) {
                        entry->browser_only = 0;
                        free(entry->detail);
                        entry->detail = str_printf("%s · Native playlist", entry->category ? entry->category : "TV");
                    }
                }
            }
            key[0] = 0;
        }
    }
    free(text);
}

static const char *channel_network(const char *name) {
    static const char *const brands[] = { "beIN", "BBC", "Sky", "TNT", "ESPN", "Fox",
        "Discovery", "Disney", "Cartoon Network", "Nickelodeon", "CNN", "SuperSport",
        "Canal+", "DAZN", "HBO", "Sport TV", "NBC", "CBS", "ITV", "MTV" };
    for (size_t i = 0; i < AS_LEN(brands); i++) {
        size_t n = strlen(brands[i]);
        if (!strncasecmp(name, brands[i], n) && (!name[n] || name[n] == ' '))
            return brands[i];
    }
    return "Other";
}

/* Event channels are available only while their source is broadcasting. */
static void ondemand_channels(LiveCatalog *catalog) {
    char *body = NULL;
    size_t len = 0;
    int code = http_get("https://ondemand.st/papi/api/streams", NULL, 0, &body, &len, 4 * 1024 * 1024);
    JNode *root = code == 200 && body ? json_parse(body, len) : NULL;
    free(body);
    const JNode *groups = json_arr(root, "streams");
    int first = catalog->count;
    for (const JNode *g = groups ? groups->child : NULL; g; g = g->next) {
        const JNode *events = json_arr(g, "streams");
        for (const JNode *e = events ? events->child : NULL; e; e = e->next) {
            const JNode *sources = json_arr(e, "sources");
            for (const JNode *f = sources ? sources->child : NULL; f; f = f->next) {
                const char *name = json_str(f, "name"), *embed = json_str(f, "embed");
                if (!name || !embed || strncmp(embed, ON_PLAYER, sizeof ON_PLAYER - 1)) continue;
                int za = str_icontains(name, "South Africa");
                int unknown_region = !za && str_icontains(name, "SuperSport") && !str_icontains(name, " UK");
                if (!za && !unknown_region && !str_icontains(name, " UK") && strcmp(name, "Sky Sports Golf")) continue;
                int i = first;
                while (i < catalog->count && strcmp(catalog->entries[i].name, name)) i++;
                if (i == catalog->count) {
                    LiveEntry *entries = realloc(catalog->entries, (i + 1) * sizeof *entries);
                    if (!entries) goto done;
                    catalog->entries = entries;
                    entries[i] = (LiveEntry){ .name = xstrdup(name) };
                    if (!entries[i].name) goto done;
                    entries[i].country = xstrdup(unknown_region ? "Unverified" : za ? "South Africa" : "United Kingdom");
                    entries[i].detail = xstrdup(unknown_region ? "OnDemand · Region unverified" : "OnDemand · Experimental");
                    entries[i].category = xstrdup("Sports");
                    entries[i].network = xstrdup(channel_network(name));
                    catalog->count++;
                }
                add_source(&catalog->entries[i], embed);
            }
        }
    }
done:
    json_free(root);
}

/* The UK provider group carries Action several pages beyond the initial catalog. */
static void include_supersport_action(LiveCatalog *catalog) {
    const char *name = "SUPERSPORT ACTION (7)";
    for (int i = 0; i < catalog->count; i++)
        if (!strcasecmp(catalog->entries[i].name, name)) return;
    char *body = NULL;
    size_t len = 0;
    int status = http_get(GEIL_SITE "/live/catalog/live/channels.json?search=SuperSport%20Action&filter%5Bgroup%5D=United%20Kingdom",
                          NULL, 0, &body, &len, 128 * 1024);
    JNode *root = status == 200 && body ? json_parse(body, len) : NULL;
    free(body);
    const JNode *items = json_arr(root, "items");
    for (const JNode *item = items ? items->child : NULL; item; item = item->next) {
        const char *title = json_str(item, "name");
        const char *url = json_str(item, "url");
        if (!title || strcasecmp(title, name) || !url || strncmp(url, GEIL_PLAY, sizeof GEIL_PLAY - 1)) continue;
        LiveEntry *entries = realloc(catalog->entries, (catalog->count + 1) * sizeof *entries);
        if (!entries) break;
        catalog->entries = entries;
        LiveEntry *entry = &entries[catalog->count];
        *entry = (LiveEntry){ .name = xstrdup(title) };
        if (!entry->name) break;
        add_source(entry, url);
        entry->network = xstrdup("SuperSport");
        entry->category = xstrdup("Sports");
        entry->country = xstrdup("United Kingdom");
        entry->detail = xstrdup("GEIL.TO · UK listing");
        catalog->count++;
        break;
    }
    json_free(root);
}

#define DL_SITE "https://daddylive.mov"
enum { M3U_PROVIDER = -1 };
static const int channel_providers[] = { 0, M3U_PROVIDER, 19, 14, 6, 5, 10, 2, 9 };

static void dl_add(LiveCatalog *catalog, const char *name, const char *url, int event) {
    if (!name || !*name || !secure_url(url)) return;
    int i = catalog->count - 1;
    if (i < 0 || strcmp(catalog->entries[i].name, name)) {
        if (catalog->count >= 1500) return;
        LiveEntry *entry = &catalog->entries[catalog->count];
        entry->name = xstrdup(name);
        if (!entry->name) return;
        entry->category = xstrdup(event || str_icontains(name, "sport") ? "Sports" : "Entertainment");
        entry->network = xstrdup(channel_network(name));
        entry->detail = xstrdup(event ? "DaddyLive · Live event" : "DaddyLive · Channel");
        i = catalog->count++;
    }
    add_source(&catalog->entries[i], url);
}

static void dl_catalog(CatalogJob *job) {
    LiveCatalog *catalog = &job->catalog;
    catalog->state = -1;
    catalog->entries = calloc(1500, sizeof(LiveEntry));
    if (!catalog->entries) return;
    char url[160];
    snprintf(url, sizeof url, DL_SITE "/player/player%d.json?v=%lld", job->daddy,
             (long long)time(NULL) * 1000);
    HttpHeader headers[] = { {"User-Agent", sb_agent}, {"Referer", DL_SITE "/channel"},
                             {"Cache-Control", "no-cache, no-store, must-revalidate"}, {"Pragma", "no-cache"} };
    char *body = NULL;
    size_t len = 0;
    int code = http_get(url, headers, AS_LEN(headers), &body, &len, 4 * 1024 * 1024);
    JNode *root = code == 200 && body ? json_parse(body, len) : NULL;
    free(body);
    const char *keys[] = {"url", "url1", "url2", "url3", "iframe"};
    for (JNode *item = root ? root->child : NULL; item; item = item->next)
        for (size_t k = 0; k < AS_LEN(keys); k++)
            dl_add(catalog, json_str(item, "name"), json_str(item, keys[k]), 0);
    json_free(root);
    if (!catalog->count) {
        body = NULL;
        len = 0;
        code = http_get(DL_SITE "/api/events", headers, AS_LEN(headers), &body, &len, 2 * 1024 * 1024);
        root = code == 200 && body ? json_parse(body, len) : NULL;
        free(body);
        JNode *groups = json_get(root, "categories");
        for (JNode *g = groups ? groups->child : NULL; g; g = g->next) {
            for (JNode *e = g->child; e; e = e->next) {
                JNode *links = json_arr(e, "channels");
                for (JNode *f = links ? links->child : NULL; f; f = f->next)
                    dl_add(catalog, json_str(e, "event"), json_str(f, "url"), 1);
            }
        }
        json_free(root);
        catalog->events_only = 1;
    }
    if (catalog->count) catalog->state = 2;
    else catalog_clear(catalog);
    if (!catalog->count) catalog->state = -1;
}

/* Only accept a literal playlist address from an embed. */
static char *dl_playlist(char *html) {
    if (!html) return NULL;
    for (char *p = html; (p = strstr(p, "https://")); p += 8) {
        size_t len = strcspn(p, "\"'<> \t\r\n\\");
        if (!len || len > 4096) continue;
        char *url = xstrndup(p, len);
        if (direct_url(url)) return url;
        free(url);
    }
    return NULL;
}

static char *playlist_attribute(const char *line, const char *prefix) {
    const char *start = strstr(line, prefix);
    if (!start) return NULL;
    start += strlen(prefix);
    const char *end = strchr(start, '"');
    return end && end > start ? xstrndup(start, end - start) : NULL;
}

static void playlist_catalog(CatalogJob *job) {
    LiveCatalog *catalog = &job->catalog;
    catalog->state = -1;
    char *body = NULL;
    if (secure_url(job->playlist)) {
        if (http_get(job->playlist, NULL, 0, &body, NULL, 4 * 1024 * 1024) != 200) {
            free(body);
            return;
        }
    } else {
        body = file_read_all("ux0:/data/NuvioVita/channels.m3u", NULL);
    }
    if (!body) return;
    catalog->entries = calloc(1500, sizeof(LiveEntry));
    if (!catalog->entries) { free(body); return; }
    char *info = NULL, *save = NULL;
    for (char *line = strtok_r(body, "\r\n", &save); line && catalog->count < 1500;
         line = strtok_r(NULL, "\r\n", &save)) {
        line += strspn(line, " \t");
        if (!strncmp(line, "#EXTINF:", 8)) { info = line; continue; }
        if (!info || !*line || *line == '#') continue;
        char *meta = info;
        info = NULL;
        char *comma = strrchr(meta, ',');
        if (!comma || !comma[1] || !secure_url(line)) continue;
        LiveEntry *entry = &catalog->entries[catalog->count];
        entry->name = xstrdup(comma + 1);
        if (!entry->name) break;
        add_source(entry, line);
        if (!entry->nsources) { free(entry->name); break; }
        entry->category = playlist_attribute(meta, "group-title=\"");
        entry->image = playlist_attribute(meta, "tvg-logo=\"");
        if (!secure_url(entry->image)) { free(entry->image); entry->image = NULL; }
        entry->detail = xstrdup(entry->category ? entry->category : "My M3U playlist");
        entry->network = xstrdup(channel_network(entry->name));
        catalog->count++;
    }
    free(body);
    if (!catalog->count) catalog_clear(catalog);
    catalog->state = catalog->count ? 2 : -1;
}

static void catalog_work(void *data) {
    CatalogJob *job = data;
    if (job->daddy == M3U_PROVIDER) { playlist_catalog(job); return; }
    if (job->daddy) { dl_catalog(job); return; }
    const HttpHeader headers[] = {
        { "User-Agent", sb_agent }, { "Accept", "application/json" }, { "Referer", job->sports ? SB_SITE "/" : GEIL_SITE "/" },
    };
    char *body = NULL;
    size_t len = 0;
    char catalog_url[192];
    snprintf(catalog_url, sizeof catalog_url, GEIL_SITE "/live/catalog/live/channels.json?filter%%5Bgroup%%5D=United%%20Kingdom%s%s",
             job->cursor[0] ? "&cursor=" : "", job->cursor);
    int status = http_get(job->sports ? SB_API "/api/schedule" : catalog_url,
                          headers, AS_LEN(headers), &body, &len, 1024 * 1024);
    JNode *root = status == 200 && body ? json_parse(body, len) : NULL;
    free(body);
    const JNode *items = json_arr(root, job->sports ? "events" : "items");
    job->catalog.state = -1;
    if (!items) { json_free(root); if (!job->sports && !job->cursor[0]) ondemand_channels(&job->catalog); if (job->catalog.count) job->catalog.state = 2; return; }
    const char *next = json_str(root, "nextCursor");
    if (next && strlen(next) < sizeof job->catalog.next_cursor &&
        strspn(next, "0123456789") == strlen(next) && strcmp(next, job->cursor))
        snprintf(job->catalog.next_cursor, sizeof job->catalog.next_cursor, "%s", next);
    int limit = items->len > 1000 ? 1000 : items->len;
    if (limit) job->catalog.entries = calloc((size_t)limit, sizeof(LiveEntry));
    if (limit && !job->catalog.entries) { json_free(root); return; }
    job->catalog.state = 2;
    for (const JNode *item = items->child; item && job->catalog.count < limit; item = item->next) {
        const char *name = json_str(item, job->sports ? "title" : "name");
        if (!name || !*name) continue;
        if (!job->sports) {
            const JNode *tags = json_arr(item, "tags");
            const JNode *tag = tags ? tags->child : NULL;
            while (tag && (!tag->str || strcmp(tag->str, "United Kingdom"))) tag = tag->next;
            if (!tag) continue;
        }
        LiveEntry *entry = &job->catalog.entries[job->catalog.count];
        entry->name = xstrdup(name);
        entry->utc_kickoff_ms = 0;
        if (!entry->name) break;
        if (job->sports) {
            const char *sport = json_str(item, "sport");
            const char *state = json_str(item, "status");
            const char *date = json_str(item, "date");
            const char *time = json_str(item, "kickoff_time");
            int now = state && !strcmp(state, "live");
            entry->live_now = now;
            entry->upcoming = state && (!strcmp(state, "upcoming") || !strcmp(state, "scheduled"));
            entry->category = xstrdup(sport);
            entry->image = xstrdup(json_str(json_get(item, "tournament"), "logo"));
            const JNode *streams = json_arr(item, "streams");
            if (now) {
                for (const JNode *s = streams ? streams->child : NULL; s; s = s->next) {
                    const char *url = json_str(s, "manifest_url");
                    if (direct_url(url)) add_source(entry, url);
                    const char *embed = json_str(s, "embed_url");
                    const char *id = json_str(s, "id");
                    if (sports_embed(embed) && id && !strncmp(id, "s-", 2) && id[2] &&
                        strspn(id, "abcdefghijklmnopqrstuvwxyz0123456789-") == strlen(id)) {
                        char *player = str_printf(SB_API "/selfhost/embed/%s", id);
                        add_source(entry, player);
                        free(player);
                    }
                }
            }
            if (now) {
                entry->detail = str_printf("%s · %s", sport ? sport : "Sports", entry->nsources ? "Live" : "No stream yet");
            } else if (date && time) {
                entry->utc_kickoff_ms = parse_kickoff_utc(date, time);
                TimeZone tz = TZ_SAST;
                char local_date[32];
                format_date_tz(local_date, sizeof local_date, entry->utc_kickoff_ms, tz);
                char time_str[32];
                format_time_tz(time_str, sizeof time_str, entry->utc_kickoff_ms, tz, 1);
                entry->detail = str_printf("%s · %s %s", sport ? sport : "Sports", local_date, time_str);
            } else {
                entry->detail = xstrdup(sport);
            }
        } else {
            const char *country = "United Kingdom";
            entry->country = xstrdup(country);
            const char *genre = "Entertainment";
            if (str_icontains(name, "sport") || str_icontains(name, "espn")) genre = "Sports";
            else if (str_icontains(name, "news") || str_icontains(name, "cnn")) genre = "News/Politics";
            else if (str_icontains(name, "movie") || str_icontains(name, "cinema")) genre = "Movies/Cinema";
            else if (str_icontains(name, "cartoon") || str_icontains(name, "kids")) genre = "Cartoons";
            entry->category = xstrdup(genre);
            entry->detail = xstrdup(country ? country : "Live TV");
            entry->network = xstrdup(channel_network(name));
            const char *logo = json_str(json_get(item, "images"), "logo");
            if (secure_url(logo)) entry->image = xstrdup(logo);
            const char *url = json_str(item, "url");
            if (url && !strncmp(url, GEIL_PLAY, sizeof GEIL_PLAY - 1)) add_source(entry, url);
        }
        job->catalog.count++;
    }
    json_free(root);
    if (!job->sports && !job->cursor[0]) {
        include_supersport_action(&job->catalog);
        ondemand_channels(&job->catalog);
    }
    if (!job->sports && job->playlist) playlist_matches(&job->catalog, job->playlist);
}

static void catalog_done(void *data) {
    CatalogJob *job = data;
    if (vn_screen_release(job->owner)) {
        LiveCatalog *catalog = &job->live->catalogs[job->sports];
        if (job->catalog.state == 2 || !catalog->entries) {
            catalog_clear(catalog);
            *catalog = job->catalog;
            memset(&job->catalog, 0, sizeof job->catalog);
        } else {
            catalog->state = 2;
            if (job->live->active) vn_toast_err("Couldn't refresh live listings");
        }
    }
    catalog_clear(&job->catalog);
    free(job->playlist);
    free(job);
}

static void request_catalog(VnLive *live, VnScreen *owner) {
    LiveCatalog *catalog = &live->catalogs[live->sports];
    if (catalog->state == 1) return;
    CatalogJob *job = calloc(1, sizeof *job);
    if (!job) return;
    job->owner = owner;
    job->live = live;
    job->sports = live->sports;
    job->daddy = live->sports ? 0 : live->daddy;
    snprintf(job->cursor, sizeof job->cursor, "%s", live->cursor);
    if (!live->sports) job->playlist = xstrdup(settings_get("livetv.native_playlist"));
    catalog->state = 1;
    vn_screen_retain(owner);
    jobs_submit_urgent(catalog_work, catalog_done, job);
}

/* SportsBite's public player supplies its HLS URL as a base64 string.
 * Read that value without evaluating the embed's scripts. */
static char *decode_source(const char *body) {
    static const char marker[] = "var source = window.atob(\"";
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const char *begin = strstr(body, marker);
    if (!begin) return NULL;
    begin += sizeof marker - 1;
    const char *end = strchr(begin, '"');
    if (!end || end - begin > 2048) return NULL;
    char *buffer = malloc((size_t)(end - begin) + 1);
    if (!buffer) return NULL;
    unsigned bits = 0;
    int count = 0, n = 0;
    for (const char *p = begin; p < end && *p != '='; p++) {
        const char *symbol = strchr(alphabet, *p);
        if (!symbol) { free(buffer); return NULL; }
        bits = (bits << 6) | (unsigned)(symbol - alphabet);
        count += 6;
        if (count >= 8) {
            count -= 8;
            unsigned char c = (unsigned char)(bits >> count);
            if (c < 33 || c > 126) { free(buffer); return NULL; }
            buffer[n++] = (char)c;
        }
    }
    buffer[n] = 0;
    return buffer;
}

/* Match the full channel name, allowing only quality and feed suffixes. */
static void find_channel_alternates(PlaybackJob *job) {
    if (!job->name || str_icontains(job->name, "SuperSport") || str_icontains(job->name, "South Africa")) return;
    size_t len = strlen(job->name);
    if (len > 3 && !strcasecmp(job->name + len - 3, " UK")) len -= 3;
    char *name = xstrndup(job->name, len);
    char *query = name ? url_encode_component(name, 0) : NULL;
    char *endpoint = query ? str_printf(GEIL_SITE "/live/catalog/live/channels.json?search=%s&filter%%5Bgroup%%5D=United%%20Kingdom", query) : NULL;
    free(query);
    char *body = NULL;
    size_t size = 0;
    int code = endpoint ? http_get(endpoint, NULL, 0, &body, &size, 512 * 1024) : 0;
    free(endpoint);
    JNode *root = code == 200 && body ? json_parse(body, size) : NULL;
    free(body);
    const JNode *items = json_arr(root, "items");
    for (const JNode *item = items ? items->child : NULL; item && job->nsources < SB_MAX_SOURCES; item = item->next) {
        const char *title = json_str(item, "name");
        const char *url = json_str(item, "url");
        if (!title || strncasecmp(title, name, len) || !url || strncmp(url, GEIL_PLAY, sizeof GEIL_PLAY - 1)) continue;
        const char *suffix = title + len;
        if (!strncasecmp(suffix, " HD", 3)) suffix += 3;
        if (*suffix) {
            if (strncmp(suffix, " (", 2)) continue;
            suffix += 2;
            size_t digits = strspn(suffix, "0123456789");
            if (!digits || strcmp(suffix + digits, ")")) continue;
        }
        char *copy = xstrdup(url);
        if (copy) job->sources[job->nsources++] = copy;
    }
    json_free(root);
    free(name);
}

static void playback_work(void *data) {
    PlaybackJob *job = data;
    for (int i = 0; i < job->nsources; i++) {
        const char *source = job->sources[i];
        const char *referer = SB_SITE "/";
        HttpHeader headers[] = { { "User-Agent", sb_agent }, { "Referer", referer } };
        char *body = NULL;
        char *url = NULL;
        if (job->daddy) {
            headers[1].value = referer = DL_SITE "/channel";
            if (direct_url(source)) url = xstrdup(source);
            else {
                job->status = http_get(source, headers, AS_LEN(headers), &body, NULL, 512 * 1024);
                if (job->status == 200 && body) {
                    url = hls_is_playlist(body) ? xstrdup(source) : dl_playlist(body);
                }
                free(body);
                body = NULL;
                headers[1].value = referer = source;
            }
        } else if (!strncmp(source, ON_PLAYER, sizeof ON_PLAYER - 1)) {
            const char *value = strstr(source, "&url=");
            if (!value) value = strstr(source, "?url=");
            if (value) {
                value += 5;
                size_t len = strcspn(value, "&");
                int decoded_len = 0;
                char *decoded = len && len < 8192 ? curl_easy_unescape(NULL, value, (int)len, &decoded_len) : NULL;
                if (secure_url(decoded) && strlen(decoded) == (size_t)decoded_len) url = xstrdup(decoded);
                curl_free(decoded);
            }
            headers[1].value = referer = source;
        } else if (!strncmp(source, GEIL_PLAY, sizeof GEIL_PLAY - 1)) {
            char *encoded = url_encode_component(source, 0);
            char *endpoint = encoded ? str_printf(GEIL_SITE "/live/resolve?url=%s", encoded) : NULL;
            free(encoded);
            size_t len = 0;
            referer = GEIL_SITE "/";
            headers[1].value = referer;
            int status = endpoint ? http_get(endpoint, headers, AS_LEN(headers), &body, &len, 65536) : 0;
            free(endpoint);
            JNode *result = status == 200 && body ? json_parse(body, len) : NULL;
            const char *resolved = json_str(result, "url");
            /* Some GEIL.TO feeds serve HLS over plain HTTP. */
            if (secure_url(resolved) ||
                (resolved && !strncmp(resolved, "http://", 7) && resolved[7] &&
                 !strpbrk(resolved, " \t\r\n\"<>")))
                url = xstrdup(resolved);
            json_free(result);
            free(body);
            body = NULL;
        } else if (direct_url(source)) {
            url = xstrdup(source);
        } else if (sports_embed(source)) {
            int code = http_get(source, headers, AS_LEN(headers), &body, NULL, 384 * 1024);
            char *decoded = code == 200 && body ? decode_source(body) : NULL;
            free(body);
            body = NULL;
            if (decoded && !strncmp(decoded, "/k/", 3) && !strpbrk(decoded, "?#\\"))
                url = hls_resolve(source, decoded);
            free(decoded);
            referer = source;
            headers[1].value = referer;
        }
        if (!url) continue;
        int code = http_get(url, headers, AS_LEN(headers), &body, NULL, 256 * 1024);
        if (code == 403 && !job->tried_alternates && !strncmp(source, ON_PLAYER, sizeof ON_PLAYER - 1)) {
            job->tried_alternates = 1;
            /* Release rejected embeds so alternatives have room in the bounded list. */
            for (int j = 0; j <= i; j++) free(job->sources[j]);
            job->nsources -= i + 1;
            memmove(job->sources, job->sources + i + 1, job->nsources * sizeof *job->sources);
            i = -1;
            find_channel_alternates(job);
        }
        job->status = code;
        int is_hls = code == 200 && body && hls_is_playlist(body);
        free(body);
        if (is_hls) {
            job->url = direct_url(url) ? xstrdup(url) : str_printf("%s#format=m3u8", url);
            job->referer = xstrdup(referer);
            free(url);
            return;
        }
        free(url);
    }
}

/* Stable IDs are the built-in channel names. Never persist resolved URLs. */
typedef struct { unsigned plays, recent; int saved, health, slow, delay; } ChannelState;
#define CHANNEL_COUNT (AS_LEN(channels) + AS_LEN(cric_feeds))
static const char *channel_name(size_t i) {
    return i < AS_LEN(channels) ? channels[i].name : cric_feeds[i-AS_LEN(channels)].name;
}

static ChannelState read_channel_state(const char *name) {
    ChannelState result = { .delay = !strcmp(name, "MovieSphere UK") ? 100 : 0 };
    const char *p = settings_get("live.history");
    size_t len = strlen(name);
    while (p && *p) {
        if (!strncmp(p, name, len) && p[len] == '|') {
            /* Old rows have no delay. Never read a digit from the next name. */
            char fields[96];
            size_t bytes = strcspn(p + len + 1, "\n");
            if (bytes >= sizeof fields) break;
            memcpy(fields, p + len + 1, bytes);
            fields[bytes] = 0;
            sscanf(fields, "%u %u %d %d %d %d", &result.plays, &result.recent,
                   &result.saved, &result.health, &result.slow, &result.delay);
            break;
        }
        p = strchr(p, '\n');
        if (p) ++p;
    }
    return result;
}

/* Avoid reparsing settings on every animation frame. */
static ChannelState channel_cache[CHANNEL_COUNT];
static int channel_cached;
static ChannelState channel_state(const char *name) {
    if (!channel_cached) {
        for (size_t i = 0; i < CHANNEL_COUNT; i++)
            channel_cache[i] = read_channel_state(channel_name(i));
        channel_cached = 1;
    }
    for (size_t i = 0; name && i < CHANNEL_COUNT; i++)
        if (!strcmp(name, channel_name(i))) return channel_cache[i];
    return (ChannelState){0};
}
static void channel_write(const char *name, ChannelState state) {
    const char *old = settings_get("live.history");
    char *buf = calloc(CHANNEL_COUNT, 128);
    if (!buf) return;
    size_t used = 0;
    int n = snprintf(buf, 128, "%s|%u %u %d %d %d %d\n", name, state.plays,
                     state.recent, state.saved, state.health, state.slow, state.delay);
    if (n <= 0 || n >= 128) { free(buf); return; }
    used = (size_t)n;
    while (old && *old) {
        const char *end = strchr(old, '\n');
        if (!end) break;
        size_t len = (size_t)(end-old)+1;
        if ((strncmp(old, name, strlen(name)) || old[strlen(name)] != '|') &&
            used + len < CHANNEL_COUNT * 128) {
            memcpy(buf + used, old, len);
            used += len;
        }
        old = end+1;
    }
    settings_set("live.history", buf);
    channel_cached = 0;
    free(buf);
}

int vn_channel_delay(const char *name) { return AS_CLAMP(channel_state(name).delay, -500, 500); }
void vn_channel_set_delay(const char *name, int delay) {
    ChannelState state = channel_state(name);
    state.delay = delay;
    channel_write(name, state);
}
int vn_channel_saved(const char *name) { return channel_state(name).saved; }
int vn_channel_limit(const char *name) { return channel_state(name).slow ? 480 : 0; }
void vn_channel_favourite(const char *name) {
    ChannelState state = channel_state(name);
    state.saved = !state.saved;
    channel_write(name, state);
    vn_toast(state.saved ? "Channel saved" : "Channel removed from favourites");
}
void vn_channel_result(const char *name, int success, int struggling) {
    ChannelState state = channel_state(name);
    state.health = success ? 1 : -1;
    if (success) {
        state.plays++;
        state.recent = (unsigned)time(NULL);
        if (struggling) state.slow = 1;
        const char *quality = settings_get("livetv.quality");
        if (!struggling && quality && atoi(quality) == 720 && !vn_setting_on("player.saver",0))
            state.slow = 0;
    }
    channel_write(name, state);
}

/* A snapshot of the filtered local channels survives list refreshes. */
static void play_channels(const int *ids, int count, int selected, int sports) {
    if (!count || selected < 0 || selected >= count) return;
    Stream *items = calloc((size_t)count, sizeof *items);
    if (!items) { vn_toast_err("Insufficient memory for channel list"); return; }
    const char *quality = settings_get("livetv.quality");
    for (int k = 0; k < count; k++) {
        size_t i = (size_t)(-1-ids[k]);
        int shared = i >= AS_LEN(channels);
        size_t j = shared ? i-AS_LEN(channels) : i;
        items[k] = (Stream){ .name = (char *)channel_name(i),
            .url = (char *)(shared ? cric_feeds[j].url : channels[j].url),
            .addon_name = (char *)(shared ? "Public sports" : channels[j].provider),
            .compat = COMPAT_LIKELY, .fixed_height = quality ? -atoi(quality) : 0 };
    }
    StreamList list = { .items = items, .count = count };
    PlayCtx ctx = { .name = items[selected].name, .direct_provider = 1,
                    .live_tv = 1, .channel_ring = sports ? 2 : 1 };
    VnScreen *screen = scr_player_create(&list, selected, &ctx);
    free(items);
    if (screen) vn_push(screen);
    else vn_toast_err("Could not start channel player");
}

void vn_resume_channel(int sports) {
    const char *name = settings_get(sports ? "livetv.last_sport" : "livetv.last_channel");
    int ids[CHANNEL_COUNT], n = 0, selected = -1;
    for (size_t i = 0; i < CHANNEL_COUNT; i++) {
        if (i >= AS_LEN(channels) && !cric_feeds[i-AS_LEN(channels)].live_sports) continue;
        if (i < AS_LEN(channels) && ((!channels[i].sports && sports) ||
            !strcmp(channels[i].provider, "iptv-org"))) continue;
        if (name && !strcmp(name, channel_name(i))) selected = n;
        ids[n++] = -(int)i-1;
    }
    if (selected >= 0) play_channels(ids, n, selected, sports);
    else vn_toast("Play a direct channel first");
}

static void play_live(const char *name, const char *url, const char *provider, const char *referer) {
    char *names[] = { "Referer", "User-Agent" };
    char *values[] = { (char *)referer, (char *)sb_agent };
    const char *quality = settings_get("livetv.quality");
    Stream stream = {
        .fixed_height = quality ? -atoi(quality) : 0,
        .addon_name = (char *)provider, .name = (char *)name, .url = (char *)url,
        .compat = COMPAT_LIKELY, .hdr_names = names, .hdr_values = values, .nhdr = referer ? 2 : 0,
    };
    StreamList streams = { .items = &stream, .count = 1 };
    PlayCtx ctx = { .name = (char *)name, .direct_provider = 1, .live_tv = 1 };
    vn_push(scr_player_create(&streams, 0, &ctx));
}

static void playback_done(void *data) {
    PlaybackJob *job = data;
    if (vn_screen_release(job->owner)) {
        job->live->opening = 0;
        if (job->live->active && job->selection == job->live->selection && vn_top() == job->owner) {
            if (job->url && job->referer) play_live(job->name, job->url, job->daddy ? "DaddyLive" : job->live->sports ? "SportsBite" : !strncmp(job->referer, ON_PLAYER, sizeof ON_PLAYER - 1) ? "OnDemand" : "GEIL.TO", job->referer);
            else if (job->status >= 400 && job->status <= 599) {
                char message[80];
                snprintf(message, sizeof message, "Stream server returned HTTP %d", job->status);
                vn_toast_err(message);
            } else vn_toast_err(job->daddy ? "DaddyLive returned no direct HLS playlist" : "No playable live stream found");
        }
    }
    for (int i = 0; i < job->nsources; i++) free(job->sources[i]);
    free(job->name);
    free(job->url);
    free(job->referer);
    free(job);
}

static void request_playback(VnLive *live, VnScreen *owner, const LiveEntry *entry) {
    if (live->opening) return;
    if (!entry->nsources) {
        vn_toast(entry->browser_only ? "No native stream is available for this channel" : "No live stream for this event yet");
        return;
    }
    PlaybackJob *job = calloc(1, sizeof *job);
    if (!job) return;
    job->owner = owner;
    job->live = live;
    job->selection = live->selection;
    job->daddy = !live->sports && live->daddy;
    job->name = xstrdup(entry->name);
    for (int i = 0; i < entry->nsources; i++) {
        char *url = xstrdup(entry->sources[i]);
        if (url) job->sources[job->nsources++] = url;
    }
    live->opening = 1;
    vn_screen_retain(owner);
    jobs_submit_urgent(playback_work, playback_done, job);
}

typedef struct {
    VnLive *live;
    VnScreen *owner;
    unsigned selection;
    char *channel, *url;
    char *rows[24];
    int count, loaded;
    uint64_t expires;
} GuideJob;

static uint64_t guide_time(const char *value) {
    if (!value || strlen(value) < 14) return 0;
    char date[11], time[6];
    snprintf(date, sizeof date, "%.4s-%.2s-%.2s", value, value + 4, value + 6);
    snprintf(time, sizeof time, "%.2s:%.2s", value + 8, value + 10);
    uint64_t result = parse_kickoff_utc(date, time);
    int hour, min;
    char sign;
    if (result && sscanf(value + 14, " %c%2d%2d", &sign, &hour, &min) == 3 &&
        (sign == '+' || sign == '-') && hour < 24 && min < 60) {
        uint64_t offset = (uint64_t)(hour * 60 + min) * 60000;
        result = sign == '+' ? result - offset : result + offset;
    }
    return result;
}

static void guide_work(void *data) {
    GuideJob *job = data;
    char *body = NULL;
    int status = http_get(job->url, NULL, 0, &body, NULL, 8 * 1024 * 1024);
    if (status != 200 || !body || !strstr(body, "<tv")) { free(body); return; }
    job->loaded = 1;
    const char *guide_name = job->channel;
    if (!strcmp(job->url, "https://www.open-epg.com/files/southafrica.xml") &&
        !strcasecmp(job->channel, "BBC News")) guide_name = "BBC World News.za";
    char *id = NULL;
    for (const char *p = body, *end; (p = strstr(p, "<channel ")) && (end = strstr(p, "</channel>")); p = end + 10) {
        XNode *root = xml_parse(p, (size_t)(end + 10 - p));
        XNode *channel = xml_child(root, "channel");
        for (XNode *name = xml_child(channel, "display-name"); name; name = xml_next(name, "display-name")) {
            if (name->text && !strcasecmp(name->text, guide_name)) {
                id = xstrdup(xml_attr(channel, "id"));
                break;
            }
        }
        xml_free(root);
        if (id) break;
    }
    uint64_t now = (uint64_t)time(NULL) * 1000;
    int next = 0;
    job->expires = now + 300000;
    for (const char *p = body, *end; id && job->count < (int)AS_LEN(job->rows) &&
         (p = strstr(p, "<programme ")) && (end = strstr(p, "</programme>")); p = end + 12) {
        const char *tag_end = strchr(p, '>');
        if (!tag_end || tag_end > end) continue;
        const char *at = strstr(p, "channel=");
        if (!at || tag_end - at < 9 || (at[8] != '"' && at[8] != 39)) continue;
        size_t id_len = strlen(id);
        if ((size_t)(tag_end - at) < 10 + id_len || strncmp(at + 9, id, id_len) || at[9 + id_len] != at[8]) continue;
        XNode *root = xml_parse(p, (size_t)(end + 12 - p));
        XNode *programme = xml_child(root, "programme");
        uint64_t start = guide_time(xml_attr(programme, "start"));
        uint64_t stop = guide_time(xml_attr(programme, "stop"));
        const char *title = xml_child_text(programme, "title");
        if (title && start && stop > now && start < now + 86400000) {
            char local[24];
            format_time_tz(local, sizeof local, start, TZ_SAST, 0);
            uint64_t boundary = start <= now ? stop : start;
            if (boundary < job->expires) job->expires = boundary;
            const char *tag = start <= now ? "On now · " : !next++ ? "Next · " : "";
            char *row = str_printf("%s · %s%s", local, tag, title);
            if (row) job->rows[job->count++] = row;
        }
        xml_free(root);
    }
    free(id);
    free(body);
}

static void guide_done(void *data) {
    GuideJob *job = data;
    if (vn_screen_release(job->owner)) {
        job->live->opening = 0;
        if (job->live->active && job->selection == job->live->selection && vn_top() == job->owner) {
            if (job->count) {
                VnLive *live = job->live;
                free(live->guide_url); free(live->guide_channel);
                for (int i = 0; i < live->guide_count; i++) free(live->guide_rows[i]);
                live->guide_url = job->url; job->url = NULL;
                live->guide_channel = job->channel; job->channel = NULL;
                live->guide_expires = job->expires;
                live->guide_count = job->count;
                for (int i = 0; i < job->count; i++) live->guide_rows[i] = job->rows[i];
                job->count = 0;
                vn_choice_open(&live->options, live->guide_channel, (const char *const *)live->guide_rows, live->guide_count, 0, 5);
            } else vn_toast(job->loaded ? "No matching programmes in this XMLTV guide" : "Couldn't load the XMLTV guide");
        }
    }
    for (int i = 0; i < job->count; i++) free(job->rows[i]);
    free(job->channel);
    free(job->url);
    free(job);
}

static void request_guide(VnLive *live, VnScreen *owner, const char *channel) {
    const char *url = settings_get("livetv.xmltv");
    if (!url || !*url) url = "https://www.open-epg.com/files/southafrica.xml";
    if (live->guide_count && (uint64_t)time(NULL)*1000 < live->guide_expires &&
        !strcmp(live->guide_url, url) && !strcmp(live->guide_channel, channel)) {
        vn_choice_open(&live->options, channel, (const char *const *)live->guide_rows, live->guide_count, 0, 5);
        return;
    }
    GuideJob *job = calloc(1, sizeof *job);
    if (!job) return;
    job->url = xstrdup(url);
    job->channel = xstrdup(channel);
    if (!job->url || !job->channel) { free(job->url); free(job->channel); free(job); return; }
    job->live = live;
    job->owner = owner;
    job->selection = live->selection;
    live->opening = 1;
    vn_screen_retain(owner);
    jobs_submit_urgent(guide_work, guide_done, job);
}

static void native_playlist_changed(const char *value, void *data) {
    (void)data;
    if (value && (!*value || secure_url(value))) {
        settings_set("livetv.native_playlist", value);
        vn_toast("Press Square to reload channels");
    }
}

static void guide_url_changed(const char *value, void *data) {
    (void)data;
    if (value && (!*value || secure_url(value))) settings_set("livetv.xmltv", value);
}

static void live_search(const char *query, void *data) {
    VnLive *live = data;
    if (!query) return;
    snprintf(live->query, sizeof live->query, "%s", query);
    live->list = (AsList){0};
    live->grid = (AsGrid){0};
}

void vn_live_tab(VnLive **slot, VnScreen *owner, bool input) {
    if (!*slot) {
        *slot = calloc(1, sizeof **slot);
        if (*slot) {
            (*slot)->native_only = 1;
            const char *mode = settings_get("livetv.direct_only");
            (*slot)->direct_only = mode && !strcmp(mode, "1");
        }
    }
    VnLive *live = *slot;
    if (!live) return;
    live->active = 1;
    AsRect area = as_frame_body();
    AsRect bar = as_cut_top(&area, AS_H_CHIP);
    const char *const categories[] = { "Channels", "Sports" };
    int selected = as_tabs(as_id("vn.live.category"), bar, categories, AS_LEN(categories), live->sports);
    if (input && selected >= 0 && selected != live->sports) {
        live->sports = selected;
        live->list = (AsList){0};
        live->query[0] = 0;
        live->category[0] = 0;
        live->grid = (AsGrid){0};
        live->selection++;
    }
    LiveCatalog local = { .state = 2 };
    LiveCatalog *catalog = live->direct_only ? &local : &live->catalogs[live->sports];
    const char *layout_key = live->sports ? "livetv.sports.layout" : "livetv.channels.layout";
    const char *layout = settings_get(layout_key);
    int grid = (!layout || strcmp(layout, "list")) && !(live->guide && !live->sports);
    if (input && as_pressed(AS_SELECT) && !live->options.open) {
        const char *opts[] = { grid ? "List layout" : "Picture grid", "Category filter",
            live->sports ? (live->direct_only ? "Search sports channels" : "Live Now / Upcoming") : "Channel Guide",
            "Quality: Auto", "Force up to 480p", "Force up to 720p",
            live->sports ? "Switch to Channels" : "Switch to Sports",
            live->direct_only ? "Show full catalogue" : "Direct channels only",
            "My channels", "Country filter", "Network filter", "XMLTV guide URL", "Native M3U playlist URL", live->native_only ? "Show all channels" : "Show native sources only", "Channel provider", "First channel page", "Next channel page" };
        vn_choice_open(&live->options, "Live TV options", opts, live->sports ? 9 : live->direct_only ? 12 : live->daddy ? 15 : AS_LEN(opts) - !catalog->next_cursor[0], 0, 0);
    }
    if (live->options.open) input = false;
    int square = input && !live->opening && as_pressed(AS_SQUARE);
    if (!live->direct_only && (!catalog->state || square)) request_catalog(live, owner);
    const char *last_key = live->sports ? "livetv.last_sport" : "livetv.last_channel";
    int replay = live->direct_only && square;
    const char *last = replay ? settings_get(last_key) : NULL;
    if (input && as_pressed(AS_TRIANGLE)) vn_text_open("Search Live TV", live->query, 0, live_search, live);
    if (!live->sports) {
        const char *const genres[] = { "All", "Cartoons", "Entertainment", "Movies / Cinema", "News / Politics", "Sports" };
        const char *const keys[] = { "", "Cartoons", "Entertainment", "Movies/Cinema", "News/Politics", "Sports" };
        int active = 0;
        for (int i = 1; i < 6; i++) if (!strcmp(keys[i], live->category)) active = i;
        int picked = as_tabs(as_id("vn.live.genres"), as_cut_top(&area, AS_H_CHIP), genres, AS_LEN(genres), active);
        if (input && picked >= 0) {
            snprintf(live->category, sizeof live->category, "%s", keys[picked]);
            live->list = (AsList){0};
            live->grid = (AsGrid){0};
        }
    }
    if (live->sports && !live->direct_only) {
        const char *const event_tabs[] = { "All Events", "Live Now", "Upcoming Events" };
        AsRect event_bar = as_cut_top(&area, AS_H_CHIP);
        int event = as_tabs(as_id("vn.live.events"), event_bar, event_tabs, AS_LEN(event_tabs), live->event_filter);
        if (input && event >= 0 && event != live->event_filter) {
            live->event_filter = event;
            live->grid = (AsGrid){0};
            live->list = (AsList){0};
        }
    }
    AsRect info = as_cut_top(&area, AS_U(4));
    if (live->direct_only || live->opening || catalog->events_only || catalog->state != 2 || live->query[0] || (live->guide && !live->sports))
        as_txt_fit(AS_T_META, live->opening ? "Opening…" :
                   catalog->state == 1 ? "Loading live listings…" :
                   catalog->state < 0 && !live->sports && live->daddy == M3U_PROVIDER ? "Set Native M3U playlist URL in Select or add channels.m3u to ux0:/data/NuvioVita/" :
                   catalog->state < 0 ? "Remote listings unavailable · Square to retry" :
                   live->query[0] ? live->query : live->direct_only && (!live->guide || live->sports) ? (live->shelf == 1 ? "Favourites" : live->shelf == 2 ? "Recently watched" : live->shelf == 3 ? "Most watched" : "Direct channels · Select for options") : catalog->events_only ? "DaddyLive · Channel list unavailable · Showing live events" : "Channel guide · Select a channel for programmes",
                   info.x, as_cy(info), info.w, TH->text2, AS_AL_LEFT);
    size_t capacity = AS_LEN(channels) + AS_LEN(cric_feeds) + (size_t)catalog->count;
    /* Reuse the visible list instead of allocating three arrays per frame. */
    if (capacity > live->capacity) {
        free(live->rows); free(live->indices); free(live->cards);
        live->rows = calloc(capacity, sizeof *live->rows);
        live->indices = calloc(capacity, sizeof *live->indices);
        live->cards = NULL;
        live->capacity = live->rows && live->indices ? capacity : 0;
        if (!live->capacity) return;
    }
    if (grid && !live->cards) live->cards = calloc(capacity, sizeof *live->cards);
    AsRowSpec *rows = live->rows;
    int *indices = live->indices;
    MetaPreview *cards = grid ? live->cards : NULL;
    unsigned rank[CHANNEL_COUNT];
    int n = 0;
    /* Negative row IDs are local feeds. Keep the original URL and logo
       together so the list, grid and player use the same source. */
    for (size_t i = 0; i < AS_LEN(channels) + AS_LEN(cric_feeds); i++) {
        int shared = i >= AS_LEN(channels);
        size_t j = shared ? i - AS_LEN(channels) : i;
        if (shared && !cric_feeds[j].live_sports) continue;
        int sport = shared || channels[j].sports;
        const char *name = shared ? cric_feeds[j].name : channels[j].name;
        const char *provider = shared ? "Public sports" : channels[j].provider;
        const char *logo = shared ? cric_feeds[j].logo : channels[j].logo;
        if (live->direct_only && !strcmp(provider, "iptv-org")) continue;
        const char *genre = sport ? "Sports" : channels[j].genre ? channels[j].genre : "Entertainment";
        const char *country = !strcmp(provider, "Freevision") ? "South Africa" :
                              !strcmp(provider, "United Kingdom") ? provider : "International";
        if (live->sports) {
            if (!sport || live->event_filter == 2 ||
                (live->category[0] && strcmp(live->category, "Sports"))) continue;
        } else {
            if ((!live->direct_only && live->daddy) || (live->category[0] && strcmp(live->category, genre)) ||
                (live->country[0] && strcmp(live->country, country)) ||
                (live->network[0] && strcmp(live->network, provider))) continue;
        }
        if (!str_icontains(name, live->query) && !str_icontains(provider, live->query)) continue;
        ChannelState state = channel_state(name);
        if ((live->shelf == 1 && !state.saved) || (live->shelf >= 2 && !state.plays)) continue;
        unsigned score = live->shelf == 2 ? state.recent : live->shelf == 3 ? state.plays : 0;
        int pos = n++;
        while (pos && rank[pos-1] < score) {
            rank[pos] = rank[pos-1];
            indices[pos] = indices[pos-1];
            rows[pos] = rows[pos-1];
            if (cards) cards[pos] = cards[pos-1];
            --pos;
        }
        const char *badge = state.health < 0 ? "Failed" : state.saved ? "Favourite" : state.health ? "Played" : NULL;
        rank[pos] = score;
        rows[pos] = (AsRowSpec){ as_icon_film, name, provider, badge, AS_ACC_CHEVRON };
        if (cards) cards[pos] = (MetaPreview){ .name = (char *)name, .poster = (char *)logo, .type = (char *)(badge ? badge : genre) };
        indices[pos] = -(int)i - 1;
    }
    int local_count = n;
    if (last) {
        for (int k = 0; k < n; k++) if (!strcmp(last, channel_name(-indices[k]-1))) {
            play_channels(indices, n, k, live->sports);
            return;
        }
        for (size_t k = 0; k < CHANNEL_COUNT; k++) if (!strcmp(last, channel_name(k))) {
            int id = -(int)k-1;
            play_channels(&id, 1, 0, live->sports);
            return;
        }
    }
    for (int i = 0; i < catalog->count; i++) {
        const LiveEntry *entry = &catalog->entries[i];
        if (!live->sports && live->native_only && !live->guide && !entry->nsources) continue;
        if (!live->sports && live->country[0] && (!entry->country || strcmp(live->country, entry->country))) continue;
        if (!live->sports && live->network[0] && (!entry->network || strcmp(live->network, entry->network))) continue;
        if (live->category[0] && (!entry->category || strcmp(live->category, entry->category))) continue;
        if (live->sports && ((live->event_filter == 1 && !entry->live_now) ||
                             (live->event_filter == 2 && !entry->upcoming))) continue;
        if (!str_icontains(entry->name, live->query) && !str_icontains(entry->detail, live->query)) continue;
        rows[n] = (AsRowSpec){ as_icon_film, entry->name, entry->detail, live->sports ? "SportsBite" : live->daddy == M3U_PROVIDER ? "M3U" : live->daddy ? "DaddyLive" : entry->nsources && !strncmp(entry->sources[0], ON_PLAYER, sizeof ON_PLAYER - 1) ? "OnDemand" : "GEIL.TO", entry->nsources ? AS_ACC_CHEVRON : AS_ACC_NONE };
        if (cards) cards[n] = (MetaPreview){ .name = entry->name, .poster = entry->image, .type = entry->detail };
        indices[n++] = i;
    }
    if (replay) vn_toast("Choose a direct channel first");
    if (!n) as_empty(area, as_icon_film, "No matching channels or events", NULL, AS_NO_BTN, NULL);
    int row = n && cards ? vn_poster_grid(as_id("vn.live.grid"), area, cards, n, &live->grid, input, 6, NULL) : n ? vn_list(as_id("vn.live.channels"), area, rows, n, &live->list, input, NULL) : -1;
    if (input && row >= 0 && row < n && !live->opening) {
        int index = indices[row];
        if (index < 0) {
            size_t i = (size_t)(-index - 1);
            int shared = i >= AS_LEN(channels);
            size_t j = shared ? i - AS_LEN(channels) : i;
            const char *name = shared ? cric_feeds[j].name : channels[j].name;
            if (live->guide && !live->sports) request_guide(live, owner, name);
            else play_channels(indices, local_count, row, live->sports);
        } else {
            if (live->guide && !live->sports) request_guide(live, owner, catalog->entries[index].name);
            else if (!live->sports && live->daddy == M3U_PROVIDER)
                play_live(catalog->entries[index].name, catalog->entries[index].sources[0], "M3U", NULL);
            else request_playback(live, owner, &catalog->entries[index]);
        }
    }
    int action = vn_choice_frame(&live->options);
    if (action < 0 || live->options.tag == 5) return;
    if (live->options.tag == 0 && action == 8) {
        const char *views[] = { "All direct channels", "Favourites", "Recently watched", "Most watched" };
        vn_choice_open(&live->options, "My channels", views, AS_LEN(views), live->shelf, 7);
        return;
    }
    if (live->options.tag == 7 || (live->options.tag == 0 && action == 7)) {
        live->shelf = live->options.tag == 7 ? action : 0;
        live->direct_only = live->options.tag == 7 || !live->direct_only;
        settings_set("livetv.direct_only", live->direct_only ? "1" : "0");
        live->query[0] = live->category[0] = live->country[0] = live->network[0] = 0;
        live->event_filter = live->guide = 0;
        live->selection++;
        live->grid = (AsGrid){0};
        live->list = (AsList){0};
        return;
    }
    /* Keep submenu indices independent of the new main menu item. */
    if (live->options.tag == 0 && action > 8) action -= 2;
    if (live->options.tag == 6) {
        if (catalog->state == 1 || action >= (int)AS_LEN(channel_providers)) return;
        live->daddy = channel_providers[action];
        live->query[0] = live->category[0] = live->country[0] = live->network[0] = live->cursor[0] = 0;
        live->selection++;
        catalog_clear(catalog);
        request_catalog(live, owner);
    } else if (live->options.tag == 1) {
        snprintf(live->category, sizeof live->category, "%s", action ? live->options.opts[action] : "");
    } else if (live->options.tag == 3 || live->options.tag == 4) {
        char *filter = live->options.tag == 3 ? live->country : live->network;
        snprintf(filter, 64, "%s", action ? live->options.opts[action] : "");
    } else if (live->options.tag == 2) {
        live->event_filter = action;
    } else if (action == 0) {
        live->guide = 0;
        settings_set(layout_key, grid ? "list" : "grid");
    } else if (action == 1 || action == 7 || action == 8) {
        const char *categories[64] = { action == 7 ? "All countries" : action == 8 ? "All networks" : "All categories" };
        int count = 1;
        if (live->sports) categories[count++] = "Sports";
        else if (live->direct_only || !live->daddy) {
            if (action == 7) {
                categories[count++] = "South Africa";
                categories[count++] = "United Kingdom";
                categories[count++] = "International";
            }
            else if (action == 8) {
                categories[count++] = "Freevision";
                categories[count++] = "United Kingdom";
                categories[count++] = "International";
                categories[count++] = "beIN SPORTS XTRA";
                categories[count++] = "Public sports";
                if (!live->direct_only) categories[count++] = "iptv-org";
            } else {
                categories[count++] = "Cartoons";
                categories[count++] = "News/Politics";
                categories[count++] = "Movies/Cinema";
                categories[count++] = "Entertainment";
                categories[count++] = "Sports";
            }
        }
        for (int i = 0; i < catalog->count && count < 64; i++) {
            const LiveEntry *entry = &catalog->entries[i];
            const char *category = action == 7 ? entry->country : action == 8 ? entry->network : entry->category;
            if (!category || !*category) continue;
            int j = 1;
            while (j < count && strcmp(categories[j], category)) j++;
            if (j == count) categories[count++] = category;
        }
        vn_choice_open(&live->options, action == 7 ? "Country" : action == 8 ? "Network" : "Category",
                       categories, count, 0, action == 7 ? 3 : action == 8 ? 4 : 1);
    } else if (action == 2) {
        if (live->sports && live->direct_only) vn_text_open("Search sports channels", live->query, 0, live_search, live);
        else if (live->sports) {
            const char *statuses[] = { "All Events", "Live Now", "Upcoming Events" };
            vn_choice_open(&live->options, "Events", statuses, AS_LEN(statuses), live->event_filter, 2);
        } else live->guide = !live->guide;
    } else if (action == 12) {
        const char *providers[] = {"GEIL.TO + OnDemand", "My M3U playlist", "DaddyLive List 19", "DaddyLive List 14",
            "DaddyLive List 4", "DaddyLive List 8", "DaddyLive List 10", "DaddyLive List 7", "DaddyLive List 9"};
        if (catalog->state == 1) vn_toast("Wait for channels to finish loading");
        else vn_choice_open(&live->options, "Channel provider", providers, AS_LEN(providers), 0, 6);
    } else if (action == 13 || action == 14) {
        if (catalog->state != 1) {
            snprintf(live->cursor, sizeof live->cursor, "%s", action == 14 ? catalog->next_cursor : "");
            request_catalog(live, owner);
        }
    } else if (action == 11) {
        live->native_only = !live->native_only;
    } else if (action == 10) {
        const char *url = settings_get("livetv.native_playlist");
        vn_text_open("Native M3U playlist URL (HTTPS)", url ? url : "", 0, native_playlist_changed, NULL);
    } else if (action == 9) {
        vn_text_open("XMLTV guide URL (HTTPS)", settings_get("livetv.xmltv"), 0, guide_url_changed, NULL);
    } else if (action == 6) {
        live->sports = !live->sports;
        live->query[0] = live->category[0] = 0;
        live->selection++;
    } else {
        settings_set("livetv.quality", action == 3 ? "0" : action == 4 ? "480" : "720");
    }
    live->grid = (AsGrid){0};
    live->list = (AsList){0};
}


void vn_cricfy_tab(VnLive **slot, bool input) {
    if (!*slot) {
        *slot = calloc(1, sizeof **slot);
        if (!*slot) return;
        const char *layout = settings_get("cricfy.layout");
        (*slot)->cric_list = layout && !strcmp(layout, "list");
    }
    VnLive *live = *slot;
    if (input && as_pressed(AS_SELECT) && !live->options.open)
        vn_choice_open(&live->options, "CricFy categories", cric_groups,
                       AS_LEN(cric_groups), live->cric_category, 0);
    if (live->options.open) input = false;
    if (input && as_pressed(AS_TRIANGLE))
        vn_text_open("Search CricFy", live->query, 0, live_search, live);
    if (input && as_pressed(AS_SQUARE)) {
        live->cric_list = !live->cric_list;
        settings_set("cricfy.layout", live->cric_list ? "list" : "grid");
    }

    int indices[AS_LEN(cric_feeds)], n = 0;
    /* Only the active layout needs scratch storage on the UI thread. */
    static union {
        AsRowSpec rows[AS_LEN(cric_feeds)];
        MetaPreview cards[AS_LEN(cric_feeds)];
    } view;
    for (size_t i = 0; i < AS_LEN(cric_feeds); i++) {
        unsigned mask = cric_feeds[i].groups;
        if (live->cric_category && !(mask & (1u << live->cric_category))) continue;
        if (!str_icontains(cric_feeds[i].name, live->query)) continue;
        int group = live->cric_category;
        if (!group) {
            for (int j = 1; j < (int)AS_LEN(cric_groups); j++)
                if (mask & (1u << j)) { group = j; break; }
        }
        indices[n] = (int)i;
        if (live->cric_list)
            view.rows[n] = (AsRowSpec){ as_icon_film, cric_feeds[i].name, cric_groups[group], NULL, AS_ACC_CHEVRON };
        else
            view.cards[n] = (MetaPreview){ .name = cric_feeds[i].name, .poster = cric_feeds[i].logo, .type = (char *)cric_groups[group] };
        n++;
    }
    AsRect area = as_frame_body();
    AsRect bar = as_cut_top(&area, AS_H_CHIP);
    char title[224];
    snprintf(title, sizeof title, "%s · %d public feeds%s%s", cric_groups[live->cric_category],
             n, live->query[0] ? " · Search: " : "", live->query);
    as_txt_fit(AS_T_META, title, bar.x, as_cy(bar), bar.w, TH->text2, AS_AL_LEFT);
    int row = -1;
    if (!n) as_empty(area, as_icon_film, "No matching channels", "Triangle to change search", AS_NO_BTN, NULL);
    else if (live->cric_list)
        row = vn_list(as_id("vn.cricfy.list"), area, view.rows, n, &live->list, input, NULL);
    else
        row = vn_poster_grid(as_id("vn.cricfy.grid"), area, view.cards, n, &live->grid, input, 6, NULL);
    if (input && row >= 0 && row < n) {
        int i = indices[row];
        play_live(cric_feeds[i].name, cric_feeds[i].url, "CricFy · Public feed", NULL);
    }
    int action = vn_choice_frame(&live->options);
    if (action >= 0 && action < (int)AS_LEN(cric_groups) && action != live->cric_category) {
        live->cric_category = action;
        live_search("", live);
    }
}
