/* HLS / MPEG-TS playback on the Vita: SceAvcdec for H.264, SceAudiodec for AAC / MP3.
 *
 *   video thread:  MediaSrc -> SceAvcdec -> ring of NV12 pictures (in display order)
 *   audio thread:  MediaSrc -> SceAudiodec -> boost -> SceAudioOut; its position is the clock
 *   main thread:   shows the ring's next picture once the clock reaches it
 *
 * Up to 720p the public decoder (with a reference-picture count it always accepts); above 720p
 * the firmware's HD decoder through its Internal entry points. Both write NV12 into
 * locked Vita GXM textures when available, with DMA/CPU uploads as fallback. */
#ifdef __vita__
#include "player_es.h"
#include "audio_boost.h"
#include "common.h"
#include "es.h"
#include "video_pacing.h"
#include "video_surfaces.h"
#include "astro/astro.h"

#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libswresample/swresample.h>
#include <malloc.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <psp2/audiodec.h>
#include <psp2/audioout.h>
#include <psp2/gxm.h>
#include <psp2/kernel/cpu.h>
#include <psp2/kernel/dmac.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/sysmodule.h>
#include <psp2/videodec.h>

#define ALIGN_UP(x, a) (((x) + ((a) - 1)) & ~((a) - 1))
#define RING 6                     /* most decoded pictures waiting to be shown (fewer if memory is short) */
#define DISPLAY_TEXTURES 3
#define MAX_PENDING 32
#define MBS_720P 3600              /* the public decoder stops at 1280x720 (in 16x16 macroblocks) */

/* one decoded picture, NV12: Y plane (pitch x plane_h) then interleaved UV */
typedef struct { void *buf; SceUID uid; volatile int64_t t; volatile int gen; int w, h, pitch, plane_h, surface; } Slot;

static MediaSrc *g_ms;
static MsInfo g_info;
static pthread_t g_vthr, g_athr;
static int g_vrun, g_arun;
static volatile int g_quit, g_paused, g_gen;
static volatile int64_t g_target;             /* pictures before this (after a seek) aren't shown */
static Slot g_ring[RING];
static int g_nring = RING;                    /* slots actually allocated */
static unsigned g_up_dma, g_up_cpu;           /* uploads by DMA / by the CPU (stats) */
static int g_slow_upload;                     /* the CPU copies pictures: pace live 720p50 down to 25 */
static _Atomic unsigned g_w, g_r;            /* ring: video thread writes, main thread reads */
static int g_dw, g_dh;                        /* size of the picture on screen (main thread) */
static int g_tw, g_th;                        /* padded texture size */
static SDL_Texture *g_tex[DISPLAY_TEXTURES];
static int g_tcur;
static SDL_YUV_CONVERSION_MODE g_yuv_mode;
static int g_yuv_mode_valid;
static int g_has_frame;
static int64_t g_last_hd_t = INT64_MIN;
static volatile int g_ready;                  /* a picture of this generation is on screen: audio may start */
static volatile int64_t g_ready_t;            /* ... and its time */
static pthread_mutex_t g_clock_mu = PTHREAD_MUTEX_INITIALIZER;
static int64_t g_aclock = -1;        /* time of the audio playing now, -1 none yet */
static volatile uint64_t g_aclock_at;
static volatile unsigned g_aclock_limit;
static volatile int32_t g_shown_ms, g_next_video_ms;
static int g_delay_ms;
void es_audio_delay(int ms) { __atomic_store_n(&g_delay_ms, ms, __ATOMIC_RELAXED); }
static int audio_delay(void) { return __atomic_load_n(&g_delay_ms, __ATOMIC_RELAXED); }
static int g_audio_mode;                      /* the clock is the audio (else the wall clock) */
static uint64_t g_ready_at;
static uint64_t g_live_prefill_at;
static int g_user_paused;                     /* paused by the viewer */
static int g_stalled;                         /* live: the buffer ran dry, held until it refills */
static uint64_t g_stall_at;
static unsigned g_stalls;
#define LIVE_LOW_MS 750
static int64_t g_wbase = -1;
static uint64_t g_wbase_at;
static uint64_t g_stats_at, g_upload_us;
static unsigned g_shown, g_dropped, g_decoded_at, g_decode_time_at, g_decode_errors_at;
static unsigned g_decode_us, g_decode_errors;
static volatile int g_boost = 100;
static int64_t g_pos;
static volatile int g_vdone, g_verr;
static char g_verr_msg[200];
static char g_labels[TS_MAX_AUDIO][48];
static int g_nlabels;
static void (*g_label_fn)(char *, size_t, int, const char *, int);
static SceUID g_reserve = -1;
static uint32_t g_reserve_size;
static SceUID g_es_uid = -1;
static uint8_t *g_es;
static uint32_t g_es_size;

static void reset_audio_clock(void) {
    pthread_mutex_lock(&g_clock_mu);
    g_aclock = -1;
    pthread_mutex_unlock(&g_clock_mu);
}

static unsigned g_fps, g_window_shown, g_window_lost, g_total_lost, g_healthy;
static uint64_t g_window_at, g_window_us;
static int g_full_rate, g_slot_target, g_display_direct;

static void update_pacing(uint64_t now) {
    uint64_t elapsed = now - g_window_at;
    if (elapsed < 2000) return;
    g_fps = (unsigned)((g_window_shown * 1000ULL + elapsed / 2) / elapsed);
    unsigned cost = g_window_shown ? (unsigned)(g_window_us / g_window_shown) : 0;
    int full = vn_full_rate(g_full_rate, &g_healthy, g_window_shown, g_window_lost,
                            cost, ms_buffered_until(g_ms) - g_pos);
    if (full != g_full_rate)
        vn_plog("video: %s cadence (%u fps, %u us per presentation)",
                full ? "native" : "limited", g_fps, cost);
    g_full_rate = full;
    g_window_at = now;
    g_window_shown = g_window_lost = 0;
    g_window_us = 0;
}

int es_stats(char lines[3][96]) {
    if (!g_ms || !g_has_frame) return 0;
    int64_t ahead = ms_buffered_until(g_ms) - g_pos;
    if (ahead < 0) ahead = 0;
    snprintf(lines[0], 96, "%dx%d   %u fps   %s", g_dw, g_dh, g_fps,
             g_display_direct ? "Zero-copy" : g_slow_upload ? "CPU copy" : "DMA");
    snprintf(lines[1], 96, "Buffer %.1f s   Dropped %u   Stalls %u", ahead / 1000.0, g_total_lost, g_stalls);
    char bitrate[32] = "unknown", speed[32] = "measuring";
    if (g_info.bitrate_kbps > 0) snprintf(bitrate, sizeof bitrate, "%.2f Mbps", g_info.bitrate_kbps / 1000.0);
    if (g_info.bw_kbps > 0) snprintf(speed, sizeof speed, "%.2f Mbps", g_info.bw_kbps / 1000.0);
    snprintf(lines[2], 96, "Stream %s   Download %s", bitrate, speed);
    return 1;
}

void es_track_label_fn(void (*fn)(char *, size_t, int, const char *, int)) { g_label_fn = fn; }

void es_reserve_vram(void) {
    static const uint32_t sizes_mb[] = { 48, 40, 32, 24, 16 };
    for (size_t i = 0; i < sizeof sizes_mb / sizeof sizes_mb[0] && g_reserve < 0; i++) {
        uint32_t size = sizes_mb[i] * 1024 * 1024;
        g_reserve = sceKernelAllocMemBlock("vn_video_reserve", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, size, NULL);
        if (g_reserve >= 0) g_reserve_size = size;
    }
}

static void reserve_release(void) {
    if (g_reserve >= 0) {
        sceKernelFreeMemBlock(g_reserve);
        g_reserve = -1;
    }
}

static void reserve_take(void) {
    for (uint32_t size = g_reserve_size; g_reserve < 0 && size >= 8 * 1024 * 1024; size -= 8 * 1024 * 1024) {
        g_reserve = sceKernelAllocMemBlock("vn_video_reserve", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, size, NULL);
        if (g_reserve >= 0) g_reserve_size = size;
    }
}

static void nap(int ms) { sceKernelDelayThread((SceUInt)ms * 1000); }

/* memory for the decoder and picture ring: physically contiguous main RAM, video memory (CDRAM),
 * or plain uncached main RAM, from kind `first` on. Prefer main RAM for the picture ring to leave
 * scarce CDRAM available for the decoder and its input buffer. */
static void *mem_alloc(uint32_t size, SceUID *uid_out, int first) {
    static const int types[3] = { SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW,
                                  SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE };
    static const uint32_t aligns[3] = { 1024 * 1024, 256 * 1024, 4096 };
    for (int k = first; k < 3; k++) {
        uint32_t sz = ALIGN_UP(size, aligns[k]);
        SceUID uid = sceKernelAllocMemBlock("vn_es", types[k], sz, NULL);
        if (uid < 0) { vn_plog("video: alloc %u KB (kind %d) -> 0x%08X", (unsigned)(sz >> 10), k, (unsigned)uid); continue; }
        void *base = NULL;
        if (sceKernelGetMemBlockBase(uid, &base) < 0) { sceKernelFreeMemBlock(uid); continue; }
        *uid_out = uid;
        return base;
    }
    return NULL;
}

static void mem_free(void *base, SceUID uid) {
    (void)base;
    if (uid >= 0) sceKernelFreeMemBlock(uid);
}

