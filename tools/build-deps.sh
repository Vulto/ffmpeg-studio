#!/bin/sh
# Builds every library ffmpeg-studio links, statically, from pinned upstream tags, into
# third_party/deps/prefix.  Only permissive licences (see THIRD_PARTY_LICENSES); FFmpeg is LGPL-only
# (no --enable-gpl, no --enable-nonfree).  Resumable: each finished step leaves a .stamp; re-running
# skips it.  Delete third_party/deps/stamps/<name>.stamp to rebuild one library.
#   usage: tools/build-deps.sh [step...]     steps: zlib webp aom dav1d jxl openh264 ffmpeg mbedtls curl ncnn esrgan_src rife_src (default: all)
set -eu
cd "$(dirname "$0")/.."
TP=$(pwd)/third_party
SRC=$TP/src
P=$TP/deps/prefix
ST=$TP/deps/stamps
mkdir -p "$SRC" "$P" "$ST"
J=${JOBS:-$(nproc)}
export PKG_CONFIG_PATH="$P/lib/pkgconfig:$P/lib64/pkgconfig"
export PKG_CONFIG_LIBDIR="$P/lib/pkgconfig:$P/lib64/pkgconfig"   # never pick a system copy by accident
export CFLAGS="-O2 -pipe -fPIC" CXXFLAGS="-O2 -pipe -fPIC"
CM="-G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=$P -DCMAKE_INSTALL_LIBDIR=lib -DBUILD_SHARED_LIBS=OFF -DCMAKE_POSITION_INDEPENDENT_CODE=ON"

# name  tag  url
ZLIB_TAG=v1.3.1;      ZLIB_URL=https://github.com/madler/zlib.git
WEBP_TAG=v1.6.0;      WEBP_URL=https://chromium.googlesource.com/webm/libwebp
AOM_TAG=v3.12.1;      AOM_URL=https://aomedia.googlesource.com/aom
DAV1D_TAG=1.5.1;      DAV1D_URL=https://code.videolan.org/videolan/dav1d.git
JXL_TAG=v0.11.1;      JXL_URL=https://github.com/libjxl/libjxl.git
OH264_TAG=v2.6.0;     OH264_URL=https://github.com/cisco/openh264.git
FFMPEG_TAG=n8.1.3;    FFMPEG_URL=https://github.com/FFmpeg/FFmpeg.git
MBEDTLS_TAG=v3.6.8;   MBEDTLS_URL=https://github.com/Mbed-TLS/mbedtls.git
CURL_TAG=curl-8_23_0; CURL_URL=https://github.com/curl/curl.git
NCNN_TAG=20261020;    NCNN_URL=https://github.com/Tencent/ncnn.git
RIFE_TAG=20221029;    RIFE_URL=https://github.com/nihui/rife-ncnn-vulkan.git           # source of src/ai rife (licence, shaders)
ESR_TAG=v0.2.0;       ESR_URL=https://github.com/xinntao/Real-ESRGAN-ncnn-vulkan.git   # source of src/ai (licence text, shaders)

fetch() {  # dir tag url [--recursive]
    if [ ! -d "$SRC/$1/.git" ]; then
        rm -rf "$SRC/$1"
        git -c advice.detachedHead=false clone --depth 1 --branch "$2" ${4:-} "$3" "$SRC/$1"
    fi
}
done_() { [ -f "$ST/$1.stamp" ]; }
mark() { date > "$ST/$1.stamp"; echo "=== $1 done"; }

