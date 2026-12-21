/* Stream picker: asks every stream add-on at once and lists the results, the
 * ones most likely to play on the Vita first. In auto-play mode (next episode)
 * it starts the stream that matches the previous one. */
#include "vn.h"
#include "jobs.h"
#include "json.h"
#include "subs.h"
#include "net.h"

#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#ifdef __vita__
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/devctl.h>
#include <psp2/io/stat.h>
#endif

#define POSTER_W 152
#define POSTER_H 228
static const struct {
    const char *name;
    int (*supports)(const PlayCtx *);
    int (*find)(const PlayCtx *, StreamList *);
} native_providers[] = {
    { VN_ANIZONE_NAME, vn_anizone_supports, vn_anizone_find },
    { VN_MOVIEBOX_NAME, vn_moviebox_supports, vn_moviebox_find },
};

#define STREAM_PROVIDERS (MAX_ADDONS + AS_LEN(native_providers))
#define STREAM_GROUPS (STREAM_PROVIDERS + 1)

typedef struct {
    VnScreen base;
    PlayCtx ctx;
    StreamList list;
    char **labels, **details;   /* display strings per stream */
    int nlab;
    int total_jobs, done_jobs;
    int fmovies_state;
    AsList sel;             /* index within the current group */
    int user_moved;
    /* streams grouped by add-on */
    char *groups[STREAM_GROUPS];
    int gcount[STREAM_GROUPS];
    int ngroups, group;
    int *items;             /* list indexes in the current group */
    int nitems;
    int zone;               /* 0 add-on tabs, 1 streams */
    int maxq;               /* Settings › Player › Stream quality (0 any) */
    /* which add-ons are still searching (shown while results arrive) */
    char *asked[STREAM_PROVIDERS];
    int asked_done[STREAM_PROVIDERS], nasked;
    int native_index[AS_LEN(native_providers)];
    AddonRef providers[STREAM_PROVIDERS];
    uint64_t health_ms[STREAM_PROVIDERS];
    int health_count[STREAM_PROVIDERS];
    VnChoice health;
    int above_hidden;       /* streams dropped for being above it */
    int none_low;           /* nothing at or below it: everything is shown */
    int autoplay;
    int download_busy;
    char *binge, *prev_addon;
    char *remembered_addon;
    int remembered_quality;
    uint64_t remembered_source;
    char remembered_format[16];
} Streams;

typedef struct {
    Streams *s;
    AddonRef ref;
    char *type, *id;
    StreamList result;
    int ok, provider, retry, native;
    uint64_t elapsed;
} StreamJob;

typedef struct {
    Streams *screen;
    Stream stream;
    char *path, *partial, *store, *type, *video_id, *label, *filename, *addon;
    AddonRef provider;
    AddonRef subtitle_addons[MAX_ADDONS];
    int subtitle_count;
    char *meta_id, *poster, *episode, *sub_lang;
    uint64_t identity, expected_size;
    char err[128];
    unsigned queue_id;
    int ok, paused, stop, wifi_only;
    HttpStream *input;
} DownloadJob;

#define DOWNLOAD_QUEUE_MAX 8
enum { DOWNLOAD_RUN, DOWNLOAD_PAUSE, DOWNLOAD_CANCEL, DOWNLOAD_WAIT_WIFI };
static DownloadJob *g_active_download;
static int g_download_percent;
static DownloadJob *g_download_queue[DOWNLOAD_QUEUE_MAX];
static int g_download_queue_count;
static char g_download_store[300];
static unsigned g_download_queue_id;
static uint64_t g_download_poll;
static pthread_mutex_t g_download_input_lock = PTHREAD_MUTEX_INITIALIZER;
static void save_download_queue(void);
static void submit_download(DownloadJob *job);
static DownloadJob *g_failed_download;

static const char *last_path_component(const char *s) {
    if (!s) return "";
    const char *a = strrchr(s, '/'), *b = strrchr(s, '\\');
    const char *p = a;
    if (b && (!p || b > p)) p = b;
    return p ? p + 1 : s;
}

static const char *video_extension(const char *s) {
    if (!s) return NULL;
    const char *end = strpbrk(s, "?#");
    size_t len = end ? (size_t)(end - s) : strlen(s);
    const char *dot = NULL;
    for (size_t i = 0; i < len; i++) {
        if (s[i] == '/') dot = NULL;
        else if (s[i] == '.') dot = s + i;
    }
    if (!dot) return NULL;
    static const char *const exts[] = { ".mp4", ".m4v", ".mov", ".mkv", ".avi", ".webm" };
    for (int i = 0; i < (int)AS_LEN(exts); i++)
        if ((size_t)(s + len - dot) == strlen(exts[i]) && strncasecmp(dot, exts[i], strlen(exts[i])) == 0) return dot;
    return NULL;
}

static int is_manifest_url(const char *url) {
    if (!url) return 0;
    const char *end = strpbrk(url, "?#");
    size_t len = end ? (size_t)(end - url) : strlen(url);
    const char *dot = NULL;
    for (size_t i = 0; i < len; i++) {
        if (url[i] == '/') dot = NULL;
        else if (url[i] == '.') dot = url + i;
    }
    if (!dot) return 0;
    size_t ext_len = (size_t)(url + len - dot);
    return (ext_len == 4 && (strncasecmp(dot, ".m3u", 4) == 0 || strncasecmp(dot, ".mpd", 4) == 0)) ||
           (ext_len == 5 && strncasecmp(dot, ".m3u8", 5) == 0);
}

static int stream_can_download(const Stream *st) {
    if (!st || !st->downloadable || !st->url || is_manifest_url(st->url)) return 0;
    return video_extension(st->url) || video_extension(st->filename);
}

static int download_destination_in_use(const char *path) {
    if (g_active_download && g_active_download->path && !strcmp(g_active_download->path, path)) return 1;
    for (int i = 0; i < g_download_queue_count; i++)
        if (g_download_queue[i]->path && !strcmp(g_download_queue[i]->path, path)) return 1;
    return 0;
}

static char *download_path(const Stream *st) {
    const char *src = st->filename && *st->filename ? st->filename : last_path_component(st->url);
    const char *end = strpbrk(src, "?#");
    size_t len = end ? (size_t)(end - src) : strlen(src);
    char name[128];
    size_t n = 0;
    for (size_t i = 0; i < len && n < sizeof(name) - 1; i++) {
        unsigned char c = (unsigned char)src[i];
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '(' || c == ')')
            name[n++] = (char)c;
        else if (c == ' ' && n && name[n - 1] != '_')
            name[n++] = '_';
    }
    while (n && name[n - 1] == '_') n--;
    if (!n || name[0] == '.') { memcpy(name, "video.mp4", 10); n = 9; }
    name[n] = '\0';

    const char *dir = "ux0:data/video";
    ensure_dir(dir);
    for (int suffix = 1; suffix <= 999; suffix++) {
        char *candidate = suffix == 1
            ? str_printf("%s/%s", dir, name)
            : str_printf("%s/%.*s (%d)%s", dir,
                         (int)(video_extension(name) ? video_extension(name) - name : strlen(name)),
                         name, suffix, video_extension(name) ? video_extension(name) : "");
        if (!candidate) return NULL;
        FILE *f = fopen(candidate, "rb");
        if (!f && !download_destination_in_use(candidate)) return candidate;
        if (f) fclose(f);
        free(candidate);
    }
    return NULL;
}

static int download_free_space(uint64_t *bytes) {
#ifdef __vita__
    SceIoDevInfo info;
    if (sceIoDevctl("ux0:", 0x3001, NULL, 0, &info, sizeof info) >= 0 && info.free_size >= 0) {
        *bytes = (uint64_t)info.free_size;
        return 1;
    }
#endif
    (void)bytes;
    return 0;
}

static uint64_t partial_size(const char *path) {
#ifdef __vita__
    SceIoStat info;
    if (sceIoGetstat(path, &info) >= 0 && info.st_size > 0) return (uint64_t)info.st_size;
#endif
    (void)path;
    return 0;
}

static char *partial_path(const DownloadJob *job) {
    uint64_t hash = UINT64_C(14695981039346656037);
    for (const unsigned char *c = (const unsigned char *)job->stream.url; *c; c++)
        hash = (hash ^ *c) * UINT64_C(1099511628211);
    return str_printf("%s.%016llx.part", job->path, (unsigned long long)hash);
}

static int is_partial(const char *name) {
    size_t len = strlen(name);
    return len > 5 && !strcmp(name + len - 5, ".part");
}

static char *download_record_path(const DownloadJob *job) {
    return job->partial && job->store
        ? str_printf("%s/download-%s.json", job->store, last_path_component(job->partial)) : NULL;
}

static void download_record(const DownloadJob *job, uint64_t total) {
    if (!job->provider.base_url || !job->type || !job->video_id) return;
    char *path = download_record_path(job);
    char *type = json_escape(job->type), *video = json_escape(job->video_id);
    char *label = json_escape(job->label), *filename = json_escape(job->filename);
    char *provider = json_escape(job->stream.addon_name);
    char *json = NULL;
    if (type && video && label && filename && provider)
        json = str_printf("{\"type\":%s,\"video\":%s,\"label\":%s,\"filename\":%s,"
                          "\"addon\":%s,\"source\":\"%016llx\",\"size\":%llu}", type, video,
                          label, filename, provider, (unsigned long long)job->identity, (unsigned long long)total);
    if (path && json) file_write_all(path, json, strlen(json));
    free(path);
    free(json);
    free(type);
    free(video);
    free(label);
    free(filename);
    free(provider);
}

static void download_job_free(DownloadJob *job) {
    if (!job) return;
    stream_free_fields(&job->stream);
    addonref_free(&job->provider);
    free(job->path);
    free(job->partial);
    free(job->store);
    free(job->type);
    free(job->video_id);
    free(job->label);
    free(job->filename);
    free(job->addon);
    for (int i = 0; i < job->subtitle_count; i++) addonref_free(&job->subtitle_addons[i]);
    free(job->meta_id);
    free(job->poster);
    free(job->episode);
    free(job->sub_lang);
    free(job);
}

static void download_provider(DownloadJob *job, const char *name) {
    for (int i = 0; name && *name && i < g_naddons; i++)
        if (g_addons[i]->name && !strcmp(g_addons[i]->name, name) &&
            addon_supports(g_addons[i], "stream", job->type, job->video_id)) {
            job->provider = addonref_make(g_addons[i]);
            return;
        }
}

