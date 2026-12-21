#include "vn.h"
#include "jobs.h"
#include "net.h"
#include "dash.h"
#include "fmp4.h"
#include "json.h"

#include <ctype.h>
#include <curl/curl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

enum { MOVIE, SERIES, ANIME, CARTOONS, CATEGORY_COUNT };
enum { CATALOG, TITLE, SEASON, LINKS };
enum { MENU_LAYOUT, MENU_FILTER, MENU_SORT };
enum { FILTER_ALL, FILTER_ARTWORK, FILTER_2020, FILTER_2010, FILTER_OLDER };
enum { SORT_PROVIDER, SORT_AZ, SORT_ZA, SORT_NEW, SORT_OLD };
#define PAGE_LIMIT 180
#define HTML_LIMIT (2 * 1024 * 1024)

static const char *const categories[] = { "Movies", "Series", "Anime", "Cartoons" };
static const char *const alpha_routes[][2] = {
    { "https://newtoxic.com/movies/", "https://ratedwap.com/movies/" },
    { "https://newtoxic.com/TV_Series/", "https://ratedwap.com/TV_Series/" },
    { "https://newtoxic.com/anime/", "https://ratedwap.com/anime/" },
    { "https://newtoxic.com/TV_Series/cartoons/", "https://ratedwap.com/TV_Series/cartoons/" }
};

typedef struct {
    char *url, *label, *poster, *referer;
    int mode, media, generated_label;
} MovieLink;

typedef struct {
    CURLSH *cookies;
    pthread_mutex_t mutex;
    int refs, alpha;
} MovieSession;

typedef struct {
    VnScreen base;
    MovieSession *session;
    AsList list;
    AsGrid grid;
    VnChoice layouts;
    int category, mode, loading, status, count;
    int filter, sort;
    int visible[PAGE_LIMIT], visible_count, results_changed;
    char *label, *url, *parent, *title, *query, *poster;
    char imdb[16];
    MovieLink links[PAGE_LIMIT];
} MoviePage;

typedef struct {
    MoviePage *page;
    int status, count, resolved_media;
    char *base_url;
    char imdb[16];
    MovieLink links[PAGE_LIMIT];
} MovieJob;

static const char *authority_end(const char *url) {
    const char *host = url + 8;
    return host + strcspn(host, "/?#");
}

int vn_fmovies_alpha_mode(void) {
    return 1;
}

static int alpha_provider(const MoviePage *page) {
    return page->session->alpha || page->category == ANIME || page->category == CARTOONS;
}

static int provider_host(const MoviePage *page, const char *url) {
    static const char *const domains[] = { "newtoxic.com", "ratedwap.com" };
    if (!alpha_provider(page)) return 0;
    if (!str_starts_with(url, "https://")) return 0;
    const char *end = authority_end(url), *host = url + 8;
    if (end - host >= 4 && !strncasecmp(host, "www.", 4)) host += 4;
    for (int i = 0; i < 2 && domains[i]; i++)
        if ((size_t)(end - host) == strlen(domains[i]) &&
            !strncasecmp(host, domains[i], (size_t)(end - host))) return 1;
    return 0;
}

static char *html_text(const char *text, const char *end) {
    StrBuf out = { 0 };
    int space = 0;
    while (text < end && out.len < 4096) {
        if (*text == '<') {
            const char *tag = memchr(text, '>', (size_t)(end - text));
            if (!tag) break;
            text = tag + 1;
            continue;
        }
        char c = *text++;
        if (c == '&') {
            static const struct { const char *code; char value; } entities[] = {
                { "amp;", '&' }, { "quot;", '"' }, { "apos;", '\'' }, { "#39;", '\'' },
                { "nbsp;", ' ' }, { "lt;", '<' }, { "gt;", '>' }, { "#38;", '&' }
            };
            for (size_t i = 0; i < AS_LEN(entities); i++) {
                size_t n = strlen(entities[i].code);
                if ((size_t)(end - text) >= n && !strncmp(text, entities[i].code, n)) {
                    text += n;
                    c = entities[i].value;
                    break;
                }
            }
        }
        if (isspace((unsigned char)c)) { space = 1; continue; }
        if (space && out.len) sb_append(&out, " ");
        char letter[2] = { c, 0 };
        sb_append(&out, letter);
        space = 0;
    }
    return out.s;
}

static char *attribute(const char *p, const char *end, const char *name) {
    size_t length = strlen(name);
    while (p < end) {
        while (p < end && isspace((unsigned char)*p)) p++;
        const char *key = p;
        while (p < end && !isspace((unsigned char)*p) && *p != '=') p++;
        size_t size = (size_t)(p - key);
        while (p < end && isspace((unsigned char)*p)) p++;
        if (p == end || *p != '=') continue;
        p++;
        while (p < end && isspace((unsigned char)*p)) p++;
        char quote = p < end && (*p == '"' || *p == '\'') ? *p++ : 0;
        const char *value = p;
        while (p < end && (quote ? *p != quote : !isspace((unsigned char)*p))) p++;
        if (size == length && !strncasecmp(key, name, size)) return html_text(value, p);
        if (quote && p < end) p++;
    }
    return NULL;
}

static char *join_provider_url(const char *base, const char *value) {
    if (!value || !*value || *value == '#' || strpbrk(value, "\\\r\n\t")) return NULL;
    if (str_starts_with(value, "https://")) return xstrdup(value);
    if (str_starts_with(value, "//")) return str_printf("https:%s", value);
    if (strchr(value, ':')) return NULL;
    const char *host_end = authority_end(base);
    if (*value == '/') return str_printf("%.*s%s", (int)(host_end - base), base, value);
    const char *path_end = base + strcspn(base, "?#");
    if (*value == '?') return str_printf("%.*s%s", (int)(path_end - base), base, value);
    const char *folder = path_end;
    while (folder > host_end && folder[-1] != '/') folder--;
    return folder == host_end ? str_printf("%.*s/%s", (int)(host_end - base), base, value)
                              : str_printf("%.*s%s", (int)(folder - base), base, value);
}

