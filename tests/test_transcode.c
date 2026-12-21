#include "transcode.h"
#include "common.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #expr); \
        failures++; \
    } \
} while (0)

int main(void) {
    char *names[] = { "User-Agent", "Referer" };
    char *values[] = { "Vita Nuvio/1.0", "https://portal.example/" };
    Stream stream = {
        .url = "https://media.example/live.m3u8?token=a%2Fb",
        .hdr_names = names,
        .hdr_values = values,
        .nhdr = 2,
    };
    char err[160];
    CHECK(vn_transcode_server_valid("http://192.168.1.2:8088/"));
    CHECK(!vn_transcode_server_valid("http://"));
    CHECK(!vn_transcode_server_valid("http://server:8088/?x=1"));
    char *url = vn_transcode_url("http://192.168.1.2:8088/", &stream, err, sizeof err);
    CHECK(url != NULL);
    CHECK(url && str_starts_with(url, "http://192.168.1.2:8088/play?url="));
    CHECK(url && strstr(url, "User-Agent%3DVita%2520Nuvio%252F1.0") != NULL);
    CHECK(url && strstr(url, "Referer%3Dhttps%253A%252F%252Fportal.example%252F") != NULL);
    free(url);

    names[0] = "Authorization";
    url = vn_transcode_url("http://192.168.1.2:8088", &stream, err, sizeof err);
    CHECK(url == NULL);
    CHECK(strstr(err, "User-Agent and Referer") != NULL);

    names[0] = "User-Agent";
    url = vn_transcode_url("http://192.168.1.2:8088/path?token=x", &stream, err, sizeof err);
    CHECK(url == NULL);
    CHECK(*err != '\0');

    stream.url = "file:///tmp/video.mp4";
    url = vn_transcode_url("http://192.168.1.2:8088", &stream, err, sizeof err);
    CHECK(url == NULL);
    CHECK(strstr(err, "HTTP or HTTPS") != NULL);

    char long_url[16386];
    memcpy(long_url, "http://", 7);
    memset(long_url + 7, 'a', sizeof long_url - 8);
    long_url[sizeof long_url - 1] = '\0';
    stream.url = long_url;
    stream.nhdr = 0;
    url = vn_transcode_url("http://192.168.1.2:8088", &stream, err, sizeof err);
    CHECK(url == NULL);
    CHECK(strstr(err, "too long") != NULL);

    if (failures) return 1;
    puts("transcode: all checks passed");
    return 0;
}