static int download_refresh(DownloadJob *job) {
    if (!job->provider.base_url || !job->type || !job->video_id) return 0;
    Addon stub;
    addonref_stub(&job->provider, &stub);
    StreamList list;
    if (addon_fetch_streams(&stub, job->type, job->video_id, &list) != 0) return 0;
    int exact = -1, filename = -1, matches = 0;
    for (int i = 0; i < list.count; i++) {
        const Stream *candidate = &list.items[i];
        if (!stream_can_download(candidate)) continue;
        if (vn_stream_identity(candidate) == job->identity) { exact = i; break; }
        if (job->filename && *job->filename && candidate->filename && !strcmp(candidate->filename, job->filename)) {
            filename = i;
            matches++;
        }
    }
    int selected = exact >= 0 ? exact : matches == 1 ? filename : -1;
    if (selected >= 0) {
        stream_free_fields(&job->stream);
        stream_copy(&job->stream, &list.items[selected]);
    }
    streamlist_free(&list);
    return selected >= 0 && job->stream.url;
}

static int download_check_overlap(const char *path, uint64_t offset, uint64_t overlap, const int *stop,
                                  HttpStream *input, uint8_t *buffer) {
    if (!overlap) return 1;
#ifdef __vita__
    SceUID file = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (file < 0) return 0;
    int valid = sceIoLseek(file, (SceOff)offset, SCE_SEEK_SET) == (SceOff)offset;
#else
    FILE *file = fopen(path, "rb");
    if (!file) return 0;
    int valid = offset <= LONG_MAX && fseek(file, (long)offset, SEEK_SET) == 0;
#endif
    uint8_t original[1024];
    while (valid && overlap) {
        if (__atomic_load_n(stop, __ATOMIC_RELAXED)) { valid = 0; break; }
        size_t chunk = overlap < sizeof original ? overlap : sizeof original;
        int got = hs_read(input, buffer, chunk);
        if (got <= 0) { valid = 0; break; }
#ifdef __vita__
        int read_local = sceIoRead(file, original, (size_t)got);
#else
        int read_local = (int)fread(original, 1, (size_t)got, file);
#endif
        valid = read_local == got && !memcmp(original, buffer, (size_t)got);
        overlap -= (size_t)got;
    }
#ifdef __vita__
    sceIoClose(file);
#else
    fclose(file);
#endif
    return valid;
}

static HttpStream *download_open(const DownloadJob *job, uint64_t offset, int *status,
                                 uint64_t *total, uint64_t *start) {
    HttpHeader *headers = job->stream.nhdr > 0 ? calloc((size_t)job->stream.nhdr, sizeof(HttpHeader)) : NULL;
    if (job->stream.nhdr > 0 && !headers) return NULL;
    for (int i = 0; i < job->stream.nhdr; i++) {
        headers[i].name = job->stream.hdr_names[i];
        headers[i].value = job->stream.hdr_values[i];
    }
    HttpStream *input = hs_open(job->stream.url, headers, job->stream.nhdr, offset, status, total, start);
    free(headers);
    return input;
}

static void close_download_input(DownloadJob *job, HttpStream *input) {
    pthread_mutex_lock(&g_download_input_lock);
    job->input = NULL;
    pthread_mutex_unlock(&g_download_input_lock);
    hs_close(input);
}

static void save_offline_download(const DownloadJob *job) {
    char *record = str_printf("%s.info.json", job->path);
    char *id = json_escape(job->video_id), *type = json_escape(job->type);
    char *name = json_escape(job->label), *meta = json_escape(job->meta_id), *episode = json_escape(job->episode);
    if (record && id && type && name && meta && episode) {
        char *body = str_printf("{\"video\":%s,\"type\":%s,\"name\":%s,\"meta\":%s,\"episode\":%s}",
                                id, type, name, meta, episode);
        if (body) file_write_all(record, body, strlen(body));
        free(body);
    }
    free(record); free(id); free(type); free(name); free(meta); free(episode);
    char *data = NULL;
    size_t length = 0;
    if (job->poster && *job->poster && http_get(job->poster, NULL, 0, &data, &length, 1024 * 1024) == 200 && length) {
        char *path = str_printf("%s.art", job->path);
        if (path) file_write_all(path, data, length);
        free(path);
    }
    free(data);
    for (int i = 0; job->sub_lang && strcmp(job->sub_lang, "off") && i < job->subtitle_count; i++) {
        Addon addon;
        addonref_stub(&job->subtitle_addons[i], &addon);
        char *url = addon_resource_url(&addon, "subtitles", job->type, job->video_id, NULL);
        data = NULL;
        length = 0;
        SubTrack *tracks = NULL;
        int count = url && http_get(url, NULL, 0, &data, &length, 1024 * 1024) == 200
            ? subs_parse_list(data, length, addon.name, &tracks, 0) : 0;
        free(url);
        free(data);
        int saved = 0;
        for (int t = 0; t < count && !saved; t++) {
            const char *wanted = subs_lang_name(job->sub_lang), *actual = subs_lang_name(tracks[t].lang);
            if (strcasecmp(job->sub_lang, tracks[t].lang) && (!wanted || !actual || strcmp(wanted, actual))) continue;
            data = NULL;
            if (http_get(tracks[t].url, NULL, 0, &data, &length, 4 * 1024 * 1024) == 200) {
                SubCue *cues = NULL;
                int n = subs_parse_cues(data, length, &cues);
                if (n > 0) {
                    char *path = str_printf("%s.srt", job->path);
                    saved = path && file_write_all(path, data, length) == 0;
                    free(path);
                }
                subs_free_cues(cues, n);
            }
            free(data);
        }
        subs_free_list(tracks, count);
        if (saved) break;
    }
}

static void download_work(void *ud) {
    DownloadJob *j = ud;
    j->err[0] = 0;
    j->ok = 0;
    if (__atomic_load_n(&j->stop, __ATOMIC_RELAXED)) return;
    int had_link = j->stream.url != NULL;
    if (!had_link && !download_refresh(j)) {
        snprintf(j->err, sizeof j->err, "Couldn't refresh this download. Check the original add-on.");
        return;
    }
    if (!j->path || !j->partial) {
        snprintf(j->err, sizeof j->err, "Couldn't create a destination filename");
        return;
    }

    int status = 0;
    uint64_t total = 0, start = 0, written = partial_size(j->partial);
    if (had_link && written && j->expected_size) download_refresh(j);
    uint64_t overlap = written < 65536 ? written : 65536;
    uint64_t offset = written - overlap;
    HttpStream *input = download_open(j, offset, &status, &total, &start);
    if (!input && (status == 401 || status == 403 || status == 404 || status == 410) && download_refresh(j))
        input = download_open(j, offset, &status, &total, &start);
    pthread_mutex_lock(&g_download_input_lock);
    j->input = input;
    pthread_mutex_unlock(&g_download_input_lock);
    if (__atomic_load_n(&j->stop, __ATOMIC_RELAXED)) {
        close_download_input(j, input);
        return;
    }

    if (input && status == 200 && offset) {
        offset = 0;
        overlap = written;
    }
    uint8_t buf[64 * 1024];
    if (input && written && (start != offset || (offset && status != 206) ||
        (j->expected_size && j->expected_size != total) || (total && total < written) ||
        !download_check_overlap(j->partial, offset, overlap, &j->stop, input, buf))) {
        snprintf(j->err, sizeof j->err, "Couldn't verify the same file. The partial download was kept.");
        close_download_input(j, input);
        return;
    }
    if (!input || (status != 200 && status != 206) || start != offset) {
        if (status >= 400) snprintf(j->err, sizeof j->err, "Download failed (HTTP %d)", status);
        else snprintf(j->err, sizeof j->err, "Couldn't open this download at its saved position");
        close_download_input(j, input);
        return;
    }
    j->expected_size = total;
    download_record(j, total);
    uint64_t available = 0;
    if (total && download_free_space(&available) && total - written > available) {
        snprintf(j->err, sizeof j->err, "Not enough free space for this download");
        close_download_input(j, input);
        return;
    }
    FILE *output = fopen(j->partial, written ? "ab" : "wb");
    if (!output) {
        snprintf(j->err, sizeof j->err, "Can't write to ux0:data/video (check free space)");
        close_download_input(j, input);
        return;
    }
    int failed = 0;
    for (;;) {
        if (__atomic_load_n(&j->stop, __ATOMIC_RELAXED)) { failed = 1; break; }
        int n = hs_read(input, buf, sizeof buf);
        if (n < 0) { snprintf(j->err, sizeof j->err, "The download connection was interrupted"); failed = 1; break; }
        if (n == 0) break;
        if (fwrite(buf, 1, (size_t)n, output) != (size_t)n) {
            snprintf(j->err, sizeof j->err, "The Vita ran out of space while saving");
            failed = 1;
            break;
        }
        written += (uint64_t)n;
        if (total && written <= total)
            __atomic_store_n(&g_download_percent, (int)((double)written * 100 / total), __ATOMIC_RELAXED);
    }
    if (!failed && (!written || (total && written != total))) {
        snprintf(j->err, sizeof j->err, "The download ended before the complete file arrived");
        failed = 1;
    }
    if (fclose(output) != 0 && !failed) {
        snprintf(j->err, sizeof j->err, "Couldn't finish writing the downloaded file");
        failed = 1;
    }
    close_download_input(j, input);
    if (!failed && !__atomic_load_n(&j->stop, __ATOMIC_RELAXED)) {
        FILE *existing = fopen(j->path, "rb");
        if (existing) fclose(existing);
        if (!existing && rename(j->partial, j->path) == 0) {
            j->ok = 1;
            save_offline_download(j);
            char *record = download_record_path(j);
            if (record) remove(record);
            free(record);
        } else snprintf(j->err, sizeof j->err, "Couldn't finalize the downloaded file");
    }
}

static void downloads_scan(VnScreen *screen);
static JNode *offline_info(const char *name);

static void detach_download_screen(DownloadJob *job) {
    if (!job->screen) return;
    job->screen->download_busy--;
    vn_screen_release(&job->screen->base);
    job->screen = NULL;
}

static void discard_download_partial(DownloadJob *job) {
    if (job->partial) remove(job->partial);
    char *record = download_record_path(job);
    if (record) remove(record);
    free(record);
}

static void download_done(void *ud) {
    DownloadJob *job = ud;
    g_active_download = NULL;
    detach_download_screen(job);
    int stop = __atomic_load_n(&job->stop, __ATOMIC_RELAXED);
    if (job->ok) {
        if (job->store && !strcmp(job->store, store_dir())) {
            char *marker = vn_media_state_path("downloaded", job->video_id);
            if (marker) file_write_all(marker, job->path, strlen(job->path));
            free(marker);
        }
        vn_toast_ok("Download saved in ux0:data/video");
        download_job_free(job);
    } else if (stop == DOWNLOAD_CANCEL) {
        discard_download_partial(job);
        download_job_free(job);
        vn_toast("Download canceled");
    } else if (g_download_queue_count < DOWNLOAD_QUEUE_MAX) {
        job->paused = stop != DOWNLOAD_WAIT_WIFI;
        job->stop = DOWNLOAD_RUN;
        g_download_queue[g_download_queue_count++] = job;
        if (stop == DOWNLOAD_PAUSE) vn_toast("Download paused");
        else if (stop == DOWNLOAD_WAIT_WIFI) vn_toast("Download will resume on Wi-Fi");
        else vn_toast_err(job->err[0] ? job->err : "Download failed");
    } else {
        download_job_free(g_failed_download);
        g_failed_download = job;
        vn_toast_err(job->err[0] ? job->err : "Download paused");
    }
    save_download_queue();
    VnScreen *top = vn_top();
    if (top && top->resume == downloads_scan) downloads_scan(top);
}