/* Compressed access units are read by decoder DMA, so malloc-backed packets are not safe inputs. */
static void *mem_alloc_contiguous(uint32_t size, SceUID *uid_out) {
    static const int kinds[] = { 1, 0 }; /* CDRAM, then physically contiguous main memory */
    static const int types[] = { SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW };
    static const uint32_t aligns[] = { 1024 * 1024, 256 * 1024 };
    for (size_t i = 0; i < sizeof kinds / sizeof kinds[0]; i++) {
        int kind = kinds[i];
        uint32_t alloc_size = ALIGN_UP(size, aligns[kind]);
        SceUID uid = sceKernelAllocMemBlock("vn_es_input", types[kind], alloc_size, NULL);
        if (uid < 0) continue;
        void *base = NULL;
        if (sceKernelGetMemBlockBase(uid, &base) < 0) {
            sceKernelFreeMemBlock(uid);
            continue;
        }
        *uid_out = uid;
        return base;
    }
    return NULL;
}

static int es_reserve(uint32_t size) {
    if (g_es && g_es_size >= size) return 1;
    if (g_es_uid >= 0) sceKernelFreeMemBlock(g_es_uid);
    g_es_uid = -1;
    g_es = NULL;
    g_es_size = 0;
    uint32_t wanted = size < 1024 * 1024 ? 1024 * 1024 : ALIGN_UP(size, 256 * 1024);
    g_es = mem_alloc_contiguous(wanted, &g_es_uid);
    if (g_es) g_es_size = wanted;
    else vn_plog("video: couldn't allocate %u KB of contiguous input memory", (unsigned)(wanted >> 10));
    return g_es != NULL;
}

/* ================================================================== video */

/* Above 720p the firmware's HD decoder is set up through its Internal entry points (the public ones
 * stop at level 3.1). vita-headers doesn't declare them; the stub libraries have them. The sequence
 * (config 2, decode mode 0x80, codec context in CDRAM opened as unmapped memory) is the one VitaIPTV
 * (github.com/emrhky/VitaIPTV, MIT) found to work on the device, as used by VitaKodi. */
typedef struct { SceAvcdecBuf memBuf; SceUID memBufUid; SceUIntVAddr vaContext; SceUInt32 contextSize; } VnVideodecCtrl;
int sceVideodecSetConfigInternal(SceVideodecType type, SceInt32 cfg);
int sceAvcdecSetDecodeMode(SceVideodecType type, SceInt32 mode);
int sceVideodecQueryMemSizeInternal(SceVideodecType type, SceVideodecQueryInitInfo *query, SceUInt32 *size);
int sceAvcdecQueryDecoderMemSizeInternal(SceVideodecType type, SceAvcdecQueryDecoderInfo *query, SceAvcdecDecoderInfo *info);
int sceVideodecInitLibraryWithUnmapMemInternal(SceVideodecType type, VnVideodecCtrl *ctrl, SceVideodecQueryInitInfo *query);
int sceAvcdecCreateDecoderInternal(SceVideodecType type, SceAvcdecCtrl *decoder, SceAvcdecQueryDecoderInfo *query);
int sceAvcdecDecodeAuInternal(SceAvcdecCtrl *decoder, SceAvcdecAu *au, SceInt32 *pic);
int sceAvcdecDecodeGetPictureWithWorkPictureInternal(SceAvcdecCtrl *decoder, SceAvcdecArrayPicture *pictures,
                                                      SceAvcdecArrayPicture *work, SceInt32 *pic);
SceUID sceCodecEngineOpenUnmapMemBlock(void *base, SceSize size);
int sceCodecEngineCloseUnmapMemBlock(SceUID uid);
SceUIntVAddr sceCodecEngineAllocMemoryFromUnmapMemBlock(SceUID uid, SceUInt32 size, SceUInt32 align);
int sceCodecEngineFreeMemoryFromUnmapMemBlock(SceUID uid, SceUIntVAddr addr);

#define AVC SCE_VIDEODEC_TYPE_HW_AVCDEC

static SceAvcdecCtrl g_dec;
static SceAvcdecQueryDecoderInfo g_q;
static SceUID g_dec_uid = -1, g_cm_uid = -1, g_unmap = -1;
static SceUIntVAddr g_va;
static SceInt32 g_pic_state;
static int g_lib, g_dec_ok, g_dec_code, g_hd, g_use_pts = 1;
static int g_fw, g_fh;                        /* decoder size (multiples of 16) */
static int g_vw, g_vh;                        /* picture size from the SPS */

static void video_fail(const char *msg) {
    snprintf(g_verr_msg, sizeof g_verr_msg, "%s", msg);
    __sync_synchronize();
    g_verr = 1;
}

/* 0x80620002 / 0x80620802: a parameter the decoder won't take (for example too many reference pictures) */
static int is_param_error(int r) { return (unsigned)r == 0x80620002u || (unsigned)r == 0x80620802u; }

static int create_decoder(void) {
    memset(&g_dec, 0, sizeof g_dec);
    SceAvcdecDecoderInfo di;
    memset(&di, 0, sizeof di);
    int r = g_hd ? sceAvcdecQueryDecoderMemSizeInternal(AVC, &g_q, &di) : sceAvcdecQueryDecoderMemSize(AVC, &g_q, &di);
    vn_plog("video: decoder memory -> 0x%08X, %u KB", (unsigned)r, (unsigned)(di.frameMemSize >> 10));
    if (r < 0) return r;
    for (int k = g_hd ? 1 : 0; k < 3; k++) {   /* (phycont is too small for 1080p frames) */
        void *base = mem_alloc(di.frameMemSize, &g_dec_uid, k);
        if (!base) break;
        memset(&g_dec, 0, sizeof g_dec);
        g_dec.frameBuf.pBuf = base;
        g_dec.frameBuf.size = ALIGN_UP(di.frameMemSize, 4096);
        r = g_hd ? sceAvcdecCreateDecoderInternal(AVC, &g_dec, &g_q) : sceAvcdecCreateDecoder(AVC, &g_dec, &g_q);
        vn_plog("video: create %sdecoder (memory from kind %d) -> 0x%08X", g_hd ? "HD " : "", k, (unsigned)r);
        if (r >= 0) { g_dec_ok = 1; return 0; }
        mem_free(base, g_dec_uid);
        g_dec_uid = -1;
        memset(&g_dec, 0, sizeof g_dec);
    }
    return r < 0 ? r : -1;
}

/* Up to 720p: the public decoder. It holds at most 18000 macroblocks of reference pictures (5 at 720p).
 * Asking for more is refused, and a refused request can leave the library unable to start at all, so
 * the count asked for always fits. */
static int open_public(int w, int h) {
    int mbs = (w / 16) * (h / 16);
    int n = mbs > 0 ? 18000 / mbs : 2;
    if (n > 16) n = 16;
    if (n < 1) n = 1;
    int r = -1;
    for (; n >= 1; n--) {
        SceVideodecQueryInitInfoHwAvcdec init;
        memset(&init, 0, sizeof init);
        init.size = sizeof init;
        init.horizontal = (uint32_t)w;
        init.vertical = (uint32_t)h;
        init.numOfRefFrames = (uint32_t)n;
        init.numOfStreams = 1;
        r = sceVideodecInitLibrary(AVC, &init);
        vn_plog("video: decoder %dx%d, %d pictures -> 0x%08X", w, h, n, (unsigned)r);
        if (r >= 0 || !is_param_error(r)) break;
    }
    if (r >= 0) g_lib = 1;
    /* else it may already be set up (by SceAvPlayer, say): carry on and see if the decoder starts */
    if (n < 1) n = 1;
    g_q.horizontal = (uint32_t)w;
    g_q.vertical = (uint32_t)h;
    g_q.numOfRefFrames = (uint32_t)n;
    return create_decoder();
}

/* Above 720p: the HD decoder. Level 4 holds 32768 macroblocks of reference pictures: 4 at 1080p. */
static int open_hd(int w, int h) {
    int mbs = (w / 16) * (h / 16);
    int n = mbs > 0 ? 32768 / mbs : 4;
    if (n > 16) n = 16;
    if (n < 1) n = 1;
    int r1 = sceVideodecSetConfigInternal(AVC, 2);
    int r2 = sceAvcdecSetDecodeMode(AVC, 0x80);              /* hand pictures out as they are ready */
    SceVideodecQueryInitInfo init;
    memset(&init, 0, sizeof init);
    init.hwAvc.size = sizeof init.hwAvc;
    init.hwAvc.horizontal = (uint32_t)w;
    init.hwAvc.vertical = (uint32_t)h;
    init.hwAvc.numOfRefFrames = (uint32_t)n;
    init.hwAvc.numOfStreams = 1;
    SceUInt32 csize = 0;
    int r = sceVideodecQueryMemSizeInternal(AVC, &init, &csize);
    vn_plog("video: HD decoder %dx%d, %d pictures: config 0x%08X, mode 0x%08X, context %u KB -> 0x%08X",
            w, h, n, (unsigned)r1, (unsigned)r2, (unsigned)(csize >> 10), (unsigned)r);
    if ((int)csize <= 0) return r < 0 ? r : -1;
    SceKernelAllocMemBlockOpt opt;
    memset(&opt, 0, sizeof opt);
    opt.size = sizeof opt;
    opt.attr = SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_ALIGNMENT;
    opt.alignment = 1024 * 1024;
    uint32_t cm_size = ALIGN_UP(csize, 1024 * 1024);
    g_cm_uid = sceKernelAllocMemBlock("vn_codec", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, cm_size, &opt);
    if (g_cm_uid < 0) { r = g_cm_uid; g_cm_uid = -1; vn_plog("video: HD context %u KB -> 0x%08X", (unsigned)(cm_size >> 10), (unsigned)r); return r; }
    void *cm = NULL;
    sceKernelGetMemBlockBase(g_cm_uid, &cm);
    g_unmap = sceCodecEngineOpenUnmapMemBlock(cm, cm_size);
    if (g_unmap <= 0) { r = g_unmap; g_unmap = -1; vn_plog("video: codec engine memory -> 0x%08X", (unsigned)r); return r < 0 ? r : -1; }
    g_va = sceCodecEngineAllocMemoryFromUnmapMemBlock(g_unmap, csize, 256 * 1024);
    if (!g_va) { vn_plog("video: codec engine address failed"); return -1; }
    VnVideodecCtrl vc;
    memset(&vc, 0, sizeof vc);
    vc.vaContext = g_va;
    vc.contextSize = csize;
    g_pic_state = 0;
    r = sceVideodecInitLibraryWithUnmapMemInternal(AVC, &vc, &init);
    vn_plog("video: HD decoder library -> 0x%08X", (unsigned)r);
    if (r < 0) return r;
    g_lib = 1;
    g_q.horizontal = (uint32_t)w;
    g_q.vertical = (uint32_t)h;
    g_q.numOfRefFrames = (uint32_t)n;
    return create_decoder();
}

