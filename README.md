<p align="center">
  <img src="assets/logo/vitanuvio-icon-1024.png" width="128" alt="VitaNuvio logo">
</p>

<h1 align="center">VitaNuvio</h1>

<p align="center">
  A native streaming app for the PlayStation Vita, built around Stremio-compatible add-ons,<br>
  with Nuvio account sync and a modern, touch-friendly interface.
</p>

<p align="center">
  <a href="../../releases/latest"><b>Download the latest VPK</b></a> ·
  <a href="#install">Install</a> ·
  <a href="#features">Features</a> ·
  <a href="#building">Build</a> ·
  <a href="#support-the-project">Support</a>
</p>

<p align="center">
  <img src="docs/screenshots/01_home.png" width="720" alt="VitaNuvio home screen">
</p>

> **Unofficial project.** VitaNuvio is a fan-made homebrew app. It is not affiliated with or
> endorsed by Nuvio, Stremio or Sony. It does not host, provide or link to any content: everything
> you watch comes from the add-ons you choose to install.

## Features

- **Runs natively on the Vita:** written in C, with hardware video decoding and no web views.
- **MP4, HLS, MPEG-DASH and MPEG-TS streams:** H.264 with AAC, MP3 or AC-3 on segmented streams, including live and AES-128 encrypted
  HLS. Automatic HLS and DASH quality up to 720p follows your Wi-Fi and steps down if live video decoding
  stays backed up; you can also choose a fixed quality up to 1080p.
- **Stremio add-ons:** install any add-on by its `manifest.json` or `stremio://` link. Catalogs,
  details, streams and subtitles all come from your add-ons. Toggle add-ons active or inactive;
  each shows its resource and catalog counts. Cinemeta is installed by default.
- **Nuvio account sync:** sign in by scanning a QR code with your phone, just like Nuvio on TV
  (or with email and password), to sync watch progress, your Library,
  watched history, collections and add-ons with Nuvio on your other devices. Profiles are supported.
- **Home:** the focused title's artwork fills the screen behind its synopsis, with rows for your
  Continue Watching, collections, Library and every catalog, in the order you choose. Continue
  Watching is the first row when enabled.
  - **Type tabs:** All, Movies and Series (plus any other type your add-ons have) filter every row,
    including Continue Watching and Library. Press △ to switch from anywhere on Home.
  - **Five layouts** to choose from in Settings › Home screen › Layout:
    - **Cinema:** the art and synopsis above rows of posters.
    - **Showcase:** full-screen artwork with one row along the bottom.
    - **Wide:** landscape backdrop cards, like a TV streaming app.
    - **Compact:** small posters and a slim title bar, so more rows fit on screen.
    - **Grid:** pick a row, then browse all of it as a poster grid.
- **Discover:** under Search, browse any catalog by type, catalog and genre in an endless poster
  grid, just like the Nuvio app. Or search every add-on at once.
- **Collections:** Nuvio collections appear as rows of folders on Home. Create, rename, pin and
  delete collections and folders, and pick which catalogs each folder mixes, right on the Vita.
  Inside a folder, All, Movies and Series tabs split what it mixes.
- **Profiles:** Nuvio profile avatars are shown when available. Each profile keeps its own Continue
  Watching, Library, collections and add-ons. Add profiles, edit their names and pictures, and
  manage PINs; changes sync with Nuvio, and a PIN is required to open a protected profile. The
  Account setting can remember the last profile and open Home directly, or show "Who's watching?"
  at launch.
- **Details:** synopsis, facts, cast and trailers, Play or Resume, a season picker and an episode
  shelf with progress and watched marks. Mark a movie, series, season or episode watched, mark
  previous episodes watched, or clear a watched mark.
- **Smart stream picker:** streams are grouped by add-on, and every stream gets a badge:
  <img src="https://img.shields.io/badge/-Plays-2ea043?style=flat-square" alt="Plays">
  <img src="https://img.shields.io/badge/-May%20not%20play-d29922?style=flat-square" alt="May not play">
  <img src="https://img.shields.io/badge/-Won't%20play-cf222e?style=flat-square" alt="Won't play">.
  The ones most likely to play on the Vita are listed first.