static int same_download(const DownloadJob *left, const DownloadJob *right) {
    return left && right && left->video_id && right->video_id && left->store && right->store &&
           left->identity == right->identity && !strcmp(left->store, right->store) &&
           !strcmp(left->video_id, right->video_id);
}

static void append_download_record(StrBuf *json, const DownloadJob *job, int comma) {
    if (!job->addon || !job->video_id || !job->type) return;
    const char *values[] = { job->addon, job->type, job->video_id, job->label, job->filename,
                             last_path_component(job->path), last_path_component(job->partial), job->meta_id, job->episode, job->poster };
    char *escaped[AS_LEN(values)];
    int valid = 1;
    for (size_t i = 0; i < AS_LEN(values); i++) {
        escaped[i] = json_escape(values[i]);
        if (!escaped[i]) valid = 0;
    }
    if (valid) sb_printf(json, "%s{\"addon\":%s,\"type\":%s,\"video\":%s,\"label\":%s,"
                        "\"filename\":%s,\"path\":%s,\"partial\":%s,\"source\":\"%016llx\","
                        "\"paused\":%s,\"wifi\":%s,\"cancel\":%s,\"meta\":%s,\"episode\":%s,\"poster\":%s}",
                        comma ? "," : "", escaped[0], escaped[1], escaped[2], escaped[3], escaped[4], escaped[5], escaped[6],
                        (unsigned long long)job->identity,
                        job->paused || __atomic_load_n(&job->stop, __ATOMIC_RELAXED) == DOWNLOAD_PAUSE ? "true" : "false",
                        job->wifi_only ? "true" : "false",
                        __atomic_load_n(&job->stop, __ATOMIC_RELAXED) == DOWNLOAD_CANCEL ? "true" : "false",
                        escaped[7], escaped[8], escaped[9]);
    for (size_t i = 0; i < AS_LEN(values); i++) free(escaped[i]);
}

static void save_download_queue(void) {
    if (!*g_download_store) return;
    StrBuf json = { 0 };
    sb_append(&json, "[");
    if (g_active_download) append_download_record(&json, g_active_download, 0);
    for (int i = 0; i < g_download_queue_count; i++)
        append_download_record(&json, g_download_queue[i], json.len > 1);
    sb_append(&json, "]");
    char *path = str_printf("%s/download-queue.json", g_download_store);
    if (path && json.s) file_write_all(path, json.s, json.len);
    free(path);
    sb_free(&json);
}

static char *download_local_path(const char *leaf) {
    if (!leaf || !*leaf || *leaf == '.' || strpbrk(leaf, "/\\:")) return NULL;
    return str_printf("ux0:data/video/%s", leaf);
}

static void load_download_queue(void) {
    if (g_active_download || !strcmp(g_download_store, store_dir())) return;
    for (int i = 0; i < g_download_queue_count; i++) {
        detach_download_screen(g_download_queue[i]);
        download_job_free(g_download_queue[i]);
    }
    g_download_queue_count = 0;
    snprintf(g_download_store, sizeof g_download_store, "%s", store_dir());
    char *path = str_printf("%s/download-queue.json", g_download_store);
    size_t len = 0;
    char *text = path ? file_read_all(path, &len) : NULL;
    JNode *root = text ? json_parse(text, len) : NULL;
    for (const JNode *entry = root && root->type == J_ARR ? root->child : NULL;
         entry && g_download_queue_count < DOWNLOAD_QUEUE_MAX; entry = entry->next) {
        const char *addon = json_str(entry, "addon"), *type = json_str(entry, "type"), *video = json_str(entry, "video");
        if (!addon || !*addon || !type || !*type || !video || !*video) continue;
        DownloadJob *job = calloc(1, sizeof *job);
        if (!job) break;
        job->store = xstrdup(g_download_store);
        job->type = xstrdup(type);
        job->video_id = xstrdup(video);
        job->addon = xstrdup(addon);
        job->label = xstrdup(json_str(entry, "label"));
        job->meta_id = xstrdup(json_str(entry, "meta"));
        job->episode = xstrdup(json_str(entry, "episode"));
        job->poster = xstrdup(json_str(entry, "poster"));
        job->filename = xstrdup(json_str(entry, "filename"));
        job->path = download_local_path(json_str(entry, "path"));
        job->partial = download_local_path(json_str(entry, "partial"));
        const char *identity = json_str(entry, "source");
        job->identity = identity ? strtoull(identity, NULL, 16) : 0;
        job->paused = json_bool(entry, "paused", 0);
        job->wifi_only = json_bool(entry, "wifi", 0);
        if (json_bool(entry, "cancel", 0)) {
            discard_download_partial(job);
            download_job_free(job);
            continue;
        }
        job->queue_id = ++g_download_queue_id;
        FILE *complete = job->path ? fopen(job->path, "rb") : NULL;
        if (complete) {
            fclose(complete);
            download_job_free(job);
            continue;
        }
        char *record = download_record_path(job);
        size_t record_len = 0;
        char *record_text = record ? file_read_all(record, &record_len) : NULL;
        JNode *saved = record_text ? json_parse(record_text, record_len) : NULL;
        double total = json_num(saved, "size", 0);
        job->expected_size = total > 0 && total < 1e14 ? (uint64_t)total : 0;
        json_free(saved);
        free(record_text);
        free(record);
        g_download_queue[g_download_queue_count++] = job;
    }
    json_free(root);
    free(text);
    free(path);
}

static DownloadJob *take_queued_download(int index) {
    DownloadJob *job = g_download_queue[index];
    g_download_queue_count--;
    memmove(g_download_queue + index, g_download_queue + index + 1,
            (size_t)(g_download_queue_count - index) * sizeof *g_download_queue);
    return job;
}

static void stop_download(DownloadJob *job, int action) {
    __atomic_store_n(&job->stop, action, __ATOMIC_RELAXED);
    pthread_mutex_lock(&g_download_input_lock);
    hs_abort(job->input);
    pthread_mutex_unlock(&g_download_input_lock);
    save_download_queue();
}

void vn_download_tick(void) {
    if (g_active_download) {
        if (g_active_download->wifi_only && now_ms() >= g_download_poll) {
            g_download_poll = now_ms() + 1000;
            if (!__atomic_load_n(&g_active_download->stop, __ATOMIC_RELAXED) && !net_is_wifi())
                stop_download(g_active_download, DOWNLOAD_WAIT_WIFI);
        }
        return;
    }
    load_download_queue();
    if (!g_download_queue_count || g_manifests_pending || now_ms() < g_download_poll) return;
    g_download_poll = now_ms() + 1000;
    if (!net_is_connected()) return;
    for (int i = 0; i < g_download_queue_count; i++) {
        DownloadJob *job = g_download_queue[i];
        if (job->paused || (job->wifi_only && !net_is_wifi())) continue;
        if (!job->provider.base_url) download_provider(job, job->addon);
        if (!job->stream.url && !job->provider.base_url) {
            job->paused = 1;
            snprintf(job->err, sizeof job->err, "Original add-on unavailable");
            save_download_queue();
            continue;
        }
        if (!job->sub_lang) {
            const char *pref = settings_get("player.sublang");
            job->sub_lang = xstrdup(pref && *pref ? pref : "eng");
            for (int a = 0; a < g_naddons; a++)
                if (addon_supports(g_addons[a], "subtitles", job->type, job->video_id))
                    job->subtitle_addons[job->subtitle_count++] = addonref_make(g_addons[a]);
        }
        g_active_download = take_queued_download(i);
        __atomic_store_n(&g_download_percent, -1, __ATOMIC_RELAXED);
        save_download_queue();
        jobs_submit(download_work, download_done, job);
        break;
    }
}

static void submit_download(DownloadJob *job) {
    load_download_queue();
    int duplicate = same_download(g_active_download, job);
    for (int i = 0; !duplicate && i < g_download_queue_count; i++)
        duplicate = same_download(g_download_queue[i], job);
    if (duplicate || g_download_queue_count + !!g_active_download >= DOWNLOAD_QUEUE_MAX ||
        !job->store || strcmp(job->store, g_download_store)) {
        detach_download_screen(job);
        download_job_free(job);
        vn_toast(duplicate ? "That source is already in the download queue" : "The download queue is unavailable or full");
        return;
    }
    if (!job->addon) job->addon = xstrdup(job->stream.addon_name ? job->stream.addon_name : job->provider.name);
    if (!job->path && job->stream.url) job->path = download_path(&job->stream);
    if (job->path && !job->partial && job->stream.url) job->partial = partial_path(job);
    if (!job->path || !job->partial) {
        detach_download_screen(job);
        download_job_free(job);
        vn_toast_err("Couldn't create a destination filename");
        return;
    }
    job->queue_id = ++g_download_queue_id;
    job->paused = 0;
    job->stop = DOWNLOAD_RUN;
    g_download_queue[g_download_queue_count++] = job;
    save_download_queue();
    g_download_poll = 0;
    vn_download_tick();
    if (job != g_active_download) vn_toast_ok("Download queued");
}

static DownloadJob *download_from_partial(const char *name) {
    size_t len = strlen(name);
    if (len <= 22 || name[len - 22] != '.') return NULL;
    DownloadJob *job = calloc(1, sizeof *job);
    if (!job) return NULL;
    job->store = xstrdup(store_dir());
    job->partial = str_printf("ux0:data/video/%s", name);
    job->path = str_printf("ux0:data/video/%.*s", (int)(len - 22), name);
    char *record = download_record_path(job);
    size_t size = 0;
    char *text = record ? file_read_all(record, &size) : NULL;
    JNode *json = text ? json_parse(text, size) : NULL;
    if (json && job->path && job->partial) {
        job->type = xstrdup(json_str(json, "type"));
        job->video_id = xstrdup(json_str(json, "video"));
        job->label = xstrdup(json_str(json, "label"));
        job->filename = xstrdup(json_str(json, "filename"));
        const char *identity = json_str(json, "source");
        if (identity) job->identity = strtoull(identity, NULL, 16);
        double total = json_num(json, "size", 0);
        job->expected_size = total > 0 && total < 1e14 ? (uint64_t)total : 0;
        job->addon = xstrdup(json_str(json, "addon"));
        if (job->type && job->video_id) download_provider(job, job->addon);
    }
    json_free(json);
    free(text);
    free(record);
    if (job->provider.base_url) return job;
    download_job_free(job);
    return NULL;
}

