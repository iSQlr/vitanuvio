#include "video_pacing.h"
#include "video_surfaces.h"

#include <stdio.h>
#include <stdint.h>

static int failures;

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #expr); \
        failures++; \
    } \
} while (0)

int main(void) {
    /* Every texture belongs to exactly one decoder slot, spare or display
     * position, even across dropped frames and a reduced low-memory ring. */
    for (int n = 3; n <= 6; ++n) {
        VnSurfaces pool = vn_surfaces_init(n);
        int slots[6] = {0,1,2,3,4,5};
        for (int frame = 0; frame < 10000; frame++) {
            int i = frame % n;
            CHECK(slots[i] != pool.current && slots[i] != pool.retired);
            if (frame % 7 == 3) continue;
            if (vn_surfaces_need_fence(&pool)) {
                CHECK(pool.retired >= 0 && pool.current >= 0);
                vn_surfaces_recycle(&pool);
            }
            int decoded = slots[i];
            slots[i] = vn_surfaces_present(&pool, decoded);
            CHECK(pool.current == decoded);
            unsigned mask = 1u << pool.current;
            if (pool.retired >= 0) mask |= 1u << pool.retired;
            for (int j = 0; j < pool.available; ++j) mask |= 1u << pool.spare[j];
            for (int j = 0; j < n; ++j) mask |= 1u << slots[j];
            CHECK(mask == (1u << (n + 2)) - 1);
        }
    }
    int64_t last = INT64_MIN;
    CHECK(!vn_skip_hd_output(1920, 1080, 0, 0, &last));
    CHECK(vn_skip_hd_output(1920, 1080, 0, 16, &last));
    CHECK(!vn_skip_hd_output(1920, 1080, 0, 33, &last));
    CHECK(vn_skip_hd_output(1920, 1080, 0, 49, &last));

    last = INT64_MIN;
    CHECK(!vn_skip_hd_output(1920, 1080, 0, 0, &last));
    CHECK(vn_skip_hd_output(1920, 1080, 0, 20, &last));
    CHECK(!vn_skip_hd_output(1920, 1080, 0, 40, &last));

    last = INT64_MIN;
    CHECK(!vn_skip_hd_output(1280, 720, 0, 0, &last));
    CHECK(!vn_skip_hd_output(1280, 720, 0, 16, &last));

    last = INT64_MIN;
    for (int i = 0; i < 50; i++)
        CHECK(vn_skip_hd_output(1280, 720, 1, i * 20, &last) == (i % 2));
    last = INT64_MIN;
    for (int i = 0; i < 30; i++)
        CHECK(!vn_skip_hd_output(1280, 720, 1, i * 1000 / 30, &last));

    CHECK(vn_picture_time(1000, 100) == 1100);
    CHECK(vn_picture_time(1000, -100) == 900);
    CHECK(vn_picture_time(40, -500) == 0);
    CHECK(vn_picture_time(1000, 0) == 1000);
    CHECK(!vn_audio_wait_for_video(1000, -1, -1));
    CHECK(!vn_audio_wait_for_video(1080, 1000, -1));
    CHECK(vn_audio_wait_for_video(1081, 1000, -1));
    CHECK(vn_audio_wait_for_video(1300, 1000, -1));
    CHECK(!vn_audio_wait_for_video(1300, 1000, 1320));
    CHECK(vn_audio_is_stale(800, 1000));
    CHECK(!vn_audio_is_stale(900, 1000));

    CHECK(!vn_live_ready(1960, 0, 0, 0));
    CHECK(vn_live_ready(2600, 1200, 0, 0));
    CHECK(!vn_live_ready(1900, 3500, 0, 0));
    CHECK(!vn_live_ready(500, 9000, 1, 0));
    CHECK(!vn_live_ready(2200, 9000, 1, 0));
    CHECK(!vn_live_ready(2880, 8008, 0, 0));
    CHECK(vn_live_ready(3500, 12001, 0, 0));
    CHECK(vn_live_ready(4800, 8000, 0, 0));
    last = INT64_MIN;
    for (int i = 0; i < 60; i++)
        CHECK(vn_skip_hd_output(1920, 1080, 1, i * 1000 / 60, &last) == (i % 2));
    CHECK(vn_skip_hd_output(1920, 1080, 1, last, &last));
    last = INT64_MIN;
    for (int i = 0; i < 25; i++)
        CHECK(!vn_skip_hd_output(1920, 1080, 1, i * 40, &last));
    CHECK(!vn_live_ready(4100, 5000, 2, 0));
    CHECK(vn_live_ready(5000, 5000, 2, 0));
    CHECK(!vn_live_ready(5500, 5200, 4, 0));
    CHECK(vn_live_ready(6500, 6000, 4, 0));
    CHECK(vn_live_ready(1500, 4000, 2, 1));

    CHECK(vn_audio_anchor(1000, 1504, 1024, 48000) == 990);
    CHECK(vn_audio_anchor(1000, -1, 1024, 48000) == 1000);
    CHECK(vn_audio_anchor(2, 2048, 1024, 48000) == 0);
    CHECK(vn_audio_anchor(1000, 1024, 1024, 48000) == 1000);
    CHECK(vn_picture_slots(4<<20, 2<<20, 6) == 3);
    CHECK(vn_picture_slots(18<<20, 2<<20, 6) == 4);
    CHECK(vn_picture_slots(64<<20, 2<<20, 6) == 6);
    unsigned healthy = 0;
    CHECK(!vn_full_rate(0, &healthy, 50, 0, 1000, 4000));
    CHECK(!vn_full_rate(0, &healthy, 50, 0, 1000, 4000));
    CHECK(vn_full_rate(0, &healthy, 50, 0, 1000, 4000));
    CHECK(!vn_full_rate(1, &healthy, 80, 15, 1000, 4000));
    CHECK(!vn_full_rate(1, &healthy, 100, 0, 8000, 4000));
    CHECK(!vn_full_rate(1, &healthy, 100, 0, 1000, 400));
    if (failures) return 1;
    puts("video pacing: all checks passed");
    return 0;
}