- **Player:**
  - Seek bar, skip buttons and double-tap seeking, with the skip interval of your choice.
  - **Right stick:** up / down for volume, left / right for screen brightness (restored when you
    leave the player).
  - Audio boost up to 300% for the Vita's small speakers.
  - Subtitles from subtitle add-ons, with your language and size remembered.
  - Audio track selection for videos with more than one audio track.
  - In-playback HLS and DASH quality selection when a stream offers multiple qualities.
  - Source switching that keeps your place, and an episode picker.
  - A buffering notice for stalls, resolution-aware NV12 colour conversion, and reduced
    presentation work for high-frame-rate 1080p video.
  - Optional PC transcoding to H.264/AAC for streams the Vita cannot decode directly.
  - Downloads only for direct video files explicitly marked with
    `behaviorHints.downloadable: true` by their add-on; saved files go to `ux0:data/video`.
    HLS and DASH manifests are not downloaded.
  - Picture size: Fit, Fill, Stretch, 16:9 or 4:3.
- **Next episode:** an "Up next" card near the end, then auto-play of the next episode from the
  same add-on (can be turned off).
- **Library:** everything you've saved, synced with your Nuvio library, in tabs by type (All,
  Movies, Series) with sorting and a watched filter, like the Nuvio app.
- **Settings:** account, add-ons, collections, Home rows, player defaults, appearance (eight theme
  presets, eight accent colours, clock) and an About page with the version and download count.
- **Stream quality:** limit streams to 480p or 360p for smooth playback on slow Wi-Fi.
- **In-app updates:** VitaNuvio checks GitHub at start-up (or when you ask) and offers new versions
  in a pop-up. It downloads and checks the new VPK, then opens VitaShell so you can install it
  with one press.
- **Support page:** donate on Ko-fi by scanning a QR code with your phone, or open
  ko-fi.com/isqlr in the browser.
- **Full touch and button support:** every action works with either, and tapping a button hint
  presses that button. The battery percentage is always in the top bar.

## Watching and downloads

- **Watch Hub:** browse or search Anime and Cartoons, then select an episode to play it in
  the built-in player.

- Install **StreamPlay · AniZone** from **Settings › Add-ons** to find HLS streams for
  matching first-season anime episodes. Choose an available HLS quality up to 720p.
  VitaNuvio queries AniZone directly and opens streams
  in its built-in player. Select the same settings row to remove the provider.
- Install **StreamPlay · MovieBox** from **Settings › Add-ons** to resolve matching
  movies and TV episodes directly on the Vita. Select it in the stream picker for
  available H.264 MP4 streams up to 720p. It uses a MovieBox guest session.
- For Live TV and CricFy, use **VitaStream**, the separate live-streaming app.
- On **Home**, press **Select** for Quick resume of your latest unfinished movie or episode.
- **Playback tools → Cinema mode** hides controls sooner. **Data saver** requests
  up to 360p on the next open when a matching adaptive rendition is available.
  Neither option transcodes a fixed-resolution stream. **Select** during
  playback shows diagnostics where supported.
- Press **Square** on a Continue Watching card for **Start over** or **Remove from Continue
  Watching**. Removal syncs to Nuvio without clearing the watched mark. Watch progress and
  history use incremental sync after their first download.
- Home includes **Recently Watched** and **What fits?**. Choose a 15-, 30-, or 60-minute limit
  under **Settings › Home screen**. That row uses known remaining times and cached movie runtimes.
  Pin a Nuvio collection to use it as a curated Home row.
- Use **Watch options** on a movie or episode to add it to **Tonight’s queue**. Open the queue
  from Settings. The player’s **Tools** menu has **Stop after this**, **Catch me up**, named
  bookmarks, and **Download next episode** when there’s a following episode.
- **Skip intro** and **Skip outro** appear for matching IntroDB timings on seekable streams.
  Use Triangle or tap the prompt. You can turn the lookup off in **Settings › Player**.
- **Settings › Downloads** shows approved direct video files, download progress, and the last
  failed download’s retry action. Supported saved files can play without Wi-Fi.
- **Follow Nuvio TV catalogs** in Home settings imports recognized TV catalog rows. To use a
  self-hosted Nuvio instance, enter its HTTPS address in **Account › Nuvio server** and sign in
  by email. Leave the address blank for Nuvio cloud and QR sign-in.

