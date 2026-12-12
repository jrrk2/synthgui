# Releasing synthgui for Windows

How the Windows package is built, checked, signed and released, and what was learnt getting there. The build itself is
described in the README (*Windows*); this file is the release procedure.

## What a release is

`synthgui-VERSION-windows-x64.zip`: one folder that runs with nothing installed (no MSYS2, bash, Perl or Python).

| Path in the zip | Contents |
| --- | --- |
| `bin/` | `synthgui.exe`, with Verilator, nextpnr-himbaechel, OpenSTA, openFPGALoader, xc7frames2bit, tileverilog and lvs_equiv linked in; Qt (windeployqt), the MinGW runtime and the other DLLs it loads |
| `share/himbaechel/xilinx/` | nextpnr's xc7a50t and xc7vx485t chip databases |
| `build-deps/prefix/share/`, `lib/tcl8.6` | Verilator's include files, openFPGALoader's data, Tcl's script library for `sta` |
| `deps/prjxray-db/` | the Artix-7 and Virtex-7 families |
| `xc7/`, `projects/`, `example.json` | cell models and the example projects |
| `README-Windows.txt`, `LICENSE` | running it, the WinUSB driver step for JTAG, and the GPL-3.0 |

`synthgui.exe` is the only executable. It is a Windows GUI program (`WIN32_EXECUTABLE`), so no console window
opens behind it; started from a Command Prompt for `--tool` or `--run`, it writes to that prompt's console
(`winconsole.cpp`), and `start /wait /b bin\synthgui.exe ...` makes the prompt wait for it and keep its exit code. The flow
starts the tools with their output on pipes, which is left alone. The third-party tools are linked into it (*One program*, below), and the flow
starts each as `synthgui.exe --tool NAME`, a process of its own, as it started the separate executables before. synthgui
runs the step commands itself (`directPieces` in `main.cpp`), so no shell is needed.

## One program

So that one Authenticode signature covers every program in the package, the tools with their own maintainers are not
shipped as executables of their own:

1. `scripts/tool-objects.sh`, after `scripts/build-deps.sh`, takes the link command each tool's build used and links
   the same objects and static libraries with `-r` into one object per tool, `build-deps/toolobjs/NAME.o`. Its `main`
   is renamed `NAME_main`; its other strong definitions are made local, so two tools may define the same name (ABC
   inside Verilator and OpenSTA both carry a CUDD; tileverilog and lvs_equiv share `regmap.cpp`). Weak and COMDAT
   definitions (C++ inline and template code) stay global for the final link to merge, as within one program; the
   script lists any it finds in two tools outside the C++ standard library, which must be the same code (today: Eigen,
   shared by nextpnr and OpenSTA; FlexLexer's typeinfo; fasm2netlist's own library, in both of its tools). The shared
   and system libraries each named go to `NAME.libs`; a static library built into `build-deps/prefix` (libusb, hidapi,
   libftdi) goes into the object, since the package job has no `build-deps/prefix`.
2. `-DSYNTHGUI_STATIC_TOOLS=build-deps/toolobjs` links them into synthgui (`tools/embedded/`), and
   `synthgui.exe --tool verilator_bin ARGS` runs Verilator.
3. `runDirect` in `main.cpp` starts a step's `verilator_bin`, `nextpnr-himbaechel`, `sta`, ... as synthgui itself with
   `--tool`, recognising them by file name, so the project files are unchanged. Each still runs in its own process:
   its memory, its global state and its `exit()` go with that process, as they did with the separate executables.

Two things moved for this. nextpnr finds its chip databases from its executable's directory (`bin/`), so they are in
`share/himbaechel/` beside `bin/`. And OpenSTA's `tcl86.dll` is now in `bin/`, where it would look for its script
library at `lib/tcl8.6`; synthgui sets `TCL_LIBRARY` to `build-deps/prefix/lib/tcl8.6` for it instead. Verilator is
linked without jemalloc, which would have replaced the whole program's malloc.

`package-windows.sh` checks that each tool starts through `synthgui.exe --tool` with only Windows on the PATH.
`SEPARATE_TOOLS=1 scripts/package-windows.sh` packages them as separate executables, as before.

## Making a release (GitHub Actions)

`.github/workflows/windows-release.yml` builds everything from source on GitHub-hosted **Linux** runners with the
MinGW-w64 cross compiler (`scripts/cross-windows.sh`): no MSYS2 and no Windows runner. The libraries come from their
release sources, checked against the SHA-256s in the script. The libraries and each tool job's archives are cached
(keyed by `cross-windows.sh`, `tool-objects.sh` and the submodule commits each uses), so a release that changes none of
them only builds synthgui.exe and packages it; *Run workflow* with *rebuild* ticked builds everything again:

