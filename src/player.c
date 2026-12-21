/* Video engine. Vita: SceAvPlayer fed by the HTTP Reader, audio through
 * SceAudioOut with VitaNuvio's boost, frames uploaded as NV12 to an SDL texture.
 * Decoder-memory and frame-layout handling follow Cutscene's findings
 * (github.com/dadcapgamer/Cutscene, MIT). */
#include "player.h"
#include "video_pacing.h"
#include "common.h"
#include "subs.h"
#ifdef __vita__
#include "player_es.h"
#include "dash.h"
#include "fmp4.h"
#endif

#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static char g_err[256];
static PlState g_state = PL_IDLE;
static const char *g_format = "";

PlState pl_state(void) { return g_state; }
const char *pl_error(void) { return g_err; }
const char *pl_format(void) { return g_format; }

/* ---------------- shared: aspect + audio-track bookkeeping */
static int g_aspect = PL_AR_FIT;
#define MAX_TRACKS 8
static struct { int stream; char label[48], lang[5]; } g_tracks[MAX_TRACKS];
static int g_ntracks, g_track;
static int g_app_gain __attribute__((unused)) = 100;   /* fallback volume when the system volume can't be set */
static int g_soft_bright = -1;        /* fallback brightness (software dimming), -1 = unused */

float pl_dim(void) { return g_soft_bright >= 0 ? (100 - g_soft_bright) / 100.f * 0.85f : 0.f; }

void pl_set_aspect(int mode) { g_aspect = AS_CLAMP(mode, 0, PL_AR_COUNT - 1); }
int pl_aspect(void) { return g_aspect; }
const char *pl_aspect_name(int mode) {
    static const char *const N[PL_AR_COUNT] = { "Fit", "Fill", "Stretch", "16:9", "4:3" };
    return N[AS_CLAMP(mode, 0, PL_AR_COUNT - 1)];
}
#ifdef __vita__
static int g_es;                /* this video plays through player_es.c */
int pl_audio_count(void) { return g_es ? es_audio_count() : g_ntracks; }
const char *pl_audio_label(int i) { if (g_es) return es_audio_label(i); return i >= 0 && i < g_ntracks ? g_tracks[i].label : ""; }
const char *pl_audio_language(int i) {
    if (g_es) return es_audio_language(i);
    return i >= 0 && i < g_ntracks ? g_tracks[i].lang : "";
}
int pl_audio_current(void) { return g_es ? es_audio_current() : g_track; }
int pl_quality_count(void) { return g_es ? es_quality_count() : 0; }
int pl_quality_current(void) { return g_es ? es_quality_current() : -1; }
int pl_quality_label(int i, char *out, size_t outlen) { return g_es ? es_quality_label(i, out, outlen) : -1; }
int pl_quality_select(int i) { return g_es ? es_quality_select(i) : -1; }
#else
int pl_audio_count(void) { return g_ntracks; }
const char *pl_audio_label(int i) { return i >= 0 && i < g_ntracks ? g_tracks[i].label : ""; }
const char *pl_audio_language(int i) { (void)i; return ""; }
int pl_audio_current(void) { return g_track; }
int pl_quality_count(void) { return 0; }
int pl_quality_current(void) { return -1; }
int pl_quality_label(int i, char *out, size_t outlen) { (void)i; (void)out; (void)outlen; return -1; }
int pl_quality_select(int i) { (void)i; return -1; }
#endif

/* where a w x h picture lands in dst for the current aspect mode */
static SDL_FRect video_rect(AsRect dst, float vw, float vh) {
    float va = vh > 0 ? vw / vh : 16.f / 9.f;
    if (g_aspect == PL_AR_16_9) va = 16.f / 9.f;
    else if (g_aspect == PL_AR_4_3) va = 4.f / 3.f;
    float w, h;
    if (g_aspect == PL_AR_STRETCH) { w = dst.w; h = dst.h; }
    else {
        float da = dst.w / dst.h;
        bool wide = va > da;
        if (g_aspect == PL_AR_FILL) wide = !wide;
        if (wide) { w = dst.w; h = dst.w / va; } else { h = dst.h; w = dst.h * va; }
    }
    SDL_FRect r = { dst.x + (dst.w - w) / 2, dst.y + (dst.h - h) / 2, w, h };
    return r;
}

static void track_label(char *out, size_t n, int idx, const char *code, int channels) {
    const char *name = code && *code && strcasecmp(code, "und") ? subs_lang_name(code) : NULL;
    char base[24];
    if (name) snprintf(base, sizeof base, "%s", name);
    else if (code && *code && strcasecmp(code, "und")) snprintf(base, sizeof base, "%s", code);
    else snprintf(base, sizeof base, "Track %d", idx + 1);
    if (channels > 2) snprintf(out, n, "%s  \xC2\xB7  %d.1", base, channels - 1);
    else if (channels == 2) snprintf(out, n, "%s  \xC2\xB7  Stereo", base);
    else snprintf(out, n, "%s", base);
}

#ifdef __vita__
/* ================================================================== Vita */
#include "audio_boost.h"
#include "hls.h"
#include "media.h"
#include "player_es.h"
#include "dash.h"
#include "fmp4.h"
#include "reader.h"
#include "store.h"
#include "ts.h"