#define MAX_LOCAL_VIDEOS 96
typedef struct {
    VnScreen base;
    AsList list;
    int count;
    VnChoice delete_choice, queue_choice;
    unsigned selected_job;
    char *delete_path;
    uint64_t free_bytes;
    int free_known;
    char *names[MAX_LOCAL_VIDEOS];
    char *titles[MAX_LOCAL_VIDEOS];
    char *video_ids[MAX_LOCAL_VIDEOS];
    char sizes[MAX_LOCAL_VIDEOS][32];
} Downloads;

static void downloads_scan(VnScreen *screen) {
    Downloads *downloads = (Downloads *)screen;
    for (int i = 0; i < downloads->count; i++) {
        free(downloads->names[i]);
        free(downloads->titles[i]);
        free(downloads->video_ids[i]);
    }
    downloads->count = 0;
    downloads->free_known = download_free_space(&downloads->free_bytes);
#ifdef __vita__
    SceUID dir = sceIoDopen("ux0:data/video");
    if (dir >= 0) {
        SceIoDirent file;
        while (downloads->count < MAX_LOCAL_VIDEOS && sceIoDread(dir, &file) > 0) {
            if (!SCE_S_ISREG(file.d_stat.st_mode) || (!video_extension(file.d_name) && !is_partial(file.d_name))) continue;
            int i = downloads->count;
            downloads->names[i] = xstrdup(file.d_name);
            if (!downloads->names[i]) continue;
            JNode *entry = offline_info(file.d_name);
            downloads->titles[i] = xstrdup(json_str(entry, "name"));
            downloads->video_ids[i] = xstrdup(json_str(entry, "video"));
            json_free(entry);
            snprintf(downloads->sizes[i], sizeof downloads->sizes[i], "%s%.1f MB",
                     is_partial(file.d_name) ? "Partial · " : "", (double)file.d_stat.st_size / 1048576.0);
            downloads->count++;
        }
        sceIoDclose(dir);
    }
#endif
}

static void manage_download_job(Downloads *downloads, int action) {
    DownloadJob *job = g_active_download;
    if (job && job->queue_id == downloads->selected_job) {
        if (action == 0 || action == 2) {
            stop_download(job, action == 0 ? DOWNLOAD_PAUSE : DOWNLOAD_CANCEL);
        }
        return;
    }
    for (int i = 0; i < g_download_queue_count; i++) {
        job = g_download_queue[i];
        if (job->queue_id != downloads->selected_job) continue;
        if (action == 0) job->paused = !job->paused;
        else if (action == 1) {
            take_queued_download(i);
            memmove(g_download_queue + 1, g_download_queue,
                    (size_t)g_download_queue_count * sizeof *g_download_queue);
            g_download_queue[0] = job;
            g_download_queue_count++;
        } else if (action == 2) {
            take_queued_download(i);
            discard_download_partial(job);
            detach_download_screen(job);
            download_job_free(job);
            downloads_scan(&downloads->base);
        }
        save_download_queue();
        g_download_poll = 0;
        return;
    }
}

static JNode *offline_info(const char *name) {
    char *path = str_printf("ux0:data/video/%s.info.json", name);
    size_t size = 0;
    char *data = path ? file_read_all(path, &size) : NULL;
    JNode *entry = data ? json_parse(data, size) : NULL;
    free(data);
    free(path);
    return entry;
}

static void downloads_frame(VnScreen *screen) {
    Downloads *downloads = (Downloads *)screen;
    as_ambient(as_hexa(0, 0));
    as_backdrop();
    char status[64];
    int percent = __atomic_load_n(&g_download_percent, __ATOMIC_RELAXED);
    if (g_active_download && percent >= 0)
        snprintf(status, sizeof status, "Downloading %d%% · %d queued", percent, g_download_queue_count);
    else if (g_active_download) snprintf(status, sizeof status, "Download in progress");
    else if (downloads->free_known)
        snprintf(status, sizeof status, "%.2f GB free on ux0:", (double)downloads->free_bytes / 1073741824.0);
    else snprintf(status, sizeof status, "Saved on this Vita");
    vn_back_title(as_frame_top(), net_is_connected() ? "Downloads" : "Offline Home", status);
    AsRowSpec rows[MAX_LOCAL_VIDEOS + DOWNLOAD_QUEUE_MAX + 2];
    char active_detail[40];
    int jobs = 0;
    int active_visible = g_active_download && !strcmp(g_download_store, store_dir());
    int queue_count = !strcmp(g_download_store, store_dir()) ? g_download_queue_count : 0;
    if (active_visible) {
        int stopping = __atomic_load_n(&g_active_download->stop, __ATOMIC_RELAXED);
        if (stopping) snprintf(active_detail, sizeof active_detail, "%s", stopping == DOWNLOAD_CANCEL ? "Canceling…" : "Pausing…");
        else if (percent < 0) snprintf(active_detail, sizeof active_detail, "Opening download");
        else snprintf(active_detail, sizeof active_detail, "Downloading · %d%%", percent);
        rows[jobs++] = (AsRowSpec){ as_icon_download, g_active_download->label ? g_active_download->label : "Download",
                                   active_detail, NULL, AS_ACC_CHEVRON };
    }
    for (int i = 0; i < queue_count; i++)
        rows[jobs++] = (AsRowSpec){ as_icon_clock, g_download_queue[i]->label ? g_download_queue[i]->label : "Download",
                                   g_download_queue[i]->paused ? (*g_download_queue[i]->err ? g_download_queue[i]->err : "Paused") :
                                   g_download_queue[i]->wifi_only ? "Queued · Wi-Fi only" : "Queued",
                                   NULL, AS_ACC_CHEVRON };
    char file_details[MAX_LOCAL_VIDEOS][64];
    for (int i = 0; i < downloads->count; i++) {
        const Progress *progress = progress_get(downloads->video_ids[i]);
        if (progress_is_resumable(progress))
            snprintf(file_details[i], sizeof file_details[i], "Resume at %llu:%02llu · %s",
                     (unsigned long long)(progress->position_ms / 60000),
                     (unsigned long long)(progress->position_ms / 1000 % 60), downloads->sizes[i]);
        else snprintf(file_details[i], sizeof file_details[i], "%s", downloads->sizes[i]);
        rows[jobs + i] = (AsRowSpec){ is_partial(downloads->names[i]) ? as_icon_download : as_icon_play,
                                    downloads->titles[i] && *downloads->titles[i] ? downloads->titles[i] : downloads->names[i],
                                    file_details[i], NULL, AS_ACC_CHEVRON };
    }
    int retry = !g_active_download && g_failed_download && g_failed_download->store &&
                !strcmp(g_failed_download->store, store_dir());
    if (retry) rows[jobs + downloads->count] = (AsRowSpec){ as_icon_refresh, "Resume last download",
        g_failed_download->label, NULL, AS_ACC_CHEVRON };
    if (!jobs && !downloads->count && !retry)
        as_empty(as_frame_body(), as_icon_download, "No saved videos", "Download a direct file from the stream picker.", AS_BACK, "Back");
    AsRect list_area = as_frame_body();
    AsRect art_area = as_cut_right(&list_area, POSTER_W + AS_U(2));
    int chosen = vn_list(as_id("vn.downloads"), list_area, rows, jobs + downloads->count + retry,
                         &downloads->list, !downloads->delete_choice.open && !downloads->queue_choice.open, NULL);
    int file_focus = downloads->list.index - jobs;
    if (file_focus >= 0 && file_focus < downloads->count && !is_partial(downloads->names[file_focus])) {
        char *url = str_printf("file://ux0:data/video/%s.art", downloads->names[file_focus]);
        AsArt art = vn_cover_art(url, POSTER_W, POSTER_H, rows[downloads->list.index].label, NULL);
        as_art(as_rect(art_area.x + AS_U(2), art_area.y, POSTER_W, POSTER_H), AS_R_MD, &art);
        free(url);
    }
    if (downloads->queue_choice.open) {
        int selection = vn_choice_frame(&downloads->queue_choice);
        if (selection >= 0) {
            if (downloads->queue_choice.tag == 1 && selection == 1) selection = 2;
            else if (downloads->queue_choice.tag == 1 && selection > 1) selection = -1;
            if (selection >= 0 && selection < 3) manage_download_job(downloads, selection);
        }
        return;
    }
    if (chosen >= 0 && chosen < jobs) {
        int active = active_visible && chosen == 0;
        DownloadJob *job = active ? g_active_download : g_download_queue[chosen - active_visible];
        downloads->selected_job = job->queue_id;
        const char *active_options[] = { "Pause", "Cancel and delete partial file", "Back" };
        const char *queued_options[] = { job->paused ? "Resume" : "Pause", "Move to front", "Cancel and delete partial file", "Back" };
        vn_choice_open(&downloads->queue_choice, job->label ? job->label : "Download",
                       active ? active_options : queued_options, active ? 3 : 4, 0, active ? 1 : 0);
        return;
    }
    if (chosen >= 0) chosen -= jobs;
    if (downloads->delete_choice.open) {
        int action = vn_choice_frame(&downloads->delete_choice);
        if (action == 1 && downloads->delete_path && !g_active_download) {
            if (remove(downloads->delete_path) == 0) {
                const char *suffixes[] = { ".art", ".srt", ".info.json" };
                for (size_t i = 0; i < AS_LEN(suffixes); i++) {
                    char *extra = str_printf("%s%s", downloads->delete_path, suffixes[i]);
                    if (extra) remove(extra);
                    free(extra);
                }
                DownloadJob descriptor = { .partial = downloads->delete_path, .store = (char *)store_dir() };
                char *record = download_record_path(&descriptor);
                if (record) remove(record);
                free(record);
                if (g_failed_download && g_failed_download->partial &&
                    !strcmp(g_failed_download->partial, downloads->delete_path)) {
                    download_job_free(g_failed_download);
                    g_failed_download = NULL;
                }
                downloads_scan(screen);
                vn_toast_ok("Download deleted");
            } else vn_toast_err("Couldn't delete the file");
        }
        return;
    }
    if (as_pressed(AS_TRIANGLE) && !g_active_download && downloads->list.index >= jobs &&
        downloads->list.index - jobs < downloads->count) {
        const char *options[] = { "Cancel", "Delete file" };
        free(downloads->delete_path);
        downloads->delete_path = str_printf("ux0:data/video/%s", downloads->names[downloads->list.index - jobs]);
        if (downloads->delete_path) vn_choice_open(&downloads->delete_choice, "Delete download?", options, 2, 0, 0);
        return;
    }
    if (chosen >= 0 && chosen < downloads->count) {
        const char *name = downloads->names[chosen];
        if (is_partial(name)) {
            if (g_active_download) { vn_toast("Wait for the current download to finish"); return; }
            DownloadJob *job = download_from_partial(name);
            if (job) submit_download(job);
            else vn_toast_err("Couldn't find the original add-on for this partial file");
            return;
        }
        char *url = str_printf("file://ux0:data/video/%s", name);
        if (url) {
            Stream item = { .url = url, .name = (char *)name, .addon_name = "Downloads" };
            StreamList list = { .items = &item, .count = 1 };
            JNode *entry = offline_info(name);
            const char *title = json_str(entry, "name"), *meta = json_str(entry, "meta");
            const char *video = json_str(entry, "video"), *type = json_str(entry, "type");
            PlayCtx context = { .name = (char *)(title && *title ? title : name),
                                .video_id = (char *)(video && *video ? video : NULL),
                                .meta_id = (char *)(meta && *meta ? meta : video),
                                .type = (char *)type, .ep_label = (char *)json_str(entry, "episode") };
            if (!context.meta_id || !context.type || !*context.type) context.video_id = NULL;
            vn_push(scr_player_create(&list, 0, &context));
            json_free(entry);
            free(url);
        }
    } else if (chosen >= 0 && retry) {
        DownloadJob *job = g_failed_download;
        g_failed_download = NULL;
        submit_download(job);
    }
    if (as_pressed(AS_SQUARE)) downloads_scan(screen);
    if (as_pressed(AS_BACK)) vn_pop();
    AsHint hints[] = { { AS_CONFIRM, 0, "Select" }, { AS_SQUARE, 0, "Refresh" },
                       { AS_BACK, 0, "Back" }, { AS_TRIANGLE, 0, "Delete" } };
    as_hints(as_frame_hints(), hints, !g_active_download && downloads->count ? 4 : 3);
}