## Screenshots

| | |
|---|---|
| ![Home rows](docs/screenshots/02_home_rows.png) | ![Collection folder](docs/screenshots/04_collection_folder.png) |
| ![Discover](docs/screenshots/08_discover.png) | ![Genre picker](docs/screenshots/09_discover_genre.png) |
| ![Details](docs/screenshots/03_details_movie.png) | ![Series](docs/screenshots/05_details_series.png) |
| ![Episodes](docs/screenshots/06_details_episodes.png) | ![Streams grouped by add-on](docs/screenshots/07_streams.png) |
| ![Player](docs/screenshots/24_player.png) | ![Volume on the right stick](docs/screenshots/25_player_volume.png) |
| ![Search](docs/screenshots/12_search_results.png) | ![Library](docs/screenshots/13_library.png) |
| ![Settings](docs/screenshots/14_settings.png) | ![Collections](docs/screenshots/17_settings_collections.png) |
| ![Folder editor](docs/screenshots/19_settings_folder.png) | ![Home screen rows](docs/screenshots/20_settings_home.png) |
| ![Player settings](docs/screenshots/21_settings_player.png) | ![About](docs/screenshots/23_settings_about.png) |
| ![Updates](docs/screenshots/27_settings_updates.png) | ![Support on Ko-fi](docs/screenshots/28_settings_support.png) |
| ![Streams limited to 480p](docs/screenshots/29_streams_480p.png) | ![Sign in with a QR code](docs/screenshots/30_sign_in_qr.png) |
| ![Update pop-up](docs/screenshots/32_update_popup.png) | ![Sign out](docs/screenshots/31_sign_out.png) |
| ![Home filtered to Series](docs/screenshots/33_home_series.png) | ![Choosing a Home layout](docs/screenshots/34_settings_layout.png) |
| ![Showcase layout](docs/screenshots/35_layout_showcase.png) | ![Wide layout](docs/screenshots/36_layout_wide.png) |
| ![Compact layout](docs/screenshots/37_layout_compact.png) | ![Poster wall layout](docs/screenshots/38_layout_wall.png) |
| ![Collection folder tabs](docs/screenshots/39_folder_series.png) | ![Home after switching to another profile](docs/screenshots/40_switch_profile.png) |
| ![Who's watching?](docs/screenshots/42_whos_watching.png) | |

<sub>Screenshots are rendered by the app itself at the Vita's 960 × 544 resolution. The stream
add-ons shown are local test fixtures.</sub>

## Install

You need a PS Vita or PS TV running homebrew-enabled firmware (HENkaku / Ensō) with
[VitaShell](https://github.com/TheOfficialFloW/VitaShell).

1. Download `VitaNuvio.vpk` from [Releases](../../releases/latest).
2. Copy it to your memory card (for example over USB or FTP in VitaShell).
3. In VitaShell, select the VPK and press ✕ to install. If asked, allow unsafe homebrew in
   HENkaku settings.
4. Launch **VitaNuvio** from the LiveArea.

**Updating:** open Settings › Updates, download the new version and choose Install update, or
install the new VPK over the old one yourself. Your add-ons, sign-in, Library, collections,
settings and history are kept in `ux0:data/NuvioVita`. Settings › About tells you when a newer
release is out.

### What plays on a Vita

The Vita's hardware decoder handles **H.264 video** up to 720p, and up to 1080p for HLS, DASH and TS
through its HD decoder (new, not yet confirmed on every Vita), in these containers:

| Stream | Audio | Notes |
|---|---|---|
| MP4 | AAC | Played by the system's SceAvPlayer. Seeking needs a server that supports byte ranges. |
| HLS (`.m3u8`) | AAC, MP3 or AC-3 | VOD and live, with MPEG-TS or fragmented MP4 (fMP4) segments, and audio either in the video or in its own playlist (several languages can be switched). With Settings › Player › Stream quality on **Auto**, VitaNuvio adapts up to 720p; for streams with multiple qualities, use **Quality** in the player to choose a variant (including 1080p). AES-128 encrypted streams work. |
| DASH (`.mpd`) | AAC or AC-3 | Live and VOD with H.264 fragmented MP4, separate audio tracks, Auto or manual quality, and seeking for VOD. Supports SegmentTemplate, SegmentList and byte-range SegmentBase. Plays one period from a multi-period manifest. |
| MPEG-TS (`.ts`) | AAC, MP3 or AC-3 | Files over HTTP, with seeking when the server reports a length, and live IPTV channels, reconnected when the server drops them. |

HLS, DASH and TS use the Vita's hardware H.264 decoder. AAC and MP3 use SceAudiodec, and AC-3 uses FFmpeg. VitaNuvio keeps
picture and sound in step itself. Multiple audio languages can be switched in the player.

These won't play, which is what the badges tell you: HEVC / x265, AV1, MPEG-2 video, 10-bit, HDR, 4K, MKV, AC-3
audio, and DRM-protected streams (SAMPLE-AES, Widevine, FairPlay). Torrent and external-link
streams are hidden because the Vita can't play them; a debrid add-on turns torrents into
direct HTTP links that it can.

**A stream won't play?** VitaNuvio writes what happened during the last playback attempt to
`ux0:data/NuvioVita/playback.log`: the stream type, its codecs, and the Vita decoder's error
codes. Links are shortened to the server name, so the log holds no private tokens. Include it
when you report a problem.

### Optional PC transcoding server

The PC-side helper converts an HTTP(S) stream to H.264/AAC MPEG-TS, which the Vita can play. It
needs Python 3 and FFmpeg on the PC:

```sh
python3 tools/vitanuvio_transcode_server.py --host 192.168.1.20
```

Replace the address with the PC's LAN IP. In VitaNuvio, open **Settings › Player**, set
**Transcoding server** to `http://192.168.1.20:8088`, then choose **Test server**. Use
**When needed** to try the direct source first and retry through the server after playback fails,
or **Always** to route streams through FFmpeg from the start. **Off** keeps normal playback.
The helper defaults to localhost; use the PC's LAN address as `--host` so the Vita can connect.

Server-routed playback uses MPEG-TS and supports resuming from a saved position with the bundled
transcoding server. Restart the server with the updated script to enable this. Seeking while
playing through the server remains unavailable.

### Subtitles

Install a subtitles add-on, such as OpenSubtitles v3:

```
https://opensubtitles-v3.strem.io/manifest.json
```

Then choose **Subtitles** in the player's options row. SRT and WebVTT are supported, including
files that aren't UTF-8.

## Controls

| | Browsing | Player |
|---|---|---|
| ✕ | Open / select | Show controls, press the focused control |
| ○ | Back | Hide controls, then exit |
| Right stick | | Up / down: volume · left / right: brightness |
| □ | Save to / remove from Library | Play / pause |
| △ | Options (on Home: switch All / Movies / Series; on Details: watched actions) | Audio boost (or play the next episode near the end) |
| Start | Switch profile | |
| L / R | Switch tabs, add-ons or seasons | Skip back / forward (10 s by default) |
| D-pad / stick | Move | Move between seek bar, controls and options |
| Touch | Tap, swipe, drag to scroll | Tap to show or hide, double-tap a side to seek |

## Building

You need [VitaSDK](https://vitasdk.org) (with its default packages: SDL2, SDL2_ttf, FreeType,
HarfBuzz, libpng, libjpeg-turbo) and the VitaSDK `ffmpeg`, `lame` and `mpg123` packages.

```sh
git clone --recursive https://github.com/iSQlr/vitanuvio.git
cd vitanuvio
./build.sh            # writes dist/VitaNuvio.vpk
```

If you cloned without `--recursive`, run `git submodule update --init` first.

### Desktop preview

The same interface code builds on macOS and Linux with SDL2, SDL2_ttf and libcurl. It's used for
development and the screenshots above (video playback is a stand-in on desktop).

```sh
cmake -S . -B build-desktop -DASTRO_DESKTOP=ON
cmake --build build-desktop
ASTRO_ASSETS=deps/astro ./build-desktop/vitanuvio
tools/shoot.sh build-desktop out/   # regenerate the screenshots
```

### Tests

The engine (JSON, add-on protocol, storage, sync, stream reader, subtitles, HLS playlists,
AES-128, MPEG-TS demuxing, H.264 and AAC headers), HD video pacing, and transcoding URL/server
helpers have host-side tests; the C tests run with AddressSanitizer and UBSan:

```sh
sh tests/run_tests.sh
```

## Project layout

```
src/            app shell, screens (scr_*.c), image cache, video players (SceAvPlayer, and
                SceAvcdec / SceAudiodec for HLS, DASH and TS)
src/core/       platform-independent engine: add-ons, sync, storage, reader, subtitles,
                HLS / DASH / MPEG-TS media source
src/platform/   networking for the Vita (libcurl + mbedTLS, SceHttp fallback) and desktop (libcurl)
deps/           Astro UI kit and libwebp (git submodules)
sce_sys/        LiveArea assets
tests/          host-side engine tests and fixtures
tools/          screenshot script, test add-on server, logo and start-screen art generators
```

## Support the project

VitaNuvio is free and always will be. If it brings your Vita back to life and you'd like to help,
you can donate on Ko-fi:

<p align="center">
  <a href="https://ko-fi.com/isqlr"><img src="https://img.shields.io/badge/Support_me_on-Ko--fi-FF5E5B?style=for-the-badge&logo=kofi&logoColor=white" alt="Support me on Ko-fi"></a><br>
  <a href="https://ko-fi.com/isqlr">ko-fi.com/isqlr</a>
</p>

Donations help support my family and fund new features, bug fixes and testing on real hardware.
Thank you, every contribution genuinely makes a difference.

Bug reports and ideas are welcome in [Issues](../../issues). Starring the repository helps others
find it too.

## Credits

VitaNuvio stands on the work of many people:

- **[dadcapgamer](https://github.com/dadcapgamer)**: the [Astro](https://github.com/dadcapgamer/astro)
  UI kit that VitaNuvio's interface is built on. Their video player
  [Cutscene](https://github.com/dadcapgamer/Cutscene) supplied key SceAvPlayer findings:
  physically contiguous frame buffers, the NV12 frame layout and the `sceLibcHeapSize` requirement.
  Their apps Mixtape and EmuStation inspired the design.
- **[Nuvio](https://nuvio.tv)**: the app that inspired VitaNuvio. Account sync uses Nuvio's public
  [server API](https://nuvio.tv/docs/server-api).
- **[Stremio](https://www.stremio.com)**: the add-on protocol, and the Cinemeta add-on used for
  catalogs and metadata.
- **[OpenSubtitles](https://www.opensubtitles.org)**: subtitles through the OpenSubtitles v3 add-on.
- **[VitaSDK](https://vitasdk.org)** and its contributors: the toolchain and libraries that make
  Vita homebrew possible.
- **[TheFloW](https://github.com/TheOfficialFloW)**: VitaShell, HENkaku and the Vita homebrew
  scene's foundations.
- **[SDL2](https://www.libsdl.org)** (with the Vita port by its contributors), **SDL2_ttf**,
  **FreeType**, **HarfBuzz**, **libpng**, **libjpeg-turbo** and **zlib**.
- **[libwebp](https://chromium.googlesource.com/webm/libwebp)** by Google: WebP artwork decoding.
- **[curl](https://curl.se)** and **[Mbed TLS](https://www.trustedfirmware.org/projects/mbed-tls/)**: secure connections
  to Nuvio and add-ons on every firmware, plus **[Zstandard](https://facebook.github.io/zstd/)**.
- **[stb_image](https://github.com/nothings/stb)** by Sean Barrett, and
  **[NanoSVG](https://github.com/memononen/nanosvg)** by Mikko Mononen.
- **[QR Code generator library](https://www.nayuki.io/page/qr-code-generator-library)** by Project Nayuki.
- **[Figtree](https://github.com/erikdkennedy/figtree)** typeface by Erik Kennedy, and
  **[Mage Icons](https://mageicons.com)**.

Licences for everything above are listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) and
[deps/astro/THIRD_PARTY_NOTICES.md](https://github.com/dadcapgamer/astro/blob/main/THIRD_PARTY_NOTICES.md),
and they ship inside the VPK.

## Licence

VitaNuvio is released under the [MIT Licence](LICENSE).