#include <malloc.h>
#include <pthread.h>
#include <psp2/audioout.h>
#include <psp2/avplayer.h>
#include <psp2/gxm.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/sysmodule.h>

/* exported by SceAvPlayer but missing from VitaSDK's header */
int sceAvPlayerStreamCount(SceAvPlayerHandle h);
int sceAvPlayerEnableStream(SceAvPlayerHandle h, uint32_t stream);
int sceAvPlayerDisableStream(SceAvPlayerHandle h, uint32_t stream);

#define ALIGN_UP(x, a) (((x) + ((a) - 1)) & ~((a) - 1))
#define AV_OK(h) ((h) != 0 && (((unsigned int)(h)) >> 24) != 0x80)

/* decoder frame buffers we handed out, so a frame pointer maps back to its size */
#define MAX_BLOCKS 24
static struct { uintptr_t base; uint32_t size; } g_blocks[MAX_BLOCKS];
static SDL_mutex *g_bmu;

typedef struct Session {
    int refs;                 /* main thread + start thread */
    SDL_mutex *mu;
    int abandoned;            /* closed while the start thread was still running */
    int started;              /* start thread finished */
    int ok;
    char err[256];
    char *url;
    char **hn, **hv;
    int nh, max_height;
    Reader *reader;
    SceAvPlayerHandle av;
    MediaSrc *ms;             /* HLS / TS: played by player_es.c instead of SceAvPlayer */
} Session;

static Session *g_s;
static SDL_Texture *g_tex;
static int g_tw, g_th;
static SDL_YUV_CONVERSION_MODE g_av_yuv_mode;
static int g_av_yuv_mode_valid;
static int g_has_frame, g_paused;
static uint64_t g_pos, g_dur, g_resume, g_open_at;
static volatile int g_boost = 100;
static volatile int g_audio_quit;
static int32_t g_av_video_ms = -1;
static unsigned g_av_epoch;

static void av_sync_reset(void) {
    __atomic_store_n(&g_av_video_ms, -1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_av_epoch, 1, __ATOMIC_RELAXED);
}
static pthread_t g_audio_thr;
static int g_audio_running;
static SceAvPlayerHandle g_av;  /* == g_s->av once started */

void pl_global_init(void) {
    sceSysmoduleLoadModule(SCE_SYSMODULE_AVPLAYER);
    g_bmu = SDL_CreateMutex();
    es_track_label_fn(track_label);
}

static void *mem_alloc(void *p, uint32_t align, uint32_t size) { (void)p; return memalign(align < 16 ? 16 : align, size); }
static void mem_free(void *p, void *ptr) { (void)p; free(ptr); }

/* The decoder writes frames by DMA: buffers must be physically contiguous (CDRAM,
 * else contiguous main RAM), and GPU-mapped so SDL can read them. */
static void *frame_alloc(void *p, uint32_t align, uint32_t size) {
    (void)p; (void)align;
    void *base = NULL;
    uint32_t sz = ALIGN_UP(size, 256 * 1024);
    SceUID uid = sceKernelAllocMemBlock("vn_frame", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, sz, NULL);
    if (uid < 0) {
        sz = ALIGN_UP(size, 1024 * 1024);
        uid = sceKernelAllocMemBlock("vn_frame", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, sz, NULL);
    }
    if (uid < 0) return NULL;
    if (sceKernelGetMemBlockBase(uid, &base) < 0 ||
        sceGxmMapMemory(base, sz, SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE) < 0) {
        sceKernelFreeMemBlock(uid);
        return NULL;
    }
    SDL_LockMutex(g_bmu);
    for (int i = 0; i < MAX_BLOCKS; i++)
        if (!g_blocks[i].base) { g_blocks[i].base = (uintptr_t)base; g_blocks[i].size = size; break; }
    SDL_UnlockMutex(g_bmu);
    return base;
}

static void frame_free(void *p, void *ptr) {
    (void)p;
    if (!ptr) return;
    SDL_LockMutex(g_bmu);
    for (int i = 0; i < MAX_BLOCKS; i++)
        if (g_blocks[i].base == (uintptr_t)ptr) { g_blocks[i].base = 0; g_blocks[i].size = 0; }
    SDL_UnlockMutex(g_bmu);
    SceUID uid = sceKernelFindMemBlockByAddr(ptr, 0);
    if (uid >= 0) { sceGxmUnmapMemory(ptr); sceKernelFreeMemBlock(uid); }
}

/* H.264 pads frames to 16-line macroblocks (1080 -> 1088): the buffer size tells
 * us the real pitch and plane height. */
