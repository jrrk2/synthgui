// embedded -- see embedded.hpp.  SYNTHGUI_TOOL_<name> is defined (CMakeLists.txt) for each object the build links.
#include "embedded.hpp"

#include <algorithm>
#include <cctype>

// the renamed mains (scripts/tool-objects.sh: main becomes <name>_main, a C symbol)
extern "C" {
#ifdef SYNTHGUI_TOOL_verilator
int verilator_main(int, char**);
#endif
#ifdef SYNTHGUI_TOOL_nextpnr
int nextpnr_main(int, char**);
#endif
#ifdef SYNTHGUI_TOOL_sta
int sta_main(int, char**);
#endif
#ifdef SYNTHGUI_TOOL_openfpgaloader
int openfpgaloader_main(int, char**);
#endif
#ifdef SYNTHGUI_TOOL_xc7frames2bit
int xc7frames2bit_main(int, char**);
#endif
#ifdef SYNTHGUI_TOOL_tileverilog
int tileverilog_main(int, char**);
#endif
#ifdef SYNTHGUI_TOOL_lvs_equiv
int lvs_equiv_main(int, char**);
#endif
}

namespace embedded {

const std::vector<Tool>& tools() {
    static const std::vector<Tool> t = {
#ifdef SYNTHGUI_TOOL_verilator
        {"verilator_bin", verilator_main},
#endif
#ifdef SYNTHGUI_TOOL_nextpnr
        {"nextpnr-himbaechel", nextpnr_main},
#endif
#ifdef SYNTHGUI_TOOL_sta
        {"sta", sta_main},
#endif
#ifdef SYNTHGUI_TOOL_openfpgaloader
        {"openFPGALoader", openfpgaloader_main},
#endif
#ifdef SYNTHGUI_TOOL_xc7frames2bit
        {"xc7frames2bit", xc7frames2bit_main},
#endif
#ifdef SYNTHGUI_TOOL_tileverilog
        {"tileverilog", tileverilog_main},
#endif
#ifdef SYNTHGUI_TOOL_lvs_equiv
        {"lvs_equiv", lvs_equiv_main},
#endif
    };
    return t;
}

const Tool* forProgram(const std::string& path) {
    std::string name = path.substr(path.find_last_of("/\\") + 1);
    // the projects name the programs without .exe; Windows may hand them back with it, in any case
    if (name.size() > 4) {
        std::string ext = name.substr(name.size() - 4);
        std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return (char)std::tolower(c); });
        if (ext == ".exe") name.resize(name.size() - 4);
    }
    for (const Tool& t : tools())
        if (name == t.program) return &t;
    return nullptr;
}

}  // namespace embedded
