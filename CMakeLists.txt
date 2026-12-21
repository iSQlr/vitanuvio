# VitaNuvio - Stremio-compatible streaming client for the PS Vita, on the Astro UI kit.
#
#   First:    git submodule update --init
#   Vita:     ./build.sh                       (needs VITASDK; output dist/VitaNuvio.vpk)
#   Desktop:  cmake -S . -B build-desktop -DASTRO_DESKTOP=ON && cmake --build build-desktop
#             (preview + screenshots; needs SDL2, SDL2_ttf and libcurl)
cmake_minimum_required(VERSION 3.16)

option(ASTRO_DESKTOP "Desktop preview build" OFF)
set(ASTRO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/deps/astro" CACHE PATH "Astro UI kit (git submodule)")

if(NOT ASTRO_DESKTOP AND NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  if(DEFINED ENV{VITASDK})
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "toolchain file")
  else()
    message(FATAL_ERROR "Set VITASDK, or configure with -DASTRO_DESKTOP=ON.")
  endif()
endif()

project(VitaNuvio C ASM)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_EXTENSIONS ON)
set(ASTRO_GALLERY OFF CACHE BOOL "" FORCE)
add_subdirectory(${ASTRO_DIR} astro)

# WebP decoder (libwebp, BSD): poster services often only have WebP art
set(WEBP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/deps/libwebp" CACHE PATH "libwebp source (git submodule)")
file(GLOB WEBP_SRC ${WEBP_DIR}/src/dec/*.c ${WEBP_DIR}/src/dsp/*.c ${WEBP_DIR}/src/utils/*.c)
add_library(webpdec STATIC ${WEBP_SRC})
target_include_directories(webpdec PUBLIC ${WEBP_DIR} ${WEBP_DIR}/src)
target_compile_options(webpdec PRIVATE -O2 -w)

set(VN_SRC
  src/main.c src/shell.c src/registry.c src/images.c src/player.c src/account.c
  src/scr_main.c src/scr_movietv.c src/scr_details.c src/scr_streams.c src/scr_player.c
  src/core/common.c src/core/json.c src/core/addon.c src/core/store.c src/core/jobs.c
  src/core/sync.c src/core/reader.c src/core/audio_boost.c src/core/subs.c src/core/collections.c
  src/core/hls.c src/core/aes128.c src/core/ts.c src/core/es.c src/core/media.c src/core/dash.c src/core/xml.c src/core/fmp4.c src/core/transcode.c src/player_es.c
  src/scr_settings.c src/provider_anizone.c src/provider_moviebox.c src/scr_live.c src/scr_folder.c src/update.c src/scr_profiles.c
  ${CMAKE_CURRENT_SOURCE_DIR}/deps/qrcodegen/c/qrcodegen.c)

if(ASTRO_DESKTOP)
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(CURL REQUIRED IMPORTED_TARGET libcurl)
  add_executable(vitanuvio ${VN_SRC} src/platform/net_desktop.c)
  target_include_directories(vitanuvio PRIVATE src src/core deps/qrcodegen/c)
  target_compile_definitions(vitanuvio PRIVATE DATA_DIR="./vn-data")
  target_compile_options(vitanuvio PRIVATE -O1 -g -Wall -Wno-unused-parameter -Wno-missing-field-initializers)
  target_link_libraries(vitanuvio astro webpdec PkgConfig::CURL pthread)
  return()
endif()

include("$ENV{VITASDK}/share/vita.cmake" REQUIRED)
# as Cutscene: keep sceLibcHeapSize in the binary so the loader sees it
set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -Wl,--defsym,__sce_headroom=0x2000 -Wl,--undefined=sceLibcHeapSize")

add_executable(vitanuvio ${VN_SRC} src/platform/net_vita.c src/core/setjmp_compat.S)
target_include_directories(vitanuvio PRIVATE src src/core deps/qrcodegen/c)
target_compile_options(vitanuvio PRIVATE -O2 -Wall -Wno-unused-parameter -Wno-missing-field-initializers -Wno-format-truncation -fsigned-char)
# setjmp_compat.S must win over newlib's setjmp (old prebuilt libs use a 92-byte jmp_buf)
# libcurl + mbedTLS (vdpm install curl-mbedtls): modern TLS the system's SceSsl lacks on some firmware
target_compile_definitions(vitanuvio PRIVATE CURL_STATICLIB)
target_link_libraries(vitanuvio curl mbedtls mbedx509 mbedcrypto zstd z astro webpdec
  avcodec swresample avutil mp3lame mpg123
  SceAvPlayer_stub SceHttp_stub SceSsl_stub SceNet_stub SceNetCtl_stub SceLibKernel_stub SceAVConfig_stub SceRegistryMgr_stub
  SceVideodec_stub SceCodecEngine_stub SceKernelDmacMgr_stub SceAudiodec_stub SceAudio_stub SceSysmodule_stub)   # pthread comes with astro (-pthread)
vita_create_self(eboot.bin vitanuvio)

set(VPK_FILES
  ${CMAKE_CURRENT_SOURCE_DIR}/sce_sys/icon0.png sce_sys/icon0.png
  ${CMAKE_CURRENT_SOURCE_DIR}/sce_sys/livearea/contents/bg.png sce_sys/livearea/contents/bg.png
  ${CMAKE_CURRENT_SOURCE_DIR}/sce_sys/livearea/contents/startup.png sce_sys/livearea/contents/startup.png
  ${CMAKE_CURRENT_SOURCE_DIR}/sce_sys/livearea/contents/template.xml sce_sys/livearea/contents/template.xml)
astro_add_assets(VPK_FILES)
list(APPEND VPK_FILES
  ${CMAKE_CURRENT_SOURCE_DIR}/assets/cacert.pem assets/cacert.pem
  ${CMAKE_CURRENT_SOURCE_DIR}/assets/CA-BUNDLE-NOTICE.txt assets/CA-BUNDLE-NOTICE.txt
  ${CMAKE_CURRENT_SOURCE_DIR}/LICENSE assets/LICENSE-VitaNuvio.txt
  ${CMAKE_CURRENT_SOURCE_DIR}/THIRD_PARTY_NOTICES.md assets/THIRD_PARTY_NOTICES-VitaNuvio.md
  ${WEBP_DIR}/COPYING assets/LICENSE-libwebp.txt)
astro_create_vpk(VitaNuvio.vpk VNUV00001 VitaNuvio 01.07 eboot.bin ${VPK_FILES})