static void frame_layout(const void *data, uint32_t w, uint32_t h, uint32_t *pitch, uint32_t *plane_h) {
    uint32_t size = 0;
    SDL_LockMutex(g_bmu);
    for (int i = 0; i < MAX_BLOCKS; i++)
        if (g_blocks[i].base && (uintptr_t)data >= g_blocks[i].base && (uintptr_t)data < g_blocks[i].base + g_blocks[i].size) {
            size = g_blocks[i].size - (uint32_t)((uintptr_t)data - g_blocks[i].base);
            break;
        }
    SDL_UnlockMutex(g_bmu);
    *pitch = ALIGN_UP(w, 16);
    *plane_h = ALIGN_UP(h, 16);
    if (!size) return;
    const uint32_t c[][2] = { { ALIGN_UP(w, 64), ALIGN_UP(h, 16) }, { ALIGN_UP(w, 32), ALIGN_UP(h, 16) },
                              { ALIGN_UP(w, 16), ALIGN_UP(h, 16) }, { ALIGN_UP(w, 16), h }, { w, ALIGN_UP(h, 16) } };
    for (unsigned i = 0; i < sizeof c / sizeof c[0]; i++) {
        uint32_t need = c[i][0] * c[i][1] * 3 / 2;
        if (need == size || (need <= size && size - need < c[i][0] * 8)) { *pitch = c[i][0]; *plane_h = c[i][1]; return; }
    }
    if (size < ALIGN_UP(w, 16) * ALIGN_UP(h, 16) * 3 / 2) { *pitch = w; *plane_h = h; }
}

/* AvPlayer "file": the HTTP reader */
static int f_open(void *p, const char *name) { (void)name; return ((Session *)p)->reader ? 0 : -1; }
static int f_close(void *p) { (void)p; return 0; }
static int f_read(void *p, uint8_t *buf, uint64_t pos, uint32_t len) { return reader_read(((Session *)p)->reader, buf, pos, len); }
static uint64_t f_size(void *p) { return reader_size(((Session *)p)->reader); }

static void session_unref(Session *s) {
    SDL_LockMutex(s->mu);
    int left = --s->refs;
    SDL_UnlockMutex(s->mu);
    if (left > 0) return;
    if (AV_OK(s->av)) { sceAvPlayerStop(s->av); sceAvPlayerClose(s->av); }
    if (s->reader) reader_release(s->reader);
    if (s->ms) ms_close(s->ms);
    for (int i = 0; i < s->nh; i++) { free(s->hn[i]); free(s->hv[i]); }
    free(s->hn); free(s->hv); free(s->url);
    SDL_DestroyMutex(s->mu);
    free(s);
}

/* HLS quality: Settings > Player > Stream quality. 0 = automatic (up to 480p, adapting to the
 * connection), else the tallest variant at or below that height, fixed */
static int hls_max_height(void) {
    const char *q = settings_get("player.maxq");
    int v = q ? atoi(q) : 0;
    return v > 0 ? v : 0;
}

static int direct_mp4_path(const char *url) {
    size_t len = strcspn(url, "?#");
    return len >= 4 && (!strncasecmp(url + len - 4, ".mp4", 4) ||
                        !strncasecmp(url + len - 4, ".m4v", 4));
}

static int start_thread(void *arg) {
    Session *s = arg;
    char err[256] = "";
    Reader *r = NULL;
    MediaSrc *ms = NULL;
    int not_media = 0;
    int local = !strncmp(s->url, "file://ux0:data/video/", sizeof "file://ux0:data/video/" - 1);
    if (!local && ms_url_is_manifest(s->url)) {
        ms = ms_open(s->url, s->hn, s->hv, s->nh, s->max_height, err, sizeof err, &not_media);
    } else {
        if (!local) vn_plog("probe: requesting the stream header");
        r = local ? reader_open_file(s->url + 7, err, sizeof err)
                  : reader_open(s->url, s->hn, s->hv, s->nh, err, sizeof err);
        if (r) {
            uint8_t head[4097];
            int n = reader_read(r, head, 0, sizeof head - 1);
            if (n >= 0) head[n] = 0;
            if (!local && n > 0 &&
                (hls_is_playlist((const char *)head) || dash_looks_mpd((const char *)head, (size_t)n) ||
                 ts_probe(head, (size_t)n))) {
                vn_plog("probe: detected %s payload", hls_is_playlist((const char *)head) ? "HLS" :
                        dash_looks_mpd((const char *)head, (size_t)n) ? "DASH" : "MPEG-TS");
                reader_release(r);
                r = NULL;
                ms = ms_open(s->url, s->hn, s->hv, s->nh, s->max_height, err, sizeof err, &not_media);
            } else if (n <= 0 || !fmp4_can_open_file(head, (size_t)n, reader_size(r))) {
                vn_plog("probe: rejected response without a supported file header (%d bytes read)", n);
                snprintf(err, sizeof err, "%s", n <= 0 ? "Couldn't read the start of the stream" :
                         strstr((const char *)head, "<html") || strstr((const char *)head, "<!DOCTYPE")
                             ? "The source returned a web page. Try refreshing the link."
                             : "The source returned an unrecognized format");
                if (n >= 4 && !memcmp(head, "\x1a\x45\xdf\xa3", 4))
                    snprintf(err, sizeof err, "The source returned Matroska or WebM. Try an MP4 or HLS source.");
                else if (n >= 12 && !memcmp(head, "RIFF", 4) && !memcmp(head + 8, "AVI ", 4))
                    snprintf(err, sizeof err, "The source returned AVI. Try an MP4 or HLS source.");
                reader_release(r);
                r = NULL;
            } else vn_plog("probe: detected MP4 payload");
        } else if (!local && !direct_mp4_path(s->url) && !strstr(err, "HTTP ")) {
            char err2[256] = "";
            ms = ms_open(s->url, s->hn, s->hv, s->nh, s->max_height, err2, sizeof err2, &not_media);
            if (!ms && (!not_media || !err[0])) snprintf(err, sizeof err, "%s", err2);
        }
    }
    if (ms) {
        SDL_LockMutex(s->mu);
        s->ms = ms;
        s->ok = 1;
        s->err[0] = 0;
        s->started = 1;
        SDL_UnlockMutex(s->mu);
        session_unref(s);
        return 0;
    }
    const char *http = strstr(err, "HTTP ");
    int http_status = http ? atoi(http + 5) : 0;
    if (http_status == 401 || http_status == 403 || http_status == 404 || http_status == 410)
        snprintf(err, sizeof err, "HTTP %d. The source link may have expired. Try refreshing it.", http_status);
    SceAvPlayerHandle av = 0;
    if (r) {
        s->reader = r;
        SceAvPlayerInitData in;
        memset(&in, 0, sizeof in);
        in.memoryReplacement.objectPointer = s;
        in.memoryReplacement.allocate = mem_alloc;
        in.memoryReplacement.deallocate = mem_free;
        in.memoryReplacement.allocateTexture = frame_alloc;
        in.memoryReplacement.deallocateTexture = frame_free;
        in.fileReplacement.objectPointer = s;
        in.fileReplacement.open = f_open;
        in.fileReplacement.close = f_close;
        in.fileReplacement.readOffset = f_read;
        in.fileReplacement.size = f_size;
        in.basePriority = 0xA0;
        in.numOutputVideoFrameBuffers = 2;
        in.autoStart = SCE_TRUE;
        av = sceAvPlayerInit(&in);
        if (!AV_OK(av)) { snprintf(err, sizeof err, "Video player init failed (0x%08X)", (unsigned)av); av = 0; }
        else if (sceAvPlayerAddSource(av, "stream.mp4") < 0) {
            snprintf(err, sizeof err, "This stream isn't H.264/AAC MP4, which the Vita needs.");
            sceAvPlayerClose(av);
            av = 0;
        }
    }
    SDL_LockMutex(s->mu);
    s->av = av;
    s->ok = av != 0;
    snprintf(s->err, sizeof s->err, "%s", err);
    s->started = 1;
    SDL_UnlockMutex(s->mu);
    session_unref(s);
    return 0;
}