static char *absolute_url(const char *base, const char *value) {
    char *url = join_provider_url(base, value);
    if (!url || !strchr(url, ' ')) return url;
    StrBuf encoded = { 0 };
    const char *part = url, *space;
    while ((space = strchr(part, ' '))) {
        sb_printf(&encoded, "%.*s%%20", (int)(space - part), part);
        part = space + 1;
    }
    sb_append(&encoded, part);
    free(url);
    return encoded.s;
}

static int extension(const char *path, const char *suffix) {
    size_t n = strcspn(path, "?#"), m = strlen(suffix);
    return n >= m && !strncasecmp(path + n - m, suffix, m);
}

static int media_url(const char *url) {
    return extension(url, ".mp4") || extension(url, ".m4v") || extension(url, ".mkv") ||
           extension(url, ".webm") || extension(url, ".m3u8") || extension(url, ".mpd");
}

static int alpha_title(int category, const char *path) {
    static const char *const folders[] = { "/movies/", "/tv-series/", "/anime/", "/cartoons/" };
    if (strncasecmp(path, "/cat/", 5) == 0 || !extension(path, ".html")) return 0;
    const char *part = path;
    while ((part = strchr(part, '/'))) {
        if (!strncasecmp(part, "/1/downloads/", 13) || !strncasecmp(part, "/1/videos/", 10)) {
            const char *kind = part + (!strncasecmp(part, "/1/downloads/", 13) ? 12 : 9);
            return !strncasecmp(kind, folders[category], strlen(folders[category])) ||
                   (category == MOVIE && !strncasecmp(kind, "/movie/", 7)) ||
                   (category == SERIES && !strncasecmp(kind, "/series/", 8)) ||
                   (category == CARTOONS && !strncasecmp(kind, "/cartoon/", 9));
        }
        part++;
    }
    return 0;
}

static int route_mode(const MoviePage *browse, const char *path, const char *label) {
    int category = browse->category, page = browse->mode;
    int alpha = alpha_provider(browse);
    if (page == CATALOG) {
        if (alpha) {
            if (alpha_title(category, path)) return TITLE;
            const char *const roots[] = { "/movies/", "/TV_Series/", "/anime/", "/TV_Series/cartoons/" };
            return !strncasecmp(path, roots[category], strlen(roots[category])) && label &&
                   (!strcasecmp(label, "A-Z") || !strcasecmp(label, "Next") || !strcasecmp(label, "Previous") ||
                    (strlen(label) == 1 && isalpha((unsigned char)*label))) ? CATALOG : -1;
        }
        if ((category == MOVIE && str_starts_with(path, "/movieslist.php")) ||
            (category == SERIES && str_starts_with(path, "/popular.php")) ||
            (category == ANIME && str_starts_with(path, "/anime/")))
            return label && (!strcasecmp(label, "Next") || !strcasecmp(label, "Previous") || !strcasecmp(label, "A-Z") ||
                             (strlen(label) == 1 && isalpha((unsigned char)*label))) ? CATALOG : -1;
        if (category == MOVIE && str_starts_with(path, "/movie-") && extension(path, ".htm")) return TITLE;
        if (category == SERIES && str_starts_with(path, "/subfolder-") && extension(path, ".htm")) return TITLE;
        if (category == ANIME && (str_icontains(path, "/downloads/anime/") || str_icontains(path, "/videos/anime/")) &&
            extension(path, ".html")) return TITLE;
        return -1;
    }
    if (page == TITLE && (str_starts_with(path, "/files-") || str_icontains(path, "/season-"))) return SEASON;
    if ((page != LINKS && str_starts_with(path, "/episode.php")) || str_starts_with(path, "/filelink.php") ||
        (str_starts_with(path, "/download") && !str_starts_with(path, "/downloading.php")) || str_starts_with(path, "/dlink.php") ||
        str_starts_with(path, "/file.php") || str_starts_with(path, "/d.php") ||
        str_icontains(path, "/full-hd-movie/") || str_icontains(path, "/high-mp4/") ||
        (alpha && (extension(path, ".mp4.html") || extension(path, ".mkv.html") ||
                               extension(path, ".webm.html")) &&
         (str_icontains(path, "/downloads/") || str_icontains(path, "/videos/"))) ||
        (category == MOVIE && str_starts_with(path, "/movie-") && extension(path, "--hmp4.htm") &&
         label && (str_icontains(label, "quality") || str_icontains(label, "download"))))
        return LINKS;
    return -1;
}

static char *label_from_url(const char *url) {
    size_t len = strcspn(url, "?#");
    while (len && url[len - 1] == '/') len--;
    size_t start = len;
    while (start && url[start - 1] != '/') start--;
    if (len == start) return xstrdup("Open");
    char *label = xstrndup(url + start, len - start);
    if (!label) return NULL;
    for (char *p = label; *p; p++) if (*p == '-' || *p == '_') *p = ' ';
    return label;
}

static void add_link(MovieJob *job, char *url, char *label, char *poster, int mode, int media) {
    if (!url || job->count >= PAGE_LIMIT) { free(url); free(label); free(poster); return; }
    for (int i = 0; i < job->count; i++) if (!strcmp(url, job->links[i].url)) {
        if (label && *label && job->links[i].generated_label) {
            free(job->links[i].label);
            job->links[i].label = label;
            job->links[i].generated_label = 0;
            label = NULL;
        }
        if (!job->links[i].poster) { job->links[i].poster = poster; poster = NULL; }
        free(poster);
        free(url);
        free(label);
        return;
    }
    int generated = !label || !*label;
    if (generated) {
        free(label);
        label = media ? xstrdup("Play video") : label_from_url(url);
    }
    job->links[job->count++] = (MovieLink){ .url = url, .label = label, .poster = poster, .mode = mode, .media = media, .generated_label = generated };
}

static void normalize_title(const char *label, char *out, size_t size);

