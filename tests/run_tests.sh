#!/bin/sh
# Runs the host-side core tests, video pacing and transcoding helper/server checks
# with AddressSanitizer + UBSan. Requires a C compiler (Xcode CLT on macOS).
set -e
cd "$(dirname "$0")/.."
OUT="${TMPDIR:-/tmp}/nuvio-tests"
mkdir -p "$OUT"
cc -std=gnu11 -g -O1 -Wall -Wextra -Wno-unused-parameter -fsanitize=address,undefined \
   -DDATA_DIR="\"$OUT/data\"" -o "$OUT/test_core" \
   -Isrc/core tests/test_core.c src/core/json.c src/core/addon.c src/core/common.c src/core/store.c src/core/reader.c src/core/sync.c src/core/audio_boost.c src/core/subs.c \
   src/core/hls.c src/core/aes128.c src/core/ts.c src/core/es.c src/core/fmp4.c src/core/dash.c src/core/xml.c -lpthread
ASAN_OPTIONS=detect_leaks=0 "$OUT/test_core"
cc -std=gnu11 -g -O1 -Wall -Wextra -fsanitize=address,undefined \
   -o "$OUT/test_transcode" tests/test_transcode.c src/core/transcode.c src/core/common.c \
   -Isrc/core
ASAN_OPTIONS=detect_leaks=0 "$OUT/test_transcode"
cc -std=gnu11 -g -O1 -Wall -Wextra -fsanitize=address,undefined \
   -o "$OUT/test_video_pacing" tests/test_video_pacing.c -Isrc/core
ASAN_OPTIONS=detect_leaks=0 "$OUT/test_video_pacing"
python3 tests/test_transcode_server.py
