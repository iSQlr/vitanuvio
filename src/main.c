/* VitaNuvio - entry point and frame loop. */
#include "vn.h"
#include "account.h"
#include "jobs.h"
#include "net.h"
#include "player.h"
#include "collections.h"

#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef __vita__
#include <unistd.h>
#endif

#ifdef __vita__
#include <psp2/kernel/processmgr.h>
#include <psp2/power.h>
#include <psp2/sysmodule.h>
#include "player_es.h"
/* Memory, as in Cutscene (dadcapgamer, MIT), which runs SceAvPlayer beside an Astro UI on
 * real hardware: a 64 MB newlib heap (VitaNuvio's stream cache is 8 MB) and a 16 MB heap for
 * the system libc that SceAvPlayer allocates from. 1.0.0-beta.2 asked for 160 + 16 MB in
 * extended-memory mode, which the Vita refused at launch by restarting. */
unsigned int _newlib_heap_size_user = 64 * 1024 * 1024;
unsigned int sceLibcHeapSize __attribute__((used)) = 16 * 1024 * 1024;
#endif

/* Start-up log: each step is appended and closed straight away, so the file shows how far
 * the last launch got even if it never finished (DATA_DIR/boot.log, rewritten every launch). */
static void boot_log(const char *step) {
    static int first = 1;
    char path[256];
    snprintf(path, sizeof path, "%s/boot.log", DATA_DIR);
    if (first) ensure_dir(DATA_DIR);
    FILE *f = fopen(path, first ? "w" : "a");
    first = 0;
    if (!f) return;
    fprintf(f, "%llu %s\n", (unsigned long long)now_ms(), step);
    fclose(f);
}

static void startup(void) {
    ensure_dir(DATA_DIR);
    boot_log("net");
    if (net_init() != 0) vn_toast_err("Network unavailable. Check Wi-Fi");
    boot_log("jobs + images");
    jobs_init(4);
    img_init();
    boot_log("settings");
    settings_load();
    vn_apply_appearance();
    account_select_store();   /* the signed-in profile's own add-ons, library and progress */
    coll_load();
    boot_log("library");
    progress_load();
    library_load();
    watched_load();
    boot_log("add-ons + account");
    reg_load();
    account_init();
    vn_text_init();
    boot_log("player");
    pl_global_init();
    if (!net_is_connected()) vn_toast_err("Not connected to Wi-Fi");
    /* like Nuvio: pick who's watching first when the account has several profiles */
    if (account_signed_in() &&
        (account_profile_pin_enabled_at(account_profile_pos()) ||
         (account_profile_count() > 1 && !vn_setting_on("profile.remember", 1))) &&
        !getenv("VN_SKIP_PROFILES"))
        vn_push(scr_profiles_create(1));
    else vn_push(scr_main_create());
    if (vn_setting_on("update.auto", 1) && net_is_connected()) up_check(1);   /* quiet unless there's news */
}

static void tick(void) {
    jobs_poll(16);
    img_pump();
    account_tick();
    vn_download_tick();
    vn_text_pump();
    VnScreen *top = vn_top();
    if (top && top->frame) top->frame(top);
    as_toast_draw();
    vn_end_frame();
}

#ifndef __vita__
/* Desktop screenshots:
 *   VN_KEYS="60:down 120:confirm"  presses a button at a frame (up down left right confirm back
 *                                   square triangle l r start)
 *   VN_SHOTS="300:home.png 600:details.png"  saves the screen at a frame, then quits after the last */
static AsButton key_button(const char *k) {
    static const struct { const char *n; AsButton b; } K[] = {
        { "up", AS_UP }, { "down", AS_DOWN }, { "left", AS_LEFT }, { "right", AS_RIGHT },
        { "confirm", AS_CONFIRM }, { "back", AS_BACK }, { "square", AS_SQUARE }, { "triangle", AS_TRIANGLE },
        { "l", AS_L }, { "r", AS_R }, { "start", AS_START },
    };
    for (size_t i = 0; i < AS_LEN(K); i++) if (!strcmp(k, K[i].n)) return K[i].b;
    return AS_NO_BTN;
}