static void downloads_destroy(VnScreen *screen) {
    Downloads *downloads = (Downloads *)screen;
    vn_choice_free(&downloads->delete_choice);
    vn_choice_free(&downloads->queue_choice);
    free(downloads->delete_path);
    for (int i = 0; i < downloads->count; i++) {
        free(downloads->names[i]);
        free(downloads->titles[i]);
        free(downloads->video_ids[i]);
    }
}

VnScreen *scr_downloads_create(void) {
    Downloads *downloads = calloc(1, sizeof *downloads);
    if (!downloads) return NULL;
    downloads->base.frame = downloads_frame;
    downloads->base.resume = downloads_scan;
    downloads->base.destroy = downloads_destroy;
    downloads_scan(&downloads->base);
    return &downloads->base;
}

typedef struct { VnScreen base; AsList list; } TonightScreen;

static void tonight_frame(VnScreen *screen) {
    TonightScreen *queue = (TonightScreen *)screen;
    as_ambient(as_hexa(0, 0));
    as_backdrop();
    int count = tonight_count();
    vn_back_title(as_frame_top(), "Tonight’s queue", NULL);
    AsRowSpec rows[20];
    for (int i = 0; i < count; i++) {
        const PlayCtx *ctx = tonight_at(i);
        rows[i] = (AsRowSpec){ as_icon_play, ctx->name ? ctx->name : ctx->meta_id, ctx->ep_label, NULL, AS_ACC_CHEVRON };
    }
    int selected = vn_list(as_id("vn.tonight"), as_frame_body(), rows, count, &queue->list, true, NULL);
    if (!count)
        as_empty(as_frame_body(), as_icon_list, "Your queue is empty", "Add a movie or episode from its Watch options.", AS_BACK, "Back");
    PlayCtx ctx;
    if (selected >= 0 && tonight_take(selected, &ctx)) {
        vn_push(scr_streams_create(&ctx, NULL, NULL, 1));
        playctx_clear(&ctx);
    } else if (count && as_pressed(AS_SQUARE)) tonight_take(queue->list.index, NULL);
    if (as_pressed(AS_BACK)) vn_pop();
    AsHint hints[] = { { AS_CONFIRM, 0, "Play" }, { AS_SQUARE, 0, "Remove" }, { AS_BACK, 0, "Back" } };
    as_hints(as_frame_hints(), hints, 3);
}

VnScreen *scr_tonight_create(void) {
    TonightScreen *queue = calloc(1, sizeof *queue);
    if (!queue) return NULL;
    queue->base.frame = tonight_frame;
    return &queue->base;
}

static void start_download(Streams *s, int idx) {
    if (idx < 0 || idx >= s->list.count || !stream_can_download(&s->list.items[idx])) return;
    DownloadJob *j = calloc(1, sizeof(*j));
    if (!j) { vn_toast_err("Couldn't start the download"); return; }
    j->screen = s;
    stream_copy(&j->stream, &s->list.items[idx]);
    j->store = xstrdup(store_dir());
    j->type = xstrdup(s->ctx.type);
    j->video_id = xstrdup(s->ctx.video_id);
    j->meta_id = xstrdup(s->ctx.meta_id);
    j->episode = xstrdup(s->ctx.ep_label);
    j->poster = xstrdup(s->ctx.poster);
    const char *title = s->ctx.name ? s->ctx.name : "Download";
    j->label = s->ctx.ep_label ? str_printf("%s · %s", title, s->ctx.ep_label) : xstrdup(title);
    j->filename = xstrdup(j->stream.filename);
    j->identity = vn_stream_identity(&j->stream);
    download_provider(j, j->stream.addon_name);
    s->download_busy++;
    vn_screen_retain(&s->base);
    submit_download(j);
}

typedef struct {
    AddonRef addons[MAX_ADDONS];
    int count;
    char *type, *id, *store, *poster, *meta, *label, *episode;
    DownloadJob *download;
    int wifi_only;
} EpisodeDownload;

static void episode_download_work(void *data) {
    EpisodeDownload *job = data;
    for (int i = 0; i < job->count && !job->download; i++) {
        Addon addon;
        StreamList list = { 0 };
        addonref_stub(&job->addons[i], &addon);
        if (addon_fetch_streams(&addon, job->type, job->id, &list) == 0) {
            for (int j = 0; j < list.count; j++) {
                const Stream *stream = &list.items[j];
                if (!stream_can_download(stream) || stream->compat == COMPAT_UNLIKELY) continue;
                job->download = calloc(1, sizeof *job->download);
                if (job->download) stream_copy(&job->download->stream, stream);
                break;
            }
        }
        streamlist_free(&list);
    }
}

static void episode_download_done(void *data) {
    EpisodeDownload *job = data;
    if (job->download && !strcmp(job->store, store_dir())) {
        DownloadJob *download = job->download;
        download->store = xstrdup(job->store);
        download->wifi_only = job->wifi_only;
        download->type = xstrdup(job->type);
        download->video_id = xstrdup(job->id);
        download->label = xstrdup(job->label);
        download->meta_id = xstrdup(job->meta);
        download->episode = xstrdup(job->episode);
        download->poster = xstrdup(job->poster);
        download->filename = xstrdup(download->stream.filename);
        download->identity = vn_stream_identity(&download->stream);
        download_provider(download, download->stream.addon_name);
        submit_download(download);
    }
    else if (!job->download) vn_toast("No approved direct file for the next episode");
    else download_job_free(job->download);
    for (int i = 0; i < job->count; i++) addonref_free(&job->addons[i]);
    free(job->type);
    free(job->id);
    free(job->store);
    free(job->poster);
    free(job->meta);
    free(job->label);
    free(job->episode);
    free(job);
}

void vn_download_episode(const PlayCtx *ctx, const char *preferred_addon, int wifi_only) {
    if (!ctx || !ctx->type || !ctx->nq || !ctx->q_ids[0]) return;
    const char *type = ctx->type, *id = ctx->q_ids[0];
    char *marker = vn_media_state_path("downloaded", id);
    char *saved_path = marker ? file_read_all(marker, NULL) : NULL;
    FILE *saved = saved_path ? fopen(saved_path, "rb") : NULL;
    free(saved_path);
    free(marker);
    if (saved) {
        fclose(saved);
        if (!wifi_only) vn_toast("Next episode is already downloaded");
        return;
    }
    if (g_download_queue_count >= DOWNLOAD_QUEUE_MAX) { vn_toast("The download queue is full"); return; }
    EpisodeDownload *job = calloc(1, sizeof *job);
    if (!job) return;
    job->type = xstrdup(type);
    job->id = xstrdup(id);
    job->store = xstrdup(store_dir());
    job->wifi_only = wifi_only;
    if (!job->store) { free(job->id); free(job->type); free(job); return; }
    job->poster = xstrdup(ctx->poster);
    job->meta = xstrdup(ctx->meta_id);
    job->episode = xstrdup(ctx->q_labels[0]);
    job->label = str_printf("%s%s%s", ctx->name ? ctx->name : "Next episode",
                            job->episode ? " · " : "", job->episode ? job->episode : "");
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < g_naddons && job->count < MAX_ADDONS; i++) {
            Addon *addon = g_addons[i];
            bool preferred = preferred_addon && addon->name && !strcmp(addon->name, preferred_addon);
            if (preferred != (pass == 0) || !addon_supports(addon, "stream", type, id)) continue;
            job->addons[job->count++] = addonref_make(addon);
        }
    }
    vn_toast("Looking for an approved next-episode download");
    jobs_submit(episode_download_work, episode_download_done, job);
}

static void stream_work(void *ud) {
    StreamJob *j = ud;
    uint64_t start = now_ms();
    if (j->native >= 0) {
        j->ok = native_providers[j->native].find(&j->s->ctx, &j->result) == 0;
    } else {
        Addon stub;
        addonref_stub(&j->ref, &stub);
        j->ok = addon_fetch_streams(&stub, j->type, j->id, &j->result) == 0;
    }
    j->elapsed = now_ms() - start;
}

static void free_labels(Streams *s) {
    for (int i = 0; i < s->nlab; i++) { free(s->labels[i]); free(s->details[i]); }
    free(s->labels); free(s->details);
    s->labels = s->details = NULL;
    s->nlab = 0;
}

/* "a\nb\nc" -> "a  ·  b  ·  c" (first `max` lines) */
static char *join_lines(const char *src, int max) {
    if (!src) return xstrdup("");
    char *own = xstrdup(src);
    vn_strip_symbols(own);
    const char *t = own;
    StrBuf b;
    memset(&b, 0, sizeof(b));
    int lines = 0;
    const char *p = t;
    while (*p && lines < max) {
        const char *e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        while (n && (p[n - 1] == ' ' || p[n - 1] == '\r')) n--;
        if (n) {
            char *seg = xstrndup(p, n);
            if (lines) sb_append(&b, "  \xC2\xB7  ");
            sb_append(&b, seg);
            free(seg);
            lines++;
        }
        if (!e) break;
        p = e + 1;
    }
    char *out = b.s ? b.s : xstrdup("");
    free(own);
    return out;
}