| Job | Builds |
| --- | --- |
| `libs` | static Boost, Qt base (with its host tools), Tcl, zlib, libusb, hidapi, libftdi, CUDD, CaDiCaL |
| `tools` (3 at once) | Verilator with ABC; nextpnr-himbaechel and both chip databases; OpenSTA, openFPGALoader, `xc7frames2bit`, tileverilog, lvs_equiv. Each job makes its tools' archives (`scripts/tool-objects.sh`) |
| `package` | synthgui.exe, statically linked with Qt, the C++ runtime and the tool archives; the folder; each tool started under Wine; the zip; the draft release |

`synthgui.exe` is then the package's only program and loads only Windows' own DLLs (the package step fails otherwise).
The same script builds it on any Linux machine: `scripts/cross-windows.sh` (all of it from scratch took 27 minutes on 20
cores; the steps are `libs tools toolobjs synthgui package check`, and each can be run again on its own).

Everything is compiled with `-fno-ipa-ra` (the script's compiler wrappers): in one statically linked program an inline
function's COMDAT copy comes from whichever object the linker takes first, and GCC's interprocedural register allocation
had Qt keep a pointer in a register that ABC's copy of `std::mt19937::_M_gen_rand` uses, which corrupted Qt's random
generator and crashed synthgui as it started its first tool. Tools run on synthgui's main thread, so `synthgui.exe` has
a 256 MB stack reserve (Verilator's recursion overflowed MinGW's 2 MB default).

`scripts/build-deps.sh` and `scripts/package-windows.sh` still build under MSYS2 MINGW64 on Windows itself, with
synthgui and Qt as DLLs; the release no longer uses them.

Steps:

1. Bump `SYNTHGUI_VERSION` in `CMakeLists.txt`: the zip's name comes from it. Commit and push.
2. Either test first: *Actions → Windows release → Run workflow*. The zip is the run's artifact `synthgui-windows`.
3. Or release: `git tag vX.Y.Z-windows && git push origin vX.Y.Z-windows`. The run does the same and also creates a
   **draft** release with the zip and its SHA-256.
4. Check the zip (below), then edit the draft's notes, using the v0.1.1-windows release as the model (download line, what
   is bundled, the driver step, the signing state, known issues, SHA-256, the commit it was built from), and publish.

If a job fails on something transient, *Re-run failed jobs* keeps the other jobs' artifacts. A re-run uses the commit
the run started from, so after fixing a script start a new run instead.

## Checking the zip before publishing

Download the run's artifact (`gh run download RUN --repo jrrk2/synthgui --name synthgui-windows`), unzip it to a new
folder, and with neither MSYS2 nor bash available (for example `PATH` set to `C:\Windows\System32;C:\Windows` and
`MSYS2_ROOT` pointing at a folder that does not exist, so synthgui cannot add `C:\msys64\mingw64\bin`):

- Start `bin\synthgui.exe` once (no console window may open behind it), and each tool in it once, prefixed with
  `start /wait /b` in a Command Prompt (`bin\synthgui.exe --tool nextpnr-himbaechel --version`,
  likewise `verilator_bin --version`, `sta -version`, `openFPGALoader --Version`, `xc7frames2bit --help`, `tileverilog`,
  `lvs_equiv`). On a PC with Smart App Control on, any refusal shows in the event log
  *Microsoft-Windows-CodeIntegrity/Operational* (event 3077).
- `bin\synthgui.exe --project projects\sonata_johnson.json --run synth,pnr,fom,sta,lvs,bit,uf2,program`, with a
  Sonata plugged in and its Interface 0 on WinUSB.
- `bin\synthgui.exe --project projects\johnson.json --run synth,pnr,lvs,bit` (VC707, xc7vx485t).
- Each step's result is in `%USERPROFILE%\synthgui-work\<project>\<step>.status` (`0` is success) and `<step>.log`.

The run of 2026-10-24 (40110127725) passed all of it on Windows 11 with Smart App Control on, except *program*, which
needed the Sonata plugged in. Its xc7vx485t chip database came out byte-identical to the one in the macOS 0.1.1 release.

## Signing (Certum, at approval)

`bin/synthgui.exe` is signed with a Certum Open Source Code Signing certificate ("Open Source Developer Jonathan
Kimmitt", issued by Certum Code Signing 2021 CA). The key stays in Certum's cloud and is reached through SimplySign
Desktop, which needs a one-time code from the SimplySign mobile app for each session, so the signature is not made on
a GitHub runner: the workflow builds an unsigned zip into a draft release, and approving the draft signs it.

    scripts/approve-release.sh v0.1.4 --dry-run     # check and sign into a work directory, GitHub untouched
    scripts/approve-release.sh v0.1.4               # sign, replace the draft's zip, SHA256SUMS and notes
    scripts/approve-release.sh v0.1.4 --publish     # the same (signed programs are left alone), then publish

It checks the draft's archives against its SHA256SUMS, signs (`scripts/sign-windows.sh`: SHA-256, Certum's timestamp,
the issuing certificate embedded, the result verified), rebuilds the zip with every other entry byte for byte as it
was, and rewrites the sums. `--sign 'build-deps/fasm2netlist/*.exe'` signs more than synthgui.exe.

