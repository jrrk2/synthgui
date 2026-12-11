#!/usr/bin/env bash
# Build the Windows package on Linux with MinGW-w64: no MSYS2 and no Windows machine. The result is one statically linked
# program, bin/synthgui.exe, with Qt and every third-party tool inside it (SYNTHGUI_STATIC_TOOLS, tools/embedded/), so
# it loads only Windows' own DLLs and one Authenticode signature covers everything the package runs.
#
#   scripts/cross-windows.sh [step ...]     steps: libs tools toolobjs synthgui package check (default: all, in order)
#   CHIPDBS="xc7a50t" JOBS=8 scripts/cross-windows.sh
#   QT_HOST_PATH=/usr scripts/cross-windows.sh   use this machine's Qt for moc/rcc/uic (it must be Qt QT_VER);
#                                                otherwise they are built from the same Qt source first
#
# Everything goes under build-cross/ (XW=dir for another place):
#   src/        the library sources, downloaded and checked against their SHA-256 (Boost, Qt base, Tcl, zlib,
#               libusb, hidapi, libftdi); the tools come from deps/ as for the native build
#   prefix/     the static Windows libraries: Boost, Qt (prefix/qt6), Tcl, zlib, libusb, hidapi, libftdi, CUDD, CaDiCaL
#   host/       what runs here during the build: Qt's tools (when QT_HOST_PATH is not given) and nextpnr's bbasm
#   build-deps/ the tools' builds, named as scripts/build-deps.sh names them, so scripts/tool-objects.sh reads them
#               (BUILD_DEPS=build-cross/build-deps); build-deps/toolobjs/ is its output
#   synthgui/   synthgui's build
#   synthgui-VERSION-windows-x64/ and its .zip: the package, laid out as scripts/package-windows.sh lays it out
#
# Needs (Ubuntu/Debian): g++-mingw-w64-x86-64-posix (the POSIX-threads compiler, for std::thread), cmake, ninja-build,
# autoconf, automake, libtool, make, bison, flex, libfl-dev (FlexLexer.h), perl, python3 (nextpnr's chip database generator), swig (OpenSTA),
# libeigen3-dev, libboost-program-options-dev (bbasm), curl, git; for Qt's host tools, libgl-dev or nothing (no
# OpenGL is used); wine for `check`.
set -euo pipefail

root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
deps=$root/deps
xw=${XW:-$root/build-cross}
mkdir -p "$xw"
xw=$(cd "$xw" && pwd)
src=$xw/src prefix=$xw/prefix host=$xw/host bd=$xw/build-deps
mkdir -p "$src" "$prefix" "$host" "$bd"
jobs=${JOBS:-$(nproc)}
CHIPDBS=${CHIPDBS:-xc7a50t xc7vx485t}
FAMILIES=${FAMILIES:-artix7 virtex7}
HOST=x86_64-w64-mingw32
command -v $HOST-g++-posix > /dev/null || { echo "no $HOST-g++-posix: install g++-mingw-w64-x86-64-posix" >&2; exit 1; }
say() { printf '== %s\n' "$*"; }

# Every compile here gets -fno-ipa-ra, through these wrappers, so CMake, autotools, Boost's b2 and ABC's makefile
# all have it. With -fipa-ra (GCC's default from -O2) a caller keeps values in registers the callee is known not to
# touch, but on Windows an inline function is a COMDAT the linker takes from any one object: another object's copy,
# compiled with other options, may use those registers. In one program with Qt (-O2) and ABC inside Verilator (-O1)
# the linker took ABC's std::mt19937::_M_gen_rand, which uses r9, for Qt's QRandomGenerator, which kept a pointer in
# r9 across the call; the next refill wrote past the generator and synthgui crashed starting its first tool.
mkdir -p "$host/bin"
for t in gcc g++; do
    printf '#!/bin/sh\nexec %s "$@" -fno-ipa-ra\n' "$(command -v $HOST-$t-posix)" > "$host/bin/$HOST-$t"
    chmod +x "$host/bin/$HOST-$t"
done
CC=$host/bin/$HOST-gcc CXX=$host/bin/$HOST-g++

QT_VER=6.10.2
BOOST_VER=1.90.0
TCL_VER=8.6.16
ZLIB_VER=1.3.1