static const char *stream_format(const char *url) {
    if (!url) return NULL;
    if (str_icontains(url, "format=mpd")) return "DASH";
    if (str_icontains(url, "format=m3u8") || str_icontains(url, "/hls/")) return "HLS";
    const char *end = url + strcspn(url, "?#");
    size_t len = (size_t)(end - url);
    if (len >= 4 && !strncasecmp(end - 4, ".mpd", 4)) return "DASH";
    if ((len >= 5 && !strncasecmp(end - 5, ".m3u8", 5)) ||
        (len >= 4 && !strncasecmp(end - 4, ".m3u", 4))) return "HLS";
    if (len >= 4 && !strncasecmp(end - 4, ".mp4", 4)) return "MP4";
    if (len >= 4 && !strncasecmp(end - 4, ".mkv", 4)) return "MKV";
    if (len >= 3 && !strncasecmp(end - 3, ".ts", 3)) return "MPEG-TS";
    return NULL;
}

static int played_before(const Streams *s, const Stream *stream) {
    return s->remembered_source && s->remembered_source == vn_stream_identity(stream);
}

static void rebuild_labels(Streams *s) {
    free_labels(s);
    int n = s->list.count;
    if (!n) return;
    s->labels = calloc((size_t)n, sizeof(char *));
    s->details = calloc((size_t)n, sizeof(char *));
    if (!s->labels || !s->details) { free(s->labels); free(s->details); s->labels = s->details = NULL; return; }
    for (int i = 0; i < n; i++) {
        Stream *st = &s->list.items[i];
        char *name = join_lines(st->name, 2);
        s->labels[i] = name[0] ? name : (free(name), xstrdup(st->addon_name ? st->addon_name : "Stream"));
        char *title = join_lines(st->title, 2);
        int played = played_before(s, st);
        const char *format = played && *s->remembered_format ? s->remembered_format : stream_format(st->url);
        if (!format) format = stream_format(st->filename);
        int quality = st->quality;
        if (!quality) quality = stream_label_quality(st->name);
        if (!quality) quality = stream_label_quality(st->title);
        if (!quality) quality = stream_label_quality(st->filename);
        char resolution[16] = "";
        if (quality) snprintf(resolution, sizeof resolution, "%dp", quality);
        const char *compat = played ? "Played before" :
            st->compat == COMPAT_UNLIKELY ? "May need transcoding" : NULL;
        const char *parts[] = { title, resolution, format, compat };
        StrBuf detail = { 0 };
        for (size_t part = 0; part < AS_LEN(parts); part++) {
            const char *value = parts[part];
            if (!value || !*value) continue;
            if (part > 0 && part < 3 && (str_icontains(s->labels[i], value) || str_icontains(title, value))) continue;
            if (detail.len) sb_append(&detail, " · ");
            sb_append(&detail, value);
        }
        s->details[i] = detail.s;
        free(title);
    }
    s->nlab = n;
}

/* Keep only streams at or below the chosen quality (unknown quality stays). If none are,
 * keep everything and say so rather than show an empty list. */
static int above_quality_limit(const Stream *stream, int limit) {
    if (stream->quality <= limit) return 0;
    /* Native provider rows are explicit quality choices. */
    return !stream->addon_name || (strcmp(stream->addon_name, VN_ANIZONE_NAME) &&
                                  strcmp(stream->addon_name, VN_MOVIEBOX_NAME));
}

static void apply_quality(Streams *s) {
    s->none_low = 0;
    if (!s->maxq) return;
    int low = 0, above = 0;
    for (int i = 0; i < s->list.count; i++) {
        int q = s->list.items[i].quality;
        if (above_quality_limit(&s->list.items[i], s->maxq)) above++;
        else if (q > 0 && q <= s->maxq) low++;
    }
    if (!above) return;
    if (!low) { s->none_low = 1; return; }
    int w = 0;
    for (int i = 0; i < s->list.count; i++) {
        if (above_quality_limit(&s->list.items[i], s->maxq)) { stream_free_fields(&s->list.items[i]); continue; }
        s->list.items[w++] = s->list.items[i];
    }
    s->above_hidden += s->list.count - w;
    s->list.count = w;
}

static void start_index(Streams *s, int idx) {
    if (idx < 0 || idx >= s->list.count) return;
    s->autoplay = 0;
    PlayCtx ctx = s->ctx;
    s->ctx.fast_resume = 0;
    vn_push(scr_player_create(&s->list, idx, &ctx));
}

static int addon_order(const char *name) {
    for (int i = 0; i < g_naddons; i++)
        if (name && g_addons[i]->name && !strcmp(g_addons[i]->name, name)) return i;
    return MAX_ADDONS;
}

static void free_groups(Streams *s) {
    for (int i = 0; i < s->ngroups; i++) free(s->groups[i]);
    s->ngroups = 0;
    free(s->items);
    s->items = NULL;
    s->nitems = 0;
}

/* the current group's streams, best first (the list is already sorted) */
static void select_group(Streams *s, int g, int keep_idx) {
    s->group = AS_CLAMP(g, 0, s->ngroups ? s->ngroups - 1 : 0);
    free(s->items);
    s->items = calloc((size_t)(s->list.count ? s->list.count : 1), sizeof(int));
    s->nitems = 0;
    int sel = 0;
    for (int i = 0; s->items && i < s->list.count && s->ngroups; i++) {
        const char *a = s->list.items[i].addon_name ? s->list.items[i].addon_name : "";
        if (strcmp(a, s->groups[s->group])) continue;
        if (i == keep_idx) sel = s->nitems;
        s->items[s->nitems++] = i;
    }
    as_list_set(&s->sel, s->nitems, sel);
    s->sel.scroll_target = AS_MAX(0.f, sel - 2.f);
}

static void request_fmovies(Streams *s);

static void rebuild_groups(Streams *s, int keep_idx) {
    char *cur = s->ngroups ? xstrdup(s->groups[s->group]) : NULL;
    free_groups(s);
    for (int i = 0; i < s->list.count; i++) {
        const char *a = s->list.items[i].addon_name ? s->list.items[i].addon_name : "";
        int found = -1;
        for (int g = 0; g < s->ngroups; g++) if (!strcmp(s->groups[g], a)) { found = g; break; }
        if (found < 0 && s->ngroups < STREAM_GROUPS) { found = s->ngroups; s->groups[s->ngroups] = xstrdup(a); s->gcount[s->ngroups++] = 0; }
        if (found >= 0) s->gcount[found]++;
    }
    for (int i = -1; i < (int)AS_LEN(native_providers); i++) {
        const char *name = i < 0
            ? (vn_fmovies_supports(&s->ctx) ? "Fmovies" : NULL)
            : (s->native_index[i] >= 0 ? native_providers[i].name : NULL);
        if (!name || s->ngroups >= STREAM_GROUPS) continue;
        int exists = 0;
        for (int g = 0; g < s->ngroups; g++)
            if (!strcmp(s->groups[g], name)) exists = 1;
        if (!exists) {
            s->gcount[s->ngroups] = 0;
            s->groups[s->ngroups++] = xstrdup(name);
        }
    }
    /* add-ons in installed order */
    for (int a = 1; a < s->ngroups; a++)
        for (int b = a; b > 0 && addon_order(s->groups[b]) < addon_order(s->groups[b - 1]); b--) {
            char *t = s->groups[b]; s->groups[b] = s->groups[b - 1]; s->groups[b - 1] = t;
            int c = s->gcount[b]; s->gcount[b] = s->gcount[b - 1]; s->gcount[b - 1] = c;
        }
    int g = 0;
    const char *want = cur;
    if (!s->user_moved && s->remembered_source)
        for (int i = 0; i < s->list.count; i++)
            if (played_before(s, &s->list.items[i])) {
                for (int group = 0; group < s->ngroups; group++)
                    if (s->list.items[i].addon_name && !strcmp(s->list.items[i].addon_name, s->groups[group])) {
                        select_group(s, group, i);
                        break;
                    }
                free(cur);
                return;
            }
    if (!s->user_moved && s->remembered_addon) {
        for (int i = 0; i < s->list.count; i++) {
            const Stream *stream = &s->list.items[i];
            if (!stream->addon_name || strcmp(stream->addon_name, s->remembered_addon) ||
                stream->compat != COMPAT_LIKELY) continue;
            want = s->remembered_addon;
            keep_idx = i;
            if (stream->quality == s->remembered_quality) break;
        }
    }
    if (!want && keep_idx >= 0 && keep_idx < s->list.count) want = s->list.items[keep_idx].addon_name;
    if (!want && s->list.count) want = s->list.items[0].addon_name;   /* the add-on with the best stream */
    for (int i = 0; want && i < s->ngroups; i++) if (!strcmp(s->groups[i], want)) g = i;
    select_group(s, g, keep_idx);
    free(cur);
}

static void try_autoplay(Streams *s, int all_done) {
    if (!s->autoplay || s->list.count == 0) {
        if (s->autoplay && all_done) {
            s->autoplay = 0;
            vn_toast(s->ctx.fast_resume ? "No stream found for this title" : "No stream found for the next episode");
            s->ctx.fast_resume = 0;
        }
        return;
    }
    if (s->binge)
        for (int i = 0; i < s->list.count; i++)
            if (s->list.items[i].binge_group && !strcmp(s->list.items[i].binge_group, s->binge)) { start_index(s, i); return; }
    if (!all_done) return;
    if (s->ctx.fast_resume)
        for (int i = 0; i < s->list.count; i++)
            if (played_before(s, &s->list.items[i])) { start_index(s, i); return; }
    for (int i = 0; i < s->list.count; i++)
        if (s->prev_addon && s->list.items[i].addon_name && !strcmp(s->list.items[i].addon_name, s->prev_addon) &&
            s->list.items[i].compat == COMPAT_LIKELY) { start_index(s, i); return; }
    if (s->ctx.fast_resume && s->remembered_addon)
        for (int i = 0; i < s->list.count; i++)
            if (s->list.items[i].addon_name && !strcmp(s->list.items[i].addon_name, s->remembered_addon) &&
                s->list.items[i].quality == s->remembered_quality && s->list.items[i].compat == COMPAT_LIKELY)
                { start_index(s, i); return; }
    for (int i = 0; i < s->list.count; i++)
        if (s->list.items[i].compat == COMPAT_LIKELY) { start_index(s, i); return; }
    s->autoplay = 0;
    vn_toast(s->ctx.fast_resume ? "Choose a source to resume" : "Choose a stream for the next episode");
    s->ctx.fast_resume = 0;
}

typedef struct {
    Streams *screen;
    StreamList result;
    int status;
    int alpha;
} FmoviesLookup;

static void fmovies_work(void *data) {
    FmoviesLookup *job = data;
    job->status = vn_fmovies_find(&job->screen->ctx, job->alpha, &job->result);
}

static void fmovies_done(void *data) {
    FmoviesLookup *job = data;
    Streams *s = job->screen;
    if (vn_screen_release(&s->base)) {
        s->fmovies_state = job->status == 0 ? 2 : job->status > 0 ? 4 : 3;
        streams_append(&s->list, &job->result);
        streams_sort(&s->list);
        rebuild_labels(s);
        rebuild_groups(s, -1);
    }
    streamlist_free(&job->result);
    free(job);
}