static void *audio_main(void *arg) {
    (void)arg;
    static int16_t buf[8192 * 2] __attribute__((aligned(64)));
    int len = 1024, freq = 48000;
    SceAudioOutMode mode = SCE_AUDIO_OUT_MODE_STEREO;
    int port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, len, freq, mode);
    if (port < 0) return NULL;
    SceAvPlayerFrameInfo f;
    memset(&f, 0, sizeof f);
    while (!g_audio_quit) {
        unsigned epoch = __atomic_load_n(&g_av_epoch, __ATOMIC_RELAXED);
        if (g_av && sceAvPlayerGetAudioData(g_av, &f) && f.pData) {
            if (f.timeStamp && f.timeStamp <= INT32_MAX) {
                int32_t shown = __atomic_load_n(&g_av_video_ms, __ATOMIC_RELAXED);
                while (!g_audio_quit && epoch == __atomic_load_n(&g_av_epoch, __ATOMIC_RELAXED) &&
                       vn_audio_wait_for_video((int64_t)f.timeStamp, shown, -1)) {
                    sceKernelDelayThread(5000);
                    shown = __atomic_load_n(&g_av_video_ms, __ATOMIC_RELAXED);
                }
                if (g_audio_quit || epoch != __atomic_load_n(&g_av_epoch, __ATOMIC_RELAXED) ||
                    vn_audio_is_stale((int64_t)f.timeStamp, shown)) continue;
            }
            int ch = f.details.audio.channelCount ? f.details.audio.channelCount : 2;
            int sr = f.details.audio.sampleRate ? (int)f.details.audio.sampleRate : 48000;
            int samples = f.details.audio.size ? (int)(f.details.audio.size / (2 * (unsigned)ch)) : 1024;
            SceAudioOutMode m = ch == 1 ? SCE_AUDIO_OUT_MODE_MONO : SCE_AUDIO_OUT_MODE_STEREO;
            if (samples <= 0 || samples > 65472) samples = 1024;
            samples &= ~63;
            if (!samples) samples = 64;
            if (samples != len || sr != freq || m != mode) { sceAudioOutSetConfig(port, samples, sr, m); len = samples; freq = sr; mode = m; }
            int n = samples * ch, pct = g_boost * g_app_gain / 100;
            if (pct > 100 && n <= (int)(sizeof buf / sizeof buf[0])) {
                audio_boost_apply((const int16_t *)f.pData, buf, n, pct);
                sceAudioOutOutput(port, buf);
            } else {
                sceAudioOutOutput(port, f.pData);
            }
        } else {
            sceKernelDelayThread(1000);
        }
    }
    sceAudioOutOutput(port, NULL);
    sceAudioOutReleasePort(port);
    return NULL;
}

static void stop_av_playback(void) {
    if (g_av && sceAvPlayerIsActive(g_av) && !g_paused) {
        sceAvPlayerPause(g_av);
        g_paused = 1;
    }
    if (g_audio_running) {
        g_audio_quit = 1;
        pthread_join(g_audio_thr, NULL);
        g_audio_running = 0;
    }
}