static void dec_close(void) {
    if (g_dec_ok) sceAvcdecDeleteDecoder(&g_dec);
    g_dec_ok = 0;
    mem_free(g_dec.frameBuf.pBuf, g_dec_uid);
    memset(&g_dec, 0, sizeof g_dec);
    g_dec_uid = -1;
    if (g_lib) sceVideodecTermLibrary(AVC);
    g_lib = 0;
    if (g_va) { sceCodecEngineFreeMemoryFromUnmapMemBlock(g_unmap, g_va); g_va = 0; }
    if (g_unmap > 0) sceCodecEngineCloseUnmapMemBlock(g_unmap);
    g_unmap = -1;
    if (g_cm_uid >= 0) { sceKernelFreeMemBlock(g_cm_uid); g_cm_uid = -1; }
    if (g_es_uid >= 0) { sceKernelFreeMemBlock(g_es_uid); g_es_uid = -1; }
    g_es = NULL;
    g_es_size = 0;
    g_fw = g_fh = g_vw = g_vh = 0;
    g_hd = 0;
}

/* forget everything buffered in the decoder (after a seek) */
static void dec_reset(void) {
    if (!g_dec_ok) return;
    SceAvcdecBuf fb = g_dec.frameBuf;
    sceAvcdecDeleteDecoder(&g_dec);
    memset(&g_dec, 0, sizeof g_dec);
    g_dec.frameBuf = fb;
    g_pic_state = 0;
    int r = g_hd ? sceAvcdecCreateDecoderInternal(AVC, &g_dec, &g_q) : sceAvcdecCreateDecoder(AVC, &g_dec, &g_q);
    if (r < 0) { g_dec_ok = 0; video_fail("The video decoder stopped working"); }
}

/* SDL's Vita GXM backend locks the linear NV12 allocation itself. Only
 * the render thread calls SDL. The producer requests new surfaces while
 * the ring is empty and waits for publication before touching the pixels. */
typedef struct { SDL_Texture *tex; void *pixels; int locked; } Surface;
static Surface g_surface[RING + 2];
static VnSurfaces g_display;
static int g_surface_request, g_direct_count;
static unsigned g_direct_shown;
enum { SURFACE_IDLE, SURFACE_CREATE, SURFACE_RELEASE };

static int request_surfaces(int op) {
    __atomic_store_n(&g_surface_request, op, __ATOMIC_RELEASE);
    while (!g_quit && __atomic_load_n(&g_surface_request, __ATOMIC_ACQUIRE)) nap(1);
    return !g_quit;
}

static void release_surfaces(void) {
    if (g_direct_count) {
        g_has_frame = 0;
        as_gfx_flush();
        SDL_RenderFlush(as_gfx_renderer());
    }
    /* SDL's Vita texture destructor calls sceGxmFinish before freeing. */
    for (int i = 0; i < RING + 2; i++) {
        Surface *f = &g_surface[i];
        if (f->locked) SDL_UnlockTexture(f->tex);
        if (f->tex) SDL_DestroyTexture(f->tex);
        *f = (Surface){0};
    }
    g_direct_count = 0;
    g_display = vn_surfaces_init(0);
}

static int lock_surface(int index, int width) {
    Surface *f = &g_surface[index];
    int pitch;
    if (SDL_LockTexture(f->tex, NULL, &f->pixels, &pitch) < 0) return 0;
    f->locked = 1;
    if (!f->pixels || ((uintptr_t)f->pixels & 63) || pitch != width) {
        vn_plog("video: surface %d pitch %d/%d, alignment offset %u", index, pitch, width,
                (unsigned)((uintptr_t)f->pixels & 63));
        return 0;
    }
    return 1;
}

static int create_surfaces(void) {
    SDL_Renderer *renderer = as_gfx_renderer();
    SDL_RendererInfo info;
    if (SDL_GetRendererInfo(renderer, &info) < 0 || !info.name) return 0;
    vn_plog("video: renderer %s, %u formats", info.name, info.num_texture_formats);
    if (SDL_strcasecmp(info.name, "VITA gxm")) return 0;
    int native = 0;
    for (unsigned i = 0; i < info.num_texture_formats; ++i)
        if (info.texture_formats[i] == SDL_PIXELFORMAT_NV12) native = 1;
    if (!native) { vn_plog("video: no native NV12"); return 0; }
    /* Set the colour conversion once, before giving the decoder its locks. */
    static const Uint8 black[] = {16, 16, 16, 16, 128, 128};
    SDL_Rect rect = {0, 0, 2, 2};
    SDL_YUV_CONVERSION_MODE saved = SDL_GetYUVConversionMode();
    SDL_YUV_CONVERSION_MODE mode = SDL_GetYUVConversionModeForResolution(g_vw, g_vh);
    as_gfx_flush();
    SDL_SetYUVConversionMode(mode);
    int count = 0;
    for (; count < g_slot_target + 2; count++) {
        Surface *f = &g_surface[count];
        f->tex = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_NV12, SDL_TEXTUREACCESS_STREAMING, g_fw, g_fh);
        if (!f->tex) break;
        if (SDL_SetTextureBlendMode(f->tex, SDL_BLENDMODE_NONE) < 0 ||
            SDL_SetTextureScaleMode(f->tex, SDL_ScaleModeLinear) < 0 ||
            SDL_UpdateNVTexture(f->tex, &rect, black, 2, black + 4, 2) < 0 ||
            !lock_surface(count, g_fw)) {
            if (f->locked) SDL_UnlockTexture(f->tex);
            SDL_DestroyTexture(f->tex);
            *f = (Surface){0};
            break;
        }
    }
    SDL_SetYUVConversionMode(saved);
    if (count < 5) {
        vn_plog("video: only %d compatible textures: %s", count, SDL_GetError());
        release_surfaces();
        return 0;
    }
    g_direct_count = count - 2;
    g_display = vn_surfaces_init(g_direct_count);
    for (int i = 0; i < g_direct_count; i++) {
        g_ring[i].surface = i;
        g_ring[i].buf = g_surface[i].pixels;
        g_ring[i].pitch = g_fw;
        g_ring[i].plane_h = g_fh;
    }
    vn_plog("video: zero-copy NV12 %dx%d, %d decoder slots + 2 display surfaces, BT.%s",
            g_fw, g_fh, g_direct_count, mode == SDL_YUV_CONVERSION_BT709 ? "709" : "601");
    return 1;
}

static void service_surfaces(void) {
    int op = __atomic_load_n(&g_surface_request, __ATOMIC_ACQUIRE);
    if (!op) return;
    if (op == SURFACE_RELEASE) {
        release_surfaces();
        /* A previous fallback size may own three large textures. Release
         * them before attempting the next decoder and direct pool. */
        for (int i = 0; i < DISPLAY_TEXTURES; i++) {
            if (g_tex[i]) SDL_DestroyTexture(g_tex[i]);
            g_tex[i] = NULL;
        }
        g_tw = g_th = g_has_frame = 0;
    }
    else if (!create_surfaces()) vn_plog("video: zero-copy unavailable, using texture uploads");
    __atomic_store_n(&g_surface_request, SURFACE_IDLE, __ATOMIC_RELEASE);
}

static int present_surface(Slot *s) {
    /* pl_update precedes pl_draw. Previous draws are already submitted by
     * SDL_RenderPresent. Retire them in pairs to amortize the GPU wait. */
    if (vn_surfaces_need_fence(&g_display)) {
        if (sceGxmDisplayQueueFinish() < 0 ||
            !lock_surface(g_display.retired, s->pitch) ||
            !lock_surface(g_display.current, s->pitch)) {
            video_fail("Could not recycle a video texture safely");
            return -1;
        }
        vn_surfaces_recycle(&g_display);
    }
    Surface *f = &g_surface[s->surface];
    SDL_UnlockTexture(f->tex);
    f->locked = 0;
    s->surface = vn_surfaces_present(&g_display, s->surface);
    s->buf = g_surface[s->surface].pixels;
    /* The atomic g_r increment publishes this replacement to the producer. */
    g_direct_shown++;
    return 0;
}

static void ring_free(void) {
    for (int i = 0; i < RING; i++) { mem_free(g_ring[i].buf, g_ring[i].uid); g_ring[i].buf = NULL; g_ring[i].uid = -1; }
    g_nring = RING;
}

