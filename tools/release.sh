#!/bin/sh
# `make release`: the portable single-file build. Builds every dependency and the app inside a
# manylinux_2_28 container (AlmaLinux 8: glibc 2.28, GCC 14 from gcc-toolset), so the result runs on any
# x86-64 Linux with glibc >= 2.28 (2018+: Debian 10, Ubuntu 18.10/20.04, RHEL/Alma/Rocky 8, Fedora 29, Arch …).
# Output: release/ffmpeg-studio-<version>-linux-x86_64 (stripped) + .sha256.
#   RELEASE_RUNTIME="podman" | "docker" | "sudo podman" …   (default: podman, else docker)
#   RELEASE_IMAGE=quay.io/pypa/manylinux_2_28_x86_64        RELEASE_CACHE=release-cache (deps built in the container; resumable)
#   TERMINAL=1 for the build with the terminal panel.
# Nothing outside native/release and native/release-cache is written (the host's build/ and third_party/ stay as they are).
set -eu
cd "$(dirname "$0")/.."
if [ "${FFS_IN_RELEASE_CONTAINER:-}" != 1 ]; then
    NATIVE=$(pwd)
    IMAGE=${RELEASE_IMAGE:-quay.io/pypa/manylinux_2_28_x86_64}
    RT=${RELEASE_RUNTIME:-$(command -v podman >/dev/null 2>&1 && echo podman || echo docker)}
    CACHE=${RELEASE_CACHE:-$NATIVE/release-cache}
    VER=$(git describe --tags --always --dirty 2>/dev/null || date +%Y%m%d)
    mkdir -p "$NATIVE/release" "$CACHE"
    echo "release $VER: building in $IMAGE ($RT); deps cache $CACHE"
    $RT run --rm --network=host -e FFS_IN_RELEASE_CONTAINER=1 -e VER="$VER" -e TERMINAL="${TERMINAL:-0}" \
        -e JOBS="${JOBS:-}" -e HOST_UID="$(id -u)" -e HOST_GID="$(id -g)" \
        -v "$NATIVE:/src:ro" -v "$CACHE:/cache" -v "$NATIVE/release:/out" "$IMAGE" sh /src/tools/release.sh
    sfx=$([ "${TERMINAL:-0}" = 1 ] && echo -terminal || true)
    f=release/ffmpeg-studio-$VER$sfx-linux-x86_64
    (cd release && sha256sum -c "${f##*/}.sha256")
    ls -l "$f"
    exit 0
fi

# ---------------------------------------------------------------- inside the container
J=${JOBS:-$(nproc)}
log=/cache/release-$(date +%Y%m%d-%H%M%S).log
echo "container: $(ldd --version | head -1), $(gcc --version | head -1); log $log"
{
dnf install -y -q epel-release >/dev/null 2>&1 || true
dnf install -y -q nasm libX11-devel libXrandr-devel libXinerama-devel libXcursor-devel libXi-devel \
    mesa-libGL-devel >/dev/null
PY=$(ls -d /opt/python/cp312-*/bin | head -1)
[ -x /cache/tools/bin/meson ] || "$PY/python3" -m venv /cache/tools
/cache/tools/bin/pip install -q meson ninja
export PATH=/cache/tools/bin:$PATH
W=/cache/work
mkdir -p "$W"
# the app's sources (no build output, no host deps); third_party lives on in the cache
(cd /src && tar cf - --exclude=./build --exclude=./third_party --exclude=./release --exclude=./release-cache \
    --exclude=./ffmpeg-studio --exclude=.git .) | (cd "$W" && tar xf -)
cd "$W"
[ -f third_party/raylib/src/libraylib.a ] || make raylib
JOBS=$J tools/build-deps.sh
rm -rf build ffmpeg-studio
make -j"$J" TERMINAL="$TERMINAL"
} > "$log" 2>&1 || { tail -40 "$log"; exit 1; }
cd /cache/work
sfx=$([ "$TERMINAL" = 1 ] && echo -terminal || true)
name=ffmpeg-studio-$VER$sfx-linux-x86_64
strip -o "/out/$name" ffmpeg-studio
# every versioned glibc symbol must be <= 2.28
max=$(objdump -T "/out/$name" | grep -o 'GLIBC_[0-9.]*' | sort -uV | tail -1)
echo "highest glibc symbol version: $max"
[ "$(printf '%s\nGLIBC_2.28\n' "$max" | sort -V | tail -1)" = GLIBC_2.28 ] || { echo "needs $max > 2.28"; exit 1; }
echo "needed libraries: $(objdump -p "/out/$name" | awk '/NEEDED/{printf "%s ", $2}')"
(cd /out && sha256sum "$name" > "$name.sha256")
chown -R "$HOST_UID:$HOST_GID" /out /cache 2>/dev/null || true
echo "built /out/$name ($(stat -c %s "/out/$name") bytes)"