static void run_script(void) {
    const char *keys = getenv("VN_KEYS"), *shots = getenv("VN_SHOTS");
    int last = 0;
    for (const char *p = shots; p && *p;) {
        int f = atoi(p);
        if (f > last) last = f;
        p = strchr(p, ' ');
        if (p) p++;
    }
    for (int frame = 0; frame <= last; frame++) {
        as_input_update(as_in_mut(), 0, 0, 0, 0, 0, 1.f / 60);
        for (const char *p = keys; p && *p;) {
            int f = atoi(p);
            const char *c = strchr(p, ':');
            const char *e = strchr(p, ' ');
            if (c && (!e || c < e) && f == frame) {
                char k[24];
                size_t n = e ? (size_t)(e - c - 1) : strlen(c + 1);
                if (n >= sizeof(k)) n = sizeof(k) - 1;
                memcpy(k, c + 1, n);
                k[n] = 0;
                AsInput *ri = as_in_mut();   /* right stick: rup rdown rleft rright */
                if (!strcmp(k, "rup")) ri->ry = -1.f;
                else if (!strcmp(k, "rdown")) ri->ry = 1.f;
                else if (!strcmp(k, "rleft")) ri->rx = -1.f;
                else if (!strcmp(k, "rright")) ri->rx = 1.f;
                AsButton b = key_button(k);
                if (b != AS_NO_BTN) {
                    AsInput *in = as_in_mut();
                    AsButton r = as_resolve(b);
                    in->pressed |= 1u << r;
                    in->nav |= 1u << r;
                    in->held |= 1u << r;
                }
            }
            p = e ? e + 1 : NULL;
        }
        as_motion_begin_frame(1.f / 60);
        as_gfx_begin_frame();
        tick();
        as_gfx_end_frame();
        for (const char *p = shots; p && *p;) {
            int f = atoi(p);
            const char *c = strchr(p, ':');
            const char *e = strchr(p, ' ');
            if (c && f == frame) {
                char path[512];
                size_t n = e ? (size_t)(e - c - 1) : strlen(c + 1);
                if (n >= sizeof(path)) n = sizeof(path) - 1;
                memcpy(path, c + 1, n);
                path[n] = 0;
                printf("%s %s\n", as_screenshot(path) ? "wrote" : "FAILED", path);
                fflush(stdout);
            }
            p = e ? e + 1 : NULL;
        }
        SDL_RenderPresent(as_gfx_renderer());
        SDL_Delay(16);   /* real time passes so network jobs can finish */
    }
}
#endif

int main(int argc, char **argv) {
    (void)argc; (void)argv;
#ifdef __vita__
    scePowerSetArmClockFrequency(444);
    scePowerSetBusClockFrequency(222);
    scePowerSetGpuClockFrequency(222);
    scePowerSetGpuXbarClockFrequency(166);
    sceSysmoduleLoadModule(SCE_SYSMODULE_AVPLAYER);
    es_reserve_vram();
#endif
    boot_log("start " VN_VERSION);
    AsAppConfig cfg = { .title = "VitaNuvio", .mode = AS_MODE_DUSK, .accent = AS_ACCENT_IRIS };
    if (!as_app_init(&cfg)) { boot_log("as_app_init FAILED"); return 1; }
    boot_log("ui ready");
    startup();
    boot_log("main screen");
#ifndef __vita__
    if (getenv("VN_DEMO_PLAYER")) {   /* screenshots of the player without a stream add-on */
        static char *hn[1], *hv[1];
        static Stream demo[3] = {
            { "Demo Streams", "Demo Streams\n720p", "demo-720", "Breaking.Bad.S01E03.720p.x264.mp4\n1.1 GB", "http://localhost/a.mp4", hn, hv, 0, COMPAT_LIKELY, 720 },
            { "Demo Streams", "Demo Streams\n1080p", "demo-1080", "Breaking.Bad.S01E03.1080p.WEB.mkv\n2.4 GB", "http://localhost/b.mkv", hn, hv, 0, COMPAT_UNKNOWN, 1080 },
            { "Other Add-on", "Other Add-on\n4K HDR", "other-4k", "Breaking.Bad.S01E03.2160p.HEVC.mkv\n9.8 GB", "http://localhost/c.mkv", hn, hv, 0, COMPAT_UNLIKELY, 2160 },
        };
        StreamList list = { demo, 3, 0 };
        PlayCtx c;
        memset(&c, 0, sizeof(c));
        c.type = "series"; c.meta_id = "tt0903747"; c.name = "Breaking Bad"; c.video_id = "tt0903747:1:3";
        c.ep_label = "S1E3"; c.ep_title = "...And the Bag's in the River";
        PlayCtx q;
        playctx_copy(&q, &c);
        playctx_queue_add(&q, "tt0903747:1:4", "S1E4", "Cancer Man");
        vn_push(scr_player_create(&list, 0, &q));
        playctx_clear(&q);
    }
    if (getenv("VN_SHOTS")) {
        run_script();
        progress_save();
        _exit(0);   /* skip teardown of in-flight requests */
    }
#endif
    int frames = 0;
    while (!vn_should_exit() && as_frame_begin()) {
        tick();
        as_frame_end();
        if (++frames == 120) boot_log("running");
    }
    VnScreen *last = vn_top();
    if (last && last->close) last->close(last);
    progress_save();
    pl_close();
#ifdef __vita__
    sceKernelExitProcess(0);
#endif
    as_app_shutdown();
    return 0;
}
