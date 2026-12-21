#include "vn.h"
#include "json.h"
#include "net.h"

#include <curl/curl.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define MB_SITE "https://moviebox.ph"
#define MB_API "https://h5-api.aoneroom.com/wefeed-h5api-bff"
#define MB_HOST "host=moviebox.ph"

static const char moviebox_agent[] =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/148.0.0.0 Safari/537.36";

static int episode_coords(const PlayCtx *ctx, int *season, int *episode) {
    if (!ctx->type || !ctx->name || !*ctx->name) return 0;
    *season = *episode = 0;
    if (!strcmp(ctx->type, "movie")) return 1;
    if (strcmp(ctx->type, "series")) return 0;
    int parsed = ctx->ep_label && sscanf(ctx->ep_label, "S%dE%d", season, episode) == 2;
    if (!parsed && ctx->meta_id && ctx->video_id) {
        size_t len = strlen(ctx->meta_id);
        parsed = !strncmp(ctx->video_id, ctx->meta_id, len) && ctx->video_id[len] == ':' &&
                 sscanf(ctx->video_id + len + 1, "%d:%d", season, episode) == 2;
    }
    return parsed && *season > 0 && *season <= 999 && *episode > 0 && *episode <= 9999;
}

int vn_moviebox_supports(const PlayCtx *ctx) {
    int season, episode;
    const char *setting = settings_get("provider.moviebox");
    return setting && !strcmp(setting, "1") && episode_coords(ctx, &season, &episode);
}

static size_t guest_header(char *line, size_t size, size_t count, void *data) {
    size_t len = size * count;
    char **token = data;
    if (len <= 7 || strncasecmp(line, "x-user:", 7)) return len;
    const char *start = line + 7;
    JNode *root = json_parse(start, len - 7);
    const char *value = json_str(root, "token");
    if (value && *value && strlen(value) <= 4096 &&
        strspn(value, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") == strlen(value)) {
        free(*token);
        *token = xstrdup(value);
    }
    json_free(root);
    return len;
}

static size_t stop_after_headers(char *body, size_t size, size_t count, void *data) {
    (void)body; (void)size; (void)count; (void)data;
    return 0;
}

static char *guest_token(void) {
    CURL *curl = curl_easy_init();
    if (!curl) return NULL;
    char *token = NULL;
    curl_easy_setopt(curl, CURLOPT_URL, MB_API "/home?" MB_HOST);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, moviebox_agent);
    curl_easy_setopt(curl, CURLOPT_REFERER, MB_SITE "/");
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 12L);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, guest_header);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &token);
    /* The guest token is in a response header. The home catalog can be large. */
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, stop_after_headers);
#ifdef __vita__
    curl_easy_setopt(curl, CURLOPT_CAINFO, "app0:assets/cacert.pem");
#endif
    curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_cleanup(curl);
    if (status == 200) return token;
    free(token);
    return NULL;
}

static JNode *moviebox_request(const char *url, const char *payload, const char *auth, const char *referer) {
    const HttpHeader headers[] = {
        { "User-Agent", moviebox_agent }, { "Referer", referer }, { "Origin", MB_SITE },
        { "Authorization", auth }, { "Content-Type", "application/json" }, { "X-Request-Lang", "en" },
    };
    char *body = NULL;
    size_t len = 0;
    int status = http_request_verified(payload ? "POST" : "GET", url, headers, AS_LEN(headers),
                                       payload, payload ? strlen(payload) : 0, &body, &len, 512 * 1024);
    JNode *result = status == 200 && body ? json_parse(body, len) : NULL;
    free(body);
    if (result && json_num(result, "code", -1) == 0) return result;
    json_free(result);
    return NULL;
}

