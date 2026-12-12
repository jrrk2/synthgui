// winconsole -- synthgui.exe is a Windows GUI program (WIN32_EXECUTABLE, CMakeLists.txt), so starting it opens no
// console window behind it. Started from a Command Prompt or PowerShell for --tool, --run or --help, it writes to that
// console instead: what is not redirected (a pipe or a file, as when the flow starts a tool) is attached to the
// parent's console here, before anything is printed.
//
// The prompt does not wait for a GUI program, so the output can come after the next prompt. To wait for it and get
// the exit code: `start /wait /b bin\synthgui.exe --tool openFPGALoader --scan-usb` (Command Prompt), or pipe it,
// `bin\synthgui.exe --tool sta -version | more`.
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdio>
#include <io.h>

static bool missing(DWORD which) {
    const HANDLE h = GetStdHandle(which);
    return h == nullptr || h == INVALID_HANDLE_VALUE || GetFileType(h) == FILE_TYPE_UNKNOWN;
}

void attachParentConsole() {
    const bool out = missing(STD_OUTPUT_HANDLE), err = missing(STD_ERROR_HANDLE);
    if (!out && !err) return;                         // both redirected: the flow, or a pipe
    if (!AttachConsole(ATTACH_PARENT_PROCESS)) return;  // started from Explorer: no console, nothing to show
    if (out && freopen("CONOUT$", "w", stdout)) SetStdHandle(STD_OUTPUT_HANDLE, (HANDLE)_get_osfhandle(_fileno(stdout)));
    if (err && freopen("CONOUT$", "w", stderr)) SetStdHandle(STD_ERROR_HANDLE, (HANDLE)_get_osfhandle(_fileno(stderr)));
}
#endif