b_zlib() {
    fetch zlib $ZLIB_TAG $ZLIB_URL
    cd "$SRC/zlib" && ./configure --static --prefix="$P" && make -j"$J" && make install
}
b_webp() {
    fetch libwebp $WEBP_TAG $WEBP_URL
    cmake -S "$SRC/libwebp" -B "$SRC/libwebp/b" $CM -DWEBP_BUILD_ANIM_UTILS=OFF -DWEBP_BUILD_CWEBP=OFF \
        -DWEBP_BUILD_DWEBP=OFF -DWEBP_BUILD_GIF2WEBP=OFF -DWEBP_BUILD_IMG2WEBP=OFF -DWEBP_BUILD_VWEBP=OFF \
        -DWEBP_BUILD_WEBPINFO=OFF -DWEBP_BUILD_WEBPMUX=OFF -DWEBP_BUILD_EXTRAS=OFF -DWEBP_BUILD_LIBWEBPMUX=ON
    cmake --build "$SRC/libwebp/b" -j"$J" && cmake --install "$SRC/libwebp/b"
}
b_aom() {   # encoder only: dav1d decodes AV1
    fetch aom $AOM_TAG $AOM_URL
    cmake -S "$SRC/aom" -B "$SRC/aom/b" $CM -DENABLE_DOCS=0 -DENABLE_EXAMPLES=0 -DENABLE_TESTS=0 \
        -DENABLE_TOOLS=0 -DENABLE_TESTDATA=0 -DCONFIG_AV1_DECODER=0
    cmake --build "$SRC/aom/b" -j"$J" && cmake --install "$SRC/aom/b"
}
b_dav1d() {
    fetch dav1d $DAV1D_TAG $DAV1D_URL
    rm -rf "$SRC/dav1d/b"
    meson setup "$SRC/dav1d/b" "$SRC/dav1d" --prefix="$P" --libdir=lib --buildtype=release \
        --default-library=static -Denable_tools=false -Denable_tests=false -Denable_examples=false
    ninja -C "$SRC/dav1d/b" -j"$J" && ninja -C "$SRC/dav1d/b" install
}
b_jxl() {
    fetch libjxl $JXL_TAG $JXL_URL
    git -C "$SRC/libjxl" submodule update --init --depth 1 third_party/highway third_party/brotli third_party/skcms
    cmake -S "$SRC/libjxl" -B "$SRC/libjxl/b" $CM -DBUILD_TESTING=OFF -DJPEGXL_ENABLE_TOOLS=OFF \
        -DJPEGXL_ENABLE_JPEGLI=OFF -DJPEGXL_ENABLE_DOXYGEN=OFF -DJPEGXL_ENABLE_MANPAGES=OFF \
        -DJPEGXL_ENABLE_BENCHMARK=OFF -DJPEGXL_ENABLE_EXAMPLES=OFF -DJPEGXL_ENABLE_SJPEG=OFF \
        -DJPEGXL_ENABLE_OPENEXR=OFF -DJPEGXL_ENABLE_SKCMS=ON -DJPEGXL_BUNDLE_LIBPNG=OFF \
        -DJPEGXL_ENABLE_JNI=OFF -DJPEGXL_ENABLE_VIEWERS=OFF -DJPEGXL_ENABLE_PLUGINS=OFF \
        -DJPEGXL_FORCE_SYSTEM_BROTLI=OFF -DJPEGXL_FORCE_SYSTEM_HWY=OFF -DJPEGXL_STATIC=OFF \
        -DJPEGXL_ENABLE_TRANSCODE_JPEG=ON -DJPEGXL_ENABLE_BOXES=ON
    cmake --build "$SRC/libjxl/b" -j"$J" && cmake --install "$SRC/libjxl/b"
}
b_openh264() {
    fetch openh264 $OH264_TAG $OH264_URL
    cd "$SRC/openh264" && make -j"$J" PREFIX="$P" install-static
}
b_ffmpeg() {
    fetch ffmpeg $FFMPEG_TAG $FFMPEG_URL
    cd "$SRC/ffmpeg"
    [ -f ffbuild/config.mak ] && make distclean >/dev/null 2>&1 || true
    ./configure --prefix="$P" --pkg-config-flags=--static \
        --extra-cflags="-I$P/include" --extra-ldflags="-L$P/lib" --extra-libs="-lstdc++ -lm -lpthread" \
        --enable-static --disable-shared --enable-pic \
        --disable-ffprobe --disable-ffplay --enable-ffmpeg --disable-doc --disable-network --disable-autodetect \
        --disable-devices --disable-avdevice --disable-hwaccels \
        --enable-pthreads --enable-zlib \
        --enable-libwebp --enable-libaom --enable-libdav1d --enable-libjxl --enable-libopenh264 \
        --disable-decoder=libaom_av1   # libaom is built encoder-only; dav1d decodes AV1
    grep -q "^CONFIG_GPL=yes" ffbuild/config.mak && { echo "refusing: GPL got enabled"; exit 1; }
    grep -q "^CONFIG_NONFREE=yes" ffbuild/config.mak && { echo "refusing: nonfree got enabled"; exit 1; }
    make -j"$J" && make install
    # the ffmpeg command-line engine (fftools, LGPL) as a library: ffmpeg-studio runs it inside its own
    # binary (`ffmpeg-studio --ffmpeg …`), so the video tools need no external ffmpeg program
    rm -rf ffs-cli && mkdir ffs-cli
    for o in $(find fftools -name '*.o'); do cp "$o" "ffs-cli/$(echo "$o" | tr / _)"; done
    objcopy --redefine-sym main=ffs_ffmpeg_main ffs-cli/fftools_ffmpeg.o
    rm -f "$P/lib/libffmpegcli.a" && ar rcs "$P/lib/libffmpegcli.a" ffs-cli/*.o
    rm -f "$P/bin/ffmpeg"
}

b_mbedtls() {   # TLS 1.2/1.3 for libcurl (Apache-2.0)
    fetch mbedtls $MBEDTLS_TAG $MBEDTLS_URL --recursive
    cd "$SRC/mbedtls" && rm -rf b && cmake -S . -B b $CM -DENABLE_TESTING=OFF -DENABLE_PROGRAMS=OFF \
        -DUSE_SHARED_MBEDTLS_LIBRARY=OFF -DUSE_STATIC_MBEDTLS_LIBRARY=ON -DMBEDTLS_FATAL_WARNINGS=OFF \
        && cmake --build b -j"$J" && cmake --install b
}

b_curl() {      # libcurl, HTTP(S) only, for Grok Imagine (curl licence, MIT-style); no curl program
    fetch curl $CURL_TAG $CURL_URL
    cd "$SRC/curl" && rm -rf b && cmake -S . -B b $CM -DBUILD_CURL_EXE=OFF -DBUILD_STATIC_LIBS=ON \
        -DHTTP_ONLY=ON -DCURL_USE_MBEDTLS=ON -DCURL_USE_OPENSSL=OFF -DCURL_USE_LIBPSL=OFF -DUSE_LIBIDN2=OFF \
        -DCURL_USE_LIBSSH2=OFF -DCURL_BROTLI=OFF -DCURL_ZSTD=OFF -DUSE_NGHTTP2=OFF -DCURL_DISABLE_LDAP=ON \
        -DCURL_CA_BUNDLE=none -DCURL_CA_PATH=none -DBUILD_TESTING=OFF -DBUILD_LIBCURL_DOCS=OFF \
        -DBUILD_MISC_DOCS=OFF -DENABLE_CURL_MANUAL=OFF -DCURL_ZLIB=ON -DZLIB_ROOT="$P" -DMBEDTLS_ROOT_DIR="$P" \
        -DCMAKE_PREFIX_PATH="$P" \
        && cmake --build b -j"$J" && cmake --install b
}

b_ncnn() {      # neural-network inference for Real-ESRGAN / RIFE (BSD-3); Vulkan is loaded at runtime (simplevk).
                # GPU-only use: no per-CPU kernel variants, int8/bf16 or pixel helpers (29 MB → 7.6 MB lib)
    fetch ncnn $NCNN_TAG $NCNN_URL
    cd "$SRC/ncnn" && git submodule update --init --depth 1 glslang
    rm -rf b && cmake -S . -B b $CM -DNCNN_VULKAN=ON -DNCNN_SIMPLEVK=ON -DNCNN_SYSTEM_GLSLANG=OFF \
        -DNCNN_BUILD_TOOLS=OFF -DNCNN_BUILD_EXAMPLES=OFF -DNCNN_BUILD_BENCHMARK=OFF -DNCNN_BUILD_TESTS=OFF \
        -DNCNN_PYTHON=OFF -DNCNN_SHARED_LIB=OFF -DNCNN_OPENMP=OFF -DNCNN_INSTALL_SDK=ON -DNCNN_C_API=OFF \
        -DNCNN_RUNTIME_CPU=OFF -DNCNN_AVX=OFF -DNCNN_INT8=OFF -DNCNN_BF16=OFF -DNCNN_WEIGHT_QUANT=OFF \
        -DNCNN_PIXEL_ROTATE=OFF -DNCNN_PIXEL_AFFINE=OFF -DNCNN_PIXEL_DRAWING=OFF \
        && cmake --build b -j"$J" && cmake --install b
}

b_rife_src() {     # fetch only, like esrgan_src
    fetch rife-ncnn $RIFE_TAG $RIFE_URL
}

b_esrgan_src() {   # nothing to build: src/ai carries the adapted code; kept for THIRD_PARTY_LICENSES and gen-ai-shaders
    fetch realesrgan-ncnn $ESR_TAG $ESR_URL
}

STEPS=${*:-zlib webp aom dav1d jxl openh264 ffmpeg mbedtls curl ncnn esrgan_src rife_src}
for s in $STEPS; do
    if done_ "$s"; then echo "=== $s already built (stamp)"; continue; fi
    echo "=== building $s"
    ( b_$s ) && mark "$s"
done
# relocatable: .pc files refer to their own folder, so the prefix can be copied to another machine
sed -i "s|$P|\${pcfiledir}/../..|g" "$P"/lib/pkgconfig/*.pc
echo "all done: $P"