/* opens the decoder and the picture ring for a vw x vh picture */
static int video_open(int vw, int vh, int bit_depth) {
    if (bit_depth > 8) { video_fail("This stream is 10-bit video, which the PS Vita can't decode. Pick an 8-bit (standard) stream."); return -1; }
    if (vw <= 0 || vh <= 0) { video_fail("Couldn't read the video's size"); return -1; }
    if (vw > 1920 || vh > 1088) { video_fail("This video is bigger than 1080p, which the PS Vita can't decode."); return -1; }
    reserve_release();
    sceSysmoduleLoadModule(SCE_SYSMODULE_AVCDEC);
    int w = ALIGN_UP(vw, 16), h = ALIGN_UP(vh, 16);
    int hd = (w / 16) * (h / 16) > MBS_720P;
    if (hd && h > 720 && h < 1088 && w <= 1920) h = 1088;   /* the HD decoder plays odd HD heights opened at 1088 */
    g_hd = hd;
    g_use_pts = 1;
    int r = hd ? open_hd(w, h) : open_public(w, h);
    if (r < 0) {
        g_dec_code = r;
        dec_close();
        reserve_take();
        char msg[160];
        snprintf(msg, sizeof msg, "The Vita's video decoder couldn't start for this %dx%d picture (0x%08X). Try a lower quality.", vw, vh, (unsigned)r);
        video_fail(msg);
        return -1;
    }
    g_fw = w;
    g_fh = h;
    g_vw = vw;
    g_vh = vh;
    SceKernelFreeMemorySizeInfo mem = { .size = sizeof mem };
    g_slot_target = RING;
    if (sceKernelGetFreeMemorySize(&mem) >= 0) {
        uint64_t avail = (uint64_t)mem.size_cdram + mem.size_user;
        g_slot_target = vn_picture_slots(avail, (unsigned)(w * h * 3 / 2), RING);
        vn_plog("video: %u KB free RAM, %u KB CDRAM, targeting %d slots",
                (unsigned)mem.size_user >> 10, (unsigned)mem.size_cdram >> 10, g_slot_target);
    }
    if (!request_surfaces(SURFACE_CREATE)) return -1;
    if (g_direct_count) {
        g_nring = g_direct_count;
        if (!es_reserve(1024 * 1024)) vn_plog("video: contiguous input reserve unavailable");
        return 0;
    }
    uint32_t one = (uint32_t)(w * h * 3 / 2);
    /* Up to RING pictures can wait for the screen: room to ride out a slow UI frame at 50 fps
     * without the decoder stalling. Fewer when memory is short, but never under 3. */
    int got = 0;
    for (; got < g_slot_target; got++) {
        g_ring[got].buf = mem_alloc(one, &g_ring[got].uid, 0);
        if (!g_ring[got].buf) break;
        g_ring[got].pitch = w;
        g_ring[got].plane_h = h;
    }
    if (got < 3) { dec_close(); ring_free(); reserve_take(); video_fail("Not enough video memory for this stream. Try a lower quality."); return -1; }
    g_nring = got;
    vn_plog("video: %d picture slots", got);
    if (!es_reserve(1024 * 1024))
        vn_plog("video: compressed units may be rejected without a contiguous input buffer");
    return 0;
}

/* HD decoder: the unit goes in, then the picture that is ready (if any) comes out. "ES buffer full"
 * (0x8062000A): an empty unit lets it hand a picture out, then the unit goes in again. "Invalid stream"
 * (0x8062000D) is reported for units that decode fine, so it isn't treated as an error. */
static int decode_hd(SceAvcdecAu *au, SceAvcdecArrayPicture *arr) {
    SceAvcdecPicture wp, *wpp[1] = { &wp };
    SceAvcdecArrayPicture work;
    memset(&wp, 0, sizeof wp);
    memset(&work, 0, sizeof work);
    work.pPicture = wpp;
    int ra = sceAvcdecDecodeAuInternal(&g_dec, au, &g_pic_state);
    if ((unsigned)ra == 0x8062000Au) {
        SceAvcdecAu empty = *au;
        empty.es.pBuf = NULL;
        empty.es.size = 0;
        sceAvcdecDecodeAuInternal(&g_dec, &empty, &g_pic_state);
        int rg = sceAvcdecDecodeGetPictureWithWorkPictureInternal(&g_dec, arr, &work, &g_pic_state);
        if (rg < 0) return rg;
        ra = sceAvcdecDecodeAuInternal(&g_dec, au, &g_pic_state);
        return ra < 0 && (unsigned)ra != 0x8062000Au && (unsigned)ra != 0x8062000Du ? ra : 0;
    }
    if (ra < 0 && (unsigned)ra != 0x8062000Du) return ra;
    return sceAvcdecDecodeGetPictureWithWorkPictureInternal(&g_dec, arr, &work, &g_pic_state);
}

/* waits until the screen has taken every picture in the ring (so it can be freed). 0 if interrupted */
static int ring_drained(int my_gen) {
    while (!g_quit && g_gen == my_gen && g_r != g_w) nap(2);
    return !g_quit && g_gen == my_gen;
}

/* The decoder and audio threads get their own cores and run ahead of the UI (core 0, priority 160)
 * and the downloader, so a busy screen or a segment being decrypted doesn't hold up a picture or
 * leave a gap in the sound. Lower numbers run first (user threads: 64 highest .. 191 lowest). */
static void tune_thread(const char *name, int priority, int cpu_mask) {
    SceUID self = sceKernelGetThreadId();
    int rp = sceKernelChangeThreadPriority(self, priority);
    int rm = sceKernelChangeThreadCpuAffinityMask(self, cpu_mask);
    vn_plog("%s thread: priority %d -> 0x%08X, core mask 0x%X -> 0x%08X", name, priority, (unsigned)rp, cpu_mask, (unsigned)rm);
}

static void *video_main(void *arg) {
    (void)arg;
    tune_thread("video", 96, SCE_KERNEL_CPU_MASK_USER_1);
    int my_gen = -1;
    int64_t pending[MAX_PENDING];
    int npend = 0, errors = 0, decoded = 0;
    while (!g_quit && !g_verr) {
        int cur = g_gen;
        if (cur != my_gen) { dec_reset(); npend = 0; my_gen = cur; }
        MPacket p;
        int r = ms_pop_video(g_ms, &p, 20);
        if (r == 0) continue;
        if (r == -1) { g_vdone = 1; nap(10); continue; }
        if (r == -2) { video_fail(ms_error(g_ms)); break; }
        g_vdone = 0;
        if (p.gen != g_gen) { ms_packet_free(&p); continue; }
        if (!g_dec_ok) {
            MsInfo in;
            ms_info(g_ms, &in);
            if (in.vkind == TS_ES_HEVC) { video_fail("This stream is HEVC (x265) video, which the PS Vita can't decode. Pick an H.264 stream."); ms_packet_free(&p); break; }
            if (in.vkind == TS_ES_MPEG2V) { video_fail("This stream is MPEG-2 video, which the PS Vita can't decode. Pick an H.264 stream."); ms_packet_free(&p); break; }
        }
        /* The decoder is opened at the picture size in the SPS that starts each keyframe, and opened
         * again when it changes (an HLS quality switch). Until the first SPS, the source's info. */
        H264Sps sps;
        int has_sps = p.key && h264_find_sps(p.data, p.len < 4096 ? p.len : 4096, &sps) == 0 && sps.width > 0 && sps.height > 0;
        if (has_sps && g_dec_ok && (sps.width != g_vw || sps.height != g_vh)) {
            vn_plog("video: picture %dx%d -> %dx%d, reopening the decoder", g_vw, g_vh, sps.width, sps.height);
            if (!ring_drained(my_gen)) { ms_packet_free(&p); continue; }
            if (!request_surfaces(SURFACE_RELEASE)) { ms_packet_free(&p); break; }
            dec_close();
            ring_free();
            npend = 0;
        }
        if (!g_dec_ok && !g_verr) {
            int vw, vh, depth;
            if (has_sps) { vw = sps.width; vh = sps.height; depth = sps.bit_depth; }
            else { MsInfo in; ms_info(g_ms, &in); vw = in.width; vh = in.height; depth = in.bit_depth; }
            if (!has_sps && (vw <= 0 || vh <= 0)) { ms_packet_free(&p); continue; }   /* wait for a keyframe */
            if (video_open(vw, vh, depth) < 0) { ms_packet_free(&p); break; }
            errors = 0;
        }
        while (!g_quit && g_gen == my_gen && g_w - g_r >= (unsigned)g_nring) nap(2);   /* wait for the screen to take a picture */
        if (g_quit || g_gen != my_gen) { ms_packet_free(&p); continue; }

        /* display order = rising timestamps: each picture out takes the smallest pending one */
        if (npend == MAX_PENDING) { memmove(pending, pending + 1, sizeof pending[0] * (MAX_PENDING - 1)); npend--; }
        pending[npend++] = p.t_ms;

        Slot *s = &g_ring[g_w % (unsigned)g_nring];
        SceAvcdecAu au;
        memset(&au, 0, sizeof au);
        if (g_use_pts && p.t_ms >= 0) {
            uint64_t t = (uint64_t)p.t_ms * 90;
            au.pts.upper = (uint32_t)(t >> 32);
            au.pts.lower = (uint32_t)t;
        } else au.pts.upper = au.pts.lower = 0xFFFFFFFF;
        au.dts.upper = au.dts.lower = 0xFFFFFFFF;
        au.es.pBuf = p.data;
        au.es.size = (uint32_t)p.len;
        if (p.len <= UINT32_MAX - 64 && es_reserve((uint32_t)p.len + 64)) {
            memcpy(g_es, p.data, p.len);
            memset(g_es + p.len, 0, 64);
            au.es.pBuf = g_es;
        }
        SceAvcdecPicture pic;
        memset(&pic, 0, sizeof pic);
        pic.size = sizeof pic;
        pic.frame.pixelType = SCE_AVCDEC_PIXELFORMAT_YUV420_PACKED_RASTER;
        pic.frame.framePitch = (uint32_t)s->pitch;
        pic.frame.frameWidth = (uint32_t)g_fw;
        pic.frame.frameHeight = (uint32_t)g_fh;
        pic.frame.pPicture[0] = s->buf;
        SceAvcdecPicture *pp = &pic;
        SceAvcdecArrayPicture arr;
        memset(&arr, 0, sizeof arr);
        arr.numOfElm = 1;
        arr.pPicture = &pp;
        uint64_t decode_at = sceKernelGetProcessTimeWide();
        int dr = g_hd ? decode_hd(&au, &arr) : sceAvcdecDecode(&g_dec, &au, &arr);
        if (dr < 0 && is_param_error(dr) && au.pts.upper != 0xFFFFFFFF) {
            /* the SDK says timestamps should be 0xFFFFFFFF: once refused, they're left out */
            vn_plog("video: decode with timestamps -> 0x%08X, retrying without", (unsigned)dr);
            g_use_pts = 0;
            au.pts.upper = au.pts.lower = 0xFFFFFFFF;
            arr.numOfOutput = 0;
            dr = g_hd ? decode_hd(&au, &arr) : sceAvcdecDecode(&g_dec, &au, &arr);
        }
        __atomic_fetch_add(&g_decode_us, (unsigned)(sceKernelGetProcessTimeWide() - decode_at), __ATOMIC_RELAXED);
        ms_packet_free(&p);
        if (dr < 0) {
            __atomic_fetch_add(&g_decode_errors, 1, __ATOMIC_RELAXED);
            if (errors < 5) vn_plog("video: Decode -> 0x%08X (%u bytes)", (unsigned)dr, (unsigned)au.es.size);
            if (++errors > 30) {
                char msg[120];
                snprintf(msg, sizeof msg, "The PS Vita couldn't decode this video (0x%08X). Try another stream.", (unsigned)dr);
                video_fail(msg);
                break;
            }
            continue;
        }
        if (!decoded++) vn_plog("video: first decode ok, %u picture(s) out", (unsigned)arr.numOfOutput);
        errors = 0;
        if (arr.numOfOutput >= 1 && npend) {
            /* the decoder's own timestamp when it kept it, else the smallest pending */
            int mi = 0;
            if (pic.info.pts.upper != 0xFFFFFFFF && g_use_pts) {
                int64_t t = (int64_t)((((uint64_t)pic.info.pts.upper << 32) | pic.info.pts.lower) / 90);
                for (int i = 1; i < npend; i++) if (llabs(pending[i] - t) < llabs(pending[mi] - t)) mi = i;
            } else {
                for (int i = 1; i < npend; i++) if (pending[i] < pending[mi]) mi = i;
            }
            s->t = pending[mi];
            pending[mi] = pending[--npend];
            int w = g_vw, h = g_vh;
            if (w > g_fw || h > g_fh || w <= 0 || h <= 0) { w = g_fw; h = g_fh; }
            s->w = w & ~1;
            s->h = h & ~1;
            s->gen = my_gen;
            __sync_synchronize();
            g_w++;
        }
    }
    return NULL;
}

