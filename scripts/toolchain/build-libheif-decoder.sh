#!/usr/bin/env bash
set -euo pipefail

# Build decoder-only libheif (libde265 + dav1d only; zero video/image encoders)
# into .tools/libheif-decoder/ using the project-isolated MSYS2 UCRT64 toolchain.
root=$(cd "$(dirname "$0")/../.." && pwd)
export PATH="/ucrt64/bin:/usr/bin:$(cygpath -u "$SYSTEMROOT")/System32:$(cygpath -u "$SYSTEMROOT")"

build_root="$root/build/libheif-decoder"
src_stage="$build_root/src"
out_prefix="$root/.tools/libheif-decoder"
src_pkg=$(ls "$root"/.tools/downloads/mingw-w64-libheif-*.src.tar.zst 2>/dev/null | head -n 1 || true)

if [[ -z "$src_pkg" || ! -f "$src_pkg" ]]; then
    echo "Missing libheif source archive under .tools/downloads/" >&2
    exit 1
fi

rm -rf "$build_root" "$out_prefix"
mkdir -p "$src_stage" "$out_prefix"

bsdtar -xf "$src_pkg" -C "$src_stage"
inner_tar=$(find "$src_stage" -maxdepth 2 -name 'libheif-*.tar.*' | head -n 1)
if [[ -z "$inner_tar" ]]; then
    echo "Cannot locate upstream libheif tarball inside $src_pkg" >&2
    exit 1
fi
bsdtar -xf "$inner_tar" -C "$src_stage"
heif_src=$(find "$src_stage" -maxdepth 1 -type d -name 'libheif-*' | head -n 1)

cmake -S "$heif_src" -B "$build_root/build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$out_prefix" \
    -DBUILD_SHARED_LIBS=ON \
    -DBUILD_TESTING=OFF \
    -DWITH_EXAMPLES=OFF \
    -DWITH_GDK_PIXBUF=OFF \
    -DENABLE_PLUGIN_LOADING=OFF \
    -DWITH_LIBDE265=ON \
    -DWITH_DAV1D=ON \
    -DWITH_X264=OFF \
    -DWITH_X265=OFF \
    -DWITH_AOM_ENCODER=OFF \
    -DWITH_AOM_DECODER=OFF \
    -DWITH_SvtEnc=OFF \
    -DWITH_RAV1E=OFF \
    -DWITH_OpenH264_DECODER=OFF \
    -DWITH_KVAZAAR=OFF \
    -DWITH_JPEG_DECODER=OFF \
    -DWITH_JPEG_ENCODER=OFF \
    -DWITH_OpenJPEG_DECODER=OFF \
    -DWITH_OpenJPEG_ENCODER=OFF \
    -DWITH_OPENJPH_ENCODER=OFF \
    -DWITH_VVDEC=OFF \
    -DWITH_VVENC=OFF \
    -DWITH_FFMPEG_DECODER=OFF \
    -DWITH_UNCOMPRESSED_CODEC=OFF \
    -DWITH_LIBSHARPYUV=OFF \
    -DWITH_HEADER_COMPRESSION=OFF

cmake --build "$build_root/build" --target install --parallel
strip --strip-unneeded "$out_prefix/bin/libheif.dll"

echo "=== libheif.dll PE imports ==="
imports=$(objdump -p "$out_prefix/bin/libheif.dll" | awk '/DLL Name:/ { print $3 }')
echo "$imports"

# Hard gate: verify zero forbidden encoder/crypto DLLs in libheif.dll
if echo "$imports" | grep -iE 'x264|x265|aom|svtav1|rav1e|openh264|cryptopp|kvazaar|openjp|brotli'; then
    echo "ERROR: Forbidden dependency leaked into libheif.dll!" >&2
    exit 1
fi

cp -f "$heif_src/COPYING" "$out_prefix/COPYING"
ls -lh "$out_prefix/bin/libheif.dll"