static void read_movie_identity(MovieJob *job, const char *html) {
    if (job->page->category != MOVIE || job->page->mode != TITLE) return;
    for (const char *tag = html; (tag = strstr(tag, "<meta")); tag += 5) {
        const char *end = strchr(tag, '>');
        if (!end) return;
        char *property = attribute(tag + 5, end, "itemprop");
        int same_as = property && !strcmp(property, "sameAs");
        free(property);
        if (!same_as) continue;
        char *value = attribute(tag + 5, end, "content");
        const char *prefix = "https://www.imdb.com/title/";
        if (str_starts_with(value, prefix)) {
            const char *id = value + strlen(prefix);
            size_t digits = str_starts_with(id, "tt") ? strspn(id + 2, "0123456789") : 0;
            if (digits >= 5 && digits <= sizeof job->imdb - 3 && (!id[digits + 2] || id[digits + 2] == '/'))
                snprintf(job->imdb, sizeof job->imdb, "%.*s", (int)digits + 2, id);
        }
        free(value);
        if (*job->imdb) return;
    }
}

static void parse_page(MovieJob *job, const char *html) {
    int category = job->page->category, mode = job->page->mode;
    char anime_query[192];
    normalize_title(alpha_provider(job->page) ? job->page->query : NULL, anime_query, sizeof anime_query);
    read_movie_identity(job, html);
    for (const char *p = html; job->count < PAGE_LIMIT && (p = strchr(p, '<'));) {
        if (!strncmp(p, "<!--", 4)) {
            const char *end = strstr(p + 4, "-->");
            const char *alternate = strstr(p + 4, "--!>");
            if (alternate && (!end || alternate < end)) p = alternate + 4;
            else if (end) p = end + 3;
            else break;
            continue;
        }
        if (!strncasecmp(p, "<script", 7)) {
            const char *end = p + 7;
            while ((end = strchr(end, '<')) && strncasecmp(end, "</script", 8)) end++;
            if (!end) break;
            p = end + 8;
            continue;
        }
        const char *end = strchr(p, '>');
        if (!end) break;
        int anchor = !strncasecmp(p, "<a", 2) && isspace((unsigned char)p[2]);
        int source = (!strncasecmp(p, "<source", 7) && isspace((unsigned char)p[7])) ||
                     (!strncasecmp(p, "<video", 6) && isspace((unsigned char)p[6]));
        if (!anchor && !source) { p = end + 1; continue; }
        const char *attrs = p + (anchor ? 2 : tolower((unsigned char)p[1]) == 's' ? 7 : 6);
        char *value = attribute(attrs, end, anchor ? "href" : "src");
        if (source && !value) value = attribute(attrs, end, "data-src");
        char *mime = source ? attribute(attrs, end, "type") : NULL;
        int video_source = source && (str_starts_with(mime, "video/mp4") ||
                                      str_starts_with(mime, "application/vnd.apple.mpegurl"));
        char *url = absolute_url(job->base_url, value);
        free(value);
        free(mime);
        p = end + 1;
        if (!url || !strcmp(url, job->base_url) || (job->page->parent && !strcmp(url, job->page->parent))) {
            free(url);
            continue;
        }
        char *label = NULL, *poster = NULL;
        if (anchor) {
            const char *close = p;
            while ((close = strchr(close, '<')) && (size_t)(close - p) < 2048 && strncasecmp(close, "</a", 3)) close++;
            if (close && (size_t)(close - p) < 2048) {
                label = html_text(p, close);
                for (const char *img = p; (img = strchr(img, '<')) && img < close; img++) {
                    if (strncasecmp(img, "<img ", 5)) continue;
                    const char *img_end = strchr(img, '>');
                    if (!img_end || img_end > close) break;
                    char *src = attribute(img + 5, img_end, "data-src");
                    if (!src) src = attribute(img + 5, img_end, "src");
                    if (src && (!strncasecmp(src, "https:///", 9))) {
                        char *fixed = xstrdup(src + 8);
                        free(src);
                        src = fixed;
                    }
                    poster = absolute_url(job->base_url, src);
                    free(src);
                    if (!label) label = attribute(img + 5, img_end, "alt");
                    break;
                }
            }
        }
        if (category == SERIES && mode == SEASON && str_starts_with(authority_end(url), "/episode.php")) {
            const char *begin = p - html > 512 ? p - 512 : html;
            int season = -1, episode = -1;
            for (const char *q = begin; q < end; q++) {
                int sn, ep, matched = 0;
                if ((*q == 'S' || *q == 's') &&
                    sscanf(q + 1, "%d%*[Ee]%d%n", &sn, &ep, &matched) == 2 &&
                    matched > 0 && q + 1 + matched <= end) {
                    season = sn;
                    episode = ep;
                }
            }
            if (season >= 0 && episode >= 0) {
                char *episode_label = str_printf("S%02dE%02d%s%s", season, episode,
                                                label ? " · " : "", label ? label : "");
                free(label);
                label = episode_label;
            }
        }
        int is_media = mode != CATALOG && (video_source || media_url(url));
        int next = provider_host(job->page, url) ? route_mode(job->page, authority_end(url), label) : -1;
        if (*anime_query) {
            char normalized[384];
            normalize_title(label ? label : authority_end(url), normalized, sizeof normalized);
            if (next != TITLE || !strstr(normalized, anime_query)) next = -1;
        }
        if (is_media || next >= 0) {
            int before = job->count;
            add_link(job, url, label, poster, next, is_media);
            if (is_media && job->count > before) job->links[before].referer = xstrdup(job->base_url);
        }
        else { free(url); free(label); free(poster); }
    }
}

typedef struct {
    char *body;
    size_t length;
    int media;
} MovieResponse;

static int media_header(const char *data, size_t used) {
    return (used >= 8 && !memcmp(data + 4, "ftyp", 4)) ||
           (used >= 7 && !memcmp(data, "#EXTM3U", 7)) ||
           (used >= 4 && !memcmp(data, "\x1a\x45\xdf\xa3", 4));
}

typedef struct {
    unsigned char bytes[4096];
    size_t used;
    uint64_t size;
    int range_start_ok;
} MediaProbe;

