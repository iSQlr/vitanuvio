#ifndef NUVIO_VIDEO_PACING_H
#define NUVIO_VIDEO_PACING_H

#include <stdint.h>

/* Positive audio delay means show a later picture for the same sound.
 * Use the same timeline for the video scheduler and audio backpressure. */
static inline int64_t vn_picture_time(int64_t audio, int delay_ms) {
    int64_t target = audio + delay_ms;
    return target > 0 ? target : 0;
}

/* Keep at most a few frames of sound ahead of the picture. A queued picture
 * can extend the horizon across a legitimate gap in video timestamps. */
static inline int vn_audio_wait_for_video(int64_t audio_ms, int64_t shown_ms, int64_t next_ms) {
    if (shown_ms < 0) return 0;
    int64_t horizon = next_ms > shown_ms ? next_ms : shown_ms;
    return audio_ms - horizon > 80;
}

static inline int vn_audio_is_stale(int64_t audio_ms, int64_t shown_ms) {
    return shown_ms >= 0 && shown_ms - audio_ms > 180;
}

static inline int vn_skip_hd_output(int width, int height, int live, int64_t t, int64_t *last_t) {
    int pace_live_720 = live && width == 1280 && height == 720;
    if ((!pace_live_720 && (width <= 1280 || height <= 720)) || t == INT64_MIN) return 0;
    if (*last_t == INT64_MIN) {
        *last_t = t;
        return 0;
    }
    int64_t delta = t - *last_t;
    /* Ignore duplicate pictures and small backwards timestamp jitter. */
    if (delta <= 0 && delta > -500) return 1;
    if (delta <= 0 || delta > 5000) {
        *last_t = t;
        return 0;
    }
    /* Leave a millisecond of timestamp rounding room at 30 fps. */
    if (delta < (height > 720 ? 32 : 23)) return 1;
    *last_t = t;
    return 0;
}

/* The audio port reports queued samples including the new block. Subtract
 * only the previous block's tail. Ignore implausible driver readings. */
static inline int64_t vn_audio_anchor(int64_t pts, int queued, int samples, int rate) {
    if (rate <= 0 || queued <= samples || queued > 3 * samples) return pts;
    int delay = (queued - samples) * 1000 / rate;
    return pts > delay ? pts - delay : 0;
}

/* Leave room for the compressed input, UI and network allocations. */
static inline int vn_picture_slots(uint64_t bytes, unsigned picture, int max) {
    if (!picture || bytes <= 6u * 1024 * 1024) return 3;
    int count = (int)((bytes - 6u * 1024 * 1024) / picture) - 2;
    return count < 3 ? 3 : count > max ? max : count;
}

/* Sample two-second display windows. Slow down quickly, restore native
 * cadence only after three healthy windows. Never interpolate frames. */
static inline int vn_full_rate(int full, unsigned *healthy, unsigned shown,
                               unsigned lost, unsigned avg_us, int64_t buffer) {
    if (shown < 20 || buffer < 750 || avg_us > 7500 ||
        (lost >= 4 && lost * 10 > shown)) {
        *healthy = 0;
        return 0;
    }
    if (buffer >= 2500 && avg_us < 5000 && lost * 20 <= shown) {
        if (*healthy < 3) ++*healthy;
    } else *healthy = 0;
    return full || *healthy >= 3;
}

/* Compare playable video gained per wall second. This ratio accounts for
 * both network throughput and the actual bitrate, even for unlabelled HLS. */
static inline int vn_live_ready(int64_t ahead, uint64_t elapsed, unsigned stalls, int full) {
    if (full) return 1;
    if (ahead < 0) return 0;
    int fast = elapsed >= 400 && ahead * 4 >= (int64_t)elapsed * 5;
    int slow = elapsed >= 1500 && ahead * 10 < (int64_t)elapsed * 9;
    int target = stalls >= 4 ? 6500 : stalls > 1 ? 5000 : stalls ? 4000 : fast ? 2400 : 3200;
    if (slow) target += 1500;
    /* A bounded fallback for small live windows, never resume on a trickle. */
    return ahead >= target || (elapsed >= 12000 && ahead >= 2500);
}

#endif
