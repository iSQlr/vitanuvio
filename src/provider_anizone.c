#include "vn.h"
#include "hls.h"
#include "json.h"
#include "net.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define ANIZONE_URL "https://anizone.to"

int vn_anizone_installed(void) {
    const char *installed = settings_get("provider.anizone");
    return installed && !strcmp(installed, "1");
}

static int anizone_episode(const PlayCtx *ctx) {
    int season, episode;
    if (!ctx->type || (strcmp(ctx->type, "series") && strcmp(ctx->type, "anime")) || !ctx->name || !*ctx->name ||
        !ctx->ep_label || sscanf(ctx->ep_label, "S%dE%d", &season, &episode) != 2 ||
        season != 1 || episode < 1) return 0;
    return episode;
}

int vn_anizone_supports(const PlayCtx *ctx) {
    return vn_anizone_installed() && anizone_episode(ctx) > 0;
}

/* AniZone embeds JSON inside a single-quoted JavaScript string. Decode
 * that string first, then parse the resulting JSON without running scripts. */
static JNode *embedded_json(const char *html, const char *marker) {
    const char *start = strstr(html, marker);
    if (!start) return NULL;
    start += strlen(marker);
    const char *end = strstr(start, "')");
    if (!end || end - start > 1024 * 1024) return NULL;
    char *quoted = malloc((size_t)(end - start) * 2 + 3);
    if (!quoted) return NULL;
    char *out = quoted;
    *out++ = '"';
    for (const char *p = start; p < end; p++) {
        if (*p == '\\' && p + 1 < end) {
            p++;
            if (*p != '\'') *out++ = '\\';
        } else if (*p == '"') {
            *out++ = '\\';
        }
        *out++ = *p;
    }
    *out++ = '"';
    JNode *string = json_parse(quoted, (size_t)(out - quoted));
    free(quoted);
    JNode *result = string && string->type == J_STR
        ? json_parse(string->str, strlen(string->str)) : NULL;
    json_free(string);
    return result;
}

static int exact_title(const JNode *item, const char *name) {
    const char *title = json_str(item, "main_title");
    if (title && !strcasecmp(title, name)) return 1;
    const JNode *aliases = json_get(item, "title_list");
    for (const JNode *alias = aliases ? aliases->child : NULL; alias; alias = alias->next)
        if (alias->type == J_STR && !strcasecmp(alias->str, name)) return 1;
    return 0;
}

static char *ani_slug(const JNode *items, const char *name, int episode) {
    const char *match = NULL;
    for (const JNode *item = items->child; item; item = item->next) {
        const char *slug = json_str(item, "slug");
        const char *type = json_str(item, "type");
        if (!slug || !*slug || strspn(slug, "abcdefghijklmnopqrstuvwxyz0123456789") != strlen(slug) ||
            !type || strcmp(type, "TV Series") || !exact_title(item, name) ||
            json_bool(item, "is_unsafe", 0) || json_num(item, "episode_count", 0) < episode) continue;
        if (match && strcmp(match, slug)) return NULL;
        match = slug;
    }
    return xstrdup(match);
}

int vn_anizone_find(const PlayCtx *ctx, StreamList *out) {
    static const HttpHeader headers[] = { { "Referer", ANIZONE_URL "/" } };
    int episode = anizone_episode(ctx);
    if (!episode) return 0;
    char *query = url_encode_component(ctx->name, 0);
    char *url = query ? str_printf(ANIZONE_URL "/anime?search=%s", query) : NULL;
    free(query);
    if (!url) return -1;

    char *body = NULL;
    int status = http_get(url, headers, 1, &body, NULL, 1024 * 1024);
    free(url);
    JNode *items = status == 200 && body ? embedded_json(body, "items: JSON.parse('") : NULL;
    free(body);
    if (!items || items->type != J_ARR) {
        json_free(items);
        return -1;
    }
    char *slug = ani_slug(items, ctx->name, episode);
    json_free(items);
    if (!slug) return 0;

    url = str_printf(ANIZONE_URL "/anime/%s/%d", slug, episode);
    free(slug);
    if (!url) return -1;
    body = NULL;
    status = http_get(url, headers, 1, &body, NULL, 6 * 1024 * 1024);
    free(url);
    JNode *player = status == 200 && body ? embedded_json(body, "vidstackPlayer(JSON.parse('") : NULL;
    free(body);
    const char *source = json_str(player, "src");
    if (!source || strncmp(source, "https://", 8) || !strstr(source, ".m3u8")) {
        json_free(player);
        return status == 404 ? 0 : -1;
    }

    body = NULL;
    status = http_get(source, headers, 1, &body, NULL, 256 * 1024);
    HlsVariant *variants = NULL;
    int count = status == 200 && body && hls_is_playlist(body)
        ? hls_parse_master(body, source, &variants) : 0;
    free(body);
    StreamList result = { .items = count ? calloc((size_t)count, sizeof(Stream)) : NULL };
    int rc = status != 200 || (count && !result.items) ? -1 : 0;
    for (int i = 0; !rc && i < count; i++) {
        const HlsVariant *variant = &variants[i];
        int quality = variant->height;
        if (quality <= 0 || quality > 720 || !variant->codecs ||
            !strstr(variant->codecs, "avc1") || !strstr(variant->codecs, "mp4a.40.2")) continue;
        int duplicate = 0;
        for (int j = 0; j < result.count; j++)
            if (result.items[j].quality == quality) duplicate = 1;
        if (duplicate) continue;

        /* Keep the master so the player can load the matching audio rendition. */
        Stream *stream = &result.items[result.count++];
        stream->url = xstrdup(source);
        stream->addon_name = xstrdup(VN_ANIZONE_NAME);
        stream->name = xstrdup("AniZone");
        stream->title = str_printf("%dp · HLS", quality);
        stream->binge_group = str_printf("native.anizone.%d", quality);
        stream->quality = quality;
        stream->fixed_height = quality;
        stream->compat = COMPAT_LIKELY;
        stream->hdr_names = calloc(1, sizeof *stream->hdr_names);
        stream->hdr_values = calloc(1, sizeof *stream->hdr_values);
        if (stream->hdr_names && stream->hdr_values) {
            stream->nhdr = 1;
            stream->hdr_names[0] = xstrdup(headers[0].name);
            stream->hdr_values[0] = xstrdup(headers[0].value);
        }
        if (!stream->url || !stream->addon_name || !stream->name || !stream->title ||
            !stream->binge_group || !stream->nhdr || !stream->hdr_names[0] ||
            !stream->hdr_values[0]) rc = -1;
    }
    hls_variants_free(variants, count);
    json_free(player);
    if (!rc && result.count) *out = result;
    else streamlist_free(&result);
    return rc;
}