static size_t media_probe_bytes(char *bytes, size_t unit, size_t count, void *data) {
    MediaProbe *probe = data;
    size_t n = unit * count;
    size_t copy = AS_MIN(n, sizeof probe->bytes - probe->used);
    memcpy(probe->bytes + probe->used, bytes, copy);
    probe->used += copy;
    return probe->used == sizeof probe->bytes ? 0 : n;
}

static size_t media_probe_headers(char *line, size_t unit, size_t count, void *data) {
    MediaProbe *probe = data;
    size_t n = unit * count;
    if (n >= 5 && !strncasecmp(line, "HTTP/", 5)) {
        probe->used = 0;
        probe->size = 0;
        probe->range_start_ok = 0;
    } else if (n > 14 && !strncasecmp(line, "Content-Range:", 14)) {
        char header[100];
        snprintf(header, sizeof header, "%.*s", (int)AS_MIN(n - 14, sizeof header - 1), line + 14);
        unsigned long long start, end, size;
        if (sscanf(header, " bytes %llu-%llu/%llu", &start, &end, &size) == 3 && start == 0 && end < size) {
            probe->size = (uint64_t)size;
            probe->range_start_ok = 1;
        }
    }
    return n;
}

static int verify_mirror(const char *url, const char *referer) {
    CURL *curl = curl_easy_init();
    if (!curl) return 0;
    MediaProbe probe = { 0 };
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_REFERER, referer);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "VitaNuvio Fmovies");
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "https");
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "https");
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 4L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 2500L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 4000L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_RANGE, "0-4095");
#ifdef __vita__
    curl_easy_setopt(curl, CURLOPT_CAINFO, "app0:assets/cacert.pem");
#endif
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, media_probe_bytes);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &probe);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, media_probe_headers);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &probe);
    curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_cleanup(curl);
    if (status != 200 && status != 206) return 0;
    if (probe.used >= 7 && !memcmp(probe.bytes, "#EXTM3U", 7)) return 1;
    if (dash_looks_mpd((const char *)probe.bytes, probe.used)) return 1;
    return status == 206 && probe.range_start_ok &&
           fmp4_can_open_file(probe.bytes, probe.used, probe.size);
}

static size_t receive_movie_page(char *bytes, size_t unit, size_t count, void *userdata) {
    MovieResponse *response = userdata;
    size_t length = unit * count;
    if (length > HTML_LIMIT - response->length) return 0;
    char *body = realloc(response->body, response->length + length + 1);
    if (!body) return 0;
    response->body = body;
    memcpy(body + response->length, bytes, length);
    response->length += length;
    body[response->length] = 0;
    if (media_header(body, response->length)) {
        response->media = 1;
        return 0;
    }
    return length;
}

static MovieSession *movie_session_create(void) {
    MovieSession *session = calloc(1, sizeof *session);
    if (!session) return NULL;
    session->cookies = curl_share_init();
    if (!session->cookies) { free(session); return NULL; }
    if (pthread_mutex_init(&session->mutex, NULL)) {
        curl_share_cleanup(session->cookies);
        free(session);
        return NULL;
    }
    curl_share_setopt(session->cookies, CURLSHOPT_SHARE, CURL_LOCK_DATA_COOKIE);
    return session;
}

static void release_movie_session(MovieSession *session) {
    if (!session || --session->refs != 0) return;
    curl_share_cleanup(session->cookies);
    pthread_mutex_destroy(&session->mutex);
    free(session);
}

static int fetch_page(MovieJob *job, const char *url) {
    MoviePage *page = job->page;
    MovieSession *session = page->session;
    if (!provider_host(page, url)) return -1;
    pthread_mutex_lock(&session->mutex);
    CURL *curl = curl_easy_init();
    if (!curl) { pthread_mutex_unlock(&session->mutex); return -1; }
    char *fresh = !alpha_provider(page) && page->category == MOVIE && page->mode == TITLE
        ? str_printf("%s%cvisit=%llu", url, strchr(url, '?') ? '&' : '?', (unsigned long long)epoch_ms()) : NULL;
    MovieResponse response = { 0 };
    curl_easy_setopt(curl, CURLOPT_URL, fresh ? fresh : url);
    curl_easy_setopt(curl, CURLOPT_SHARE, session->cookies);
    curl_easy_setopt(curl, CURLOPT_COOKIEFILE, "");
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS, (long)CURLPROTO_HTTPS);
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, (long)CURLPROTO_HTTPS);
#ifdef __vita__
    curl_easy_setopt(curl, CURLOPT_CAINFO, "app0:assets/cacert.pem");
#endif
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "VitaNuvio Fmovies");
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 7L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_REFERER, page->parent);
    char *post = NULL;
    if (page->category == MOVIE && page->query && str_starts_with(authority_end(url), "/csearch.php")) {
        char *query = url_encode_component(page->query, 0);
        if (query) post = str_printf("searchname=%s&searchby=Name&category=All&Search=Search&vsearch=", query);
        if (post) curl_easy_setopt(curl, CURLOPT_POSTFIELDS, post);
        free(query);
    }
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, receive_movie_page);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    CURLcode result = curl_easy_perform(curl);
    long status = 0;
    char *effective = NULL;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &effective);
    free(job->base_url);
    job->base_url = xstrdup(effective ? effective : url);
    curl_easy_cleanup(curl);
    pthread_mutex_unlock(&session->mutex);
    free(fresh);
    free(post);
    if (job->base_url && status >= 200 && status < 300 && response.media && page->mode != CATALOG) {
        job->resolved_media = 1;
        int before = job->count;
        add_link(job, xstrdup(job->base_url), xstrdup("Play video"), NULL, LINKS, 1);
        if (job->count > before) job->links[before].referer = xstrdup(page->parent);
    } else if (job->base_url && result == CURLE_OK && status == 200 && response.body &&
             provider_host(page, job->base_url)) {
        if (page->category == MOVIE && page->mode == LINKS && str_icontains(response.body, "download keys have expired"))
            status = 410;
        else {
            int before = job->count;
            parse_page(job, response.body);
            if (job->count == before && page->mode == LINKS &&
                str_icontains(response.body, "/areyouhuman")) status = 403;
        }
    } else if (result != CURLE_OK && !response.media) status = -1;
    free(response.body);
    return (int)status;
}