/* ================================================================== audio */

static void downmix(int16_t *pcm, int samples, int ch) {
    /* AAC 5.1 order: C, L, R, Ls, Rs, LFE */
    for (int i = 0; i < samples; i++) {
        const int16_t *s = pcm + i * ch;
        int c = s[0], l = s[1], r = s[2], ls = ch > 3 ? s[3] : 0, rs = ch > 4 ? s[4] : 0;
        int L = l + (c * 7) / 10 + (ls * 7) / 10, R = r + (c * 7) / 10 + (rs * 7) / 10;
        L /= 2; R /= 2;
        pcm[i * 2] = (int16_t)(L > 32767 ? 32767 : L < -32768 ? -32768 : L);
        pcm[i * 2 + 1] = (int16_t)(R > 32767 ? 32767 : R < -32768 ? -32768 : R);
    }
}

typedef struct {
    AVCodecContext *ctx;
    AVFrame *frame;
    SwrContext *resampler;
    AVChannelLayout layout;
    int rate, format;
} Ac3Decoder;

static int decode_ac3(Ac3Decoder *ac3, const uint8_t *data, int len, int16_t *pcm, int *rate) {
    if (!ac3->ctx) {
        const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_AC3);
        if (!codec) return -1;
        ac3->ctx = avcodec_alloc_context3(codec);
        ac3->frame = av_frame_alloc();
        if (!ac3->ctx || !ac3->frame || avcodec_open2(ac3->ctx, codec, NULL) < 0) {
            avcodec_free_context(&ac3->ctx);
            av_frame_free(&ac3->frame);
            return -1;
        }
    }
    AVPacket packet = { .data = (uint8_t *)data, .size = len };
    if (avcodec_send_packet(ac3->ctx, &packet) < 0 || avcodec_receive_frame(ac3->ctx, ac3->frame) < 0)
        return -1;
    AVFrame *frame = ac3->frame;
    *rate = frame->sample_rate;
    if (!ac3->resampler || ac3->rate != *rate || ac3->format != frame->format ||
        av_channel_layout_compare(&ac3->layout, &frame->ch_layout)) {
        AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
        swr_free(&ac3->resampler);
        av_channel_layout_uninit(&ac3->layout);
        if (av_channel_layout_copy(&ac3->layout, &frame->ch_layout) < 0 ||
            swr_alloc_set_opts2(&ac3->resampler, &stereo, AV_SAMPLE_FMT_S16, *rate,
                                &ac3->layout, frame->format, *rate, 0, NULL) < 0 ||
            swr_init(ac3->resampler) < 0) {
            swr_free(&ac3->resampler);
            av_frame_unref(frame);
            return -1;
        }
        ac3->rate = *rate;
        ac3->format = frame->format;
    }
    uint8_t *output[] = { (uint8_t *)pcm };
    int samples = swr_convert(ac3->resampler, output, 2048,
                              (const uint8_t **)frame->extended_data, frame->nb_samples);
    av_frame_unref(frame);
    return samples;
}

