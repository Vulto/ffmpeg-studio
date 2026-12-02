#!/bin/sh
# Regenerates THIRD_PARTY_LICENSES from the vendored sources (third_party/) and licenses/.
# Run after `make deps` / `make raylib` whenever a pinned version changes.
set -eu
cd "$(dirname "$0")/.."
S=third_party/src
out=THIRD_PARTY_LICENSES
{
cat <<'HDR'
Third-party software in ffmpeg-studio
=====================================

ffmpeg-studio's own code is MIT-licensed (see LICENSE).  The binary also contains the
following libraries and assets, all under permissive licences, except FFmpeg, which is LGPL-2.1+
(built without --enable-gpl and without --enable-nonfree).

| Component | Version | Licence | Use |
|---|---|---|---|
HDR
ver() { git -C "$1" describe --tags 2>/dev/null || echo "?"; }
printf '| FFmpeg (libavformat, libavcodec, libavfilter, libswscale, libswresample, libavutil, and the fftools engine as libffmpegcli) | %s | LGPL-2.1-or-later | decoding, encoding, filters, the built-in ffmpeg engine |\n' "$(ver $S/ffmpeg)"
printf '| libwebp (+ libsharpyuv, libwebpmux) | %s | BSD-3-Clause + patent grant | WebP |\n' "$(ver $S/libwebp)"
printf '| libaom | %s | BSD-2-Clause + AOM patent licence 1.0 | AV1 / AVIF encoding |\n' "$(ver $S/aom)"
printf '| dav1d | %s | BSD-2-Clause | AV1 / AVIF decoding |\n' "$(ver $S/dav1d)"
printf '| libjxl (+ highway, brotli, skcms) | %s | BSD-3-Clause + patent grant (highway Apache-2.0/BSD-3, brotli MIT, skcms BSD-3) | JPEG XL |\n' "$(ver $S/libjxl)"
printf '| OpenH264 | %s | BSD-2-Clause | H.264 encoding |\n' "$(ver $S/openh264)"
printf '| zlib | %s | zlib | PNG/TIFF/EXR deflate, HTTP compression |\n' "$(ver $S/zlib)"
printf '| libcurl | %s | curl (MIT-style) | HTTPS for Grok Imagine |\n' "$(ver $S/curl)"
printf '| Mbed TLS | %s | Apache-2.0 (dual-licensed Apache-2.0 OR GPL-2.0-or-later; used under Apache-2.0) | TLS for libcurl |\n' "$(ver $S/mbedtls)"
printf '| ncnn | %s | BSD-3-Clause | neural-network inference (Real-ESRGAN) on Vulkan |\n' "$(ver $S/ncnn)"
printf '| glslang (inside ncnn) | ncnn submodule | BSD-3-Clause / BSD-2 / MIT / Apache-2.0 (the GPL-3 text it carries covers only Bison skeleton code, under the Bison exception) | compiles the GLSL shaders at run time |\n'
printf '| Real-ESRGAN-ncnn-vulkan (realesrgan.cpp + shaders, adapted in src/ai) | 2022-04-24 | MIT | Real-ESRGAN front end |\n'
printf '| rife-ncnn-vulkan (rife.cpp, warp.cpp + shaders, in src/ai) | 20221029 | MIT | RIFE front end |\n'
printf '| RIFE model weights (not embedded; loaded from disk) | | MIT | AI frame interpolation models |\n'
printf '| Real-ESRGAN model weights (not embedded; loaded from disk) | | BSD-3-Clause | AI upscale models |\n'
printf '| raylib (+ GLFW, stb, miniaudio …) | 5.5 | zlib (bundled single-header libs: MIT / public domain / zlib) | window, drawing |\n'
printf '| Inter, IBM Plex Mono | | SIL OFL 1.1 | fonts (embedded) |\n'
printf '| lucide icons | 1.17 | ISC | icons (embedded) |\n'
printf '| Window icon (Nerd Fonts nf-linux-ffmpeg / linux-ffmpeg, U+F384; artwork from Font Logos) | Nerd Fonts 3.5.1 / Font Logos 1.4.0 | Unlicense (Font Logos); Nerd Fonts MIT | window / taskbar icon (embedded PNG) |\n'
printf '| GCC runtime (libstdc++, libgcc, libatomic), linked statically | | GPL-3.0 with the GCC Runtime Library Exception (no obligations on the program) | C++ runtime for libjxl |\n'
cat <<'NOTE'

LGPL (FFmpeg): what it requires when you distribute the binary
---------------------------------------------------------------
* Say that the program uses FFmpeg under the LGPL-2.1+ and include the licence text (below).
* Offer the FFmpeg source you built (the pinned tag and the configure line in tools/build-deps.sh).
* Let users relink the program against a modified FFmpeg. With static linking, that means providing
  ffmpeg-studio's object files (or its source, which is MIT anyway) so a user can relink:
  `make deps` with their FFmpeg, then `make`.  Shipping the source satisfies this.
* It does NOT require ffmpeg-studio itself to be LGPL or GPL, and selling the program is allowed.

Patents (not copyright)
-----------------------
AV1 (libaom/dav1d), WebP and JPEG XL come with royalty-free patent grants.  H.264 is covered by a
patent pool: Cisco pays the royalties only for its own prebuilt OpenH264 binaries, not for OpenH264
compiled from source.  For commercial distribution, prefer AV1/VP9/WebM outputs, or check H.264
licensing for your market.  AAC (FFmpeg's native encoder) is similar.

NOTE
emit() { printf '\n\n==================== %s ====================\n\n' "$1"; cat "$2"; }
emit "FFmpeg — LGPL-2.1" $S/ffmpeg/COPYING.LGPLv2.1
emit "libwebp — licence" $S/libwebp/COPYING;  emit "libwebp — patents" $S/libwebp/PATENTS
emit "libaom — licence" $S/aom/LICENSE;       emit "libaom — patents" $S/aom/PATENTS
emit "dav1d" $S/dav1d/COPYING
emit "libjxl — licence" $S/libjxl/LICENSE;    emit "libjxl — patents" $S/libjxl/PATENTS
emit "highway" $S/libjxl/third_party/highway/LICENSE-BSD3
emit "brotli" $S/libjxl/third_party/brotli/LICENSE
emit "skcms" $S/libjxl/third_party/skcms/LICENSE
emit "OpenH264" $S/openh264/LICENSE
emit "zlib" $S/zlib/LICENSE
emit "libcurl" $S/curl/COPYING
emit "Mbed TLS (Apache-2.0)" $S/mbedtls/LICENSE
emit "ncnn (+ third-party notices)" $S/ncnn/LICENSE.txt
emit "glslang" $S/ncnn/glslang/LICENSE.txt
emit "Real-ESRGAN-ncnn-vulkan" $S/realesrgan-ncnn/LICENSE
emit "rife-ncnn-vulkan" $S/rife-ncnn/LICENSE
emit "raylib" third_party/raylib/LICENSE
emit "GLFW (inside raylib)" third_party/raylib/src/external/glfw/LICENSE.md
emit "Inter" licenses/Inter-OFL.txt
emit "IBM Plex Mono" licenses/IBMPlexMono-OFL.txt
emit "lucide" licenses/lucide-ISC.txt
emit "Font Logos (window icon, Unlicense)" licenses/font-logos-Unlicense.txt
} > $out
echo "wrote $out ($(wc -l < $out) lines)"