static void log_av_streams(void) {
    int count = sceAvPlayerStreamCount(g_av);
    int videos = 0, audios = 0;
    vn_plog("avplayer: %d stream(s)", count);
    if (count < 0) return;
    if (count > 16) count = 16;
    for (int i = 0; i < count; i++) {
        SceAvPlayerStreamInfo info;
        memset(&info, 0, sizeof info);
        if (sceAvPlayerGetStreamInfo(g_av, (uint32_t)i, &info) < 0) continue;
        if (info.type == SCE_AVPLAYER_VIDEO) {
            videos++;
            vn_plog("avplayer: video stream %d %ux%u", i, info.details.video.width, info.details.video.height);
        } else if (info.type == SCE_AVPLAYER_AUDIO) {
            audios++;
            vn_plog("avplayer: audio stream %d %u Hz %u ch", i, info.details.audio.sampleRate, info.details.audio.channelCount);
        }
    }
    vn_plog("avplayer: %d video, %d audio stream(s)", videos, audios);
}

void pl_open(const char *url, char **hn, char **hv, int nh, uint64_t resume_ms) {
    pl_open_limited(url, hn, hv, nh, resume_ms, hls_max_height());
}

void pl_open_limited(const char *url, char **hn, char **hv, int nh, uint64_t resume_ms, int max_height) {
    vn_plog_reset();
    {   /* the host and file type only: the rest of a link can hold a private token */
        const char *h = strstr(url, "://");
        h = h ? h + 3 : url;
        size_t hl = strcspn(h, "/?#"), pl = strcspn(h + hl, "?#");
        const char *path = h + hl, *dot = NULL;
        for (const char *q = path; q < path + pl; q++) if (*q == '.') dot = q; else if (*q == '/') dot = NULL;
        vn_plog("open: %.*s ... %.*s (%d header(s), resume %llu ms)", (int)hl, h, dot ? (int)(path + pl - dot) : 0, dot ? dot : "",
                nh, (unsigned long long)resume_ms);
    }
    pl_close();
    Session *s = calloc(1, sizeof(Session));
    if (!s) { g_state = PL_FAILED; snprintf(g_err, sizeof g_err, "Out of memory"); return; }
    s->mu = SDL_CreateMutex();
    s->refs = 2;
    s->max_height = max_height;
    s->url = xstrdup(url);
    if (nh > 0) {
        s->hn = calloc((size_t)nh, sizeof(char *));
        s->hv = calloc((size_t)nh, sizeof(char *));
        for (int i = 0; s->hn && s->hv && i < nh; i++) { s->hn[i] = xstrdup(hn[i]); s->hv[i] = xstrdup(hv[i]); s->nh++; }
    }
    g_s = s;
    g_state = PL_CONNECTING;
    g_err[0] = 0;
    g_has_frame = g_paused = 0;
    g_pos = g_dur = 0;
    g_resume = resume_ms;
    g_open_at = now_ms();
    SDL_Thread *t = SDL_CreateThreadWithStackSize(start_thread, "vn_start", 256 * 1024, s);
    if (t) SDL_DetachThread(t);
    else { s->refs--; g_state = PL_FAILED; snprintf(g_err, sizeof g_err, "Could not start the player"); }
}

static void query_tracks(void) {
    g_ntracks = 0;
    g_track = 0;
    int n = sceAvPlayerStreamCount(g_av);
    if (n <= 0 || n > 16) n = 4;
    for (int i = 0; i < n && g_ntracks < MAX_TRACKS; i++) {
        SceAvPlayerStreamInfo info;
        memset(&info, 0, sizeof info);
        if (sceAvPlayerGetStreamInfo(g_av, (uint32_t)i, &info) < 0 || info.type != SCE_AVPLAYER_AUDIO) continue;
        char code[5];
        memcpy(code, &info.details.audio.languageCode, 4);
        code[4] = 0;
        for (int k = 0; k < 4; k++) if ((unsigned char)code[k] < 32 || (unsigned char)code[k] > 126) { code[k] = 0; break; }
        g_tracks[g_ntracks].stream = i;
        memcpy(g_tracks[g_ntracks].lang, code, sizeof code);
        track_label(g_tracks[g_ntracks].label, sizeof g_tracks[0].label, g_ntracks, code, info.details.audio.channelCount);
        g_ntracks++;
    }
}

void pl_audio_select(int i) {
    if (g_es) { es_audio_select(i); return; }
    if (!g_av || i < 0 || i >= g_ntracks || i == g_track) return;
    sceAvPlayerDisableStream(g_av, (uint32_t)g_tracks[g_track].stream);
    sceAvPlayerEnableStream(g_av, (uint32_t)g_tracks[i].stream);
    g_track = i;
    av_sync_reset();
    sceAvPlayerJumpToTime(g_av, g_pos);   /* flush the old track's buffered audio */
}

static void query_duration(void) {
    for (uint32_t i = 0; i < 4; i++) {
        SceAvPlayerStreamInfo info;
        memset(&info, 0, sizeof info);
        if (sceAvPlayerGetStreamInfo(g_av, i, &info) < 0) continue;
        if (info.duration > g_dur) g_dur = info.duration;
    }
}