static void *audio_main(void *arg) {
    (void)arg;
    tune_thread("audio", 72, SCE_KERNEL_CPU_MASK_USER_2);
    sceSysmoduleLoadModule(SCE_SYSMODULE_AUDIOCODEC);
    uint8_t *es = memalign(SCE_AUDIODEC_ALIGNMENT_SIZE, 8192 + AV_INPUT_BUFFER_PADDING_SIZE);
    const uint32_t pcm_max = SCE_AUDIODEC_ROUND_UP(2048 * 2 * 8);
    int16_t *pcm[2] = { memalign(SCE_AUDIODEC_ALIGNMENT_SIZE, pcm_max), memalign(SCE_AUDIODEC_ALIGNMENT_SIZE, pcm_max) };
    if (!es || !pcm[0] || !pcm[1]) { free(es); free(pcm[0]); free(pcm[1]); return NULL; }
    int port = -1, port_len = 0, port_sr = 0;
    SceAudioOutMode port_mode = SCE_AUDIO_OUT_MODE_STEREO;
    SceAudiodecCtrl ctrl;
    SceAudiodecInfo info;
    Ac3Decoder ac3 = { 0 };
    int dec_ok = 0, dec_type = 0, dec_track = -1, dec_sr = 0, dec_ch = 0, lib_aac = 0, lib_mp3 = 0, fails = 0;
    int which = 0, my_gen = g_gen;
    while (!g_quit) {
        if (g_paused || !g_ready) { nap(5); continue; }
        if (g_gen != my_gen) {
            my_gen = g_gen;
            if (dec_ok) sceAudiodecClearContext(&ctrl);
            if (ac3.ctx) avcodec_flush_buffers(ac3.ctx);
        }
        MPacket p;
        int r = ms_pop_audio(g_ms, &p, 20);
        if (r != 1) { if (r < 0) nap(10); continue; }
        if (p.gen != g_gen || p.preroll || p.t_ms < g_ready_t - 30) { ms_packet_free(&p); continue; }
        MsInfo in;
        ms_info(g_ms, &in);
        int track = in.audio_sel;
        int kind = track < in.naudio ? in.audio[track].kind : TS_ES_NONE;
        int type = kind == TS_ES_AAC ? SCE_AUDIODEC_TYPE_AAC : kind == TS_ES_MP3 ? SCE_AUDIODEC_TYPE_MP3 : 0;
        int sr = in.audio[track].sample_rate, ch = in.audio[track].channels;
        int64_t t = p.t_ms;
        int samples, rate = sr, out_ch;
        if (kind == TS_ES_AC3) {
            size_t n = p.len;
            if (n > 8192) { ms_packet_free(&p); continue; }
            memcpy(es, p.data, n);
            memset(es + n, 0, AV_INPUT_BUFFER_PADDING_SIZE);
            ms_packet_free(&p);
            samples = decode_ac3(&ac3, es, (int)n, pcm[which], &rate);
            if (samples <= 0) continue;
            out_ch = 2;
        } else {
            if (!type || !sr) { ms_packet_free(&p); continue; }
            if (!dec_ok || dec_type != type || dec_track != track || dec_sr != sr || dec_ch != ch) {
                if (dec_ok) sceAudiodecDeleteDecoder(&ctrl);
                dec_ok = 0;
                SceAudiodecInitParam ip;
                memset(&ip, 0, sizeof ip);
                if (type == SCE_AUDIODEC_TYPE_AAC && !lib_aac) { ip.size = sizeof ip.aac; ip.aac.totalStreams = 1; sceAudiodecInitLibrary(type, &ip); lib_aac = 1; }
                if (type == SCE_AUDIODEC_TYPE_MP3 && !lib_mp3) { ip.size = sizeof ip.mp3; ip.mp3.totalStreams = 1; sceAudiodecInitLibrary(type, &ip); lib_mp3 = 1; }
                memset(&info, 0, sizeof info);
                if (type == SCE_AUDIODEC_TYPE_AAC) {
                    info.size = sizeof info.aac;
                    info.aac.isAdts = 1;
                    info.aac.ch = (SceUInt32)ch;
                    info.aac.samplingRate = (SceUInt32)sr;
                    info.aac.isSbr = 0;
                } else {
                    MpaHeader h;
                    info.size = sizeof info.mp3;
                    info.mp3.ch = (SceUInt32)ch;
                    info.mp3.version = mpa_parse(p.data, p.len, &h) == 0 ? (h.version == 1 ? 3 : h.version == 2 ? 2 : 0) : 3;
                }
                memset(&ctrl, 0, sizeof ctrl);
                ctrl.size = sizeof ctrl;
                ctrl.wordLength = SCE_AUDIODEC_WORD_LENGTH_16BITS;
                ctrl.pInfo = &info;
                ctrl.pEs = es;
                ctrl.maxEsSize = type == SCE_AUDIODEC_TYPE_AAC ? SCE_AUDIODEC_AAC_MAX_ES_SIZE : SCE_AUDIODEC_MP3_MAX_ES_SIZE;
                ctrl.maxPcmSize = pcm_max;
                int cr = sceAudiodecCreateDecoder(&ctrl, (SceUInt32)type);
                vn_plog("audio: CreateDecoder %s %d Hz %d ch -> 0x%08X", type == SCE_AUDIODEC_TYPE_AAC ? "AAC" : "MP3", sr, ch, (unsigned)cr);
                if (cr < 0) { ms_packet_free(&p); if (++fails > 20) break; continue; }
                dec_ok = 1;
                dec_type = type; dec_track = track; dec_sr = sr; dec_ch = ch;
            }
            size_t n = p.len < 8192 ? p.len : 8192;
            memcpy(es, p.data, n);
            ms_packet_free(&p);
            ctrl.pEs = es;
            ctrl.pPcm = pcm[which];
            int adr = sceAudiodecDecode(&ctrl);
            if (adr < 0 || !ctrl.outputPcmSize) {
                static int logged;
                if (logged++ < 5) vn_plog("audio: Decode -> 0x%08X (%u bytes in)", (unsigned)adr, (unsigned)n);
                continue;
            }
            int frame_samples = type == SCE_AUDIODEC_TYPE_AAC ? 1024 : (sr >= 32000 ? 1152 : 576);
            out_ch = (int)(ctrl.outputPcmSize / 2 / (uint32_t)frame_samples);
            samples = frame_samples;
            if (out_ch > 8 || out_ch == 0) {   /* HE-AAC: twice the samples at twice the rate */
                out_ch = (int)(ctrl.outputPcmSize / 2 / (uint32_t)(frame_samples * 2));
                samples = frame_samples * 2;
                rate = sr * 2;
            }
        }
        if (out_ch < 1) continue;
        if (out_ch > 2) { downmix(pcm[which], samples, out_ch); out_ch = 2; }
        SceAudioOutMode mode = out_ch == 1 ? SCE_AUDIO_OUT_MODE_MONO : SCE_AUDIO_OUT_MODE_STEREO;
        if (port < 0) {
            port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, samples, rate, mode);
            vn_plog("audio: OpenPort %d samples %d Hz %d ch -> 0x%08X", samples, rate, out_ch, (unsigned)port);
            if (port < 0) break;
            port_len = samples; port_sr = rate; port_mode = mode;
        } else if (samples != port_len || rate != port_sr || mode != port_mode) {
            sceAudioOutSetConfig(port, samples, rate, mode);
            port_len = samples; port_sr = rate; port_mode = mode;
        }
        while (!g_quit && g_gen == my_gen) {
            int32_t shown = g_shown_ms;
            /* The first audio block must start the clock even with a large delay.
             * Only a negative delay needs extra audio lead allowance. */
            int delay = audio_delay();
            int discontinuity = in.live && shown >= 0 && t - shown >= 5000;
            if (!g_paused && (discontinuity || g_vdone ||
                !vn_audio_wait_for_video(vn_picture_time(t, delay < 0 ? delay : 0), shown, g_next_video_ms))) break;
            nap(5);
        }
        int delay = audio_delay();
        if (g_quit || g_gen != my_gen || vn_audio_is_stale(vn_picture_time(t, delay > 0 ? delay : 0), g_shown_ms)) continue;
        int pct = g_boost;
        if (pct != 100) audio_boost_apply(pcm[which], pcm[which], samples * out_ch, pct);
        int output = sceAudioOutOutput(port, pcm[which]);   /* waits for the previous buffer */
        if (output >= 0 && g_gen == my_gen) {
            int queued = sceAudioOutGetRestSample(port);
            pthread_mutex_lock(&g_clock_mu);
            g_aclock_limit = (unsigned)((samples * 1000 + rate - 1) / rate);
            g_aclock_at = now_ms();
            g_aclock = vn_audio_anchor(t, queued, samples, rate);
            pthread_mutex_unlock(&g_clock_mu);
        }
        which ^= 1;
    }
    if (port >= 0) { sceAudioOutOutput(port, NULL); sceAudioOutReleasePort(port); }
    if (dec_ok) sceAudiodecDeleteDecoder(&ctrl);
    if (lib_aac) sceAudiodecTermLibrary(SCE_AUDIODEC_TYPE_AAC);
    if (lib_mp3) sceAudiodecTermLibrary(SCE_AUDIODEC_TYPE_MP3);
    swr_free(&ac3.resampler);
    av_channel_layout_uninit(&ac3.layout);
    avcodec_free_context(&ac3.ctx);
    av_frame_free(&ac3.frame);
    free(es); free(pcm[0]); free(pcm[1]);
    return NULL;
}

/* ================================================================== main thread */

int es_start(MediaSrc *ms, char *err, size_t errlen) {
    es_stop();
    g_ms = ms;
    g_quit = g_paused = 0;
    g_gen = ms_gen(ms);
    g_target = 0;
    g_w = g_r = 0;
    g_live_prefill_at = 0;
    g_user_paused = g_stalled = 0;
    g_stalls = 0;
    g_has_frame = g_ready = 0;
    g_last_hd_t = INT64_MIN;
    reset_audio_clock();
    g_shown_ms = g_next_video_ms = -1;
    g_wbase = -1;
    g_pos = 0;
    g_vdone = g_verr = 0;
    g_stats_at = g_window_at = now_ms();
    g_fps = g_window_shown = g_window_lost = g_total_lost = g_healthy = 0;
    g_window_us = 0;
    g_full_rate = g_display_direct = 0;
    g_shown = g_dropped = g_decoded_at = g_decode_time_at = g_decode_errors_at = 0;
    g_decode_us = g_decode_errors = 0;
    g_upload_us = 0;
    g_nlabels = 0;
    memset(g_ring, 0, sizeof g_ring);
    for (int i = 0; i < RING; i++) g_ring[i].uid = -1;
    g_nring = RING;
    g_direct_shown = g_up_dma = g_up_cpu = 0;
    g_slow_upload = 0;
    {
        MsInfo in;
        ms_info(ms, &in);
        vn_plog("source: %s%s, video %d %dx%d profile %d depth %d refs %d, %s, %d audio track(s), duration %llu ms",
                in.kind == MS_DASH ? "DASH" : in.kind == MS_HLS ? "HLS" : "MPEG-TS", in.live ? " (live)" : "", in.vkind, in.width, in.height, in.profile,
                in.bit_depth, in.ref_frames, in.variant[0] ? in.variant : "-", in.naudio, (unsigned long long)ms_duration_ms(ms));
        for (int i = 0; i < in.naudio; i++)
            vn_plog("source: audio %d kind %d lang '%s' %d Hz %d ch%s", i, in.audio[i].kind, in.audio[i].lang,
                    in.audio[i].sample_rate, in.audio[i].channels, i == in.audio_sel ? " (playing)" : "");
    }
    g_vrun = pthread_create(&g_vthr, NULL, video_main, NULL) == 0;
    g_arun = pthread_create(&g_athr, NULL, audio_main, NULL) == 0;
    if (!g_vrun) { snprintf(err, errlen, "Could not start the video decoder"); es_stop(); return -1; }
    return 0;
}

void es_stop(void) {
    g_quit = 1;
    if (g_ms) {
        /* unblock both threads */
        if (g_vrun) pthread_join(g_vthr, NULL);
        if (g_arun) pthread_join(g_athr, NULL);
    }
    g_vrun = g_arun = 0;
    __atomic_store_n(&g_surface_request, SURFACE_IDLE, __ATOMIC_RELEASE);
    release_surfaces();
    dec_close();
    ring_free();
    reserve_take();
    if (g_ms) ms_close(g_ms);
    g_ms = NULL;
    for (int i = 0; i < DISPLAY_TEXTURES; i++) {
        if (g_tex[i]) SDL_DestroyTexture(g_tex[i]);
        g_tex[i] = NULL;
    }
    g_tw = g_th = 0;
    g_dw = g_dh = 0;
    g_tcur = 0;
    g_has_frame = 0;
}