On the approver's Linux machine:

- SimplySign Desktop (Certum's Linux package), running and logged in. It was built against libxml2 2.9: on a
  distribution that has only libxml2.so.16 (Ubuntu 26.04), put Ubuntu 24.04's `libxml2.so.2` and the libicu 74
  libraries it needs into `/opt/SimplySignDesktop`.
- `osslsigncode` (2.6 or later), OpenSC's `pkcs11-tool` and OpenSSL's `pkcs11-provider`, installed or unpacked under
  `SIGN_ROOT`. osslsigncode's older pkcs11 engine crashes with Certum's module; the provider works.
- No PIN is asked once SimplySign Desktop is logged in: anything running as that user can sign until it is logged
  out. Log out after a release.

The same by hand on a Windows PC where SimplySign is logged in, if the Linux route is not to hand: unzip the draft's
zip, `signtool sign /fd SHA256 /tr http://time.certum.pl /td SHA256 /a bin\synthgui.exe`, `signtool verify /pa /v` it,
zip the folder again under the same name and put it on the draft with `gh release upload TAG ZIP --clobber`, with the
new SHA-256 in the notes.

Until a release has been signed its notes say so. `synthgui.exe` is the package's one executable, and with the
third-party tools linked into it (*One program*) its signature covers them too. The DLLs (Qt, the MinGW runtime, Tcl,
Boost, zlib) are bundled unsigned.

Why signing matters: Windows 11's Smart App Control judges unsigned programs one by one and can block any of them, and
a user cannot allow a single program, only turn Smart App Control off (and Windows only lets it back on after a reset).
It blocked a stripped `openFPGALoader.exe` here while letting the unstripped one run, which is why the package leaves
openFPGALoader unstripped. That was the reason for *One program*: signing `synthgui.exe` now covers every tool the flow
runs, and Smart App Control has one signed program to judge instead of eight unsigned ones.

Other routes, looked at and not taken: Azure Artifact Signing
takes individual developers only in the US and Canada, and its organisation validation needs a legal entity in public
records, which a UK sole trader is not. Cloudflare issues TLS certificates, not code-signing ones. A signing service with
an API for CI would let the workflow sign by itself, if the by-hand step becomes a burden.

## Programming boards on Windows

openFPGALoader needs the board's JTAG interface on Microsoft's WinUSB driver, set once per board and PC with Zadig;
`README-Windows.txt` in the zip has the steps (Sonata: *Sonata (Interface 0)*, `0403 6011 00`; VC707: the Digilent
device's Interface 0, `0403 6010 00`, untested). Leave the other interfaces on FTDI's driver: they are the serial ports.
Vivado's Hardware Manager no longer sees an interface after the change; *Roll Back Driver* in Device Manager undoes it.

## Known issues

- OpenSTA reports `fmax = inf` on designs with carry chains: nextpnr's SDF names those cells `…$LUT$…`, the netlist
  `sta_prep` writes names them `…$legal$…`, so the paths are not timed. Not Windows-specific as far as is known; compare a
  macOS run's `sta.log`. nextpnr's own timing report (the Place & Route log) is right.
- The Sonata *Program (SONATA drive)* step copies to `/Volumes/SONATA`, the macOS mount point; on Windows use the drive
  letter or copy the UF2 by hand.
- JTAG on a VC707 has not been tried on Windows.

## Pitfalls met on the way

- **CRLF**: Git for Windows checks out with `core.autocrlf=true`, which breaks the autotools and generator scripts. Set
  `core.autocrlf false` before cloning (the workflow does).
- **MSYS2 mirrors** sometimes stall ("Operation too slow"), failing the whole pacman transaction: the workflow retries
  the package install three times.
- **prjxray-db symlinks** (`virtex7/tileconn.json`, `kintex7/xc7k420t`): real symlinks on the runner, text files in a
  checkout with `core.symlinks` off. `package-windows.sh` copies their targets. (The 0.1.1-windows zip has the 23-byte
  text file as `virtex7/tileconn.json`; the flow's readers prefer the per-device file, so it worked regardless.)
- **Memory**: building locally with 8 GB, use `JOBS=2` or `3`, and make the xc7vx485t chip database on a run of its own
  (`CHIPDBS`); it takes several GB.
- **MSYS2 from Git for Windows' bash** loses the whole environment: export `MSYSTEM=MINGW64`, `OS=Windows_NT` and
  `USERPROFILE` inside the `bash -c` command, then `source /etc/profile`.
- **nextpnr with LTO** fails to link under MinGW ("defined in discarded section .gnu.linkonce"): `build-deps.sh` turns
  it off on Windows.

## History

- v0.1.1-windows (2026-10-24): first Windows release, built locally with `scripts/package-windows.sh` from commit
  f80ef5e, unsigned; its xc7vx485t chip database was copied from the macOS 0.1.1 release.
- 2026-10-24: the workflow's first complete run (40110127725) built the same package on GitHub, all from source.
