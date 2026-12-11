#!/bin/bash
# Build synthgui for Windows and put it, Qt and the tools the flow runs into one folder that needs nothing installed:
# no MSYS2, no bash, no Perl, no Python.  Run from an MSYS2 MINGW64 shell after scripts/build-deps.sh.
# Output goes to build-release/.
#
#   scripts/package-windows.sh
#   FAMILIES="artix7 virtex7 kintex7" CHIPDBS="xc7a50t xc7vx485t" SYNTHGUI_VERSION=0.2.0 scripts/package-windows.sh
#   SEPARATE_TOOLS=1 scripts/package-windows.sh     the third-party tools as their own executables, as before
#
# ONE PROGRAM: when scripts/tool-objects.sh has made build-deps/toolobjs/, the third-party tools (Verilator,
# nextpnr-himbaechel, OpenSTA, openFPGALoader, xc7frames2bit, tileverilog, lvs_equiv) are linked into synthgui.exe
# (SYNTHGUI_STATIC_TOOLS, tools/embedded/) and the flow starts each as synthgui.exe --tool NAME, a process of its own:
# the package has one executable, and one Authenticode signature covers every program in it. Their data stays where
# it was, except nextpnr's chip databases: nextpnr looks for share/ beside or above its executable, which is now
# bin/synthgui.exe, so they go to share/himbaechel/.
#
# The folder has the layout the checkout has beside build/, because synthgui resolves {root}, {prefix} and {builds}
# from the directory above its executable (Project::repoRoot):
#
#   bin/                               synthgui.exe, Qt (windeployqt) and the MinGW runtime
#   build-deps/prefix/{bin,share,lib}  verilator_bin, sta, openFPGALoader; Tcl's script library for sta
#   build-deps/nextpnr/                nextpnr-himbaechel and the chip databases (CHIPDBS)
#   build-deps/fasm2netlist/           tileverilog, lvs_equiv
#   build-deps/prjxray/tools/          xc7frames2bit
#     (one program: none of those executables; Verilator's, openFPGALoader's and Tcl's data under build-deps/prefix,
#      and the chip databases in share/himbaechel/xilinx/)
#   deps/prjxray-db                    the families in FAMILIES (default artix7 virtex7)
#   xc7/, projects/, example.json
#   README-Windows.txt                 running it, and the WinUSB driver step for programming (scripts/README-Windows.txt)
#
# Windows looks for a program's DLLs beside it first, so every directory with programs gets the MINGW64 DLLs they load.
# synthgui runs the step commands itself (directPieces in main.cpp), so no shell is needed. Not signed (Authenticode is
# a separate step).
set -euo pipefail
cd "$(dirname "$0")/.."
case $(uname -s) in MINGW64*) ;; *) echo "run this from an MSYS2 MINGW64 shell" >&2; exit 1 ;; esac
VER=${SYNTHGUI_VERSION:-$(sed -n 's/^set(SYNTHGUI_VERSION "\([^"]*\)".*/\1/p' CMakeLists.txt)}
FAMILIES=${FAMILIES:-artix7 virtex7}
CHIPDBS=${CHIPDBS:-xc7a50t xc7vx485t}
B=build-release
OUT=$B/synthgui-$VER-windows-x64
BD=build-deps