static void set_paused(int p);

static int64_t clock_locked(void) {
    uint64_t now = now_ms();
    if (!g_audio_mode && !g_paused && g_aclock >= 0 && now - g_aclock_at < 100)
        g_audio_mode = 1;
    if (g_audio_mode) {
        int64_t a = g_aclock;
        if (a >= 0) {
            a = vn_picture_time(a, audio_delay());
            if (g_paused) return a;
            uint64_t d = now - g_aclock_at;
            unsigned limit = g_aclock_limit;
            int64_t clock = a + (int64_t)(d > limit ? limit : d);
            if (d < 600) return clock;
            g_audio_mode = 0;
            g_wbase = clock;
            g_wbase_at = now;
            return clock;
        }
        /* audio hasn't started: hold the first picture a moment, then go by the wall clock */
        if (now - g_ready_at < 1500) return g_ready_t;
        g_audio_mode = 0;
        g_wbase = g_ready_t + 1500;
        g_wbase_at = now;
    }
    if (g_wbase < 0) return g_ready ? g_ready_t : 0;
    if (g_paused) return g_wbase;
    return g_wbase + (int64_t)(now - g_wbase_at);
}

static int64_t clock_now(void) {
    pthread_mutex_lock(&g_clock_mu);
    int64_t result = clock_locked();
    pthread_mutex_unlock(&g_clock_mu);
    return result;
}

static int ensure_textures(int w, int h, int picture_w, int picture_h) {
    SDL_YUV_CONVERSION_MODE mode = SDL_GetYUVConversionModeForResolution(picture_w, picture_h);
    int size_changed = !g_tex[0] || g_tw != w || g_th != h;
    if (!size_changed && g_yuv_mode_valid && mode == g_yuv_mode) return 1;
    if (size_changed) {
        for (int i = 0; i < DISPLAY_TEXTURES; i++) {
            if (g_tex[i]) SDL_DestroyTexture(g_tex[i]);
            g_tex[i] = NULL;
        }
        g_tw = g_th = 0;
        for (int i = 0; i < DISPLAY_TEXTURES; i++) {
            g_tex[i] = SDL_CreateTexture(as_gfx_renderer(), SDL_PIXELFORMAT_NV12, SDL_TEXTUREACCESS_STREAMING, w, h);
            if (!g_tex[i]) {
                vn_plog("video: display texture %dx%d failed: %s", w, h, SDL_GetError());
                for (int k = 0; k < i; k++) { SDL_DestroyTexture(g_tex[k]); g_tex[k] = NULL; }
                video_fail("Couldn't create video display textures");
                return 0;
            }
            SDL_SetTextureBlendMode(g_tex[i], SDL_BLENDMODE_NONE);
            SDL_SetTextureScaleMode(g_tex[i], SDL_ScaleModeLinear);
        }
    }

    static uint8_t blank[6] = { 16, 16, 16, 16, 128, 128 };
    SDL_Rect r = { 0, 0, 2, 2 };
    SDL_YUV_CONVERSION_MODE previous_mode = SDL_GetYUVConversionMode();
    as_gfx_flush();
    SDL_SetYUVConversionMode(mode);
    for (int i = 0; i < DISPLAY_TEXTURES; i++) {
        if (SDL_UpdateNVTexture(g_tex[i], &r, blank, 2, blank + 4, 2) < 0) {
            SDL_SetYUVConversionMode(previous_mode);
            vn_plog("video: display texture colour setup failed: %s", SDL_GetError());
            video_fail("Couldn't set video colour conversion");
            return 0;
        }
    }
    SDL_SetYUVConversionMode(previous_mode);
    if (size_changed) {
        g_tw = w;
        g_th = h;
        g_tcur = DISPLAY_TEXTURES - 1;
    }
    g_yuv_mode = mode;
    g_yuv_mode_valid = 1;
    vn_plog("video: display colour matrix BT.%s for %dx%d picture",
            mode == SDL_YUV_CONVERSION_BT709 ? "709" : "601", picture_w, picture_h);
    return 1;
}

static int upload_picture(Slot *s) {
    if (!ensure_textures(s->pitch, s->plane_h, s->w, s->h)) return -1;
    int next = (g_tcur + 1) % DISPLAY_TEXTURES;
    const uint8_t *y = s->buf;
    const uint8_t *uv = y + (size_t)s->pitch * (size_t)s->plane_h;
    /* The textures are the decoder's size (pitch x plane height), so a picture's Y and UV planes
     * sit the same way in both and one DMA copy moves it: the CPU reading 1.4 MB (720p) of uncached
     * memory on the UI thread is what made 720p50 stutter. The colour matrix was set when the
     * textures were made (ensure_textures). CPU copy through SDL if the layouts differ. */
    int result = -1;
    void *px = NULL;
    int tpitch = 0;
    size_t ysz = (size_t)s->pitch * (size_t)s->plane_h;
    if (SDL_LockTexture(g_tex[next], NULL, &px, &tpitch) == 0 && px) {
        /* errors are SCE codes 0x80xxxxxx; success returns the destination */
        if (tpitch == s->pitch && ((unsigned)sceDmacMemcpy(px, y, ysz + ysz / 2) & 0xFF000000u) != 0x80000000u) {
            result = 0;
            g_up_dma++;
        }
        SDL_UnlockTexture(g_tex[next]);
    }
    if (result < 0) {
        SDL_YUV_CONVERSION_MODE previous_mode = SDL_GetYUVConversionMode();
        SDL_SetYUVConversionMode(g_yuv_mode);
        result = SDL_UpdateNVTexture(g_tex[next], NULL, y, s->pitch, uv, s->pitch);
        SDL_SetYUVConversionMode(previous_mode);
        if (result == 0) {
            if (!g_up_cpu++) vn_plog("video: texture pitch %d, picture pitch %d: copying by CPU", tpitch, s->pitch);
            g_slow_upload = 1;
        }
    }
    if (result < 0) {
        vn_plog("video: display texture upload failed: %s", SDL_GetError());
        video_fail("Couldn't upload a video display texture");
        return -1;
    }
    g_tcur = next;
    return 0;
}

static int show(Slot *s) {
    uint64_t upload_at = sceKernelGetProcessTimeWide();
    if ((g_direct_count ? present_surface(s) : upload_picture(s)) < 0) return -1;
    g_dw = s->w;
    g_dh = s->h;
    g_has_frame = 1;
    g_shown_ms = (int32_t)s->t;
    g_pos = s->t;
    g_shown++;
    uint64_t cost = sceKernelGetProcessTimeWide() - upload_at;
    g_upload_us += cost;
    g_window_us += cost;
    g_window_shown++;
    g_display_direct = g_direct_count != 0;
    return 0;
}

static void reset_quality_clock(void) {
    g_target = g_pos;
    g_gen = ms_gen(g_ms);
    reset_audio_clock();
    g_shown_ms = g_next_video_ms = -1;
    g_wbase = -1;
    g_vdone = 0;
    g_last_hd_t = INT64_MIN;
    __sync_synchronize();
    g_live_prefill_at = 0;
    if (g_stalled) { g_stalled = 0; set_paused(g_user_paused); }
    g_ready = 0;
}