static void request_fmovies(Streams *s) {
    if (s->fmovies_state || !vn_fmovies_supports(&s->ctx)) return;
    FmoviesLookup *job = calloc(1, sizeof *job);
    if (!job) return;
    job->screen = s;
    job->alpha = vn_fmovies_alpha_mode();
    s->fmovies_state = 1;
    vn_screen_retain(&s->base);
    jobs_submit_urgent(fmovies_work, fmovies_done, job);
}

static void open_addon_health(Streams *s);

static void stream_done(void *ud) {
    StreamJob *j = ud;
    Streams *s = j->s;
    if (vn_screen_release(&s->base)) {
        s->done_jobs++;
        s->asked_done[j->provider] = 1;
        s->health_ms[j->provider] = j->elapsed;
        s->health_count[j->provider] = j->ok ? j->result.count : -1;
        char *sel_url = NULL;
        int sel_height = 0;
        if (s->user_moved && s->sel.index < s->nitems) {
            const Stream *selected = &s->list.items[s->items[s->sel.index]];
            sel_url = xstrdup(selected->url);
            sel_height = selected->fixed_height;
        }
        if (j->retry && j->ok) {
            int count = 0;
            for (int i = 0; i < s->list.count; i++) {
                Stream *stream = &s->list.items[i];
                if (stream->addon_name && j->ref.name && !strcmp(stream->addon_name, j->ref.name))
                    stream_free_fields(stream);
                else s->list.items[count++] = *stream;
            }
            s->list.count = count;
        }
        streams_append(&s->list, &j->result);
        streams_sort(&s->list);
        apply_quality(s);
        for (int i = 1; i < s->list.count; i++)
            if (played_before(s, &s->list.items[i])) {
                Stream preferred = s->list.items[i];
                memmove(s->list.items + 1, s->list.items, (size_t)i * sizeof preferred);
                s->list.items[0] = preferred;
                break;
            }
        rebuild_labels(s);
        int idx = -1;
        if (sel_url) {
            for (int i = 0; i < s->list.count; i++) {
                if (s->list.items[i].fixed_height == sel_height && !strcmp(s->list.items[i].url, sel_url)) {
                    idx = i;
                    break;
                }
            }
            free(sel_url);
        }
        if (!s->user_moved) { free_groups(s); }   /* follow the best add-on until the user picks */
        rebuild_groups(s, idx);
        if (s->health.open) open_addon_health(s);
        else if (vn_top() == &s->base) try_autoplay(s, s->done_jobs >= s->total_jobs);
    }
    streamlist_free(&j->result);
    addonref_free(&j->ref);
    free(j->type);
    free(j->id);
    free(j);
}

static void request_stream_provider(Streams *s, int index) {
    if (index < 0 || index >= s->nasked || !s->asked_done[index]) return;
    StreamJob *job = calloc(1, sizeof *job);
    if (!job) return;
    job->s = s;
    job->provider = index;
    job->native = -1;
    for (size_t i = 0; i < AS_LEN(native_providers); i++)
        if (index == s->native_index[i]) job->native = (int)i;
    job->retry = s->health_count[index] > 0;
    for (int i = 0; job->retry && i < s->nasked; i++)
        if (i != index && !strcmp(s->asked[i], s->asked[index])) job->retry = 0;
    job->ref.base_url = xstrdup(s->providers[index].base_url);
    job->ref.name = xstrdup(s->providers[index].name);
    job->type = xstrdup(s->ctx.type);
    job->id = xstrdup(s->ctx.video_id);
    s->asked_done[index] = 0;
    s->total_jobs++;
    vn_screen_retain(&s->base);
    jobs_submit_urgent(stream_work, stream_done, job);
}

static void open_addon_health(Streams *s) {
    char details[STREAM_PROVIDERS][112];
    const char *rows[STREAM_PROVIDERS];
    for (int i = 0; i < s->nasked; i++) {
        int count = s->health_count[i];
        if (!s->asked_done[i]) snprintf(details[i], sizeof details[i], "%s · Waiting", s->asked[i]);
        else if (count < 0) snprintf(details[i], sizeof details[i], "%s · Failed · %.1f s", s->asked[i], s->health_ms[i] / 1000.0);
        else snprintf(details[i], sizeof details[i], "%s · %d direct links · %.1f s", s->asked[i], count, s->health_ms[i] / 1000.0);
        rows[i] = details[i];
    }
    if (s->nasked) vn_choice_open(&s->health, "Add-on health · Select to retry", rows, s->nasked, 0, 0);
}

static const char *quality_text(int q) {
    if (q >= 2000) return "4K";
    if (q >= 1000) return "1080p";
    if (q >= 700) return "720p";
    if (q >= 400) return "480p";
    if (q >= 300) return "360p";
    return NULL;
}

static void group_label(Streams *s, int g, char *out, size_t n) {
    snprintf(out, n, "%s  %d", s->groups[g][0] ? s->groups[g] : "Add-on", s->gcount[g]);
}