static void free_links(MovieLink *links, int count) {
    for (int i = 0; i < count; i++) {
        free(links[i].url);
        free(links[i].label);
        free(links[i].poster);
        free(links[i].referer);
    }
}

static int fetch_provider_page(MovieJob *job, const char *url) {
    int status = fetch_page(job, url);
    MoviePage *page = job->page;
    if (status != 403 || job->count || !alpha_provider(page) || page->mode != LINKS ||
        !provider_host(page, url)) return status;
    const char *path = authority_end(url);
    if (!extension(path, ".mp4.html") && !extension(path, ".mkv.html") &&
        !extension(path, ".webm.html")) return status;

    const char *host = str_icontains(url, "://ratedwap.com/") || str_icontains(url, "://www.ratedwap.com/")
        ? "https://newtoxic.com" : "https://ratedwap.com";
    char *alternate = str_printf("%s%s", host, path);
    if (alternate) {
        int alternate_status = fetch_page(job, alternate);
        if (job->count) status = alternate_status;
        free(alternate);
    }
    return status;
}

static void movie_work(void *data) {
    MovieJob *job = data;
    MoviePage *page = job->page;
    if (page->url) job->status = fetch_provider_page(job, page->url);
    else {
        job->status = fetch_page(job, alpha_routes[page->category][0]);
        if (!job->count) job->status = fetch_page(job, alpha_routes[page->category][1]);
    }
}

static void browse_movie_work(void *data) {
    movie_work(data);
    MovieJob *job = data;
    int original = job->count, kept = 0, checked = 0, rejected = 0;
    for (int i = 0; i < original; i++) {
        MovieLink *link = &job->links[i];
        if (!link->media || (checked++ < 6 && verify_mirror(link->url, link->referer)))
            job->links[kept++] = *link;
        else { free_links(link, 1); rejected++; }
    }
    job->count = kept;
    if (rejected && !kept) job->status = 424;
}

static void movie_done(void *data) {
    MovieJob *job = data;
    MoviePage *page = job->page;
    if (vn_screen_release(&page->base)) {
        free_links(page->links, page->count);
        memcpy(page->links, job->links, (size_t)job->count * sizeof *page->links);
        page->count = job->count;
        page->results_changed = 1;
        job->count = 0;
        if (page->count && job->base_url && !job->resolved_media) {
            free(page->url);
            page->url = job->base_url;
            job->base_url = NULL;
        }
        if (*job->imdb) snprintf(page->imdb, sizeof page->imdb, "%s", job->imdb);
        page->status = job->status;
        page->loading = 0;
    }
    free_links(job->links, job->count);
    free(job->base_url);
    free(job);
}

static void movie_fetch(MoviePage *page) {
    if (page->loading) return;
    MovieJob *job = calloc(1, sizeof *job);
    if (!job) return;
    job->page = page;
    page->loading = 1;
    vn_screen_retain(&page->base);
    jobs_submit_urgent(browse_movie_work, movie_done, job);
}

static VnScreen *movie_page_create(int category, int mode, const char *label, const char *url, const char *parent, const char *title, MovieSession *session, const char *poster);

static void play_movie_link(MoviePage *page, int selected) {
    Stream streams[PAGE_LIMIT];
    int count = 0, index = 0;
    for (int i = 0; i < page->count; i++) {
        MovieLink *link = &page->links[i];
        if (!link->media) continue;
        if (i == selected) index = count;
        streams[count] = (Stream){ .addon_name = "Fmovies", .name = link->label, .url = link->url };
        streams[count].compat = stream_compat(link->url, 0, &streams[count].quality);
        if (link->referer) {
            static char *name = "Referer";
            streams[count].hdr_names = &name;
            streams[count].hdr_values = &link->referer;
            streams[count].nhdr = 1;
        }
        count++;
    }
    StreamList list = { .items = streams, .count = count };
    PlayCtx context = { .name = page->title ? page->title : page->label, .poster = page->poster, .direct_provider = 1 };
    if (page->category == MOVIE && *page->imdb) {
        context.video_id = context.meta_id = page->imdb;
        context.type = "movie";
    }
    vn_push(scr_player_create(&list, index, &context));
}

static const char *layout_key(const MoviePage *page) {
    static const char *const keys[][2] = {
        { "fmovies.movies.catalog", "fmovies.movies.folder" },
        { "fmovies.series.catalog", "fmovies.series.folder" },
        { "fmovies.anime.catalog", "fmovies.anime.folder" },
        { "fmovies.cartoons.catalog", "fmovies.cartoons.folder" }
    };
    return keys[page->category][page->mode != CATALOG];
}

static const char *const catalog_filters[] = { "All titles", "With artwork", "2020 and later", "2010–2019", "Before 2010" };
static const char *const catalog_sorts[] = { "Provider order", "Title A–Z", "Title Z–A", "Newest year", "Oldest year" };

static int year_from_label(const char *text) {
    int year = 0;
    for (const char *p = text; p && *p; p++) {
        if (p != text && isalnum((unsigned char)p[-1])) continue;
        if (*p != '1' && *p != '2') continue;
        size_t digits = strspn(p, "0123456789");
        if (digits != 4 || isalnum((unsigned char)p[4])) continue;
        int value = atoi(p);
        if (value >= 1900 && value <= 2099) year = value;
    }
    return year;
}

static int catalog_year(const MovieLink *link) {
    int year = year_from_label(link->label);
    if (year || !link->poster) return year;
    const char *end = link->poster + strcspn(link->poster, "?#"), *dot = end;
    while (dot > link->poster && dot[-1] != '.' && dot[-1] != '/') dot--;
    if (dot - link->poster < 6 || dot[-1] != '.') return 0;
    const char *digits = dot - 5;
    if (isalnum((unsigned char)digits[-1]) || strspn(digits, "0123456789") != 4) return 0;
    int candidate = atoi(digits);
    return candidate >= 1900 && candidate <= 2099 ? candidate : 0;
}