int es_update(int boost_pct, char *err, size_t errlen) {
    g_boost = boost_pct;
    if (!g_ms) return -1;
    if (g_verr) { snprintf(err, errlen, "%s", g_verr_msg); return -1; }
    service_surfaces();
    ms_info(g_ms, &g_info);
    uint64_t stats_now = now_ms();
    update_pacing(stats_now);
    if (stats_now - g_stats_at >= 10000) {
        unsigned decoded = g_w;
        unsigned decode_time = __atomic_load_n(&g_decode_us, __ATOMIC_RELAXED);
        unsigned errors = __atomic_load_n(&g_decode_errors, __ATOMIC_RELAXED);
        int64_t buffered = ms_buffered_until(g_ms) - g_pos;
        vn_plog("playback: %u decoded, %u shown, %u dropped, %u decode errors, %u ms decoding, %llu ms presenting (%u zero-copy, %u DMA, %u CPU), %lld ms buffered, %u/%d slots full",
                decoded - g_decoded_at, g_shown, g_dropped, errors - g_decode_errors_at,
                (decode_time - g_decode_time_at) / 1000, (unsigned long long)(g_upload_us / 1000), g_direct_shown, g_up_dma, g_up_cpu,
                (long long)(buffered > 0 ? buffered : 0), g_w - g_r, g_nring);
        pthread_mutex_lock(&g_clock_mu);
        int64_t sound = g_aclock;
        if (sound >= 0 && !g_paused && stats_now >= g_aclock_at) {
            uint64_t age = stats_now - g_aclock_at;
            sound += age < g_aclock_limit ? age : g_aclock_limit;
        }
        pthread_mutex_unlock(&g_clock_mu);
        if (sound >= 0 && g_shown_ms >= 0 && g_audio_mode && !g_paused)
            vn_plog("sync: audio minus displayed video %lld ms, requested audio delay %+d ms",
                    (long long)(sound - g_shown_ms), audio_delay());
        g_direct_shown = g_up_dma = g_up_cpu = 0;
        int lowered = !g_paused && g_info.var_h >= 720 && g_dropped >= 12 && g_dropped > g_shown / 8 &&
                      ms_quality_auto_step_down(g_ms, (uint64_t)(g_pos > 0 ? g_pos : 0));
        g_stats_at = stats_now;
        g_decoded_at = decoded;
        g_decode_time_at = decode_time;
        g_decode_errors_at = errors;
        g_shown = g_dropped = 0;
        g_upload_us = 0;
        if (lowered) {
            vn_plog("frequent frame drops; lowering automatic quality");
            reset_quality_clock();
            return 0;
        }
    }
    if (g_info.naudio != g_nlabels) {
        g_nlabels = g_info.naudio;
        for (int i = 0; i < g_nlabels; i++) {
            if (g_label_fn) g_label_fn(g_labels[i], sizeof g_labels[i], i, g_info.audio[i].lang, g_info.audio[i].channels);
            else snprintf(g_labels[i], sizeof g_labels[i], "Track %d", i + 1);
        }
    }
    __sync_synchronize();
    if (!g_ready) {
        /* first picture (after opening or a seek): show it straight away and start the clock there */
        while (g_r < g_w) {
            Slot *s = &g_ring[g_r % (unsigned)g_nring];
            if (s->gen != g_gen || s->t < g_target - 40) { g_r++; continue; }
            if (g_info.live && g_info.kind == MS_HLS) {
                uint64_t now = now_ms();
                if (!g_live_prefill_at) {
                    if (show(s) < 0) { snprintf(err, errlen, "%s", g_verr_msg); return -1; }
                    g_live_prefill_at = now;
                }
                int64_t ahead = ms_buffered_until(g_ms) - s->t;
                /* A single two-second fragment may arrive in one burst after
                 * several seconds of downloading. Require another fragment
                 * before treating it as a fast connection. */
                if (!vn_live_ready(ahead, now - g_live_prefill_at, 0, ms_queue_full(g_ms))) break;
                vn_plog("live HLS start: %lld ms queued after %llu ms prefill",
                        (long long)ahead, (unsigned long long)(now - g_live_prefill_at));
            }
            if (!g_live_prefill_at && show(s) < 0) { snprintf(err, errlen, "%s", g_verr_msg); return -1; }
            g_r++;
            vn_plog("video: first picture at %lld ms", (long long)s->t);
            int track = g_info.audio_sel;
            int kind = track < g_info.naudio ? g_info.audio[track].kind : TS_ES_NONE;
            g_audio_mode = kind == TS_ES_AAC || kind == TS_ES_MP3 || kind == TS_ES_AC3;
            g_ready_t = s->t;
            g_ready_at = now_ms();
            reset_audio_clock();
            g_wbase = g_audio_mode ? -1 : s->t;
            g_wbase_at = now_ms();
            g_last_hd_t = s->t;
            __sync_synchronize();
            g_ready = 1;
            break;
        }
    } else {
        /* Live TV that runs out of video doesn't trickle on at whatever rate pictures arrive (the
         * stutter): it holds the picture, lets a few seconds build up, then plays smoothly again. */
        if (g_info.live && !g_vdone) {
            int64_t ahead = ms_buffered_until(g_ms) - clock_now();
            uint64_t now = now_ms();
            if (!g_stalled && !g_user_paused && ahead < LIVE_LOW_MS && !ms_queue_full(g_ms)) {
                g_stalled = 1;
                g_stall_at = now;
                g_stalls++;
                set_paused(1);
                vn_plog("live: %lld ms left, holding to refill (%u so far)", (long long)ahead, g_stalls);
            } else if (g_stalled && vn_live_ready(ahead, now - g_stall_at, g_stalls, ms_queue_full(g_ms))) {
                g_stalled = 0;
                set_paused(g_user_paused);
                vn_plog("live: resumed after %llu ms with %lld ms queued", (unsigned long long)(now - g_stall_at), (long long)ahead);
            }
        }
        int64_t clock = clock_now();
        if (!g_paused && !g_audio_mode && g_r == g_w && ms_waiting(g_ms) &&
            g_shown_ms >= 0 && clock > (int64_t)g_shown_ms + 200) {
            clock = (int64_t)g_shown_ms + 200;
            g_wbase = clock;
            g_wbase_at = now_ms();
        }
        if (!g_paused) g_pos = clock;
        while (g_r < g_w) {
            Slot *s = &g_ring[g_r % (unsigned)g_nring];
            if (s->gen != g_gen || s->t < g_target - 40) { g_r++; continue; }
            if (g_info.live && !g_paused && llabs(s->t - clock) > 5000) {
                reset_audio_clock();
                g_audio_mode = 0;
                g_wbase = clock = s->t;
                g_wbase_at = now_ms();
                g_last_hd_t = INT64_MIN;
            }
            if (s->t > clock + 8) break;   /* not yet */
            /* Select the newest due picture before touching a GPU texture.
             * Skip duplicate timestamps even on SD feeds. A seek resets the
             * displayed timestamp, so its first frame is always uploaded. */
            if (s->t == g_shown_ms) { g_r++; continue; }
            if (g_r + 1 < g_w) {
                Slot *nx = &g_ring[(g_r + 1) % (unsigned)g_nring];
                if (nx->gen == g_gen && nx->t >= s->t && nx->t <= clock + 8) {
                    int64_t probe = g_last_hd_t;
                    if (g_full_rate || !vn_skip_hd_output(s->w, s->h, g_info.live, s->t, &probe)) {
                        g_dropped++;
                        g_window_lost++;
                        g_total_lost++;
                    }
                    g_r++;
                    continue;
                }
            }
            if (!g_full_rate && vn_skip_hd_output(s->w, s->h, g_info.live, s->t, &g_last_hd_t)) {
                g_r++;
                /* Intentional display pacing is not decoder overload. */
                continue;
            }
            if (show(s) < 0) { snprintf(err, errlen, "%s", g_verr_msg); return -1; }
            g_last_hd_t = s->t;
            if (!g_paused) g_pos = clock;
            g_r++;
            break;
        }
    }
    g_next_video_ms = -1;
    if (g_r < g_w) {
        const Slot *next = &g_ring[g_r % (unsigned)g_nring];
        if (next->gen == g_gen && next->t >= g_target - 40) g_next_video_ms = (int32_t)next->t;
    }
    if (g_vdone && g_r == g_w && g_ready) return 1;
    return 0;
}

SDL_Texture *es_texture(int *w, int *h) {
    if (w) *w = g_dw;
    if (h) *h = g_dh;
    if (!g_has_frame) return NULL;
    if (g_direct_count) return g_display.current >= 0 ? g_surface[g_display.current].tex : NULL;
    return g_tex[g_tcur];
}

int es_has_frame(void) { return g_has_frame; }
uint64_t es_pos_ms(void) { return g_pos > 0 ? (uint64_t)g_pos : 0; }
uint64_t es_dur_ms(void) { return g_ms ? ms_duration_ms(g_ms) : 0; }

static void set_paused(int p) {
    if (p == g_paused) return;
    if (p) {
        g_wbase = clock_now();   /* freeze the wall clock */
        g_paused = 1;
    } else {
        g_paused = 0;
        g_wbase_at = now_ms();
        pthread_mutex_lock(&g_clock_mu);
        if (g_aclock >= 0) g_aclock_at = now_ms();
        pthread_mutex_unlock(&g_clock_mu);
    }
}

void es_pause(int p) {
    g_user_paused = p;
    set_paused(p || g_stalled);
}

void es_seek_ms(uint64_t ms) {
    if (!g_ms || g_info.live) return;
    uint64_t dur = ms_duration_ms(g_ms);
    if (dur && ms > dur - 2000) ms = dur > 2000 ? dur - 2000 : 0;
    ms_seek(g_ms, ms);
    g_target = (int64_t)ms;
    reset_audio_clock();
    g_shown_ms = g_next_video_ms = -1;
    g_wbase = -1;
    g_pos = (int64_t)ms;
    g_vdone = 0;
    g_last_hd_t = INT64_MIN;
    __sync_synchronize();
    g_live_prefill_at = 0;
    if (g_stalled) { g_stalled = 0; set_paused(g_user_paused); }
    g_ready = 0;
    g_gen = ms_gen(g_ms);
}

int es_refilling(void) { return g_ms && g_stalled && !g_user_paused; }
int es_waiting(void) { return g_ms && (es_refilling() || (ms_waiting(g_ms) && g_r == g_w)); }

float es_buffered(void) {
    uint64_t d = es_dur_ms();
    if (!d) return 0;
    float f = (float)ms_buffered_until(g_ms) / (float)d;
    return f < 0 ? 0 : f > 1 ? 1 : f;
}

int es_audio_count(void) { return g_nlabels; }
const char *es_audio_language(int i) { return i >= 0 && i < g_info.naudio ? g_info.audio[i].lang : ""; }
const char *es_audio_label(int i) { return i >= 0 && i < g_nlabels ? g_labels[i] : ""; }
int es_audio_current(void) { return g_info.audio_sel; }

int es_quality_count(void) { return g_ms ? ms_quality_count(g_ms) : 0; }
int es_quality_current(void) { return g_ms ? ms_quality_current(g_ms) : -1; }
int es_quality_label(int i, char *out, size_t outlen) { return g_ms ? ms_quality_label(g_ms, i, out, outlen) : -1; }

int es_quality_select(int i) {
    if (!g_ms) return -1;
    int result = ms_quality_select(g_ms, i, (uint64_t)(g_pos > 0 ? g_pos : 0));
    if (result < 0) return -1;
    if (result > 0) return 0;
    reset_quality_clock();
    return 0;
}

void es_audio_select(int i) {
    if (!g_ms || i < 0 || i >= g_nlabels || i == g_info.audio_sel) return;
    ms_select_audio(g_ms, i);
    es_seek_ms(es_pos_ms());   /* the new track's audio for what's already buffered */
}
#endif