ONE=0
if [ "${SEPARATE_TOOLS:-0}" != 1 ] && ls $BD/toolobjs/*.[oa] >/dev/null 2>&1; then ONE=1; fi
toolobjs=
[ $ONE = 1 ] && toolobjs=$PWD/$BD/toolobjs
# given either way: the cache would keep a setting the command line no longer names
cmake -S . -B $B/build -G Ninja -DCMAKE_BUILD_TYPE=Release -DSYNTHGUI_VERSION="$VER" -DSYNTHGUI_STATIC_TOOLS="$toolobjs" >/dev/null
cmake --build $B/build --parallel "${JOBS:-$(nproc)}"
echo "tools: $([ $ONE = 1 ] && echo "linked into synthgui.exe ($(ls $BD/toolobjs/*.[oa] | xargs -n1 basename | tr '\n' ' '))" || echo "separate executables")"

rm -rf "$OUT"
mkdir -p "$OUT/bin"
copy() {  # copy SRC DST, creating DST's directory
    [ -e "$1" ] || { echo "missing: $1 (scripts/build-deps.sh builds it)" >&2; exit 1; }
    mkdir -p "$(dirname "$2")"
    cp -R "$1" "$2"
}

# ---- synthgui and Qt; offscreen too, for headless batch runs (QT_QPA_PLATFORM=offscreen)
cp $B/build/synthgui.exe "$OUT/bin/"
windeployqt6 --release --no-translations --no-system-d3d-compiler --no-opengl-sw "$OUT/bin/synthgui.exe" >/dev/null
mkdir -p "$OUT/bin/platforms"
cp "$(qtpaths6 --query QT_INSTALL_PLUGINS)/platforms/qoffscreen.dll" "$OUT/bin/platforms/"

# ---- the tools with their own maintainers: inside synthgui.exe, or as separate executables
if [ $ONE = 0 ]; then
    for b in verilator_bin sta openFPGALoader; do copy $BD/prefix/bin/$b.exe "$OUT/$BD/prefix/bin/$b.exe"; done
    copy $BD/nextpnr/nextpnr-himbaechel.exe "$OUT/$BD/nextpnr/nextpnr-himbaechel.exe"
    for b in tileverilog lvs_equiv; do copy $BD/fasm2netlist/$b.exe "$OUT/$BD/fasm2netlist/$b.exe"; done
    copy $BD/prjxray/tools/xc7frames2bit.exe "$OUT/$BD/prjxray/tools/xc7frames2bit.exe"
fi
copy $BD/prefix/share/verilator "$OUT/$BD/prefix/share/verilator"
copy $BD/prefix/share/openFPGALoader "$OUT/$BD/prefix/share/openFPGALoader"
rm -rf "$OUT/$BD/prefix/share/verilator/examples"
# Verilator's install puts copies of its programs in share/verilator/bin/ for its perl wrapper, which the flow does not
# use (it runs verilator_bin from build-deps/prefix/bin, or inside synthgui.exe): no executables there
rm -f "$OUT/$BD/prefix/share/verilator/bin/"*.exe
# nextpnr finds share/ beside or above its executable: build-deps/nextpnr/ for its own, bin/../ inside synthgui.exe
chipdbs=$OUT/$BD/nextpnr/share/himbaechel/xilinx
[ $ONE = 1 ] && chipdbs=$OUT/share/himbaechel/xilinx
for d in $CHIPDBS; do copy $BD/nextpnr/share/himbaechel/xilinx/chipdb-$d.bin "$chipdbs/chipdb-$d.bin"; done
# tcl86.dll finds its script library at ../lib/tcl8.6 from the directory it is loaded from
copy /mingw64/lib/tcl8.6 "$OUT/$BD/prefix/lib/tcl8.6"
rm -rf "$OUT/$BD/prefix/lib/tcl8.6/tzdata"

# ---- the database the tools read; the example projects without the Sonata Linux tree
for fam in $FAMILIES; do
    mkdir -p "$OUT/deps/prjxray-db"
    cp -RL deps/prjxray-db/$fam "$OUT/deps/prjxray-db/"
    rm -rf "$OUT/deps/prjxray-db/$fam/harness"
done
# prjxray-db has symlinks (virtex7/tileconn.json -> xc7vx485t/tileconn.json). A checkout with core.symlinks off has
# them as text files holding the target; either way the package gets a copy of the target itself
git -C deps/prjxray-db ls-files -s | awk '$1 == "120000" {print $4}' | while read -r link; do
    case " $FAMILIES " in *" ${link%%/*} "*) ;; *) continue ;; esac
    target=$(dirname "$link")/$(git -C deps/prjxray-db cat-file -p "HEAD:$link")
    rm -rf "$OUT/deps/prjxray-db/$link"
    cp -RL "deps/prjxray-db/$target" "$OUT/deps/prjxray-db/$link"
done
cp -R xc7 "$OUT/"
rm -rf "$OUT"/xc7/__pycache__ "$OUT"/xc7/*.py   # the reference the built-in tools (tools/) were checked against
mkdir -p "$OUT/projects"
tar -C projects --exclude linux --exclude '*.log' -cf - . | tar -C "$OUT/projects" -xf -
cp example.json "$OUT/"
# how to run it, and the one-off WinUSB driver step openFPGALoader needs
cp scripts/README-Windows.txt "$OUT/"
cp LICENSE "$OUT/"   # GPL-3.0, which goes with the binaries
# no debug information in the shipped programs (nextpnr is 180 MB with it, 6 without). Not openFPGALoader: it has
# little (0.5 MB), and Smart App Control blocked the stripped copy while it let the one built here run
strip --strip-debug "$OUT"/bin/*.exe
[ $ONE = 1 ] || strip --strip-debug "$OUT/$BD"/{nextpnr,fasm2netlist,prjxray/tools}/*.exe "$OUT/$BD"/prefix/bin/{verilator_bin,sta}.exe

# ---- every directory with programs gets the MINGW64 DLLs they (and, under bin/, the Qt plugins) load
dlls() {  # the non-system DLLs FILE... load, as MSYS paths
    ldd "$@" 2>/dev/null | sed -n 's|.* => \(/mingw64/[^ ]*\) .*|\1|p' | sort -u
}
for dir in "$OUT/bin" "$OUT/$BD/prefix/bin" "$OUT/$BD/nextpnr" "$OUT/$BD/fasm2netlist" "$OUT/$BD/prjxray/tools"; do
    ls "$dir"/*.exe >/dev/null 2>&1 || continue
    if [ "$dir" = "$OUT/bin" ]; then files=$(find "$dir" -name '*.exe' -o -name '*.dll'); else files=$(ls "$dir"/*.exe); fi
    # repeat until nothing new: a copied DLL can need others
    while :; do
        new=0
        # shellcheck disable=SC2086
        for d in $(dlls $files $(ls "$dir"/*.dll 2>/dev/null)); do
            [ -f "$dir/$(basename "$d")" ] || { cp "$d" "$dir/"; new=1; }
        done
        [ $new = 1 ] || break
    done
done

# ---- one program: no other executable in the package (each would need a signature of its own)
if [ $ONE = 1 ]; then
    others=$(find "$OUT" -iname '*.exe' ! -path "$OUT/bin/synthgui.exe")
    if [ -n "$others" ]; then echo "executables besides synthgui.exe:" >&2; echo "$others" >&2; exit 1; fi
fi

# ---- nothing may still come from MSYS2: run each program with only Windows on the PATH
bad=0
for exe in "$OUT/bin/synthgui.exe" "$OUT/$BD/prefix/bin/"*.exe "$OUT/$BD/nextpnr/"*.exe "$OUT/$BD/fasm2netlist/"*.exe \
           "$OUT/$BD/prjxray/tools/"*.exe; do
    [ -f "$exe" ] || continue
    # ldd loads the program, so this also fails when Windows refuses it (Smart App Control)
    if ! deps=$(PATH=/c/Windows/System32 /usr/bin/ldd "$exe" 2>&1); then
        echo "cannot load $exe: $deps" >&2
        bad=1
    elif echo "$deps" | grep -q "/mingw64/\|not found"; then
        echo "still needs MSYS2: $exe" >&2
        echo "$deps" | grep "/mingw64/\|not found" >&2
        bad=1
    fi
done
# one program: start each tool it carries, with only Windows on the PATH (a tool's own usage or version text, exit
# status ignored: what matters is that it starts and prints)
if [ $ONE = 1 ]; then
    for t in "verilator_bin --version" "nextpnr-himbaechel --version" "openFPGALoader --Version" "xc7frames2bit --help" \
             "tileverilog" "lvs_equiv" "sta -version"; do
        # shellcheck disable=SC2086
        rc=0
        o=$(PATH=/c/Windows/System32 "$OUT/bin/synthgui.exe" --tool $t 2>&1 < /dev/null) || rc=$?
        if [ -z "$o" ]; then
            echo "synthgui.exe --tool $t printed nothing (exit status $rc)" >&2; bad=1
        else
            echo "  --tool $t: $(echo "$o" | head -1) (exit status $rc)"
        fi
    done
fi
echo "$OUT: $(du -sm "$OUT" | cut -f1) MB"
[ $bad = 0 ] || exit 1

# ---- the zip a release carries (pacman -S zip), and its SHA-256 for the release notes
ZIP=$OUT.zip
rm -f "$ZIP"
(cd "$B" && zip -qr -9 "$(basename "$ZIP")" "$(basename "$OUT")")
echo "$ZIP: $(du -sm "$ZIP" | cut -f1) MB"
echo "SHA-256: $(sha256sum "$ZIP" | cut -d' ' -f1)"