static int catalog_filter_matches(const MovieLink *link, int year, int filter) {
    switch (filter) {
    case FILTER_ARTWORK: return link->poster && *link->poster;
    case FILTER_2020: return year >= 2020;
    case FILTER_2010: return year >= 2010 && year <= 2019;
    case FILTER_OLDER: return year && year < 2010;
    default: return 1;
    }
}

static int catalog_compare(const MovieLink *a, int ay, const MovieLink *b, int by, int sort) {
    if (sort == SORT_NEW || sort == SORT_OLD) {
        if ((ay == 0) != (by == 0)) return ay ? -1 : 1;
        if (ay != by) return sort == SORT_NEW ? by - ay : ay - by;
    }
    const char *left = a->label ? a->label : "", *right = b->label ? b->label : "";
    return sort == SORT_ZA ? strcasecmp(right, left) : strcasecmp(left, right);
}

static int visible_movie_links(const MoviePage *page, int *indices) {
    int count = 0, years[PAGE_LIMIT];
    for (int i = 0; i < page->count; i++) {
        const MovieLink *link = &page->links[i];
        if (page->mode == CATALOG && link->mode == CATALOG) continue;
        int year = page->mode == CATALOG ? catalog_year(link) : 0;
        if (page->mode == CATALOG && !catalog_filter_matches(link, year, page->filter)) continue;
        int pos = count;
        while (page->mode == CATALOG && page->sort != SORT_PROVIDER && pos > 0 &&
               catalog_compare(link, year, &page->links[indices[pos - 1]], years[pos - 1], page->sort) < 0) {
            indices[pos] = indices[pos - 1];
            years[pos] = years[pos - 1];
            pos--;
        }
        indices[pos] = i;
        years[pos] = year;
        count++;
    }
    for (int i = 0; page->mode == CATALOG && i < page->count; i++)
        if (page->links[i].mode == CATALOG) indices[count++] = i;
    return count;
}

static void search_movies(const char *query, void *data) {
    MoviePage *page = data;
    if (!vn_screen_release(&page->base) || !query || page->loading) return;
    free(page->query);
    page->query = *query ? xstrdup(query) : NULL;
    free(page->url);
    page->url = NULL;
    memset(&page->grid, 0, sizeof page->grid);
    memset(&page->list, 0, sizeof page->list);
    movie_fetch(page);
}

static void movie_frame(VnScreen *screen) {
    MoviePage *page = (MoviePage *)screen;
    as_ambient(as_hexa(0, 0));
    as_backdrop();
    vn_back_title(as_frame_top(), page->label, categories[page->category]);
    AsRect body = as_frame_body();
    const char *saved_layout = settings_get(layout_key(page));
    int layout = saved_layout ? CLAMP(atoi(saved_layout), 0, 2) : 0;
    bool input = !page->loading && !page->layouts.open && !vn_text_active();
    if (page->results_changed) {
        page->visible_count = visible_movie_links(page, page->visible);
        page->results_changed = 0;
    }
    const int *indices = page->visible;
    int count = page->visible_count;
    if (page->mode == CATALOG) {
        char summary[192];
        snprintf(summary, sizeof summary, "%s%s  ·  %s  ·  %s", page->query ? "Search: " : "",
                 page->query ? page->query : "Watch Hub",
                 catalog_filters[page->filter], catalog_sorts[page->sort]);
        as_txt_mid(AS_T_META, summary, as_cut_top(&body, AS_H_CHIP), TH->text2, AS_AL_LEFT);
    }
    if (count) {
        int chosen = -1;
        if (layout < 2) {
            MetaPreview cards[PAGE_LIMIT];
            for (int i = 0; i < count; i++)
                cards[i] = (MetaPreview){ .name = page->links[indices[i]].label,
                    .poster = page->links[indices[i]].poster ? page->links[indices[i]].poster : page->poster,
                    .type = page->links[indices[i]].media ? "Play" : NULL };
            chosen = vn_poster_grid(as_id("vn.fmovies.grid"), body, cards, count, &page->grid,
                                    input, layout == 0 ? 6 : 4, NULL);
            if (!input) chosen = -1;
        } else {
            AsRowSpec rows[PAGE_LIMIT];
            for (int i = 0; i < count; i++)
                rows[i] = (AsRowSpec){ page->links[indices[i]].media ? as_icon_play : as_icon_folder,
                    page->links[indices[i]].label, page->links[indices[i]].media ? "Stream in VitaNuvio" : NULL, NULL, AS_ACC_CHEVRON };
            chosen = vn_list(as_id("vn.fmovies.list"), body, rows, count, &page->list, input, NULL);
        }
        if (chosen >= 0) {
            MovieLink *link = &page->links[indices[chosen]];
            if (link->media) play_movie_link(page, indices[chosen]);
            else {
                VnScreen *next = movie_page_create(page->category, link->mode, link->label, link->url, page->url,
                                                  link->mode == TITLE ? link->label : page->title, page->session,
                                                  link->poster ? link->poster : page->poster);
                if (next && link->mode != TITLE) {
                    MoviePage *child = (MoviePage *)next;
                    memcpy(child->imdb, page->imdb, sizeof page->imdb);
                    if (link->mode == CATALOG) { child->filter = page->filter; child->sort = page->sort; }
                }
                vn_push(next);
            }
        }
    } else if (page->loading) as_spinner(as_cx(body), as_cy(body), AS_U(4), TH->text2);
    else if (page->mode == CATALOG && page->filter != FILTER_ALL && page->count)
        as_empty(body, as_icon_grid, "No titles match this filter", "Press L to choose another filter.", AS_L, "Filters");
    else if (page->status == 403 && alpha_provider(page))
        as_empty(body, as_icon_warning, "No in-app stream on this mirror",
                 "Go back and try another source, or press Square to retry.", AS_SQUARE, "Retry");
    else if (page->status == 424)
        as_empty(body, as_icon_warning, "No reachable video mirrors",
                 "Go back to try another mirror, or press Square to check again.", AS_SQUARE, "Retry");
    else if (page->status == 410)
        as_empty(body, as_icon_warning, "Movie link expired", "Go back to the movie and refresh its links.", AS_BACK, "Back");
    else as_empty(body, as_icon_warning, page->status == 200 ? (page->query ? "No search results" : "No supported links on this page") : "Watch Hub is unavailable right now",
                  "Press Square to retry.", AS_SQUARE, "Retry");
    if (input && as_pressed(AS_TRIANGLE)) {
        const char *options[] = { "Poster grid", "Large posters", "List" };
        vn_choice_open(&page->layouts, page->mode == CATALOG ? "Catalog layout" : "Folder layout", options, 3, layout, MENU_LAYOUT);
    }
    if (input && page->mode == CATALOG) {
        if (as_pressed(AS_L))
            vn_choice_open(&page->layouts, "Catalog filters", catalog_filters, AS_LEN(catalog_filters), page->filter, MENU_FILTER);
        else if (as_pressed(AS_R))
            vn_choice_open(&page->layouts, "Catalog sort", catalog_sorts, AS_LEN(catalog_sorts), page->sort, MENU_SORT);
    }
    if (input && as_pressed(AS_SELECT)) {
        if (page->mode == CATALOG) {
            vn_screen_retain(&page->base);
            vn_text_open("Search Watch Hub", page->query ? page->query : "", 0, search_movies, page);
        }
    }
    if (input && as_pressed(AS_SQUARE)) movie_fetch(page);
    if (!page->layouts.open && !vn_text_active() && as_pressed(AS_BACK)) vn_pop();
    int choice = vn_choice_frame(&page->layouts);
    if (choice >= 0) {
        page->results_changed = 1;
        if (page->layouts.tag == MENU_FILTER) page->filter = choice;
        else if (page->layouts.tag == MENU_SORT) page->sort = choice;
        else {
            const char *values[] = { "0", "1", "2" };
            settings_set(layout_key(page), values[choice]);
        }
        memset(&page->grid, 0, sizeof page->grid);
        memset(&page->list, 0, sizeof page->list);
    }
    AsHint hints[7] = { { AS_CONFIRM, 0, "Open / Play" }, { AS_SQUARE, 0, "Refresh" },
                        { AS_TRIANGLE, 0, "Layout" }, { AS_BACK, 0, "Back" } };
    int n = 4;
    if (page->mode == CATALOG)
        hints[n++] = (AsHint){ AS_SELECT, 0, "Search" };
    if (page->mode == CATALOG) {
        hints[n++] = (AsHint){ AS_L, 0, "Filter" };
        hints[n++] = (AsHint){ AS_R, 0, "Sort" };
    }
    as_hints(as_frame_hints(), hints, n);
}

