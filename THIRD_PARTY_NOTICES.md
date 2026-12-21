# Third-party notices: VitaNuvio

VitaNuvio is MIT licensed (see `LICENSE`). It is built on, and ships, work by others.
Astro's own notices (Figtree, Mage Icons, NanoSVG, stb, SDL2, SDL2_ttf, FreeType, HarfBuzz,
libpng, libjpeg-turbo, bzip2, zlib) are in `assets/THIRD_PARTY_NOTICES.md` inside the VPK and in
`deps/astro/THIRD_PARTY_NOTICES.md` in this repository.

| Component | Where | Licence |
|---|---|---|
| Astro UI kit, by dadcapgamer and contributors | `deps/astro` (submodule) | MIT |
| libwebp (WebP decoder), by Google | `deps/libwebp` (submodule) | BSD 3-Clause (`assets/LICENSE-libwebp.txt` in the VPK) |
| QR Code generator library, by Project Nayuki | `deps/qrcodegen` (submodule) | MIT (notice below) |
| curl (libcurl), by Daniel Stenberg and contributors | linked into the Vita build (VitaSDK `curl-mbedtls`) | curl licence (MIT-style, notice below) |
| Mbed TLS, by the Mbed TLS contributors | linked into the Vita build (VitaSDK `curl-mbedtls`) | Apache 2.0 |
| VitaKodi DASH manifest and XML parsing | `src/core/dash.*` and `src/core/xml.*` | MIT |
| FFmpeg (libavcodec, libavutil, libswresample) | linked into the Vita build (VitaSDK package) | LGPL 2.1 or later |
| LAME and mpg123 | linked into the Vita build (VitaSDK packages used by FFmpeg) | LGPL 2.1 |
| Zstandard, by Meta Platforms, Inc. and affiliates | linked into the Vita build | BSD 3-Clause |

Copyright (c) 2010, Google Inc. All rights reserved (libwebp).

QR Code generator library: Copyright (c) Project Nayuki. Released under the MIT License
(https://www.nayuki.io/page/qr-code-generator-library).

curl: Copyright (c) 1996 - 2025, Daniel Stenberg, <daniel@haxx.se>, and many contributors, see the
THANKS file. All rights reserved. Permission to use, copy, modify, and distribute this software for
any purpose with or without fee is hereby granted, provided that the above copyright notice and
this permission notice appear in all copies. THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF
ANY KIND, EXPRESS OR IMPLIED. Except as contained in this notice, the name of a copyright holder
shall not be used in advertising or otherwise to promote the sale, use or other dealings in this
Software without prior written authorization of the copyright holder.

Mbed TLS: Copyright The Mbed TLS Contributors. Licensed under the Apache License, Version 2.0
(https://www.apache.org/licenses/LICENSE-2.0). VitaNuvio uses it unmodified.

Zstandard: Copyright (c) Meta Platforms, Inc. and affiliates. All rights reserved. Released under
the BSD 3-Clause licence (https://github.com/facebook/zstd/blob/dev/LICENSE).

FFmpeg source is available from https://ffmpeg.org/download.html. The VitaNuvio source and
build scripts can be used to rebuild and relink VitaNuvio against compatible versions of the
VitaSDK libraries.
