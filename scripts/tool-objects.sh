#!/usr/bin/env bash
# Turn each tool the flow runs into one relocatable object that synthgui links in, so the Windows package is one
# program (one Authenticode signature) instead of eight (SYNTHGUI_STATIC_TOOLS in CMakeLists.txt, tools/embedded/).
#
#   scripts/tool-objects.sh [tool ...]   tools: verilator nextpnr sta openfpgaloader xc7frames2bit tileverilog lvs_equiv
#                                        (default: all of them; run after scripts/build-deps.sh built them)
#
# For each tool, from the link command its own build used (CMake's link.txt, Ninja's command for the target, or
# Verilator's makefile):
#
#   1. the same objects and static libraries are linked with -r into one object, build-deps/toolobjs/NAME.o
#      (with -flinker-output=nolto-rel where the build used LTO, so the result is plain code);
#   2. main is renamed NAME_main, which synthgui's --tool NAME calls (tools/embedded/embedded.cpp);
#   3. every other strong definition is made local, so two tools may each define the same name (ABC inside Verilator
#      and OpenSTA both carry a CUDD, tileverilog and lvs_equiv share regmap.cpp) without a clash.  Weak definitions --
#      C++ inline and template code, COMDAT, in a '.text$name' section on Windows -- stay global: the final link
#      merges them across tools as it would within one program, and localising them leaves references into
#      sections the merge discards;
#   4. the shared and system libraries the command named go to NAME.libs, for synthgui's link.
#
# Afterwards the weak symbols that two tools both define outside the C++ standard library are listed: the final link
# keeps one copy, so they must be the same code (shared headers: Eigen, FlexLexer). Something else there is a real clash.
#
# Verilator is linked without jemalloc: its malloc would replace the whole program's, or, localised, would be handed
# memory the C library allocated (strdup).  Each tool runs in a process of its own (synthgui --tool NAME), so
# nothing else changes.
set -euo pipefail

root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
bd=${BUILD_DEPS:-$root/build-deps}
out=$bd/toolobjs
mkdir -p "$out"
say() { printf '== %s\n' "$*"; }