# the CMake toolchain file every CMake build here uses
tc=$xw/toolchain.cmake
cat > "$tc" <<EOF
set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)
set(CMAKE_C_COMPILER $CC)
set(CMAKE_CXX_COMPILER $CXX)
set(CMAKE_RC_COMPILER $HOST-windres)
set(CMAKE_FIND_ROOT_PATH /usr/$HOST $prefix)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
EOF
xcmake() { cmake -G Ninja -DCMAKE_TOOLCHAIN_FILE="$tc" -DCMAKE_BUILD_TYPE=Release -DCMAKE_POLICY_VERSION_MINIMUM=3.5 "$@"; }
# autotools: the target's compilers and binutils
xconf() { "$@" --host=$HOST CC=$CC CXX=$CXX AR=$HOST-ar RANLIB=$HOST-ranlib --prefix="$prefix"; }

# fetch URL SHA256 [NAME]: download into src/ once, checked
fetch() {
    local f=$src/${3:-$(basename "$1")}
    if [ ! -f "$f" ]; then curl -sSLf -o "$f.part" "$1" && mv "$f.part" "$f"; fi
    echo "$2  $f" | sha256sum -c --quiet - || { rm -f "$f"; echo "checksum mismatch: $1" >&2; exit 1; }
}
unpack() {  # unpack ARCHIVE DIR: once
    [ -d "$src/$2" ] || tar -C "$src" -xf "$src/$1"
}

# ---------------------------------------------------------------- libraries