static void movie_destroy(VnScreen *screen) {
    MoviePage *page = (MoviePage *)screen;
    free_links(page->links, page->count);
    free(page->label);
    free(page->url);
    free(page->parent);
    free(page->title);
    free(page->poster);
    free(page->query);
    vn_choice_free(&page->layouts);
    release_movie_session(page->session);
}

static VnScreen *movie_page_create(int category, int mode, const char *label, const char *url, const char *parent, const char *title, MovieSession *session, const char *poster) {
    MoviePage *page = calloc(1, sizeof *page);
    if (!page) return NULL;
    page->session = session ? session : movie_session_create();
    if (!page->session) { free(page); return NULL; }
    if (!session) page->session->alpha = vn_fmovies_alpha_mode();
    page->session->refs++;
    page->base.frame = movie_frame;
    page->base.destroy = movie_destroy;
    page->category = category;
    page->mode = mode;
    page->label = xstrdup(label ? label : categories[category]);
    page->url = xstrdup(url);
    page->parent = xstrdup(parent);
    page->title = xstrdup(title);
    page->poster = xstrdup(poster);
    movie_fetch(page);
    return &page->base;
}

void vn_movietv_tab(AsGrid *grid, int input) {
    if (input && as_pressed(AS_SELECT)) {
        Stream sample = { .addon_name = "Playback test", .name = "Big Buck Bunny trailer",
                          .url = "https://media.w3.org/2010/05/bunny/trailer.mp4", .compat = COMPAT_LIKELY };
        StreamList streams = { .items = &sample, .count = 1 };
        PlayCtx context = { .name = sample.name, .direct_provider = 1 };
        vn_push(scr_player_create(&streams, 0, &context));
        return;
    }
    const MetaPreview sections[] = {
        { .name = "Anime", .poster = "https://newtoxic.com/top_anime/PSYREN.jpg" },
        { .name = "Cartoons", .poster = "https://newtoxic.com/TV_Series/cartoons/XMen97.jpg" }
    };
    AsRect body = as_frame_body();
    AsRect heading = as_cut_top(&body, AS_H_CHIP);
    as_txt_mid(AS_T_HEADING, "Watch Hub", heading, TH->text, AS_AL_CENTER);
    as_cut_top(&body, AS_U(1));
    body.w = AS_MIN(body.w, 820);
    body.x = (AS_SCREEN_W - body.w) * 0.5f;
    int selected = vn_poster_grid(as_id("vn.fmovies.sections"), body, sections, AS_LEN(sections), grid, input, 4, NULL);
    if (input && selected >= 0) vn_push(movie_page_create(ANIME + selected, CATALOG, NULL, NULL, NULL, NULL, NULL, NULL));
}

static void normalize_title(const char *label, char *out, size_t size) {
    size_t used = 0;
    for (const unsigned char *c = (const unsigned char *)label; c && *c && used + 1 < size; c++)
        if (isalnum(*c)) out[used++] = (char)tolower(*c);
    out[used] = 0;
}

static int same_provider_title(const char *wanted, const char *label) {
    char left[192], right[192];
    normalize_title(wanted, left, sizeof left);
    normalize_title(label, right, sizeof right);
    if (!*left || !*right) return 0;
    if (!strcmp(left, right)) return 1;
    size_t length = strlen(left);
    return strlen(right) == length + 4 && !strncmp(left, right, length) &&
           (right[length] == '1' || right[length] == '2') && strspn(right + length, "0123456789") == 4;
}

