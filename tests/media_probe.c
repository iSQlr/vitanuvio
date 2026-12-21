/* Desktop check of the HLS / TS source against a real stream:
 *   media_probe <url> [seconds] [seek_ms]      (VN_MAXQ=height for a fixed quality; default automatic)
 * Pulls packets for a while, writes out.h264 / out.aac, prints what it saw. */
#include "media.h"
#include "net.h"
#include "es.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/time.h>

static long long now_ms_(void) { struct timeval tv; gettimeofday(&tv, NULL); return tv.tv_sec * 1000LL + tv.tv_usec / 1000; }

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s url [seconds] [seek_ms]\n", argv[0]); return 2; }
    int secs = argc > 2 ? atoi(argv[2]) : 20;
    long long seek = argc > 3 ? atoll(argv[3]) : -1;
    net_init();
    char err[256] = "";
    int not_media = 0;
    long long t0 = now_ms_();
    const char *mq = getenv("VN_MAXQ");
    MediaSrc *m = ms_open(argv[1], NULL, NULL, 0, mq ? atoi(mq) : 0, err, sizeof err, &not_media);
    if (!m) { printf("OPEN FAILED: %s (not_media=%d)\n", err, not_media); return 1; }
    printf("opened in %lld ms, duration %llu ms\n", now_ms_() - t0, (unsigned long long)ms_duration_ms(m));
    if (seek >= 0) { ms_seek(m, (uint64_t)seek); printf("seek to %lld\n", seek); }
    FILE *fv = fopen("out.h264", "wb"), *fa = fopen("out.aac", "wb");
    int nv = 0, na = 0, keys = 0, pre = 0, vbad = 0, abad = 0;
    long long vfirst = -1, vlast = -1, afirst = -1, alast = -1;
    long long vmax = -1;
    int gen = ms_gen(m);
    while (now_ms_() - t0 < secs * 1000LL) {
        MPacket p;
        int r = ms_pop_video(m, &p, 50);
        if (r == 1) {
            if (p.gen != gen) { ms_packet_free(&p); continue; }
            if (nv == 0 && !p.key) vbad++;
            nv++; keys += p.key; pre += p.preroll;
            if (p.key) {
                static int lw, lh;
                H264Sps sps;
                if (h264_find_sps(p.data, p.len < 4096 ? p.len : 4096, &sps) == 0 && (sps.width != lw || sps.height != lh)) {
                    printf("  t=%lld ms: picture %dx%d\n", (long long)p.t_ms, sps.width, sps.height);
                    lw = sps.width; lh = sps.height;
                }
            }
            if (vfirst < 0) vfirst = p.t_ms;
            vlast = p.t_ms;
            if (p.t_ms > vmax) vmax = p.t_ms;
            fwrite(p.data, 1, p.len, fv);
            ms_packet_free(&p);
        } else if (r < 0) { printf("video ended: %d %s\n", r, r == -2 ? ms_error(m) : ""); break; }
        while ((r = ms_pop_audio(m, &p, 0)) == 1) {
            if (p.gen != gen) { ms_packet_free(&p); continue; }
            AdtsHeader h;
            if (adts_parse(p.data, p.len, &h) < 0 || h.frame_len != (int)p.len) abad++;
            if (alast >= 0 && p.t_ms < alast) abad++;
            if (afirst < 0) afirst = p.t_ms;
            alast = p.t_ms;
            na++;
            fwrite(p.data, 1, p.len, fa);
            ms_packet_free(&p);
        }
    }
    MsInfo in;
    ms_info(m, &in);
    printf("kind %d live %d vkind %d %dx%d depth %d profile %d refs %d variant '%s'\n", in.kind, in.live, in.vkind, in.width, in.height,
           in.bit_depth, in.profile, in.ref_frames, in.variant);
    printf("quality %s, now %dp, measured %d kbit/s\n", in.auto_q ? "automatic" : "fixed", in.var_h, in.bw_kbps);
    for (int i = 0; i < in.naudio; i++) printf("audio %d: kind %d lang '%s' %d Hz %d ch\n", i, in.audio[i].kind, in.audio[i].lang, in.audio[i].sample_rate, in.audio[i].channels);
    printf("video %d packets (%d key, %d preroll, first-not-key %d) t %lld..%lld (max %lld)\n", nv, keys, pre, vbad, vfirst, vlast, vmax);
    printf("audio %d frames (bad %d) t %lld..%lld\n", na, abad, afirst, alast);
    printf("buffered until %lld\n", (long long)ms_buffered_until(m));
    fclose(fv); fclose(fa);
    ms_close(m);
    return 0;
}