# The command that runs the linker, from a build command as Ninja on Windows writes it: the whole command inside
# C:\Windows\system32\cmd.exe /C "cd . && COMMAND && cd ." (any path, any case), and of the pieces joined by &&
# the one with -o.  Elsewhere the command is returned as it is.
unwrap_cmd() {
    local c=$1 p best=
    shopt -s nocasematch
    if [[ $c =~ cmd(\.exe)?\ +/c\ +\"(.*)\"[[:space:]]*$ ]]; then c=${BASH_REMATCH[2]}; fi
    shopt -u nocasematch
    while :; do
        p=${c%% && *}
        case " $p " in *" -o "*) best=$p; break ;; esac
        [ "$p" = "$c" ] && break
        c=${c#* && }
    done
    printf '%s' "${best:-$c}"
}

# a path as MSYS spells it (D:/a/x or D:\a\x is /d/a/x), so it compares with this script's own; others unchanged
msys_path() {
    case $1 in ?:[/\\]*) if command -v cygpath > /dev/null; then cygpath -u "$1"; return; fi ;; esac
    printf '%s' "$1"
}

# DIR PATH: PATH made absolute against DIR, its . and .. resolved by name, as realpath -m does (macOS's has no -m)
abspath() {
    local p=$2 part n
    local -a parts=()
    case $p in /*) ;; *) p=$1/$p ;; esac
    set -f
    local IFS=/
    for part in $p; do
        case $part in
            ''|.) ;;
            ..) n=${#parts[@]}; [ "$n" -gt 0 ] && unset "parts[$((n - 1))]" ;;
            *) parts+=("$part") ;;
        esac
    done
    set +f
    if [ ${#parts[@]} -gt 0 ]; then printf '/%s' "${parts[@]}"; else printf /; fi
}

# the link command of TARGET in the CMake build DIR, as "WORKDIR<TAB>COMMAND"
cmake_link() {
    local dir=$1 target=$2 f
    if [ -f "$dir/build.ninja" ]; then
        local c
        c=$(ninja -C "$dir" -t commands "$target" | tail -1)
        c=$(unwrap_cmd "$c")
        printf '%s\t%s\n' "$dir" "$c"
        return
    fi
    f=$(find "$dir/" -path "*/CMakeFiles/$target.dir/link.txt" | head -1)
    [ -n "$f" ] || { echo "no link command for $target under $dir (build it first)" >&2; exit 1; }
    # link.txt runs from the directory that holds CMakeFiles/
    printf '%s\t%s\n' "$(dirname "$(dirname "$(dirname "$f")")")" "$(head -1 "$f")"
}

# Verilator's link, from its makefile's dry run, without jemalloc and --gc-sections (which -r refuses)
verilator_link() {
    local src=$bd/verilator/src c
    c=$(make -B -n -C "$src/obj_opt" TGT=../../bin/verilator_bin.toolobj -f ../Makefile_obj 2>/dev/null |
        grep -E -- '-o \.\./\.\./bin/verilator_bin\.toolobj' | tail -1)
    [ -n "$c" ] || { echo "no link command for verilator_bin (scripts/build-deps.sh verilator first)" >&2; exit 1; }
    c=${c//-Xlinker --whole-archive -l:libjemalloc.a -Xlinker --no-whole-archive/}
    c=${c//-Xlinker -gc-sections/}
    printf '%s\t%s\n' "$src/obj_opt" "$c"
}

# Windows: a definition marked dllexport (OpenSTA's Tcl entry points, Sta_Init) leaves "-export:NAME" in the object's
# .drectve section, an instruction to synthgui.exe's link to export it; made local above, the link then fails with
# "cannot export Sta_Init: symbol not found".  synthgui.exe exports nothing, so the -export: directives go and the
# section's other directives stay.
drop_exports() {
    local o=$1 d=$1.drectve
    [ "$win" = 1 ] || return 0
    $OBJDUMP -h "$o" | grep -q '[[:space:]]\.drectve[[:space:]]' || return 0
    $OBJCOPY --dump-section .drectve="$d" "$o"
    local n
    n=$(grep -a -o -- '-export:' "$d" | wc -l)
    if [ "$n" -gt 0 ]; then
        # -export:NAME, -export:"NAME" and either with ,data
        sed -E 's/ ?-export:("[^"]*"|[^ ,"]+)(,data)?//g' "$d" > "$d.new"
        if [ -n "$(tr -d ' \0' < "$d.new")" ]; then
            $OBJCOPY --update-section .drectve="$d.new" "$o"
        else
            $OBJCOPY --remove-section .drectve "$o"
        fi
        say "$(basename "$o" .o): $n export directives removed"
    fi
    rm -f "$d" "$d.new"
}

# Windows: NAME WORKDIR LIBS... -- ARGS...  A relocatable link (ld -r) of PE objects merges sections of the same name
# from different inputs, so a C++ inline function's COMDAT section loses the unwind data and jump tables that go with
# it; the final link then keeps one copy and the data of another (nextpnr linked into synthgui.exe and died, or did
# not link: "relocation truncated to fit ... against .text$...").  So on Windows the objects stay as they are: every
# strong definition outside a COMDAT section, in the tool's objects and in the static libraries it links, is renamed
# NAME__SYMBOL (main: NAME_main) in all of them, the objects go into NAME.a (linked whole), the libraries into
# NAME.libdir/ (linked as libraries, so only the members it needs), and the linker sees what it would in the tool's
# own build.
make_archive() {
    local name=$1 wd=$2; shift 2
    local -a libs=() objs=() archives=()
    while [ $# -gt 0 ] && [ "$1" != -- ]; do libs+=("$1"); shift; done
    shift
    local x n=0 d=$out/$name.objs l=$out/$name.libdir
    rm -rf "$d" "$l"; mkdir -p "$d" "$l"
    for x in "$@"; do
        case "$x" in
            *.dll.a) ;;
            *.o|*.obj) n=$((n + 1)); cp "$(cd "$wd" && realpath "$(msys_path "$x")")" "$d/$(printf %04d $n)-$(basename "$x")" ;;
            *.a) n=$((n + 1)); archives+=("$(printf %04d $n)-$(basename "$x")"); cp "$(cd "$wd" && realpath "$(msys_path "$x")")" "$l/${archives[-1]}" ;;
        esac
    done
    # each library's members, one directory per library (kept in the archive's order)
    local a m
    for a in ${archives[@]+"${archives[@]}"}; do
        mkdir -p "$l/$a.x"
        if [ -n "$($AR t "$l/$a" | sort | uniq -d)" ]; then
            echo "$name: $a has two members of one name; renamed whole, export directives kept" >&2
            rmdir "$l/$a.x"
            continue
        fi
        (cd "$l/$a.x" && $AR x "../$a")
    done
    # the strong definitions outside COMDAT, over everything the tool links
    find "$d" "$l" -type f \( -name '*.o' -o -name '*.obj' -o -name '*.a' \) -print0 | sort -z |
        xargs -0 $NM -f sysv --defined-only -g 2>/dev/null |
        awk -F'|' '{
            gsub(/ /, "", $1); gsub(/ /, "", $3); gsub(/ /, "", $7)
            if ($1 == "") next
            if ($3 ~ /^[WVvw]$/ || $7 ~ /\$/) { print $1 > "/dev/stderr"; next }   # weak or COMDAT: stays as it is
            print $1
        }' 2> "$out/$name.weak.u" | LC_ALL=C sort -u > "$out/$name.strong"
    LC_ALL=C sort -u "$out/$name.weak.u" > "$out/$name.weak"
    rm -f "$out/$name.weak.u"
    awk -v t="$name" '{ print $1, ($1 == "main" ? t "_main" : t "__" $1) }' "$out/$name.strong" > "$out/$name.map"
    grep -q '^main ' "$out/$name.map" || { echo "$name: no main among its objects" >&2; exit 1; }
    local f
    for f in "$d"/* "$l"/*.x/*; do
        [ -f "$f" ] || continue
        $OBJCOPY --redefine-syms="$out/$name.map" "$f" 2> >(grep -v 'COMDAT symbol' >&2)
        drop_exports "$f"
    done
    # the libraries again, from their renamed members in the original order (or renamed whole, above)
    for a in ${archives[@]+"${archives[@]}"}; do
        if [ -d "$l/$a.x" ]; then
            # member order does not matter to the linker, which looks members up in the archive's index
            rm -f "$l/$a"
            (cd "$l/$a.x" && $AR rcs "../$a" ./*)
            rm -rf "$l/$a.x"
        else
            $OBJCOPY --redefine-syms="$out/$name.map" "$l/$a" 2> >(grep -v 'COMDAT symbol' >&2)
        fi
    done
    rm -f "$out/$name.a"
    (cd "$d" && $AR rcs "$out/$name.a" ./*)
    rm -rf "$d"
    # the libraries relative to this directory (CMakeLists.txt resolves them), as the package job unpacks it elsewhere
    { for a in ${archives[@]+"${archives[@]}"}; do echo "$name.libdir/$a"; done; printf '%s\n' ${libs[@]+"${libs[@]}"}; } > "$out/$name.libs"
    rm -f "$out/$name.o"
    say "$name: $(du -h "$out/$name.a" | cut -f1) in $n inputs, $(wc -l < "$out/$name.strong") definitions renamed, libraries: ${libs[*]:-none}"
}

# macOS: NAME WORKDIR COMPILER LTO LIBS... -- ARGS...  Apple's toolchain has no objcopy, and its linker does steps 2
# and 3 itself in a second relocatable link: -alias gives main its new name, and -exported_symbols_list keeps only the
# listed symbols global -- NAME_main and the weak definitions (C++ inline and template code, "weak external" in nm -m),
# for the final link to merge -- while every other global becomes private extern, which a relocatable link turns into
# a local symbol (as it does unless -keep_private_externs).  Clang allocates registers without looking into what it
# calls (no IPA-RA, unlike GCC on Windows), so a merged copy of a weak function built by another tool is safe to call.
make_macho() {
    local name=$1 wd=$2 cc=$3 lto=$4; shift 4
    local -a libs=() args=()
    while [ $# -gt 0 ] && [ "$1" != -- ]; do libs+=("$1"); shift; done
    shift
    args=("$@")
    # LTO bitcode is compiled to machine code by the relocatable link itself
    (cd "$wd" && "$cc" -r -nostdlib "${args[@]}" -o "$out/$name.raw.o")
    printf '%s\n' ${libs[@]+"${libs[@]}"} > "$out/$name.libs"
    # the global definitions: "weak external" stay global, the rest become local
    nm -m -g -U "$out/$name.raw.o" | awk -v w="$out/$name.weak.u" -v l="$out/$name.localize" '
        { sym = $NF }
        sym == "_main" { next }
        / weak external / { print sym > w; next }
        { print sym > l }'
    touch "$out/$name.weak.u" "$out/$name.localize"
    LC_ALL=C sort -u "$out/$name.weak.u" > "$out/$name.weak"
    { cat "$out/$name.weak"; echo "_${name}_main"; } > "$out/$name.exported"
    "$cc" -r -nostdlib "$out/$name.raw.o" -Wl,-alias,_main,"_${name}_main" \
        -Wl,-exported_symbols_list,"$out/$name.exported" -o "$out/$name.o"
    # the check that it worked: main under its new name, nothing of the tool's own left global but weak definitions
    nm -m -g -U "$out/$name.o" | grep -q " _${name}_main\$" || { echo "$name: no _${name}_main in $name.o" >&2; exit 1; }
    local strong
    strong=$(nm -m -g -U "$out/$name.o" | grep -v ' weak external ' | grep -vc " _${name}_main\$" || true)
    [ "$strong" = 0 ] || { echo "$name: $strong strong definitions still global in $name.o" >&2; exit 1; }
    rm -f "$out/$name.raw.o" "$out/$name.weak.u"
    say "$name: $(du -h "$out/$name.o" | cut -f1), $(wc -l < "$out/$name.localize") definitions local, libraries: ${libs[*]:-none}"
}

# NAME WORKDIR COMMAND: steps 1-4 above
make_object() {
    local name=$1 wd=$2 cmd=$3
    local -a a args=() libs=()
    local lto=0 skip=0 fw=0 x
    read -ra a <<< "$cmd"
    # the compiler as a Windows path (C:\msys64\mingw64\bin\c++.exe): bash runs it by its MSYS path
    a[0]=${a[0]//\"/}
    case ${a[0]} in *\\*|?:*) a[0]=$(msys_path "${a[0]}") ;; esac
    # the target, from the compiler: Windows objects (MINGW64, or a MinGW-w64 cross compiler) need the steps marked
    # "Windows" below, and a cross build the binutils for its target (x86_64-w64-mingw32-objcopy ...)
    local machine
    machine=$("${a[0]}" -dumpmachine 2>/dev/null || true)
    win=0
    case $machine in *mingw*|*windows*) win=1 ;; esac
    local pfx=
    if [ "$win" = 1 ] && [ "$(uname -s | cut -c1-5)" != MINGW ] && command -v "$machine-objcopy" > /dev/null; then pfx=$machine-; fi
    OBJCOPY=${OBJCOPY_OVERRIDE:-${pfx}objcopy} NM=${NM_OVERRIDE:-${pfx}nm} OBJDUMP=${OBJDUMP_OVERRIDE:-${pfx}objdump} AR=${AR_OVERRIDE:-${pfx}ar}
    for x in "${a[@]:1}"; do
        x=${x//\"/}
        if [ $skip = 1 ]; then skip=0; continue; fi
        # macOS: -framework NAME is one library in two words
        if [ $fw = 1 ]; then fw=0; libs+=("-framework $x"); continue; fi
        case "$x" in
            -o) skip=1 ;;
            -framework) fw=1 ;;
            -Wl,--dependency-file=*|-Wl,--out-implib,*|-Wl,--major-image-version,*|-Wl,--subsystem,*|-static-libgcc|-static-libstdc++) ;;
            # macOS: final-link options that a relocatable link (-r) refuses or has no use for
            -Wl,-search_paths_first|-Wl,-headerpad_max_install_names|-Wl,-dead_strip|-Wl,-dead_strip_dylibs|-Wl,-rpath,*) ;;
            -flto*) lto=1 ;;
            -fno-fat-lto-objects) ;;
            *.so|*.so.*|*.dylib|*.tbd|*.dll.a|*.lib|-l*|-pthread) libs+=("$x") ;;
            *) args+=("$x") ;;
        esac
    done
    # a -lNAME that is a static library this checkout built (build-deps/prefix: libusb, hidapi, libftdi for
    # openFPGALoader on Windows) goes into the object: synthgui's link, on another machine, has no build-deps/prefix
    local -a ldirs=() keep_libs=()
    for x in ${args[@]+"${args[@]}"}; do
        case "$x" in -L*) ldirs+=("$(abspath "$wd" "$(msys_path "${x#-L}")")") ;; esac
    done
    local bdreal d lib found
    bdreal=$(abspath "$PWD" "$bd")
    # and where this checkout installs them, in case the command names them without -L
    ldirs+=("$bdreal/prefix/lib")
    for x in ${libs[@]+"${libs[@]}"}; do
        found=
        case "$x" in
            -l:*) ;;
            -l*)
                for d in ${ldirs[@]+"${ldirs[@]}"}; do
                    case "$d" in "$bdreal"/*) ;; *) continue ;; esac
                    lib=$d/lib${x#-l}.a
                    if [ -f "$lib" ]; then found=$lib; break; fi
                done ;;
        esac
        if [ -n "$found" ]; then args+=("$found"); else keep_libs+=("$x"); fi
    done
    libs=(${keep_libs[@]+"${keep_libs[@]}"})
    # the -L directories outside this checkout go with the libraries, for synthgui's link to find them there too
    # (Homebrew's /opt/homebrew/lib, which is not on macOS's default search path); not on Windows, whose libraries are
    # in the prefix the package job unpacks
    if [ "$win" = 0 ] && [ ${#libs[@]} -gt 0 ]; then
        local -a dirs=()
        for d in ${ldirs[@]+"${ldirs[@]}"}; do
            case "$d" in "$bdreal"/*) ;; *) dirs+=("-L$d") ;; esac
        done
        libs=(${dirs[@]+"${dirs[@]}"} "${libs[@]}")
    fi
    if [ "$win" = 1 ]; then make_archive "$name" "$wd" ${libs[@]+"${libs[@]}"} -- "${args[@]}"; return; fi
    case $machine in *apple-darwin*) make_macho "$name" "$wd" "${a[0]}" "$lto" ${libs[@]+"${libs[@]}"} -- "${args[@]}"; return ;; esac
    local extra=()
    # one partition: GCC 15's partitioner fails on a relocatable LTO link (lto-partition.cc:236)
    [ $lto = 1 ] && extra=(-flto=auto -flto-partition=one -flinker-output=nolto-rel)
    # Windows: a COFF object holds at most 65279 sections, and a tool built with -ffunction-sections -fdata-sections
    # (Verilator, with ABC) has more: ld crashed writing it (exit 116, heap corruption).  The big-object format has no
    # such limit, and ld and objcopy read it like any other
    [ "$win" = 1 ] && extra+=(-Wl,--oformat=pe-bigobj-x86-64)
    (cd "$wd" && "${a[0]}" -r -nostdlib ${extra[@]+"${extra[@]}"} "${args[@]}" -o "$out/$name.raw.o")
    printf '%s\n' ${libs[@]+"${libs[@]}"} > "$out/$name.libs"
    $OBJCOPY --redefine-sym main="${name}_main" "$out/$name.raw.o" "$out/$name.ren.o"
    # strong (T D B R C G S) definitions outside COMDAT sections become local
    $NM -f sysv --defined-only -g "$out/$name.ren.o" |
        awk -F'|' -v keep="${name}_main" '{
            gsub(/ /, "", $1); gsub(/ /, "", $3); gsub(/ /, "", $7)
            if ($1 == "" || $1 == keep) next
            if ($3 ~ /^[WVvw]$/) { print $1 > "/dev/stderr"; next }               # weak: stays global
            if ($7 ~ /\$/ || $7 ~ /^\.gnu\.linkonce/) { print $1 > "/dev/stderr"; next }  # COFF COMDAT
            print $1
        }' > "$out/$name.localize" 2> "$out/$name.weak.u"
    LC_ALL=C sort -u "$out/$name.weak.u" > "$out/$name.weak"
    rm -f "$out/$name.weak.u"
    $OBJCOPY --localize-symbols="$out/$name.localize" "$out/$name.ren.o" "$out/$name.o"
    # no debug information (KEEP_DEBUG=1 keeps it): Verilator's object is 448 MB with it and 85 MB without, nextpnr's
    # 294 MB and 7 MB, which matters for a CI cache and a package; the code is the same
    [ -n "${KEEP_DEBUG:-}" ] || $OBJCOPY --strip-debug "$out/$name.o"
    drop_exports "$out/$name.o"
    rm -f "$out/$name.raw.o" "$out/$name.ren.o"
    say "$name: $(du -h "$out/$name.o" | cut -f1), $(wc -l < "$out/$name.localize") definitions local, libraries: ${libs[*]:-none}"
}

build_one() {
    local t=$1 wl
    case $t in
        verilator) wl=$(verilator_link) ;;
        nextpnr) wl=$(cmake_link "$bd/nextpnr" nextpnr-himbaechel) ;;
        sta) wl=$(cmake_link "$bd/OpenSTA" sta) ;;
        openfpgaloader) wl=$(cmake_link "$bd/openFPGALoader" openFPGALoader) ;;
        xc7frames2bit) wl=$(cmake_link "$bd/prjxray" xc7frames2bit) ;;
        tileverilog|lvs_equiv) wl=$(cmake_link "$bd/fasm2netlist" "$t") ;;
        *) echo "unknown tool $t" >&2; exit 1 ;;
    esac
    make_object "$t" "${wl%%$'\t'*}" "${wl#*$'\t'}"
}

all=(verilator nextpnr sta openfpgaloader xc7frames2bit tileverilog lvs_equiv)
tools=("$@")
[ ${#tools[@]} -gt 0 ] || tools=("${all[@]}")
for t in "${tools[@]}"; do build_one "$t"; done

# the weak symbols two tools share outside the standard library: one copy is kept, so they must be the same code
say "weak symbols shared between tools, outside the C++ standard library"
shared=0
names=()
for t in "${all[@]}"; do [ -f "$out/$t.weak" ] && names+=("$t"); done
for ((i = 0; i < ${#names[@]}; i++)); do
    for ((j = i + 1; j < ${#names[@]}; j++)); do
        s=$(LC_ALL=C comm -12 "$out/${names[i]}.weak" "$out/${names[j]}.weak" | c++filt |
            grep -vE 'std::|__gnu_cxx|__cxxabiv|^DW\.ref\.|^__x86|^\.refptr\.' || true)
        [ -n "$s" ] || continue
        shared=1
        echo "${names[i]} / ${names[j]}:"
        echo "$s" | sed 's/^/    /' | cut -c1-160 | head -8
    done
done
[ $shared = 1 ] || echo "none"
