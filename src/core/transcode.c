#include "transcode.h"
#include "common.h"

#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#include <string.h>

#define MAX_TRANSCODE_TARGET 16384

static int web_url(const char *url) {
    if (!url) return 0;
    const char *authority = str_starts_with(url, "https://") ? url + 8 :
                           str_starts_with(url, "http://") ? url + 7 : NULL;
    return authority && *authority && *authority != '/' && *authority != '?' && *authority != '#';
}

int vn_transcode_server_valid(const char *server) {
    return web_url(server) && !strchr(server, '?') && !strchr(server, '#') && strlen(server) <= 2048;
}

char *vn_transcode_url(const char *server, const Stream *stream, char *err, size_t errlen) {
    if (err && errlen) err[0] = '\0';
    if (!vn_transcode_server_valid(server)) {
        if (err && errlen) snprintf(err, errlen, "Enter a transcoding server address starting with http:// or https://");
        return NULL;
    }
    if (!stream || !web_url(stream->url)) {
        if (err && errlen) snprintf(err, errlen, "The transcoding server can only play HTTP or HTTPS streams");
        return NULL;
    }
    if (stream->nhdr < 0 || (stream->nhdr && (!stream->hdr_names || !stream->hdr_values))) {
        if (err && errlen) snprintf(err, errlen, "The stream headers are incomplete");
        return NULL;
    }
    size_t url_len = strlen(stream->url);
    if (url_len > MAX_TRANSCODE_TARGET) {
        if (err && errlen) snprintf(err, errlen, "The stream address is too long for the transcoding server");
        return NULL;
    }

    StrBuf source = { 0 };
    sb_append(&source, stream->url);
    if (!source.s || source.len != url_len) {
        sb_free(&source);
        if (err && errlen) snprintf(err, errlen, "Couldn't build the transcoding address");
        return NULL;
    }
    int added_header = 0;
    for (int i = 0; i < stream->nhdr; i++) {
        if (!stream->hdr_names[i] || !stream->hdr_values[i]) {
            sb_free(&source);
            if (err && errlen) snprintf(err, errlen, "The stream headers are incomplete");
            return NULL;
        }
        if (!*stream->hdr_values[i]) continue;
        if (strlen(stream->hdr_values[i]) > 4096) {
            sb_free(&source);
            if (err && errlen) snprintf(err, errlen, "A stream header is too long for the transcoding server");
            return NULL;
        }
        const char *name = NULL;
        if (!strcasecmp(stream->hdr_names[i], "User-Agent")) name = "User-Agent";
        else if (!strcasecmp(stream->hdr_names[i], "Referer") ||
                 !strcasecmp(stream->hdr_names[i], "Referrer")) name = "Referer";
        else {
            sb_free(&source);
            if (err && errlen) snprintf(err, errlen, "The transcoding server supports User-Agent and Referer headers only");
            return NULL;
        }
        char *value = url_encode_component(stream->hdr_values[i], 0);
        if (!value) {
            sb_free(&source);
            if (err && errlen) snprintf(err, errlen, "Couldn't encode the stream headers");
            return NULL;
        }
        size_t previous_len = source.len;
        sb_printf(&source, "%c%s=%s", added_header ? '&' : '|', name, value);
        free(value);
        if (source.len == previous_len || source.len > MAX_TRANSCODE_TARGET) {
            sb_free(&source);
            if (err && errlen) snprintf(err, errlen, "Couldn't build the transcoding address");
            return NULL;
        }
        added_header = 1;
    }

    char *encoded = url_encode_component(source.s, 0);
    sb_free(&source);
    if (!encoded) {
        if (err && errlen) snprintf(err, errlen, "Couldn't encode the stream address");
        return NULL;
    }
    size_t n = strlen(server);
    while (n > 0 && server[n - 1] == '/') n--;
    char *base = xstrndup(server, n);
    char *url = base ? str_printf("%s/play?url=%s", base, encoded) : NULL;
    free(base);
    free(encoded);
    if (!url && err && errlen) snprintf(err, errlen, "Couldn't build the transcoding address");
    return url;
}