boost() {
    say Boost $BOOST_VER
    local d=boost_${BOOST_VER//./_}
    fetch https://archives.boost.io/release/$BOOST_VER/source/$d.tar.bz2 \
        49551aff3b22cbc5c5a9ed3dbc92f0e23ea50a0f7325b0d198b705e8ee3fc305
    unpack $d.tar.bz2 $d
    (cd "$src/$d" &&
        { [ -x b2 ] || ./bootstrap.sh --with-libraries=program_options,iostreams,thread > "$xw/boost-bootstrap.log"; } &&
        echo "using gcc : mingw : $CXX ;" > user-config.jam &&
        ./b2 -j"$jobs" --user-config=user-config.jam toolset=gcc-mingw target-os=windows threadapi=win32 link=static \
            runtime-link=shared variant=release threading=multi address-model=64 architecture=x86 \
            -sNO_BZIP2=1 -sNO_ZLIB=1 -sNO_LZMA=1 -sNO_ZSTD=1 --build-dir="$xw/boost-build" --prefix="$prefix" install \
            > "$xw/boost.log" 2>&1) || { tail -20 "$xw/boost.log" >&2; exit 1; }
}

zlib() {
    say zlib $ZLIB_VER
    fetch https://github.com/madler/zlib/releases/download/v$ZLIB_VER/zlib-$ZLIB_VER.tar.gz \
        9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23
    unpack zlib-$ZLIB_VER.tar.gz zlib-$ZLIB_VER
    xcmake -S "$src/zlib-$ZLIB_VER" -B "$xw/zlib" -DCMAKE_INSTALL_PREFIX="$prefix" -DZLIB_BUILD_EXAMPLES=OFF > /dev/null
    cmake --build "$xw/zlib" --parallel "$jobs" > /dev/null && cmake --install "$xw/zlib" > /dev/null
    # static only, under the name -lz and pkg-config's zlib find
    rm -f "$prefix/lib/libzlib.dll.a" "$prefix"/bin/libzlib*.dll
    cp "$prefix/lib/libzlibstatic.a" "$prefix/lib/libz.a"
    mkdir -p "$prefix/lib/pkgconfig"
    [ -f "$prefix/share/pkgconfig/zlib.pc" ] && mv "$prefix/share/pkgconfig/zlib.pc" "$prefix/lib/pkgconfig/"
    return 0
}

tcl() {
    say Tcl $TCL_VER
    fetch https://prdownloads.sourceforge.net/tcl/tcl$TCL_VER-src.tar.gz \
        91cb8fa61771c63c262efb553059b7c7ad6757afa5857af6265e4b0bdc2a14a5
    unpack tcl$TCL_VER-src.tar.gz tcl$TCL_VER
    mkdir -p "$xw/tcl"
    (cd "$xw/tcl" && xconf "$src/tcl$TCL_VER/win/configure" --enable-64bit --disable-shared > configure.log &&
        make -j"$jobs" > make.log 2>&1 && make install > install.log 2>&1) || { tail -20 "$xw/tcl/make.log" >&2; exit 1; }
}

usblibs() {
    say libusb hidapi libftdi
    [ -d "$src/libusb" ] || git -c advice.detachedHead=false clone -q --depth 1 -b v1.0.27 https://github.com/libusb/libusb.git "$src/libusb"
    [ -d "$src/hidapi" ] || git -c advice.detachedHead=false clone -q --depth 1 -b hidapi-0.14.0 https://github.com/libusb/hidapi.git "$src/hidapi"
    fetch https://www.intra2net.com/en/developer/libftdi/download/libftdi1-1.5.tar.bz2 \
        7c7091e9c86196148bd41177b4590dccb1510bfe6cea5bf7407ff194482eb049
    unpack libftdi1-1.5.tar.bz2 libftdi1-1.5
    (cd "$src/libusb" && { [ -f configure ] || ./bootstrap.sh > /dev/null 2>&1; })
    mkdir -p "$xw/libusb"
    (cd "$xw/libusb" && xconf "$src/libusb/configure" --disable-shared > configure.log &&
        make -j"$jobs" > make.log 2>&1 && make install > install.log 2>&1) || { tail -20 "$xw/libusb/make.log" >&2; exit 1; }
    xcmake -S "$src/hidapi" -B "$xw/hidapi" -DCMAKE_INSTALL_PREFIX="$prefix" -DBUILD_SHARED_LIBS=OFF -DHIDAPI_BUILD_HIDTEST=OFF > /dev/null
    cmake --build "$xw/hidapi" --parallel "$jobs" > /dev/null && cmake --install "$xw/hidapi" > /dev/null
    PKG_CONFIG_LIBDIR=$prefix/lib/pkgconfig xcmake -S "$src/libftdi1-1.5" -B "$xw/libftdi" -DCMAKE_INSTALL_PREFIX="$prefix" \
        -DCMAKE_PREFIX_PATH="$prefix" -DSTATICLIBS=ON -DEXAMPLES=OFF -DFTDI_EEPROM=OFF -DPYTHON_BINDINGS=OFF \
        -DLINK_PYTHON_LIBRARY=OFF -DDOCUMENTATION=OFF > /dev/null
    cmake --build "$xw/libftdi" --parallel "$jobs" > /dev/null && cmake --install "$xw/libftdi" > /dev/null
    # static only: openFPGALoader would otherwise take the import library
    rm -f "$prefix/lib/libftdi1.dll.a" "$prefix/bin/libftdi1.dll" "$prefix/lib/libftdipp1.dll.a" "$prefix/bin/libftdipp1.dll"
}

cudd() {
    say CUDD
    # a git checkout leaves the generated autotools files no newer than their sources (see build-deps.sh)
    (cd "$deps/cudd" && touch aclocal.m4 configure Makefile.in config.h.in)
    mkdir -p "$xw/cudd"
    (cd "$xw/cudd" && xconf "$deps/cudd/configure" > configure.log &&
        make -j"$jobs" > make.log 2>&1 && make install > install.log 2>&1) || { tail -20 "$xw/cudd/make.log" >&2; exit 1; }
}

cadical() {
    say CaDiCaL
    # its configure runs what it compiles, which cannot run here: the library is its sources compiled with the options
    # configure would choose for MinGW (no build.hpp, no getc_unlocked, no closefrom)
    git -C "$deps/fasm2netlist" submodule update --init third_party/cadical
    local s=$deps/fasm2netlist/third_party/cadical/src o=$xw/cadical f
    rm -rf "$o" && mkdir -p "$o"
    for f in "$s"/*.cpp; do
        case $(basename "$f") in cadical.cpp|mobical.cpp) continue ;; esac
        echo "$CXX -std=c++11 -O3 -DNDEBUG -DNBUILD -DNUNLOCKED -DNCLOSEFROM -c $f -o $o/$(basename "$f" .cpp).o"
    done > "$o/compile.sh"
    for f in "$s"/*.c; do echo "$CC -O3 -DNDEBUG -DNBUILD -c $f -o $o/$(basename "$f" .c).o"; done >> "$o/compile.sh"
    xargs -P "$jobs" -I{} sh -c '{}' < "$o/compile.sh"
    rm -f "$prefix/lib/libcadical.a"
    $HOST-ar rcs "$prefix/lib/libcadical.a" "$o"/*.o
    cp "$s/cadical.hpp" "$prefix/include/"
}

qt() {
    say Qt $QT_VER, static
    fetch https://download.qt.io/archive/qt/${QT_VER%.*}/$QT_VER/submodules/qtbase-everywhere-src-$QT_VER.tar.xz \
        aeb78d29291a2b5fd53cb55950f8f5065b4978c25fb1d77f627d695ab9adf21e
    unpack qtbase-everywhere-src-$QT_VER.tar.xz qtbase-everywhere-src-$QT_VER
    local qsrc=$src/qtbase-everywhere-src-$QT_VER
    local hostqt=${QT_HOST_PATH:-}
    if [ -z "$hostqt" ]; then
        # moc, rcc and uic for this machine, from the same source: what a cross build of Qt needs (QT_HOST_PATH)
        hostqt=$host/qt
        if [ ! -x "$hostqt/libexec/moc" ]; then
            say Qt $QT_VER host tools
            cmake -S "$qsrc" -B "$xw/qt-host" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$hostqt" \
                -DQT_BUILD_EXAMPLES=OFF -DQT_BUILD_TESTS=OFF -DFEATURE_opengl=OFF -DINPUT_opengl=no -DFEATURE_xcb=OFF \
                -DFEATURE_wayland=OFF -DFEATURE_dbus=OFF -DFEATURE_icu=OFF -DFEATURE_sql=OFF -DFEATURE_network=OFF \
                -DFEATURE_testlib=OFF -DFEATURE_printsupport=OFF -DFEATURE_concurrent=OFF -DFEATURE_glib=OFF \
                -DFEATURE_fontconfig=OFF -DFEATURE_libinput=OFF -DFEATURE_xkbcommon=OFF > "$xw/qt-host.log"
            cmake --build "$xw/qt-host" --parallel "$jobs" >> "$xw/qt-host.log" 2>&1 || { tail -20 "$xw/qt-host.log" >&2; exit 1; }
            cmake --install "$xw/qt-host" > /dev/null
        fi
    fi
    local hostcmake=$hostqt/lib/cmake
    [ -d "$hostcmake/Qt6HostInfo" ] || hostcmake=$(dirname "$(find "$hostqt/lib" -maxdepth 3 -type d -name Qt6HostInfo | head -1)")
    # Widgets is all synthgui uses; the bundled image and font libraries; no OpenGL, so no opengl32sw
    xcmake -S "$qsrc" -B "$xw/qt" -DBUILD_SHARED_LIBS=OFF -DCMAKE_INSTALL_PREFIX="$prefix/qt6" \
        -DQT_HOST_PATH="$hostqt" -DQT_HOST_PATH_CMAKE_DIR="$hostcmake" \
        -DQT_BUILD_EXAMPLES=OFF -DQT_BUILD_TESTS=OFF -DQT_BUILD_BENCHMARKS=OFF -DFEATURE_static_runtime=ON \
        -DFEATURE_sql=OFF -DFEATURE_network=OFF -DFEATURE_dbus=OFF -DFEATURE_icu=OFF -DFEATURE_opengl=OFF -DINPUT_opengl=no \
        -DFEATURE_testlib=OFF -DFEATURE_printsupport=OFF -DFEATURE_concurrent=OFF -DFEATURE_xml=OFF \
        -DFEATURE_system_zlib=OFF -DFEATURE_system_pcre2=OFF -DFEATURE_system_freetype=OFF -DFEATURE_system_harfbuzz=OFF \
        -DFEATURE_system_jpeg=OFF -DFEATURE_zstd=OFF > "$xw/qt-configure.log"
    cmake --build "$xw/qt" --parallel "$jobs" > "$xw/qt.log" 2>&1 || { tail -20 "$xw/qt.log" >&2; exit 1; }
    cmake --install "$xw/qt" > /dev/null
    echo "$hostqt" > "$xw/qt-host-path"
}

libs() { boost; zlib; tcl; usblibs; cudd; cadical; qt; }

# ---------------------------------------------------------------- the tools, from deps/

verilator() {
    say Verilator
    git -C "$deps/verilator" submodule update --init --recursive
    [ -f "$deps/verilator/configure" ] || (cd "$deps/verilator" && autoconf)
    mkdir -p "$bd/verilator"
    # Verilator writes bin/ in its source tree whatever the build directory (as for the native build). Its debug build
    # (-O0, _GLIBCXX_DEBUG) has objects with more sections than plain PE allows: big-obj
    (cd "$bd/verilator" && { [ -f Makefile ] || xconf "$deps/verilator/configure" CXXFLAGS="-O2 -Wa,-mbig-obj" > configure.log; } &&
        make -j"$jobs" > make.log 2>&1 && make install > install.log 2>&1) || { grep -B5 -m5 'Error\|error:' "$bd/verilator/make.log" >&2; exit 1; }
}

nextpnr() {
    say nextpnr-himbaechel "($CHIPDBS)"
    git -C "$deps/nextpnr" submodule update --init --recursive
    # bbasm turns the chip databases into binaries during the build, so it runs here
    if [ ! -f "$host/bba/bba-export.cmake" ]; then
        cmake -S "$deps/nextpnr/bba" -B "$host/bba" -G Ninja -DCMAKE_BUILD_TYPE=Release > /dev/null
        cmake --build "$host/bba" > /dev/null
    fi
    xcmake -S "$deps/nextpnr" -B "$bd/nextpnr" -DARCH=himbaechel -DHIMBAECHEL_UARCH=xilinx -DBUILD_GUI=OFF -DBUILD_PYTHON=OFF \
        -DHIMBAECHEL_XILINX_DEVICES="$(echo $CHIPDBS | tr ' ' ';')" -DHIMBAECHEL_PRJXRAY_DB="$deps/prjxray-db" \
        -DUSE_IPO=OFF -DBoost_ROOT="$prefix" -DEigen3_DIR=/usr/share/eigen3/cmake -DBBA_IMPORT="$host/bba/bba-export.cmake" > /dev/null
    cmake --build "$bd/nextpnr" --target nextpnr-himbaechel --parallel "$jobs" > "$bd/nextpnr.log" 2>&1 ||
        { tail -20 "$bd/nextpnr.log" >&2; exit 1; }
    # the chip databases where a native build has them, for the package
    for d in $CHIPDBS; do [ -f "$bd/nextpnr/share/himbaechel/xilinx/chipdb-$d.bin" ] || { echo "no chipdb-$d.bin" >&2; exit 1; }; done
}

sta() {
    say OpenSTA
    # FlexLexer.h from this machine's flex, apart from the system headers it would bring along
    mkdir -p "$prefix/include/flex" && cp /usr/include/FlexLexer.h "$prefix/include/flex/"
    # no IPO, as on MINGW64 (see build-deps.sh); Tcl is static (STATIC_BUILD: no dllimport), and needs its system libraries
    xcmake -S "$deps/OpenSTA" -B "$bd/OpenSTA" -DCMAKE_BUILD_TYPE=RelWithDebInfo \
        -DCMAKE_CXX_FLAGS_RELWITHDEBINFO="-O3 -DNDEBUG" -DCMAKE_C_FLAGS_RELWITHDEBINFO="-O3 -DNDEBUG" -DCMAKE_CXX_FLAGS=-DSTATIC_BUILD \
        -DCMAKE_INSTALL_PREFIX="$prefix" -DCUDD_DIR="$prefix" -DBUILD_TESTS=OFF -DFLEX_INCLUDE_DIR="$prefix/include/flex" \
        -DTCL_LIBRARY="$prefix/lib/libtcl86.a" -DTCL_HEADER="$prefix/include/tcl.h" -DEigen3_DIR=/usr/share/eigen3/cmake \
        -DZLIB_LIBRARY="$prefix/lib/libzlibstatic.a" -DZLIB_INCLUDE_DIR="$prefix/include" \
        "-DCMAKE_CXX_STANDARD_LIBRARIES=-lnetapi32 -lws2_32 -luserenv" > /dev/null
    cmake --build "$bd/OpenSTA" --parallel "$jobs" > "$bd/OpenSTA.log" 2>&1 || { tail -20 "$bd/OpenSTA.log" >&2; exit 1; }
}

ofl() {
    say openFPGALoader
    PKG_CONFIG_LIBDIR=$prefix/lib/pkgconfig xcmake -S "$deps/openFPGALoader" -B "$bd/openFPGALoader" -DBUILD_STATIC=ON \
        -DCMAKE_INSTALL_PREFIX="$prefix" > /dev/null
    PKG_CONFIG_LIBDIR=$prefix/lib/pkgconfig cmake --build "$bd/openFPGALoader" --parallel "$jobs" > "$bd/openFPGALoader.log" 2>&1 ||
        { tail -20 "$bd/openFPGALoader.log" >&2; exit 1; }
    cmake --install "$bd/openFPGALoader" > /dev/null   # its cable and part lists, share/openFPGALoader
}

prjxray() {
    say prjxray xc7frames2bit
    git -C "$deps/prjxray" submodule update --init --recursive
    # NTDDI_VERSION below Windows 10 NI keeps Abseil's time zone code off WinRT's headers, which MinGW-w64 13 cannot compile
    xcmake -S "$deps/prjxray" -B "$bd/prjxray" -DCMAKE_CXX_FLAGS=-DNTDDI_VERSION=0x0A000000 > /dev/null
    cmake --build "$bd/prjxray" --target xc7frames2bit --parallel "$jobs" > "$bd/prjxray.log" 2>&1 ||
        { tail -20 "$bd/prjxray.log" >&2; exit 1; }
}

fasm2netlist() {
    say fasm2netlist
    git -C "$deps/fasm2netlist" submodule update --init --recursive
    xcmake -S "$deps/fasm2netlist" -B "$bd/fasm2netlist" -DLVS_Z3=OFF -DCADICAL_ROOT="$prefix" > /dev/null
    cmake --build "$bd/fasm2netlist" --target tileverilog lvs_equiv --parallel "$jobs" > "$bd/fasm2netlist.log" 2>&1 ||
        { tail -20 "$bd/fasm2netlist.log" >&2; exit 1; }
}

tools() { verilator; nextpnr; sta; ofl; prjxray; fasm2netlist; }

toolobjs() {   # TOOLOBJS="nextpnr sta" for some of them (default: all)
    local t=${TOOLOBJS:-} log
    say tool archives ${t:-(all)}
    log=$xw/toolobjs-$(echo "${t:-all}" | tr ' ' -).log
    ln -sfn "$prefix" "$bd/prefix"
    # shellcheck disable=SC2086
    BUILD_DEPS=$bd "$root/scripts/tool-objects.sh" $t > "$log" 2>&1 || { tail -20 "$log" >&2; exit 1; }
}

# ---------------------------------------------------------------- synthgui and the package

VER=${SYNTHGUI_VERSION:-$(sed -n 's/^set(SYNTHGUI_VERSION "\([^"]*\)".*/\1/p' "$root/CMakeLists.txt")}
OUT=$xw/synthgui-$VER-windows-x64

synthgui() {
    say synthgui $VER
    local hostqt; hostqt=$(cat "$xw/qt-host-path")
    local hostcmake=$hostqt/lib/cmake
    [ -d "$hostcmake/Qt6HostInfo" ] || hostcmake=$(dirname "$(find "$hostqt/lib" -maxdepth 3 -type d -name Qt6HostInfo | head -1)")
    # -static: libstdc++, libgcc and winpthread inside the program too
    xcmake -S "$root" -B "$xw/synthgui" -DCMAKE_PREFIX_PATH="$prefix/qt6" -DQT_HOST_PATH="$hostqt" \
        -DQT_HOST_PATH_CMAKE_DIR="$hostcmake" -DSYNTHGUI_DEPLOY=OFF -DCMAKE_EXE_LINKER_FLAGS=-static \
        -DSYNTHGUI_VERSION="$VER" -DSYNTHGUI_STATIC_TOOLS="$bd/toolobjs" > /dev/null
    cmake --build "$xw/synthgui" --target synthgui --parallel "$jobs" > "$xw/synthgui.log" 2>&1 || { tail -20 "$xw/synthgui.log" >&2; exit 1; }
    grep -o 'synthgui: [a-z_0-9]* linked in' "$xw/synthgui.log" || true
}

package() {
    say package $OUT
    rm -rf "$OUT"
    mkdir -p "$OUT/bin"
    local BD=build-deps
    copy() { [ -e "$1" ] || { echo "missing: $1" >&2; exit 1; }; mkdir -p "$(dirname "$2")"; cp -R "$1" "$2"; }
    copy "$xw/synthgui/synthgui.exe" "$OUT/bin/synthgui.exe"
    $HOST-strip --strip-debug "$OUT/bin/synthgui.exe"
    copy "$prefix/share/verilator" "$OUT/$BD/prefix/share/verilator"
    rm -rf "$OUT/$BD/prefix/share/verilator/examples" "$OUT/$BD/prefix/share/verilator/bin"
    copy "$prefix/share/openFPGALoader" "$OUT/$BD/prefix/share/openFPGALoader"
    # nextpnr inside synthgui.exe looks for share/ beside or above bin/
    for d in $CHIPDBS; do copy "$bd/nextpnr/share/himbaechel/xilinx/chipdb-$d.bin" "$OUT/share/himbaechel/xilinx/chipdb-$d.bin"; done
    # Tcl's script library, for OpenSTA (the flow sets TCL_LIBRARY to it)
    copy "$prefix/lib/tcl8.6" "$OUT/$BD/prefix/lib/tcl8.6"
    rm -rf "$OUT/$BD/prefix/lib/tcl8.6/tzdata"
    # the database: each family, with the symlinks it has replaced by copies of their targets
    mkdir -p "$OUT/deps/prjxray-db"
    for fam in $FAMILIES; do
        cp -RL "$deps/prjxray-db/$fam" "$OUT/deps/prjxray-db/"
        rm -rf "$OUT/deps/prjxray-db/$fam/harness"
    done
    cp -R "$root/xc7" "$OUT/"
    rm -rf "$OUT"/xc7/__pycache__ "$OUT"/xc7/*.py
    mkdir -p "$OUT/projects"
    tar -C "$root/projects" --exclude linux --exclude '*.log' -cf - . | tar -C "$OUT/projects" -xf -
    cp "$root/example.json" "$root/scripts/README-Windows.txt" "$root/LICENSE" "$OUT/"
    # one program: nothing else in the package that Windows would run
    local others; others=$(find "$OUT" \( -iname '*.exe' -o -iname '*.dll' \) ! -path "$OUT/bin/synthgui.exe")
    if [ -n "$others" ]; then echo "programs besides synthgui.exe:" >&2; echo "$others" >&2; exit 1; fi
    # and that one loads only Windows' own DLLs
    local dlls; dlls=$($HOST-objdump -p "$OUT/bin/synthgui.exe" | sed -n 's/.*DLL Name: //p' | sort -u)
    local bad; bad=$(echo "$dlls" | grep -viE '^(advapi32|authz|comdlg32|d3d11|d3d12|dwmapi|dwrite|dxgi|gdi32|imm32|kernel32|msvcrt|netapi32|ntdll|ole32|oleaut32|setupapi|shcore|shell32|shlwapi|user32|userenv|uxtheme|version|winmm|ws2_32|wtsapi32|bcrypt|psapi|crypt32|winspool\.drv|api-ms-win-[a-z0-9-]*)\.dll$' || true)
    if [ -n "$bad" ]; then echo "synthgui.exe loads DLLs Windows does not have:" >&2; echo "$bad" >&2; exit 1; fi
    (cd "$xw" && rm -f "$(basename "$OUT").zip" && cmake -E tar cf "$(basename "$OUT").zip" --format=zip "$(basename "$OUT")")
    ls -la "$OUT.zip"
}

# under Wine, when it is installed: each linked-in tool starts and reports its version
check() {
    command -v wine > /dev/null || { echo "no wine: check skipped"; return 0; }
    say check under Wine
    export WINEDEBUG=-all
    local exe=$OUT/bin/synthgui.exe t out rc fail=0
    for t in "verilator_bin --version" "nextpnr-himbaechel --version" "sta -version" "openFPGALoader --Version" \
             "xc7frames2bit --version" "tileverilog --help" "lvs_equiv --help" "autotune --help"; do
        rc=0; out=$(timeout 120 wine "$exe" --tool $t 2>&1 | tr -d '\r' | head -n 1) || rc=$?
        printf '  %-28s %s\n' "${t%% *}" "$out"
        case $out in ""|*"no built-in tool"*|*"not found"*) fail=1 ;; esac
    done
    [ $fail = 0 ] || { echo "a tool did not start" >&2; exit 1; }
}

steps=("$@")
[ ${#steps[@]} -gt 0 ] || steps=(libs tools toolobjs synthgui package check)
for s in "${steps[@]}"; do "$s"; done
