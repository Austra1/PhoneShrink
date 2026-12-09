#!/usr/bin/env bash
set -euo pipefail

# Build upstream unpatched FFmpeg 9.1 as shared libraries (+ ffmpeg, ffprobe, ffplay)
# into .tools/ffmpeg-shared/ using the project-isolated MSYS2 UCRT64 toolchain.
root=$(cd "$(dirname "$0")/../.." && pwd)
export PATH="/ucrt64/bin:/usr/bin:$(cygpath -u "$SYSTEMROOT")/System32:$(cygpath -u "$SYSTEMROOT")"

build_root="$root/build/ffmpeg-shared"
src_dir="$build_root/src/ffmpeg-9.1"
vpl_build="$build_root/vpl-build"
vpl_prefix="$build_root/vpl-prefix"
nv_prefix="$build_root/nv-prefix"
amf_headers="$build_root/amf-headers"
ff_build="$build_root/ffmpeg-build"
ff_stage="$build_root/ffmpeg-stage"
out_prefix="$root/.tools/ffmpeg-shared"

ffmpeg_tar="$root/.tools/downloads/ffmpeg-9.1.tar.xz"
nv_src="$root/.tools/src/nv-codec-headers-n12.2.72.0"
vpl_src="$root/.tools/src/libvpl-2.17.0"
amf_src="$root/.tools/src/AMF-1.5.3"
sdl_prefix="$root/.tools/src/stage03-sdl2/ucrt64"

if [[ ! -f "$ffmpeg_tar" ]]; then
    echo "Missing upstream FFmpeg archive: $ffmpeg_tar" >&2
    exit 1
fi

rm -rf "$ff_build" "$ff_stage" "$out_prefix"
mkdir -p "$build_root/src" "$ff_build" "$ff_stage" "$out_prefix"

# Always extract fresh unpatched upstream FFmpeg sources (zero private patches).
rm -rf "$src_dir"
tar -xf "$ffmpeg_tar" -C "$build_root/src"

# 1. Install nv-codec-headers into build-local prefix
make -C "$nv_src" PREFIX="$nv_prefix" install

# 2. Stage AMF public headers
rm -rf "$amf_headers"
mkdir -p "$amf_headers/AMF"
cp -r "$amf_src/amf/public/include/." "$amf_headers/AMF/"

# 3. Build static oneVPL (libvpl) dispatcher into build-local prefix
if [[ ! -f "$vpl_prefix/lib/pkgconfig/vpl.pc" ]]; then
    rm -rf "$vpl_build" "$vpl_prefix"
    cmake -S "$vpl_src" -B "$vpl_build" -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX="$vpl_prefix" \
        -DCMAKE_CXX_FLAGS="-include windows.h" \
        -DBUILD_SHARED_LIBS=OFF \
        -DBUILD_EXPERIMENTAL=OFF \
        -DBUILD_EXAMPLES=OFF \
        -DINSTALL_EXAMPLES=OFF \
        -DBUILD_TESTS=OFF
    cmake --build "$vpl_build" --target install --parallel
fi

export PKG_CONFIG_PATH="$nv_prefix/lib/pkgconfig:$vpl_prefix/lib/pkgconfig:$sdl_prefix/lib/pkgconfig"
pkg-config --define-prefix --modversion ffnvcodec vpl x264 dav1d sdl2

cd "$src_dir"
./configure \
    --prefix=/ffmpeg \
    --cc=gcc --cxx=g++ --arch=x86_64 --target-os=mingw32 \
    --pkg-config-flags=--define-prefix \
    --enable-shared --disable-static \
    --disable-network --disable-autodetect --disable-doc --disable-debug \
    --enable-zlib --enable-bzlib --enable-iconv \
    --enable-gpl --enable-libx264 --enable-libdav1d \
    --enable-ffnvcodec --enable-nvenc --enable-nvdec --enable-cuvid \
    --enable-amf --enable-libvpl --enable-d3d11va \
    --enable-sdl2 --enable-ffplay \
    "--extra-cflags=-I../../amf-headers" \
    "--extra-libs=-lstdc++ -liconv"

jobs=$(nproc 2>/dev/null || echo 8)
make -j"$jobs"
make install DESTDIR="$ff_stage"
cp -a "$ff_stage/ffmpeg/." "$out_prefix/"

# Stage libvpl licensing texts into .tools/ffmpeg-shared/ so release packaging
# does not depend on build/ remaining present.
mkdir -p "$out_prefix/libvpl-licenses"
cp -f "$vpl_prefix/share/vpl/licensing/license.txt" "$out_prefix/libvpl-licenses/license.txt"
cp -f "$vpl_prefix/share/vpl/licensing/third-party-programs.txt" "$out_prefix/libvpl-licenses/third-party-programs.txt"

# Strip installed binaries and DLLs to minimize footprint.
strip --strip-unneeded "$out_prefix/bin/"*.exe "$out_prefix/bin/"*.dll

# Stage SDL2 + non-system runtime DLLs into bin/ so dev/CTest runs are self-contained.
cp -f "$sdl_prefix/bin/SDL2.dll" "$out_prefix/bin/SDL2.dll"
cp -f "$sdl_prefix/share/licenses/SDL2/LICENSE.txt" "$out_prefix/SDL2-LICENSE.txt"

collect() {
    local pe="$1" dll
    while read -r dll; do
        [[ -z "$dll" ]] && continue
        if [[ -f "$out_prefix/bin/$dll" ]]; then
            continue
        fi
        if [[ -f "/ucrt64/bin/$dll" ]]; then
            cp "/ucrt64/bin/$dll" "$out_prefix/bin/$dll"
            collect "$out_prefix/bin/$dll"
        fi
    done < <(objdump -p "$pe" | awk '/DLL Name:/ { print $3 }')
}

for pe in "$out_prefix/bin/"*.exe "$out_prefix/bin/"*.dll; do
    collect "$pe"
done

# Save sanitized build config for corresponding-source packaging.
mkdir -p "$out_prefix/build-config"
win_root=$(cygpath -m "$root")
for f in config.h config_components.h ffbuild/config.mak; do
    base=$(basename "$f")
    sed -e "s|$root|<SOURCE_ROOT>|g" -e "s|$win_root|<SOURCE_ROOT>|g" \
        "$src_dir/$f" > "$out_prefix/build-config/$base"
done

ls -lh "$out_prefix/bin"