void pl_update(void) {
    Session *s = g_s;
    if (!s) return;
    if (g_state == PL_CONNECTING) {
        SDL_LockMutex(s->mu);
        int started = s->started, ok = s->ok;
        SDL_UnlockMutex(s->mu);
        if (!started) return;
        if (!ok) { g_state = PL_FAILED; snprintf(g_err, sizeof g_err, "%s", s->err[0] ? s->err : "Could not open the stream"); vn_plog("failed: %s", g_err); return; }
        if (s->ms) {
            MsInfo info;
            ms_info(s->ms, &info);
            g_format = info.kind == MS_DASH ? "DASH" : info.kind == MS_TS ? "MPEG-TS" : "HLS";
            vn_plog("open: %s", g_format);
            SDL_LockMutex(s->mu);
            MediaSrc *ms = s->ms;
            s->ms = NULL;
            SDL_UnlockMutex(s->mu);
            if (es_start(ms, g_err, sizeof g_err) < 0) { g_state = PL_FAILED; vn_plog("failed: %s", g_err); return; }
            g_es = 1;
            g_state = PL_PLAYING;
            return;
        }
        g_format = "MP4";
        vn_plog("open: MP4 (SceAvPlayer)");
        g_av = s->av;
        g_state = PL_PLAYING;
        av_sync_reset();
        g_audio_quit = 0;
        g_audio_running = pthread_create(&g_audio_thr, NULL, audio_main, NULL) == 0;
    }
    if (g_state != PL_PLAYING) return;
    if (g_es) {
        int r = es_update(g_boost * g_app_gain / 100, g_err, sizeof g_err);
        int had = g_has_frame;
        g_has_frame = es_has_frame();
        g_pos = es_pos_ms();
        g_dur = es_dur_ms();
        if (g_has_frame && !had) {
            g_ntracks = 0;
            if (g_resume) { es_seek_ms(g_resume); g_resume = 0; }
        }
        if (r == 1) { g_state = PL_ENDED; vn_plog("ended"); }
        else if (r < 0) {
            g_state = PL_FAILED;
            vn_plog("failed: %s", g_err);
            es_stop();
            g_es = 0;
            g_has_frame = 0;
        }
        else if (!g_has_frame && now_ms() - g_open_at > 45000) {
            g_state = PL_FAILED;
            snprintf(g_err, sizeof g_err, "No video frame after 45 seconds. The stream may be slow or use an unsupported video codec.");
            vn_plog("failed: %s", g_err);
            es_stop();
            g_es = 0;
            g_has_frame = 0;
        }
        return;
    }

    SceAvPlayerFrameInfo vf;
    memset(&vf, 0, sizeof vf);
    if (sceAvPlayerGetVideoData(g_av, &vf) && vf.pData) {
        int w = (int)vf.details.video.width & ~1, h = (int)vf.details.video.height & ~1;
        uint32_t pitch, plane_h;
        frame_layout(vf.pData, vf.details.video.width, vf.details.video.height, &pitch, &plane_h);
        if (!g_tex || g_tw != w || g_th != h) {
            if (g_tex) SDL_DestroyTexture(g_tex);
            g_av_yuv_mode_valid = 0;
            /* SceAvPlayer gives NV12 (U before V) */
            g_tex = SDL_CreateTexture(as_gfx_renderer(), SDL_PIXELFORMAT_NV12, SDL_TEXTUREACCESS_STREAMING, w, h);
            g_tw = g_tex ? w : 0;
            g_th = g_tex ? h : 0;
            if (g_tex) { SDL_SetTextureBlendMode(g_tex, SDL_BLENDMODE_NONE); SDL_SetTextureScaleMode(g_tex, SDL_ScaleModeLinear); }
        }
        const uint8_t *y = vf.pData;
        SDL_YUV_CONVERSION_MODE mode = SDL_GetYUVConversionModeForResolution(w, h);
        SDL_YUV_CONVERSION_MODE previous_mode = SDL_GetYUVConversionMode();
        SDL_SetYUVConversionMode(mode);
        int updated = g_tex ? SDL_UpdateNVTexture(g_tex, NULL, y, (int)pitch,
                                                   y + (size_t)pitch * plane_h, (int)pitch) : -1;
        SDL_SetYUVConversionMode(previous_mode);
        if (g_tex && updated == 0) {
            if (vf.timeStamp && vf.timeStamp <= INT32_MAX)
                __atomic_store_n(&g_av_video_ms, (int32_t)vf.timeStamp, __ATOMIC_RELAXED);
            if (!g_av_yuv_mode_valid || mode != g_av_yuv_mode) {
                vn_plog("AV video: display colour matrix BT.%s for %dx%d picture",
                        mode == SDL_YUV_CONVERSION_BT709 ? "709" : "601", w, h);
                g_av_yuv_mode = mode;
                g_av_yuv_mode_valid = 1;
            }
            if (!g_has_frame) {
                g_has_frame = 1;
                query_duration();
                query_tracks();
                if (g_resume) { av_sync_reset(); sceAvPlayerJumpToTime(g_av, g_resume); g_resume = 0; }
            }
        }
    }
    if (g_has_frame) { g_pos = sceAvPlayerCurrentTime(g_av); query_duration(); }
    if (!sceAvPlayerIsActive(g_av)) {
        if (!g_has_frame) {
            g_state = PL_FAILED;
            snprintf(g_err, sizeof g_err, "No video frames were decoded. The stream may not contain Vita-compatible H.264 video.");
            log_av_streams();
            vn_plog("failed: %s", g_err);
            stop_av_playback();
        } else if (g_dur && g_pos + 3000 >= g_dur) {
            g_state = PL_ENDED;
            stop_av_playback();
        } else {
            g_state = PL_FAILED;
            snprintf(g_err, sizeof g_err, "Playback stopped (connection lost or stream error).");
            vn_plog("failed: %s", g_err);
            stop_av_playback();
        }
    } else if (!g_has_frame && now_ms() - g_open_at > 45000) {
        g_state = PL_FAILED;
        snprintf(g_err, sizeof g_err, "No video frame after 45 seconds. The stream may be slow or use an unsupported video codec.");
        log_av_streams();
        vn_plog("failed: %s", g_err);
        stop_av_playback();
    }
}