static int episode_matches(const MovieLink *link, int season, int episode) {
    int s, e;
    const char *fields[] = { link->label, link->url };
    for (size_t i = 0; i < AS_LEN(fields); i++)
        for (const char *q = fields[i]; q && *q && *q != '?'; q++)
            if ((*q == 'S' || *q == 's') && sscanf(q + 1, "%d%*[Ee]%d", &s, &e) == 2 &&
                s == season && e == episode) return 1;
    return 0;
}

static void append_provider_stream(StreamList *out, const MovieLink *link, const char *referer) {
    for (int i = 0; i < out->count; i++)
        if (!strcmp(out->items[i].url, link->url)) return;
    Stream *items = realloc(out->items, (size_t)(out->count + 1) * sizeof *items);
    if (!items) return;
    out->items = items;
    Stream entry = { .addon_name = "Fmovies", .name = link->label, .url = link->url };
    char *names[] = { "Referer" }, *values[] = { (char *)referer };
    if (referer) { entry.hdr_names = names; entry.hdr_values = values; entry.nhdr = 1; }
    entry.compat = stream_compat(link->url, 0, &entry.quality);
    if (!entry.quality) entry.quality = stream_label_quality(link->label);
    stream_copy(&out->items[out->count++], &entry);
}

typedef struct {
    char *url, *parent;
    int mode;
} ProviderHop;

int vn_fmovies_supports(const PlayCtx *ctx) {
    return ctx && (vn_fmovies_alpha_mode() || (ctx->type && !strcmp(ctx->type, "anime"))) && ctx->type && ctx->name && *ctx->name && ctx->video_id &&
           (!strcmp(ctx->type, "movie") || !strcmp(ctx->type, "series") || !strcmp(ctx->type, "anime"));
}

int vn_fmovies_find(const PlayCtx *ctx, int alpha, StreamList *out) {
    memset(out, 0, sizeof *out);
    if (!vn_fmovies_supports(ctx)) return 0;
    if (!alpha && strcmp(ctx->type, "anime")) return 0;
    int category = !strcmp(ctx->type, "movie") ? MOVIE : !strcmp(ctx->type, "series") ? SERIES : ANIME;
    int season = -1, episode = -1;
    if (category != MOVIE && (!ctx->ep_label || sscanf(ctx->ep_label, "S%dE%d", &season, &episode) != 2) &&
        !video_id_episode(ctx->video_id, &season, &episode)) return 0;
    MovieSession *session = movie_session_create();
    if (!session) return -1;
    session->refs = 1;
    session->alpha = alpha;
    MoviePage page = { .session = session, .category = category, .mode = CATALOG, .query = ctx->name };
    MovieJob job = { .page = &page };
    movie_work(&job);
    const MovieLink *match = NULL;
    int ambiguous = 0;
    for (int i = 0; i < job.count; i++) {
        const MovieLink *link = &job.links[i];
        if (link->mode != TITLE || !same_provider_title(ctx->name, link->label)) continue;
        if (match) ambiguous = 1;
        else match = link;
    }
    enum { MAX_HOPS = 16 };
    ProviderHop hops[MAX_HOPS] = { 0 };
    int count = 0;
    if (match && !ambiguous)
        hops[count++] = (ProviderHop){ xstrdup(match->url), xstrdup(job.base_url), TITLE };
    free_links(job.links, job.count);
    page.query = NULL;
    int status = job.status;
    for (int read = 0; read < count && out->count < 8; read++) {
        ProviderHop *hop = &hops[read];
        if (!hop->url) continue;
        page.url = hop->url;
        page.parent = hop->parent;
        page.mode = hop->mode;
        job.count = 0;
        job.resolved_media = 0;
        job.imdb[0] = 0;
        status = fetch_provider_page(&job, page.url);
        if (category == MOVIE && page.mode == TITLE && *job.imdb && str_starts_with(ctx->meta_id, "tt") &&
            strcmp(job.imdb, ctx->meta_id)) {
            free_links(job.links, job.count);
            break;
        }
        for (int i = 0; i < job.count && out->count < 8; i++) {
            const MovieLink *link = &job.links[i];
            int episode_page = category != MOVIE && page.mode != LINKS;
            if (link->media) {
                if (!episode_page || episode_matches(link, season, episode))
                    append_provider_stream(out, link, link->referer);
                continue;
            }
            if (count == MAX_HOPS || (link->mode == SEASON && page.mode != TITLE)) continue;
            if (episode_page && link->mode == SEASON) {
                int shown_season = -1;
                if (link->label) sscanf(link->label, "Season %d", &shown_season);
                if (shown_season < 0)
                    for (const char *q = link->url; *q && *q != '?'; q++)
                        if (!strncasecmp(q, "/season-", 8) && sscanf(q + 8, "%d", &shown_season) == 1) break;
                if (shown_season != season) continue;
            } else if (episode_page && !episode_matches(link, season, episode)) continue;
            int seen = 0;
            for (int k = 0; k < count; k++) if (hops[k].url && !strcmp(hops[k].url, link->url)) seen = 1;
            if (!seen) hops[count++] = (ProviderHop){ xstrdup(link->url), xstrdup(job.base_url), link->mode };
        }
        free_links(job.links, job.count);
    }
    for (int i = 0; i < count; i++) { free(hops[i].url); free(hops[i].parent); }
    free(job.base_url);
    release_movie_session(session);
    int found = out->count, verified = 0;
    for (int i = 0; i < found; i++) {
        Stream *stream = &out->items[i];
        if (i < 6 && verify_mirror(stream->url, stream->nhdr ? stream->hdr_values[0] : NULL))
            out->items[verified++] = *stream;
        else stream_free_fields(stream);
    }
    out->count = verified;
    if (found && !verified) return 1;
    return verified || status == 200 ? 0 : -1;
}
