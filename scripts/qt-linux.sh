#!/bin/bash
# Qt for the Linux package, static: synthgui links it in, so the package carries no Qt libraries and loads no ICU (whose
# version changes with every Ubuntu release, which is what kept the 24.04 package from starting on 26.04).
#
#   scripts/qt-linux.sh            builds Qt QT_VER's qtbase into build-deps/qt6 (once; about 15 minutes)
#
# Widgets is all synthgui uses. Bundled: PCRE2, HarfBuzz, libpng, zlib, double-conversion, md4c, libb2. Left out: ICU,
# GLib, OpenGL, D-Bus, SQL, network, printing, JPEG. The xcb platform plugin is linked in statically too; what it loads
# from the system -- libxcb and its extensions, libX11, libxkbcommon, fontconfig and FreeType -- every Linux desktop has,
# under the same names for many years. Needs the -dev packages of those (README.md lists them).
set -euo pipefail
cd "$(dirname "$0")/.."
QT_VER=6.10.2
QT_SHA=aeb78d29291a2b5fd53cb55950f8f5065b4978c25fb1d77f627d695ab9adf21e
mkdir -p build-deps
out=$(realpath build-deps)   # Qt will not build under a path with a symlink in it
src=$out/src
prefix=$out/qt6
jobs=${JOBS:-$(nproc)}
mkdir -p "$src"

if [ -f "$prefix/lib/cmake/Qt6/Qt6Config.cmake" ] && [ "$(cat "$prefix/qt-version" 2>/dev/null)" = "$QT_VER" ]; then
    echo "== Qt $QT_VER (static): already in $prefix"; exit 0
fi
f=$src/qtbase-everywhere-src-$QT_VER.tar.xz
if [ ! -f "$f" ]; then
    curl -sSLf -o "$f.part" "https://download.qt.io/archive/qt/${QT_VER%.*}/$QT_VER/submodules/qtbase-everywhere-src-$QT_VER.tar.xz"
    mv "$f.part" "$f"
fi
echo "$QT_SHA  $f" | sha256sum -c --quiet - || { rm -f "$f"; echo "checksum mismatch: $f" >&2; exit 1; }
[ -d "$src/qtbase-everywhere-src-$QT_VER" ] || tar -C "$src" -xf "$f"

echo "== Qt $QT_VER, static, into $prefix"
rm -rf "$out/qt-build" "$prefix"
cmake -S "$src/qtbase-everywhere-src-$QT_VER" -B "$out/qt-build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$prefix" -DBUILD_SHARED_LIBS=OFF \
    -DQT_BUILD_EXAMPLES=OFF -DQT_BUILD_TESTS=OFF -DQT_BUILD_BENCHMARKS=OFF \
    -DFEATURE_sql=OFF -DFEATURE_network=OFF -DFEATURE_dbus=OFF -DFEATURE_icu=OFF -DFEATURE_glib=OFF \
    -DFEATURE_opengl=OFF -DINPUT_opengl=no -DFEATURE_egl=OFF -DFEATURE_vulkan=OFF \
    -DFEATURE_testlib=OFF -DFEATURE_printsupport=OFF -DFEATURE_concurrent=OFF -DFEATURE_xml=OFF \
    -DFEATURE_libudev=OFF -DFEATURE_libinput=OFF -DFEATURE_evdev=OFF -DFEATURE_tslib=OFF -DFEATURE_mtdev=OFF \
    -DFEATURE_linuxfb=OFF -DFEATURE_vnc=OFF -DFEATURE_eglfs=OFF -DFEATURE_wayland=OFF \
    -DFEATURE_xcb=ON -DFEATURE_fontconfig=ON \
    -DFEATURE_system_zlib=OFF -DFEATURE_system_pcre2=OFF -DFEATURE_system_harfbuzz=OFF -DFEATURE_system_png=OFF \
    -DFEATURE_system_doubleconversion=OFF -DFEATURE_system_textmarkdownreader=OFF -DFEATURE_system_libb2=OFF \
    -DFEATURE_jpeg=OFF -DFEATURE_system_jpeg=OFF -DFEATURE_zstd=OFF -DFEATURE_brotli=OFF \
    > "$out/qt-configure.log" 2>&1 || { tail -40 "$out/qt-configure.log" >&2; exit 1; }
grep -E '^ *(XCB|Fontconfig|FreeType|ICU|GLib|OpenGL) ' "$out/qt-configure.log" | head -12 || true
cmake --build "$out/qt-build" --parallel "$jobs" > "$out/qt-build.log" 2>&1 || { tail -30 "$out/qt-build.log" >&2; exit 1; }
cmake --install "$out/qt-build" > /dev/null
echo "$QT_VER" > "$prefix/qt-version"
rm -rf "$out/qt-build"
echo "== Qt $QT_VER (static) in $prefix"