void pl_draw(AsRect dst) {
    if (g_es) {
        int w = 0, h = 0;
        SDL_Texture *t = es_texture(&w, &h);
        if (!t || !w || !h) return;
        as_gfx_flush();
        SDL_FRect r = video_rect(dst, (float)w, (float)h);
        SDL_Rect src = { 0, 0, w, h };
        SDL_RenderCopyF(as_gfx_renderer(), t, &src, &r);
        return;
    }
    if (!g_tex || !g_has_frame || !g_tw || !g_th) return;
    as_gfx_flush();
    SDL_FRect r = video_rect(dst, (float)g_tw, (float)g_th);
    SDL_RenderCopyF(as_gfx_renderer(), g_tex, NULL, &r);
}

void pl_close(void) {
    g_format = "";
    if (g_es) { es_stop(); g_es = 0; }
    stop_av_playback();
    Session *s = g_s;
    g_s = NULL;
    g_av = 0;
    if (s) {
        if (s->reader) reader_signal_quit(s->reader);
        session_unref(s);   /* the start thread holds its own reference while it runs */
    }
    if (g_tex) { SDL_DestroyTexture(g_tex); g_tex = NULL; g_tw = g_th = 0; }
    g_av_yuv_mode_valid = 0;
    g_has_frame = 0;
    g_ntracks = g_track = 0;
    g_state = PL_IDLE;
}

void pl_audio_delay(int ms) { es_audio_delay(ms); }
int pl_stats(char lines[3][96]) {
    if (g_es) return es_stats(lines);
    if (!g_has_frame) return 0;
    snprintf(lines[0], 96, "%dx%d   SceAvPlayer", g_tw, g_th);
    snprintf(lines[1], 96, "Detailed statistics available for HLS / TS");
    lines[2][0] = 0;
    return 1;
}
int pl_has_frame(void) { return g_has_frame; }
uint64_t pl_pos_ms(void) { return g_pos; }
uint64_t pl_dur_ms(void) { return g_dur; }
int pl_paused(void) { return g_paused; }
void pl_pause(int p) {
    if (g_es) { es_pause(p); g_paused = p; return; }
    if (!g_av || p == g_paused) return;
    if (p) sceAvPlayerPause(g_av); else sceAvPlayerResume(g_av);
    g_paused = p;
}
void pl_seek_ms(uint64_t ms) {
    if (g_es) { es_seek_ms(ms); g_pos = es_pos_ms(); return; }
    if (!g_av) return;
    if (g_dur && ms > g_dur - 2000) ms = g_dur > 2000 ? g_dur - 2000 : 0;
    av_sync_reset();
    sceAvPlayerJumpToTime(g_av, ms);
    g_pos = ms;
}
int pl_refilling(void) { return g_es && es_refilling(); }
int pl_waiting(void) { if (g_es) return es_waiting(); return g_s && g_s->reader ? reader_is_waiting(g_s->reader) : 0; }
float pl_buffered(void) { if (g_es) return es_buffered(); return g_s && g_s->reader ? reader_buffered_frac(g_s->reader) : 0; }
void pl_set_boost(int pct) { g_boost = pct; }


/* ---------------- system volume + brightness */
#include <psp2/avconfig.h>
#include <psp2/registrymgr.h>

static int g_bright_orig = -1, g_bright_max = 0, g_bright_pct = -1;

int pl_volume(void) {
    int v = 0;
    if (g_app_gain != 100 || sceAVConfigGetSystemVol(&v) < 0) return g_app_gain;
    return v * 100 / 30;
}

void pl_set_volume(int pct) {
    pct = AS_CLAMP(pct, 0, 100);
    if (g_app_gain == 100 && sceAVConfigSetSystemVol((pct * 30 + 50) / 100) >= 0) return;
    g_app_gain = pct;   /* the system said no: scale our own output instead */
}

