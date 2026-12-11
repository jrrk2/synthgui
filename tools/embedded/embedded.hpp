// embedded -- the third-party tools linked into synthgui, so a package is one program to sign.
//
// With SYNTHGUI_STATIC_TOOLS (CMakeLists.txt) the build links the objects scripts/tool-objects.sh makes from each tool's
// own build: Verilator, nextpnr-himbaechel, OpenSTA, openFPGALoader, xc7frames2bit, tileverilog and lvs_equiv, each
// with its main renamed and its other definitions local.  `synthgui --tool verilator_bin ARGS` then runs Verilator in
// that process, and the flow (runDirect in main.cpp) starts a step's verilator_bin, nextpnr-himbaechel, ... as
// synthgui itself with --tool NAME: one signed executable, each tool still in a process of its own, as before (its
// memory, its globals and its exit() go with the process).
//
// Without SYNTHGUI_STATIC_TOOLS nothing is linked, tools() is empty and the flow runs the separate executables.
#pragma once
#include <string>
#include <vector>

namespace embedded {

struct Tool {
    const char* program;              // the executable's name in the projects' commands (and argv[0] for the tool)
    int (*main)(int argc, char** argv);
};

// the tools this build carries
const std::vector<Tool>& tools();

// the tool a step's program is, by its file name ("/x/nextpnr-himbaechel", "verilator_bin.exe"), or nullptr
const Tool* forProgram(const std::string& path);

}  // namespace embedded