static char *player_origin(const char *auth) {
    JNode *root = moviebox_request(MB_API "/media-player/get-domain?" MB_HOST, NULL, auth, MB_SITE "/");
    const char *origin = json_str(root, "data");
    char *result = NULL;
    if (origin && !strncmp(origin, "https://", 8)) {
        const char *host = origin + 8;
        size_t len = strspn(host, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-");
        if (len && (host[len] == 0 || (host[len] == '/' && host[len + 1] == 0)))
            result = xstrndup(origin, 8 + len);
    }
    json_free(root);
    return result;
}

/* The service uses either the exact show title or a season suffix such as
 * "Breaking Bad S1" or "Spinners S1-S2". */
static int title_rank(const char *query, const char *title, int season) {
    if (!strcasecmp(query, title)) return 1;
    size_t len = strlen(query);
    if (!season || strncasecmp(title, query, len) || strncasecmp(title + len, " S", 2)) return 0;
    const char *suffix = title + len + 2;
    if (!isdigit((unsigned char)*suffix)) return 0;
    char *end;
    long first = strtol(suffix, &end, 10);
    if (!*end) return first == season ? 3 : 0;
    if (strncasecmp(end, "-S", 2) || !isdigit((unsigned char)end[2])) return 0;
    long last = strtol(end + 2, &end, 10);
    return !*end && first <= season && season <= last ? 2 : 0;
}

static const JNode *match_title(const JNode *items, const PlayCtx *ctx, int season) {
    const JNode *best = NULL;
    int best_rank = 0, ambiguous = 0;
    for (const JNode *item = items ? items->child : NULL; item; item = item->next) {
        const char *title = json_str(item, "title");
        const char *id = json_str(item, "subjectId");
        const char *path = json_str(item, "detailPath");
        if (!title || !id || !*id || strspn(id, "0123456789") != strlen(id) || !path || !*path ||
            json_num(item, "subjectType", 0) != (season ? 2 : 1)) continue;
        int rank = title_rank(ctx->name, title, season);
        if (!rank || rank < best_rank) continue;
        /* A standalone season can have a different year from the series premiere. */
        if (ctx->release_year && (season <= 1 || rank == 1)) {
            const char *date = json_str(item, "releaseDate");
            if (!date || atoi(date) != ctx->release_year) continue;
        }
        if (rank > best_rank) {
            best = item;
            best_rank = rank;
            ambiguous = 0;
        } else if (strcmp(id, json_str(best, "subjectId"))) ambiguous = 1;
    }
    return ambiguous ? NULL : best;
}

static int resolution(const JNode *item) {
    const char *value = json_str(item, "resolutions");
    return value ? atoi(value) : (int)json_num(item, "resolutions", 0);
}

static int moviebox_stream(Stream *stream, const JNode *item, const char *referer) {
    const char *url = json_str(item, "url");
    const char *format = json_str(item, "format");
    const char *codec = json_str(item, "codecName");
    const char *cookie = json_str(item, "signCookie");
    const char *sign_header = json_str(item, "signHeaderKey");
    int quality = resolution(item);
    if (!url || strncmp(url, "https://", 8) || !format || strcasecmp(format, "MP4") ||
        !codec || strcasecmp(codec, "h264") || quality < 144 || quality > 720 ||
        (cookie && *cookie) || (sign_header && *sign_header) || json_bool(item, "vipLocked", 0)) return 0;

    stream->addon_name = xstrdup(VN_MOVIEBOX_NAME);
    stream->name = xstrdup("MovieBox");
    stream->title = str_printf("%dp · MP4", quality);
    stream->url = xstrdup(url);
    stream->binge_group = str_printf("native.moviebox.%d", quality);
    stream->quality = quality;
    stream->compat = COMPAT_LIKELY;
    stream->hdr_names = calloc(2, sizeof *stream->hdr_names);
    stream->hdr_values = calloc(2, sizeof *stream->hdr_values);
    if (stream->hdr_names && stream->hdr_values) {
        stream->nhdr = 2;
        stream->hdr_names[0] = xstrdup("Referer");
        stream->hdr_values[0] = xstrdup(referer);
        stream->hdr_names[1] = xstrdup("User-Agent");
        stream->hdr_values[1] = xstrdup(moviebox_agent);
    }
    if (!stream->addon_name || !stream->name || !stream->title || !stream->url || !stream->binge_group ||
        !stream->nhdr || !stream->hdr_names[0] || !stream->hdr_values[0] ||
        !stream->hdr_names[1] || !stream->hdr_values[1]) {
        stream_free_fields(stream);
        return -1;
    }
    return 1;
}

int vn_moviebox_find(const PlayCtx *ctx, StreamList *out) {
    int season, episode;
    if (!episode_coords(ctx, &season, &episode)) return 0;
    char *token = guest_token();
    char *auth = token ? str_printf("Bearer %s", token) : NULL;
    free(token);
    if (!auth) return -1;

    char *title = json_escape(ctx->name);
    char *query = title ? str_printf("{\"keyword\":%s,\"page\":1,\"perPage\":24}", title) : NULL;
    free(title);
    JNode *search = query ? moviebox_request(MB_API "/subject/search?" MB_HOST, query, auth, MB_SITE "/") : NULL;
    free(query);
    if (!search) { free(auth); return -1; }
    const JNode *match = match_title(json_arr(json_get(search, "data"), "items"), ctx, season);
    if (!match) { json_free(search); free(auth); return 0; }

    const char *id = json_str(match, "subjectId");
    char *path = url_encode_component(json_str(match, "detailPath"), 0);
    char *url = path ? str_printf(MB_API "/subject/play?subjectId=%s&se=%d&ep=%d&detailPath=%s&" MB_HOST,
                                  id, season, episode, path) : NULL;
    char *origin = url ? player_origin(auth) : NULL;
    char *referer = origin ? str_printf("%s/spa/videoPlayPage/movies/%s?id=%s&type=/movie/detail&detailSe=%d&detailEp=%d&lang=en",
                                        origin, path, id, season, episode) : NULL;
    free(origin);
    free(path);
    json_free(search);

    JNode *play = url && referer ? moviebox_request(url, NULL, auth, referer) : NULL;
    free(auth);
    free(url);
    if (!play) { free(referer); return -1; }

    const JNode *streams = json_arr(json_get(play, "data"), "streams");
    enum { MAX_STREAMS = 8 };
    StreamList result = { .items = calloc(MAX_STREAMS, sizeof(Stream)) };
    int rc = result.items ? 0 : -1;
    for (const JNode *item = streams ? streams->child : NULL;
         !rc && item && result.count < MAX_STREAMS; item = item->next) {
        int added = moviebox_stream(&result.items[result.count], item, referer);
        if (added < 0) rc = -1;
        else result.count += added;
    }
    free(referer);
    json_free(play);
    if (!rc && result.count) *out = result;
    else streamlist_free(&result);
    return rc;
}