static void bright_init(void) {
    if (g_bright_max) return;
    if (sceAVConfigGetDisplayMaxBrightness(&g_bright_max) < 0 || g_bright_max <= 21) g_bright_max = 65536;
    int v = -1;
    if (sceRegMgrGetKeyInt("/CONFIG/DISPLAY", "brightness", &v) >= 0 && v > 0) g_bright_orig = v;
    int base = g_bright_orig > 0 ? g_bright_orig : g_bright_max;
    g_bright_pct = AS_CLAMP((base - 21) * 100 / (g_bright_max - 21), 0, 100);
}

int pl_brightness(void) {
    if (g_soft_bright >= 0) return g_soft_bright;
    bright_init();
    return g_bright_pct;
}

void pl_set_brightness(int pct) {
    pct = AS_CLAMP(pct, 5, 100);
    bright_init();
    if (g_soft_bright < 0 && sceAVConfigSetDisplayBrightness(21 + (g_bright_max - 21) * pct / 100) >= 0) { g_bright_pct = pct; return; }
    g_soft_bright = pct;
}

void pl_restore_brightness(void) {
    if (g_bright_orig > 0 && g_soft_bright < 0 && g_bright_pct >= 0) sceAVConfigSetDisplayBrightness(g_bright_orig);
    g_soft_bright = -1;
    g_bright_max = 0;
    g_bright_pct = -1;
}
#else
/* ================================================================== desktop stand-in */
static uint64_t g_t0, g_pos, g_seek_base;
static int g_paused, g_boost = 100;
#define DUR (42ull * 60 * 1000 + 15000)

void pl_global_init(void) {}
void pl_open_limited(const char *url, char **hn, char **hv, int nh, uint64_t resume_ms, int max_height) {
    (void)max_height;
    pl_open(url, hn, hv, nh, resume_ms);
}

void pl_open(const char *url, char **hn, char **hv, int nh, uint64_t resume_ms) {
    (void)url; (void)hn; (void)hv; (void)nh;
    g_state = PL_PLAYING;
    g_t0 = now_ms();
    const char *at = getenv("VN_PLAYER_AT");   /* screenshots: start at a given second */
    g_seek_base = at ? (uint64_t)atoll(at) * 1000 : resume_ms;
    g_pos = g_seek_base;
    g_paused = getenv("VN_PLAYER_PAUSED") != NULL;
    /* a dual-audio stand-in, so the audio picker can be designed */
    g_ntracks = 2;
    g_track = 0;
    track_label(g_tracks[0].label, sizeof g_tracks[0].label, 0, "eng", 6);
    track_label(g_tracks[1].label, sizeof g_tracks[1].label, 1, "jpn", 2);
}
void pl_audio_select(int i) { if (i >= 0 && i < g_ntracks) g_track = i; }
void pl_update(void) {
    if (g_state != PL_PLAYING) return;
    if (!g_paused) g_pos = g_seek_base + (now_ms() - g_t0);
    if (g_pos >= DUR) g_state = PL_ENDED;
}
void pl_draw(AsRect dst) {
    /* a stand-in 2.39:1 "scene": dusk sky over water */
    SDL_FRect fr = video_rect(dst, 1920, 804);
    dst = as_rect(fr.x, fr.y, fr.w, fr.h);
    as_fill_v(as_rect(dst.x, dst.y, dst.w, dst.h * 0.55f), 0, as_hex(0x2C5364), as_hex(0x7A5C7A));
    as_fill_v(as_rect(dst.x, dst.y + dst.h * 0.55f, dst.w, dst.h * 0.45f), 0, as_hex(0x203A43), as_hex(0x0F2027));
    as_circle(dst.x + dst.w * 0.68f, dst.y + dst.h * 0.36f, dst.h * 0.12f, as_hexa(0xF6C177, 0.9f));
}
void pl_close(void) {
    g_format = ""; g_state = PL_IDLE; g_ntracks = 0; }
void pl_audio_delay(int ms) { (void)ms; }
int pl_stats(char lines[3][96]) { (void)lines; return 0; }
int pl_has_frame(void) { return g_state == PL_PLAYING || g_state == PL_ENDED; }
uint64_t pl_pos_ms(void) { return g_pos; }
uint64_t pl_dur_ms(void) { return DUR; }
int pl_paused(void) { return g_paused; }
void pl_pause(int p) { if (p == g_paused) return; g_paused = p; g_seek_base = g_pos; g_t0 = now_ms(); }
void pl_seek_ms(uint64_t ms) { g_seek_base = g_pos = ms; g_t0 = now_ms(); }
int pl_refilling(void) { return 0; }
int pl_waiting(void) { return 0; }
float pl_buffered(void) { return g_pos < DUR ? (float)(g_pos + 300000) / (float)DUR : 1.0f; }
void pl_set_boost(int pct) { g_boost = pct; (void)g_boost; }
static int g_vol = 60;
int pl_volume(void) { return g_vol; }
void pl_set_volume(int pct) { g_vol = AS_CLAMP(pct, 0, 100); }
int pl_brightness(void) { return g_soft_bright >= 0 ? g_soft_bright : 100; }
void pl_set_brightness(int pct) { g_soft_bright = AS_CLAMP(pct, 5, 100); }
void pl_restore_brightness(void) { g_soft_bright = -1; }
#endif

void pl_startup_timeout(void) {
    pl_close();
    g_state = PL_FAILED;
    snprintf(g_err, sizeof g_err, "The stream connection did not open within 60 seconds");
}