static void streams_frame(VnScreen *sc) {
    Streams *s = (Streams *)sc;
    const AsRect body = as_frame_body();
    AsRect list = body;
    AsRect left = as_cut_left(&list, POSTER_W + AS_U(2));
    as_cut_left(&list, AS_U(2));
    const float rh = AS_H_ROW_DETAIL + AS_HALF;
    AsRect head = as_cut_top(&list, AS_U(4));
    AsRect tabs = as_cut_top(&list, AS_H_CHIP);
    as_cut_top(&list, AS_U(2));
    AsRect lr = list;
    float vis = lr.h / rh;
    int n = s->nitems;
    int fmovies = s->ngroups && !strcmp(s->groups[s->group], "Fmovies");
    if (fmovies && !s->autoplay) request_fmovies(s);
    bool loading = s->done_jobs < s->total_jobs;

    if (!s->health.open && as_pressed(AS_SELECT)) { s->autoplay = 0; open_addon_health(s); }
    if (!s->health.open && !vn_text_active()) {
        if (as_pressed(AS_BACK)) {
            if (s->autoplay) s->autoplay = 0;
            else vn_pop();
        } else {
            int dir = as_nav(AS_L) ? -1 : as_nav(AS_R) ? 1 : 0;
            if (s->zone == 0) {
                if (as_nav(AS_LEFT)) dir = -1;
                if (as_nav(AS_RIGHT)) dir = 1;
                if ((as_nav(AS_DOWN) || as_pressed(AS_CONFIRM)) && n) s->zone = 1;
            } else if (n) {
                int old = s->sel.index;
                if (as_nav(AS_UP) && s->sel.index == 0 && s->ngroups > 1) s->zone = 0;
                else as_list_nav(&s->sel, false, vis);
                if (s->sel.index != old) { s->user_moved = 1; s->autoplay = 0; }
                if (as_pressed(AS_CONFIRM)) { s->ctx.fast_resume = 0; start_index(s, s->items[s->sel.index]); }
            }
            if (s->zone == 1 && n && as_pressed(AS_TRIANGLE) &&
                s->sel.index >= 0 && s->sel.index < n)
                start_download(s, s->items[s->sel.index]);
            if (dir && s->ngroups > 1) {
                int g = AS_CLAMP(s->group + dir, 0, s->ngroups - 1);
                if (g != s->group) { select_group(s, g, -1); s->user_moved = 1; s->autoplay = 0; }
            }
        }
    }
    n = s->nitems;
    fmovies = s->ngroups && !strcmp(s->groups[s->group], "Fmovies");
    int native_index = -1;
    for (size_t i = 0; s->ngroups && i < AS_LEN(native_providers); i++)
        if (s->native_index[i] >= 0 && !strcmp(s->groups[s->group], native_providers[i].name))
            native_index = s->native_index[i];
    if (!n && s->zone == 1 && s->ngroups) s->zone = 0;

    AsArt pa = vn_cover_art(s->ctx.poster, POSTER_W, POSTER_H, s->ctx.name, NULL);
    as_ambient(as_art_color(&pa));
    as_backdrop();

    char meta[200] = "";
    if (s->ctx.ep_label) snprintf(meta, sizeof(meta), "%s%s%s", s->ctx.ep_label, s->ctx.ep_title && *s->ctx.ep_title ? "  \xC2\xB7  " : "", s->ctx.ep_title ? s->ctx.ep_title : "");
    vn_back_title(as_frame_top(), s->ctx.name ? s->ctx.name : "Streams", meta);

    /* left: poster + what we're playing */
    AsRect pr = as_rect(left.x, left.y, POSTER_W, POSTER_H);
    as_elevation(pr, AS_R_MD, AS_ELEV_3);
    as_art(pr, AS_R_MD, &pa);
    float y = as_bottom(pr) + AS_U(2);
    if (s->ctx.ep_label) {
        as_txt_fit(AS_T_LABEL, s->ctx.ep_label, left.x, y, left.w, TH->text, AS_AL_LEFT);
        y += as_txt_h(AS_T_LABEL);
        if (s->ctx.ep_title) as_txt_wrap(AS_T_META, s->ctx.ep_title, left.x, y, POSTER_W, TH->text2, AS_AL_LEFT, 2);
    } else {
        as_txt_wrap(AS_T_LABEL, s->ctx.name ? s->ctx.name : "", left.x, y, POSTER_W, TH->text, AS_AL_LEFT, 2);
    }

    /* header: count + progress */
    char hd[96], trail[96] = "";
    int total = s->list.count;
    if (loading && !total) snprintf(hd, sizeof(hd), "Finding streams");
    else snprintf(hd, sizeof(hd), "%d stream%s from %d add-on%s", total, total == 1 ? "" : "s", s->ngroups, s->ngroups == 1 ? "" : "s");
    if (s->download_busy) snprintf(trail, sizeof trail, "Saving approved file to ux0:data/video");
    else if (loading) {   /* name who we're still waiting for */
        int w = 0;
        size_t tl = 0;
        for (int k = 0; k < s->nasked && tl < sizeof(trail) - 40; k++) {
            if (s->asked_done[k]) continue;
            if (w == 2) { tl += (size_t)snprintf(trail + tl, sizeof(trail) - tl, " +%d", s->total_jobs - s->done_jobs - 2); break; }
            tl += (size_t)snprintf(trail + tl, sizeof(trail) - tl, "%s%s", w ? ", " : "Waiting for ", s->asked[k]);
            w++;
        }
        if (!w) snprintf(trail, sizeof(trail), "%d of %d add-ons", s->done_jobs, s->total_jobs);
    }
    else if (s->none_low) snprintf(trail, sizeof(trail), "No %dp streams: showing all", s->maxq);
    else if (s->above_hidden) snprintf(trail, sizeof(trail), "%d above %dp hidden", s->above_hidden, s->maxq);
    else if (s->list.hidden_unsupported) snprintf(trail, sizeof(trail), "%d hidden (torrents, external links)", s->list.hidden_unsupported);
    as_section(head, hd, trail);
    if (loading || s->download_busy) as_spinner(head.x + as_txt_w(AS_T_HEADING, hd) + AS_U(3), as_cy(head), AS_U(2), TH->text2);

    /* add-on tabs */
    if (s->ngroups) {
        float acc = 0, want = 0;
        for (int g = 0; g < s->ngroups; g++) {
            char t[96];
            group_label(s, g, t, sizeof t);
            float cw = as_chip_w(t);
            if (g == s->group) want = acc + cw;
            acc += cw + AS_U(1);
        }
        float off = as_spring(as_id("vn.st.tabs"), AS_MAX(0.f, want - tabs.w + AS_U(2)), AS_SPRING_GLIDE);
        as_clip_push(as_rect(tabs.x - AS_U(1), tabs.y - AS_U(1), tabs.w + AS_U(2), tabs.h + AS_U(2)));
        float cx = tabs.x;
        for (int g = 0; g < s->ngroups; g++) {
            char t[96];
            group_label(s, g, t, sizeof t);
            float cw = as_chip_w(t);
            AsRect r = as_rect(roundf(cx - off), tabs.y, cw, AS_H_CHIP);
            cx += cw + AS_U(1);
            if (as_chip(as_idx(as_id("vn.st.tab"), g), r, t, g == s->group, s->zone == 0 && g == s->group) == AS_G_TAP && !s->health.open) {
                s->zone = 0;
                if (g != s->group) { select_group(s, g, -1); s->user_moved = 1; s->autoplay = 0; }
            }
        }
        as_clip_pop();
    }

    if (!n) {
        if (fmovies) {
            if (s->fmovies_state <= 1) as_spinner(as_cx(lr), as_cy(lr), AS_U(4), TH->text2);
            else as_empty(lr, as_icon_film, s->fmovies_state == 4 ? "No reachable Fmovies mirrors" :
                          s->fmovies_state == 3 ? "Fmovies provider unavailable" : "No matching Fmovies streams",
                          "Press Square to search again.", AS_SQUARE, "Retry");
            if (s->fmovies_state >= 2 && !s->health.open && as_pressed(AS_SQUARE)) {
                s->fmovies_state = 0;
                request_fmovies(s);
            }
        } else if (native_index >= 0) {
            int index = native_index;
            if (!s->asked_done[index]) as_spinner(as_cx(lr), as_cy(lr), AS_U(4), TH->text2);
            else {
                as_empty(lr, as_icon_film, s->health_count[index] < 0 ? "Provider unavailable" : "No matching streams",
                         "Press Square to search again.", AS_SQUARE, "Retry");
                if (!s->health.open && as_pressed(AS_SQUARE)) request_stream_provider(s, index);
            }
        } else if (!loading) {
            if (s->total_jobs == 0)
                as_empty(lr, as_icon_grid, "No stream add-ons", "Install an add-on that provides streams from the Add-ons tab", AS_NO_BTN, NULL);
            else if (!total)
                as_empty(lr, as_icon_film, "No playable streams", "None of your add-ons returned a stream for this title", AS_NO_BTN, NULL);
        } else {
            for (int i = 0; i < 3; i++)
                as_fill(as_rect(lr.x, lr.y + i * rh, lr.w, AS_H_ROW_DETAIL), AS_R_LG, as_alpha(TH->surface1, 0.6f - i * 0.15f));
        }
    } else {
        float maxs = AS_MAX(0.f, n - vis);
        s->sel.scroll_target = AS_CLAMP(s->sel.scroll_target, 0, maxs);
        float pos = as_touch_scroll(as_id("vn.st.scroll"), lr, false, &s->sel.scroll_target, rh, maxs);
        as_clip_push(as_rect(lr.x - AS_U(2), lr.y - AS_HALF, lr.w + AS_U(4), lr.h + AS_HALF));
        for (int k = 0; k < n; k++) {
            float ry = roundf(lr.y + (k - pos) * rh);
            if (ry > as_bottom(lr) || ry + rh < lr.y) continue;
            int i = s->items[k];
            Stream *st = &s->list.items[i];
            const char *q = quality_text(st->quality);
            float qw = q ? AS_MAX(AS_H_BADGE, as_ceil8(as_txt_w(AS_T_TINY, q) + AS_U(2))) + AS_U(1) : 0;
            float bw = vn_compat_badge_w(st->compat) + qw;
            AsRowSpec row;
            memset(&row, 0, sizeof(row));
            row.icon = as_icon_play;
            row.label = s->labels ? s->labels[i] : st->addon_name;
            row.detail = s->details ? s->details[i] : NULL;
            row.value = vn_spacer(bw);    /* room for the badges drawn below */
            row.acc = AS_ACC_VALUE;
            AsRect r = as_rect(lr.x, ry, lr.w, AS_H_ROW_DETAIL);
            bool foc = s->zone == 1 && k == s->sel.index;
            AsGesture g = as_row(as_idx(as_id("vn.st.row"), i), r, &row, foc);
            float bx = as_right(r) - AS_U(2), cy = as_cy(r) - (foc ? 2 : 0);
            if (q) { as_badge(bx, cy, q, false, AS_AL_RIGHT); bx -= qw; }
            vn_compat_badge(bx, cy, st->compat);
            if (g == AS_G_TAP && !s->health.open) {
                if (foc) { s->ctx.fast_resume = 0; start_index(s, i); }
                else { s->zone = 1; as_list_focus(&s->sel, k, vis); s->user_moved = 1; s->autoplay = 0; }
            }
        }
        as_clip_pop();
        if (n > vis) as_scrollbar(lr, pos, vis, (float)n);
    }

    AsHint h[6];
    int nh = 0;
    if (s->ngroups > 1) h[nh++] = (AsHint){ AS_L, AS_R, "Add-on" };
    int focused = n && s->sel.index >= 0 && s->sel.index < n ? s->items[s->sel.index] : -1;
    if (n && s->zone == 1) {
        h[nh++] = (AsHint){ AS_UP, AS_DOWN, "Move" };
        h[nh++] = (AsHint){ AS_CONFIRM, 0, "Play" };
        if (focused >= 0 && stream_can_download(&s->list.items[focused]))
            h[nh++] = (AsHint){ AS_TRIANGLE, 0, "Download" };
    }
    else if (n) h[nh++] = (AsHint){ AS_CONFIRM, 0, "Streams" };
    if (s->nasked) h[nh++] = (AsHint){ AS_SELECT, 0, "Add-on health" };
    h[nh++] = (AsHint){ AS_BACK, 0, s->autoplay ? "Cancel" : "Back" };
    as_hints(as_frame_hints(), h, nh);

    /* auto-play card */
    float ap = as_spring(as_id("vn.st.auto"), s->autoplay ? 1.f : 0.f, AS_SPRING_GLIDE);
    if (ap > 0.01f) {
        as_scrim(ap * 0.75f);
        as_alpha_push(ap);
        AsRect c = as_sheet(as_center(as_screen(), AS_U(56), AS_U(22)), ap, true);
        char t[160];
        snprintf(t, sizeof(t), "Up next  \xC2\xB7  %s", s->ctx.ep_label ? s->ctx.ep_label : "");
        as_txt_fit(AS_T_TITLE, t, c.x, c.y, c.w, TH->text, AS_AL_LEFT);
        as_txt_fit(AS_T_CALLOUT, s->ctx.ep_title ? s->ctx.ep_title : s->ctx.name, c.x, c.y + as_txt_h(AS_T_TITLE), c.w, TH->text2, AS_AL_LEFT);
        as_spinner(c.x + AS_U(2), as_bottom(c) - AS_U(2), AS_U(2), TH->accent);
        as_txt(AS_T_META, "Finding a matching stream\xE2\x80\xA6", c.x + AS_U(5), as_bottom(c) - AS_U(2) - as_txt_h(AS_T_META) / 2, TH->text3, AS_AL_LEFT);
        as_alpha_pop();
    }
    int retry_provider = vn_choice_frame(&s->health);
    if (retry_provider >= 0) { request_stream_provider(s, retry_provider); open_addon_health(s); }
}

static void streams_destroy(VnScreen *sc) {
    Streams *s = (Streams *)sc;
    free_labels(s);
    free_groups(s);
    for (int k = 0; k < s->nasked; k++) {
        free(s->asked[k]);
        addonref_free(&s->providers[k]);
    }
    vn_choice_free(&s->health);
    streamlist_free(&s->list);
    playctx_clear(&s->ctx);
    free(s->binge);
    free(s->prev_addon);
    free(s->remembered_addon);
}

VnScreen *scr_streams_create(const PlayCtx *ctx, const char *binge, const char *addon, int autoplay) {
    Streams *s = calloc(1, sizeof(Streams));
    if (!s) return NULL;
    s->base.frame = streams_frame;
    for (size_t i = 0; i < AS_LEN(native_providers); i++) s->native_index[i] = -1;
    s->base.destroy = streams_destroy;
    playctx_copy(&s->ctx, ctx);
    char *preference = vn_media_state_path("source", ctx->meta_id);
    char *saved = preference ? file_read_all(preference, NULL) : NULL;
    if (saved) {
        char *name = strchr(saved, '\n');
        if (name && name[1]) {
            s->remembered_quality = atoi(saved);
            char *identity = strchr(++name, '\n');
            if (identity) {
                *identity++ = 0;
                char *format;
                s->remembered_source = strtoull(identity, &format, 16);
                if (*format == '\n') snprintf(s->remembered_format, sizeof s->remembered_format, "%s", format + 1);
            }
            s->remembered_addon = xstrdup(name);
        }
    }
    free(saved);
    free(preference);
    s->autoplay = autoplay;
    s->zone = 1;
    const char *mq = settings_get("player.maxq");
    s->maxq = mq ? atoi(mq) : 0;
    s->binge = xstrdup(binge);
    s->prev_addon = xstrdup(addon);
    for (int i = 0; i < g_naddons; i++) {
        if (!addon_supports(g_addons[i], "stream", ctx->type, ctx->video_id)) continue;
        if (s->nasked >= MAX_ADDONS) break;
        int index = s->nasked++;
        s->providers[index] = addonref_make(g_addons[i]);
        s->asked[index] = xstrdup(g_addons[i]->name ? g_addons[i]->name : "Add-on");
        s->asked_done[index] = 1;
        request_stream_provider(s, index);
    }
    for (size_t i = 0; i < AS_LEN(native_providers); i++) {
        if (!native_providers[i].supports(ctx)) continue;
        int index = s->nasked++;
        s->native_index[i] = index;
        s->providers[index].name = xstrdup(native_providers[i].name);
        s->asked[index] = xstrdup(native_providers[i].name);
        s->asked_done[index] = 1;
        request_stream_provider(s, index);
    }
    if (s->total_jobs == 0) s->autoplay = 0;
    rebuild_groups(s, -1);
    return &s->base;
}
