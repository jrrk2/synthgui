// autotune -- choose nextpnr-himbaechel (xilinx) options for one design in a time budget, then place and route with them.
//
//   synthgui --tool autotune [--budget S] [--jobs N] [--cores C] [--dir D] [--margin F] [--rank fom|estimate] [--dry-run]
//                            -- NEXTPNR ARGS...
//
// NEXTPNR ARGS is the place-and-route command as the project runs it ({nextpnr} --device ... --json ... -o fasm=...).
// Most of what the series of nextpnr pull requests from openXC7/nextpnr#252 adds is off unless asked for, and which of
// it helps depends on the design: the static placer routes the dense Sonata builds HeAP does not, the carry options
// help carry-heavy logic and cost a DSP design, the join rule gains Fmax where the route converges. So, within the
// budget (default 300 s):
//
//   1. what the binary offers: its placers (--help) and its uarch options with their defaults (-o help);
//   2. the design: cell counts, carry chains and fanout from the --json netlist, utilisation from a --pack-only run;
//   3. wave 1, the placers: each candidate placed (--no-route) in parallel and ranked (RANKING below);
//   4. wave 2, on the best placer: each option that acts before routing flipped from its default, one per run, kept
//      if it ranks above the plain run (by the estimate, by more than the margin: default 2%, the noise of one seed);
//   5. the route-stage options by rule (the router cannot be judged from a placement);
//
// then the command is run once more, whole, with the chosen options, and its output passed through. A probe that is
// not done by its wave's deadline is stopped and does not count; with nothing scored the options are the rules'. An
// option the command already sets is left as it is. D (default: the directory of the --write file, else .) gets
// autotune/ with every probe's log and autotune.json with the features, the probes and the choice. --dry-run stops
// before the final run and prints the options.
//
// RANKING (--rank fom, the default, where the binary's -o place-metrics writes a "fom:" line): a placement is judged by
// what predicts its routed result, in this order, each step deciding only when the difference is beyond its noise:
//   1. congestion: the share of placed cells in tiles over RUDY demand 300 (differs by more than 0.1 point and 10%),
//      then the RUDY overflow over 250 per cell (by more than 0.5 and 10%): the lower is better;
//   2. path winding: the mean total turning of the worst paths (by more than 10%): the lower is better;
//   3. the post-placement Fmax estimate, by more than the margin: the higher is better.
// On the photoframe (legend64 sonata, xc7a50t) the estimate ranked the routed layouts backwards: its two best did not
// route, and over the four that did its rank correlation with the routed Fmax was -0.4, against +0.8 for winding;
// congestion separated the layouts router2 routed (0.04% or fewer cells over 300) from four of the five it did not
// (0.17% or more).  --rank estimate ranks by the estimate alone, as before.
//
// Probes run as processes of their own: posix_spawn in a process group, or on Windows CreateProcess in a job object, so
// a probe stopped at its deadline takes whatever it started with it. A tool linked into this program (tools/embedded/)
// runs as this program with --tool NAME, as the flow runs it.
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#endif
#include "../common/minijson.hpp"
#include "../common/toolio.hpp"
#include "../embedded/embedded.hpp"

#ifndef _WIN32
extern char** environ;
#endif

namespace {

using Clock = std::chrono::steady_clock;
using Args = std::vector<std::string>;

double secs_since(Clock::time_point t0) { return std::chrono::duration<double>(Clock::now() - t0).count(); }

std::string read_text(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

bool starts_with(const std::string& s, const std::string& p) { return s.compare(0, p.size(), p) == 0; }

std::string json_str(const std::string& s) {
    std::string o = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\') o += '\\', o += c;
        else if (c == '\n') o += "\\n";
        else if ((unsigned char)c < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", c); o += b; }
        else o += c;
    }
    return o + "\"";
}

std::string join(const Args& a, const char* sep = " ") {
    std::string o;
    for (size_t i = 0; i < a.size(); i++) o += (i ? sep : "") + a[i];
    return o;
}

// ------------------------------------------------------------------ processes

// the program a probe runs: a tool linked into this program (tools/embedded/) is this program with --tool NAME, as the
// flow starts it (runDirect in flow.h); anything else as named
std::string self_exe() {
#ifdef _WIN32
    std::wstring w(32768, L'\0');
    DWORD n = GetModuleFileNameW(nullptr, w.data(), (DWORD)w.size());
    w.resize(n);
    int len = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), len, nullptr, nullptr);
    return s;
#elif defined(__APPLE__)
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string s(size, '\0');
    if (_NSGetExecutablePath(s.data(), &size) != 0) return {};
    s.resize(strlen(s.c_str()));
    return s;
#else
    char b[4096];
    ssize_t n = readlink("/proc/self/exe", b, sizeof b - 1);
    return n > 0 ? std::string(b, (size_t)n) : std::string();
#endif
}

Args resolve(const Args& argv) {
    if (argv.empty()) return argv;
    const embedded::Tool* t = embedded::forProgram(argv[0]);
    if (!t) return argv;
    std::string self = self_exe();
    if (self.empty()) return argv;
    Args a{self, "--tool", t->program};
    a.insert(a.end(), argv.begin() + 1, argv.end());
    return a;
}

// an exit status as a shell gives it: the code, or 128 + the signal that ended it (an assertion's abort: 134). -1 is kept
// for a run this tool stopped at a deadline, so a crash is never taken for a run that was only slow.
#ifdef _WIN32

// Windows: each probe in a job object of its own, so a stop also ends whatever it started; output to its log through an
// inherited handle. A crash's NTSTATUS (0xC0000005 ...) counts as 255.
struct Proc {
    HANDLE process = nullptr;
    HANDLE job = nullptr;
    std::string log;
    bool ok() const { return process != nullptr; }
};

std::wstring widen(const std::string& s) {
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(len, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), len);
    return w;
}

// one argument as CommandLineToArgvW (and the C runtime) reads it back
void quote_arg(std::wstring& cmd, const std::wstring& a) {
    if (!cmd.empty()) cmd += L' ';
    if (!a.empty() && a.find_first_of(L" \t\n\v\"") == std::wstring::npos) { cmd += a; return; }
    cmd += L'"';
    for (size_t i = 0;; i++) {
        size_t bs = 0;
        while (i < a.size() && a[i] == L'\\') i++, bs++;
        if (i == a.size()) { cmd.append(bs * 2, L'\\'); break; }
        if (a[i] == L'"') cmd.append(bs * 2 + 1, L'\\');
        else cmd.append(bs, L'\\');
        cmd += a[i];
    }
    cmd += L'"';
}

int exit_code(DWORD code) { return code > 255 ? 255 : (int)code; }

// start argv with its standard handles as given (inheritable), in a new job; Proc.process null when it did not start
Proc start(const Args& argv0, HANDLE in, HANDLE out) {
    Args argv = resolve(argv0);
    Proc p;
    std::wstring cmd;
    for (auto& s : argv) quote_arg(cmd, widen(s));
    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = in;
    si.hStdOutput = out;
    si.hStdError = out;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr, nullptr,
                        &si, &pi))
        return p;
    p.job = CreateJobObjectW(nullptr, nullptr);
    if (p.job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(p.job, JobObjectExtendedLimitInformation, &li, sizeof li);
        AssignProcessToJobObject(p.job, pi.hProcess);
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    p.process = pi.hProcess;
    return p;
}

HANDLE open_inheritable(const std::wstring& path, bool write) {
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    return CreateFileW(path.c_str(), write ? GENERIC_WRITE : GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                       write ? CREATE_ALWAYS : OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
}

// start argv with stdout and stderr to log
Proc spawn(const Args& argv, const std::string& log) {
    HANDLE out = open_inheritable(widen(log), true);
    HANDLE in = open_inheritable(L"NUL", false);
    Proc p;
    if (out != INVALID_HANDLE_VALUE && in != INVALID_HANDLE_VALUE) p = start(argv, in, out);
    if (out != INVALID_HANDLE_VALUE) CloseHandle(out);
    if (in != INVALID_HANDLE_VALUE) CloseHandle(in);
    p.log = log;
    return p;
}

void release(Proc& p) {
    if (p.process) CloseHandle(p.process);
    if (p.job) CloseHandle(p.job);
    p.process = p.job = nullptr;
}

// whether p has ended, with its exit code; not waiting
bool finished(Proc& p, int& rc) {
    if (WaitForSingleObject(p.process, 0) != WAIT_OBJECT_0) return false;
    DWORD code = 255;
    GetExitCodeProcess(p.process, &code);
    rc = exit_code(code);
    release(p);
    return true;
}

void stop(Proc& p) {
    if (!p.process) return;
    if (p.job) TerminateJobObject(p.job, 1);
    else TerminateProcess(p.process, 1);
    WaitForSingleObject(p.process, 5000);
    release(p);
}

// run argv with its output passed through as it comes; its exit code
int run_through(const Args& argv) {
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE rd, wr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return -1;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    HANDLE in = open_inheritable(L"NUL", false);
    Proc p = start(argv, in, wr);
    CloseHandle(wr);
    if (in != INVALID_HANDLE_VALUE) CloseHandle(in);
    if (!p.ok()) { CloseHandle(rd); return -1; }
    char buf[4096];
    DWORD n;
    while (ReadFile(rd, buf, sizeof buf, &n, nullptr) && n > 0) toolio::write(false, buf, n);
    CloseHandle(rd);
    WaitForSingleObject(p.process, INFINITE);
    int rc = 255;
    finished(p, rc);
    return rc;
}

#else

struct Proc {
    pid_t pid = -1;
    std::string log;
    bool ok() const { return pid > 0; }
};

// start argv with stdout and stderr to log, in a process group of its own (so a stop reaches its threads' children)
Proc spawn(const Args& argv0, const std::string& log) {
    Args argv = resolve(argv0);
    Proc p;
    p.log = log;
    std::vector<char*> cargv;
    for (auto& s : argv) cargv.push_back(const_cast<char*>(s.c_str()));
    cargv.push_back(nullptr);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    posix_spawn_file_actions_adddup2(&fa, 1, 2);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawnattr_t at;
    posix_spawnattr_init(&at);
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETPGROUP);
    posix_spawnattr_setpgroup(&at, 0);
    if (posix_spawnp(&p.pid, cargv[0], &fa, &at, cargv.data(), environ) != 0) p.pid = -1;
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&at);
    return p;
}

int exit_code(int st) { return WIFEXITED(st) ? WEXITSTATUS(st) : WIFSIGNALED(st) ? 128 + WTERMSIG(st) : 255; }

bool finished(Proc& p, int& rc) {
    int st = 0;
    if (waitpid(p.pid, &st, WNOHANG) != p.pid) return false;
    rc = exit_code(st);
    p.pid = -1;
    return true;
}

void stop(Proc& p) {
    if (p.pid <= 0) return;
    kill(-p.pid, SIGTERM);
    for (int i = 0; i < 20; i++) {
        if (waitpid(p.pid, nullptr, WNOHANG) == p.pid) { p.pid = -1; return; }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    kill(-p.pid, SIGKILL);
    waitpid(p.pid, nullptr, 0);
    p.pid = -1;
}

// run argv with its output passed through as it comes; its exit code
int run_through(const Args& argv0) {
    Args argv = resolve(argv0);
    int fds[2];
    if (pipe(fds) != 0) return -1;
    std::vector<char*> cargv;
    for (auto& s : argv) cargv.push_back(const_cast<char*>(s.c_str()));
    cargv.push_back(nullptr);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, fds[1], 1);
    posix_spawn_file_actions_adddup2(&fa, fds[1], 2);
    posix_spawn_file_actions_addclose(&fa, fds[0]);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    pid_t pid;
    int rc = posix_spawnp(&pid, cargv[0], &fa, nullptr, cargv.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    close(fds[1]);
    if (rc != 0) { close(fds[0]); return -1; }
    char buf[4096];
    ssize_t n;
    while ((n = read(fds[0], buf, sizeof buf)) > 0) toolio::write(false, buf, (size_t)n);
    close(fds[0]);
    int st = 0;
    waitpid(pid, &st, 0);
    return exit_code(st);
}

#endif

// run argv to completion (or the deadline); its exit code, -1 when stopped or not started
int run_wait(const Args& argv, const std::string& log, Clock::time_point deadline) {
    Proc p = spawn(argv, log);
    if (!p.ok()) return -1;
    while (true) {
        int rc;
        if (finished(p, rc)) return rc;
        if (Clock::now() >= deadline) { stop(p); return -1; }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
}

// ------------------------------------------------------------------ the command

// The user's nextpnr command, read for what the probes need: the device, the netlist, the outputs to leave out, and the
// options it already sets (left alone).
struct Command {
    Args argv;
    std::string json, write_path;
    std::set<std::string> long_opts;  // "--placer" ...
    std::set<std::string> vopts;      // "join-rule" ... (from -o key=value)

    static bool takes_value(const std::string& a) {
        static const std::set<std::string> flags = {"--pack-only", "--no-route", "--no-place", "--timing-allow-fail",
                                                    "--placer-heap-congestion-spread", "--placer-heap-no-ctrl-set",
                                                    "--verbose", "--debug", "--quiet", "--no-tmdriv", "--report-json",
                                                    "--static-dump-density", "--parallel-refine", "--randomize-seed",
                                                    "--ignore-loops", "--no-print-critical-path-source", "--detailed-timing-report",
                                                    "--router2-heatmap", "--force", "--test", "--gui", "--version", "-V", "-v", "-q"};
        return starts_with(a, "-") && !flags.count(a) && a.find('=') == std::string::npos;
    }

    void parse() {
        for (size_t i = 1; i < argv.size(); i++) {
            const std::string& a = argv[i];
            if (a == "-o" || a == "--vopt") {
                if (i + 1 < argv.size()) {
                    std::string kv = argv[++i];
                    vopts.insert(kv.substr(0, kv.find('=')));
                }
                continue;
            }
            if (starts_with(a, "--")) {
                std::string key = a.substr(0, a.find('='));
                long_opts.insert(key);
                std::string val;
                if (a.find('=') != std::string::npos) val = a.substr(a.find('=') + 1);
                else if (takes_value(a) && i + 1 < argv.size()) val = argv[++i];
                if (key == "--json") json = val;
                if (key == "--write") write_path = val;
            }
        }
    }

    // the command without its outputs (fasm, placement, routed JSON, SDF, reports) and without what a probe sets itself
    Args probe_base() const {
        static const std::set<std::string> drop_long = {"--write", "--sdf", "--report", "--detailed-timing-report",
                                                        "--placed-svg", "--routed-svg", "--threads"};
        static const std::set<std::string> drop_vopt = {"fasm", "placement", "arc-delays", "place-metrics", "pr-interface"};
        Args out{argv[0]};
        for (size_t i = 1; i < argv.size(); i++) {
            const std::string& a = argv[i];
            if (a == "-o" || a == "--vopt") {
                if (i + 1 < argv.size()) {
                    const std::string& kv = argv[++i];
                    if (!drop_vopt.count(kv.substr(0, kv.find('=')))) { out.push_back(a); out.push_back(kv); }
                }
                continue;
            }
            std::string key = a.substr(0, a.find('='));
            if (drop_long.count(key)) {
                if (a.find('=') == std::string::npos && takes_value(a) && i + 1 < argv.size()) i++;
                continue;
            }
            out.push_back(a);
        }
        return out;
    }
};

// ------------------------------------------------------------------ what the binary offers

struct Caps {
    std::set<std::string> placers;
    std::map<std::string, bool> vopt_default_on;  // option -> on by default (from its help text)
    std::set<std::string> vopts;
    bool has(const std::string& o) const { return vopts.count(o) != 0; }
};

Caps read_caps(const Command& cmd, const std::string& dir, Clock::time_point deadline) {
    Caps c;
    std::string h1 = dir + "/help.txt", h2 = dir + "/vopt-help.txt";
    run_wait({cmd.argv[0], "--help"}, h1, deadline);
    std::string help = read_text(h1);
    // "--placer arg   placer algorithm to use; available: sa,\n   heap, static; default: heap"
    size_t p = help.find("placer algorithm to use; available:");
    if (p != std::string::npos) {
        size_t e = help.find("default:", p);
        std::string list = help.substr(p, e == std::string::npos ? 80 : e - p);
        for (const char* pl : {"sa", "heap", "static"})
            if (list.find(std::string(" ") + pl) != std::string::npos) c.placers.insert(pl);
    }
    // -o help needs the device (it picks the uarch)
    Args a{cmd.argv[0]};
    for (size_t i = 1; i + 1 < cmd.argv.size(); i++)
        if (cmd.argv[i] == "--device" || cmd.argv[i] == "--chipdb") { a.push_back(cmd.argv[i]); a.push_back(cmd.argv[i + 1]); }
    a.push_back("-o");
    a.push_back("help");
    run_wait(a, h2, deadline);
    std::istringstream in(read_text(h2));
    std::string line, cur;
    std::map<std::string, std::string> text;
    while (std::getline(in, line)) {
        size_t q = line.find("--vopt ");
        if (q != std::string::npos) {
            std::string rest = line.substr(q + 7);
            cur = rest.substr(0, rest.find('='));
            size_t d = rest.find('>');
            text[cur] = d == std::string::npos ? "" : rest.substr(d + 1);
            c.vopts.insert(cur);
        } else if (!cur.empty()) text[cur] += " " + line;
    }
    for (auto& kv : text) {
        std::string t = kv.second;
        t.erase(0, t.find_first_not_of(' '));
        // "off: ..." describes turning off something that is on; "1: ..." / "on: ..." something off; "on/off: ... (off by
        // default" says so
        bool on = starts_with(t, "off:") || t.find("on by default") != std::string::npos ||
                  t.find("(removed by default)") != std::string::npos;
        if (t.find("off by default") != std::string::npos || t.find("off unless given") != std::string::npos) on = false;
        c.vopt_default_on[kv.first] = on;
    }
    return c;
}

// ------------------------------------------------------------------ the design

struct Features {
    long cells = 0, luts = 0, ffs = 0, carry4 = 0, dsp = 0, bram = 0, lutram = 0;
    long longest_carry = 0, carry_chains = 0;
    long max_fanout = 0, nets_fanout_over_64 = 0;
    std::map<std::string, std::pair<long, long>> util;  // bel type -> used, available (from --pack-only)
    double util_of(const std::string& t) const {
        auto it = util.find(t);
        return it == util.end() || it->second.second == 0 ? 0.0 : double(it->second.first) / it->second.second;
    }
    double carry_share() const { return luts ? 4.0 * carry4 / luts : 0.0; }
};

void read_netlist(const std::string& path, Features& f) {
    minijson::JV top = minijson::json_file(path);
    const minijson::JV* mods = top.get("modules");
    if (!mods) return;
    const minijson::JV* m = nullptr;
    for (auto& kv : mods->o) {
        const minijson::JV* at = kv.second.get("attributes");
        const minijson::JV* t = at ? at->get("top") : nullptr;
        if (t && (t->t == minijson::JV::Num ? t->n != 0 : !t->s.empty() && t->s.find_first_not_of('0') != std::string::npos)) {
            m = &kv.second;
            break;
        }
    }
    if (!m && mods->o.size() == 1) m = &mods->o[0].second;
    if (!m) return;
    const minijson::JV* cells = m->get("cells");
    if (!cells) return;
    std::unordered_map<long, long> fanout;               // net bit -> input pins on it
    std::unordered_map<long, size_t> carry_by_co3;        // CO[3] bit -> CARRY4 index
    std::vector<long> carry_ci;                           // CI bit of each CARRY4 (-1: none)
    for (auto& ckv : cells->o) {
        const minijson::JV& c = ckv.second;
        const minijson::JV* ty = c.get("type");
        std::string t = ty ? ty->s : "";
        f.cells++;
        if (starts_with(t, "LUT") && t.size() == 4) f.luts++;
        else if (starts_with(t, "FD")) f.ffs++;
        else if (t == "CARRY4") f.carry4++;
        else if (starts_with(t, "DSP48")) f.dsp++;
        else if (starts_with(t, "RAMB")) f.bram++;
        else if (starts_with(t, "RAM") || starts_with(t, "SRL")) f.lutram++;
        const minijson::JV* conns = c.get("connections");
        const minijson::JV* dirs = c.get("port_directions");
        if (!conns) continue;
        for (auto& pkv : conns->o) {
            const minijson::JV* d = dirs ? dirs->get(pkv.first) : nullptr;
            bool input = !d || d->s == "input";
            for (auto& b : pkv.second.a)
                if (b.t == minijson::JV::Num && input) fanout[(long)b.n]++;
        }
        if (t == "CARRY4") {
            const minijson::JV* co = conns->get("CO");
            const minijson::JV* ci = conns->get("CI");
            long ci_bit = ci && !ci->a.empty() && ci->a[0].t == minijson::JV::Num ? (long)ci->a[0].n : -1;
            if (co && co->a.size() == 4 && co->a[3].t == minijson::JV::Num) carry_by_co3[(long)co->a[3].n] = carry_ci.size();
            carry_ci.push_back(ci_bit);
        }
    }
    for (auto& kv : fanout) {
        f.max_fanout = std::max(f.max_fanout, kv.second);
        if (kv.second > 64) f.nets_fanout_over_64++;
    }
    // chains: a CARRY4 whose CI is another's CO[3] continues it
    std::vector<long> len(carry_ci.size(), 0);
    std::vector<char> is_next(carry_ci.size(), 0);
    for (size_t i = 0; i < carry_ci.size(); i++)
        if (carry_ci[i] >= 0 && carry_by_co3.count(carry_ci[i])) is_next[i] = 1;
    std::unordered_map<size_t, size_t> next;  // carry -> the carry its CO[3] feeds
    for (size_t i = 0; i < carry_ci.size(); i++)
        if (carry_ci[i] >= 0) {
            auto it = carry_by_co3.find(carry_ci[i]);
            if (it != carry_by_co3.end()) next[it->second] = i;
        }
    for (size_t i = 0; i < carry_ci.size(); i++) {
        if (is_next[i]) continue;
        f.carry_chains++;
        long n = 1;
        size_t cur = i;
        for (auto it = next.find(cur); it != next.end() && n < 100000; it = next.find(cur)) { cur = it->second; n++; }
        f.longest_carry = std::max(f.longest_carry, n);
    }
}

void read_utilisation(const std::string& log, Features& f) {
    std::istringstream in(read_text(log));
    std::string line;
    bool on = false;
    while (std::getline(in, line)) {
        if (line.find("Device utilisation:") != std::string::npos) { on = true; continue; }
        if (!on) continue;
        size_t c = line.find(':', 6);
        size_t s = line.find('/');
        if (c == std::string::npos || s == std::string::npos || s < c) { if (!f.util.empty()) break; continue; }
        std::string name = line.substr(5, c - 5);
        name.erase(0, name.find_first_not_of(" \t"));
        long used = atol(line.c_str() + c + 1), avail = atol(line.c_str() + s + 1);
        f.util[name] = {used, avail};
    }
}

// ------------------------------------------------------------------ probes

struct Probe {
    std::string name;
    Args extra;          // options this probe adds
    std::string why;
    std::string log = {};
    int rc = -2;          // -2 not run, -1 stopped
    double secs = 0;
    double score = 0;     // worst over the clocks of the estimated Fmax over its target (0: none)
    std::string fmax_text = {};
    double mean_tiles = -1;  // place-metrics: mean length of all timed connections (a congestion hint)
    bool route = false;      // placed and routed, scored by the router's final timing report
    // -o place-metrics's "fom:" line (place_fom.h): congestion and winding
    bool fom = false;
    double hot = 0, over250 = 0, turn = 0, revs = 0, cl_crit = 0;
};

// the "fom:" line: "fom: fmax F tort T revs R turn U over250 O hot H cl_all A cl_crit C"
void read_fom(const std::string& path, Probe& pr) {
    std::istringstream in(read_text(path));
    std::string line;
    while (std::getline(in, line)) {
        if (!starts_with(line, "fom:")) continue;
        std::istringstream w(line.substr(4));
        std::string k;
        double v;
        std::map<std::string, double> m;
        while (w >> k >> v) m[k] = v;
        if (!m.count("hot") || !m.count("over250") || !m.count("turn")) return;
        pr.fom = true;
        pr.hot = m["hot"], pr.over250 = m["over250"], pr.turn = m["turn"];
        pr.revs = m.count("revs") ? m["revs"] : 0, pr.cl_crit = m.count("cl_crit") ? m["cl_crit"] : 0;
    }
}

bool rank_by_fom = true;

// a beyond b by more than both an absolute and a relative step (the noise of one seed)
bool beyond(double a, double b, double abs_step, double rel_step) {
    return a - b > std::max(abs_step, rel_step * std::min(std::fabs(a), std::fabs(b)));
}

// does a rank above b (RANKING)?  Probes without a "fom:" line, routed ones, and --rank estimate: by the score.
bool ranks_above(const Probe& a, const Probe& b, double margin, std::string* why = nullptr) {
    auto say = [&](const char* fmt, double x, double y) {
        if (why) { char t[160]; snprintf(t, sizeof t, fmt, x, y); *why = t; }
        return true;
    };
    if (rank_by_fom && a.fom && b.fom && !a.route && !b.route) {
        if (beyond(b.hot, a.hot, 0.1, 0.1)) return say("less congested: %.2f%% of cells in hot tiles against %.2f%%", a.hot, b.hot);
        if (beyond(a.hot, b.hot, 0.1, 0.1)) return false;
        if (beyond(b.over250, a.over250, 0.5, 0.1)) return say("less congested: overflow %.2f per cell against %.2f", a.over250, b.over250);
        if (beyond(a.over250, b.over250, 0.5, 0.1)) return false;
        if (beyond(b.turn, a.turn, 0.0, 0.1)) return say("straighter critical paths: turning %.2f against %.2f", a.turn, b.turn);
        if (beyond(a.turn, b.turn, 0.0, 0.1)) return false;
    }
    if (b.score <= 0) return a.score > 0 && say("scored: %.3f against %.3f", a.score, b.score);
    return a.score > b.score * (1 + margin) && say("estimate %.3f against %.3f", a.score, b.score);
}

// -o place-metrics's file: "clock X period P ns; worst setup slack S ns; estimated Fmax F MHz" per clock, and "all timed
// connections: N, T tiles (mean M)". Every placer gets the same analysis there, which its own log does not promise (the
// static placer's dp refinement prints no timing).
double score_metrics(const std::string& path, std::string& text, double& mean_tiles) {
    std::istringstream in(read_text(path));
    std::string line;
    double worst = 0;
    bool any = false;
    text.clear();
    while (std::getline(in, line)) {
        if (starts_with(line, "clock ")) {
            size_t pe = line.find(" period "), fm = line.find("estimated Fmax ");
            if (pe == std::string::npos || fm == std::string::npos) continue;
            double period = atof(line.c_str() + pe + 8), fmax = atof(line.c_str() + fm + 15);
            double r = period > 0 ? fmax * period / 1000.0 : fmax;
            if (!any || r < worst) worst = r;
            any = true;
            char b[160];
            snprintf(b, sizeof b, "%s%s %.2f MHz", text.empty() ? "" : ", ", line.substr(6, pe - 6).c_str(), fmax);
            text += b;
        } else if (starts_with(line, "all timed connections:")) {
            size_t m = line.find("(mean ");
            if (m != std::string::npos) mean_tiles = atof(line.c_str() + m + 6);
        }
    }
    return any ? worst : 0;
}

// "Info: Max frequency for clock 'clk': 123.45 MHz (PASS at 100.00 MHz)": the last report's worst ratio
double score_log(const std::string& log, std::string& text) {
    std::istringstream in(read_text(log));
    std::string line;
    std::map<std::string, std::pair<double, double>> last;  // clock -> fmax, target
    while (std::getline(in, line)) {
        size_t p = line.find("Max frequency for clock");
        if (p == std::string::npos) continue;
        size_t q1 = line.find('\'', p), q2 = q1 == std::string::npos ? q1 : line.find('\'', q1 + 1);
        size_t c = line.find("': ", p);
        if (q1 == std::string::npos || q2 == std::string::npos || c == std::string::npos) continue;
        double fmax = atof(line.c_str() + c + 3);
        size_t at = line.find(" at ", c);
        double target = at == std::string::npos ? 0 : atof(line.c_str() + at + 4);
        last[line.substr(q1 + 1, q2 - q1 - 1)] = {fmax, target};
    }
    double worst = 0;
    bool any = false;
    text.clear();
    for (auto& kv : last) {
        double r = kv.second.second > 0 ? kv.second.first / kv.second.second : kv.second.first;
        if (!any || r < worst) worst = r;
        any = true;
        char b[160];
        snprintf(b, sizeof b, "%s%s %.2f MHz", text.empty() ? "" : ", ", kv.first.c_str(), kv.second.first);
        text += b;
    }
    return any ? worst : 0;
}

// run the probes, at most jobs at a time, each with threads threads, until the deadline. At soft (if given), keep_going
// decides whether the ones still running may go on to the deadline; none start after it.
void run_probes(std::vector<Probe>& probes, const Args& base, const std::string& dir, int jobs, int threads,
                Clock::time_point deadline, bool metrics, Clock::time_point soft = Clock::time_point::max(),
                const std::function<bool()>& keep_going = nullptr) {
    bool soft_passed = false;
    struct Running { size_t idx; Proc p; Clock::time_point t0; };
    std::vector<Running> running;
    size_t next = 0;
    while (next < probes.size() || !running.empty()) {
        while (running.size() < (size_t)jobs && next < probes.size() && Clock::now() < deadline) {
            Probe& pr = probes[next];
            Args a = base;
            a.insert(a.end(), pr.extra.begin(), pr.extra.end());
            if (!pr.route) a.push_back("--no-route");
            a.push_back("--threads");
            a.push_back(std::to_string(threads));
            pr.log = dir + "/probe-" + pr.name + ".log";
            if (metrics && !pr.route) {
                a.push_back("-o");
                a.push_back("place-metrics=" + dir + "/probe-" + pr.name + ".metrics");
            }
            {
                std::ofstream cmdf(dir + "/probe-" + pr.name + ".cmd");
                cmdf << join(a) << "\n";
            }
            Proc p = spawn(a, pr.log);
            if (!p.ok()) { pr.rc = -1; next++; continue; }
            running.push_back({next, p, Clock::now()});
            next++;
        }
        if (!soft_passed && Clock::now() >= soft) {
            soft_passed = true;
            next = probes.size();
            if (!keep_going || !keep_going()) deadline = std::min(deadline, soft);
            else if (!running.empty())
                toolio::out("autotune:   nothing placed in time for a second wave: the placers left run on to the end of the budget\n");
        }
        if (next < probes.size() && Clock::now() >= deadline) next = probes.size();  // the rest do not start
        for (size_t i = 0; i < running.size();) {
            int rc = 0;
            const bool done = finished(running[i].p, rc);
            Probe& pr = probes[running[i].idx];
            if (done) {
                pr.rc = rc;
                pr.secs = secs_since(running[i].t0);
                if (pr.rc == 0) {
                    if (metrics && !pr.route) {
                        pr.score = score_metrics(dir + "/probe-" + pr.name + ".metrics", pr.fmax_text, pr.mean_tiles);
                        read_fom(dir + "/probe-" + pr.name + ".metrics", pr);
                        if (pr.fom) {
                            char b[128];
                            snprintf(b, sizeof b, "; hot %.2f%%, over250 %.2f, turning %.2f", pr.hot, pr.over250, pr.turn);
                            pr.fmax_text += b;
                        }
                    }
                    if (pr.score <= 0) pr.score = score_log(pr.log, pr.fmax_text);
                }
                toolio::out("autotune:   %-24s %s in %.0f s%s%s\n", pr.name.c_str(), pr.rc != 0 ? "failed" : pr.route ? "routed" : "placed",
                            pr.secs, pr.rc == 0 ? ", " : "", pr.fmax_text.c_str());
                running.erase(running.begin() + i);
            } else if (Clock::now() >= deadline) {
                stop(running[i].p);
                pr.rc = -1;
                pr.secs = secs_since(running[i].t0);
                toolio::out("autotune:   %-24s stopped at the deadline after %.0f s\n", pr.name.c_str(), pr.secs);
                running.erase(running.begin() + i);
            } else i++;
        }
        if (!running.empty()) std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
}

// HeAP's main-loop iterations in a probe's log ("at iteration #N, type ALL: ..."): how far a probe stopped at the
// deadline had got
int heap_iterations(const std::string& log) {
    std::istringstream in(read_text(log));
    std::string line;
    int n = 0;
    while (std::getline(in, line))
        if (line.find(", type ALL:") != std::string::npos) n++;
    return n;
}

// the best of the probes that finished: RANKING, with ties (no step decides) going to the higher estimate
const Probe* best(const std::vector<Probe>& probes) {
    const Probe* b = nullptr;
    for (auto& p : probes) {
        if (p.rc != 0 || p.score <= 0) continue;
        if (!b || ranks_above(p, *b, 0.0) || (!ranks_above(*b, p, 0.0) && p.score > b->score)) b = &p;
    }
    return b;
}

// "-o key=value" for a probe or the final command
void add_vopt(Args& a, const std::string& kv) { a.push_back("-o"); a.push_back(kv); }

}  // namespace

int autotune_main(int argc, char** argv) {
    double budget = 300, margin = 0.02;
    int jobs = 0, cores_opt = 0;
    bool dry = false;
    std::string dir;
    Command cmd;
    int i = 1;
    for (; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--") { i++; break; }
        if (a == "--budget" && i + 1 < argc) budget = atof(argv[++i]);
        else if (a == "--jobs" && i + 1 < argc) jobs = atoi(argv[++i]);
        else if (a == "--cores" && i + 1 < argc) cores_opt = atoi(argv[++i]);
        else if (a == "--dir" && i + 1 < argc) dir = argv[++i];
        else if (a == "--margin" && i + 1 < argc) margin = atof(argv[++i]);
        else if (a == "--dry-run") dry = true;
        else if (a == "--rank" && i + 1 < argc) {
            std::string r = argv[++i];
            if (r == "fom") rank_by_fom = true;
            else if (r == "estimate") rank_by_fom = false;
            else { toolio::out("autotune: --rank takes fom or estimate\n"); return 2; }
        }
        else if (a == "-h" || a == "--help") {
            toolio::out("usage: autotune [--budget S] [--jobs N] [--cores C] [--dir D] [--margin F] [--rank fom|estimate] [--dry-run] -- NEXTPNR ARGS...\n");
            return 0;
        } else {
            toolio::err("autotune: unknown option %s (the nextpnr command goes after --)\n", a.c_str());
            return 2;
        }
    }
    for (; i < argc; i++) cmd.argv.push_back(argv[i]);
    if (cmd.argv.empty()) {
        toolio::err("autotune: no nextpnr command (it goes after --)\n");
        return 2;
    }
    cmd.parse();
    if (dir.empty()) {
        dir = cmd.write_path.empty() ? "." : cmd.write_path.substr(0, cmd.write_path.find_last_of("/\\") == std::string::npos ? 0 : cmd.write_path.find_last_of("/\\"));
        if (dir.empty()) dir = ".";
    }
    std::string adir = dir + "/autotune";
    {
        std::error_code ec;
        std::filesystem::create_directories(adir, ec);
    }
    const unsigned ncpu = std::max(1u, std::thread::hardware_concurrency());
    if (jobs <= 0) jobs = (int)std::max(1u, std::min(4u, ncpu / 2));
    const int cores = cores_opt > 0 ? cores_opt : (int)ncpu;   // shared by the probes that run at once
    const int threads = std::max(1, cores / jobs);              // per probe, when jobs of them run
    const auto t0 = Clock::now();
    const auto end_all = t0 + std::chrono::milliseconds((long)(budget * 1000));
    toolio::out("autotune: budget %.0f s, %d probes at a time with %d threads each, logs in %s\n", budget, jobs, threads, adir.c_str());

    // 1. what the binary offers
    Caps caps = read_caps(cmd, adir, end_all);
    toolio::out("autotune: placers {%s}; %zu uarch options\n", join(Args(caps.placers.begin(), caps.placers.end()), ",").c_str(),
                caps.vopts.size());

    // 2. the design
    Features f;
    try {
        if (!cmd.json.empty()) read_netlist(cmd.json, f);
    } catch (std::exception& e) {
        toolio::err("autotune: netlist not read (%s); going on without its figures\n", e.what());
    }
    {
        Args a = cmd.probe_base();
        a.push_back("--pack-only");
        run_wait(a, adir + "/pack.log", end_all);
        read_utilisation(adir + "/pack.log", f);
    }
    const double u_lut = f.util_of("SLICE_LUTX"), u_ff = f.util_of("SLICE_FFX"), u_carry = f.util_of("CARRY4");
    const double u_bram = std::max(f.util_of("RAMB18E1"), std::max(f.util_of("RAMB36E1"), f.util_of("RAMBFIFO36E1")));
    const double u_dsp = f.util_of("DSP48E1");
    toolio::out("autotune: %ld cells: %ld LUTs, %ld FFs, %ld CARRY4 (%ld chains, longest %ld), %ld DSP, %ld BRAM; max fanout %ld, "
                "%ld nets over 64\n",
                f.cells, f.luts, f.ffs, f.carry4, f.carry_chains, f.longest_carry, f.dsp, f.bram, f.max_fanout, f.nets_fanout_over_64);
    toolio::out("autotune: utilisation LUT %.0f%%, FF %.0f%%, CARRY4 %.0f%%, BRAM %.0f%%, DSP %.0f%% (%.0f s so far)\n", 100 * u_lut,
                100 * u_ff, 100 * u_carry, 100 * u_bram, 100 * u_dsp, secs_since(t0));

    const bool dense = u_lut > 0.60 || u_bram > 0.70;
    const bool carry_heavy = f.carry_share() > 0.08 || f.longest_carry >= 16;
    const bool dsp_heavy = f.dsp >= 32 || u_dsp > 0.25;
    const Args base = cmd.probe_base();
    auto user_sets = [&](const std::string& vopt) { return cmd.vopts.count(vopt) != 0; };

    // 3. wave 1: the placers
    std::vector<Probe> w1;
    if (!cmd.long_opts.count("--placer")) {
        // the demos gate's weight: 60 over nextpnr's default 10 (the gate's setting for every design it does not tune)
        if (cmd.long_opts.count("--placer-heap-timingweight"))
            w1.push_back({"heap", {"--placer", "heap"}, "HeAP"});
        else
            w1.push_back({"heap", {"--placer", "heap", "--placer-heap-timingweight", "60"}, "HeAP, timing weight 60"});
        // Spreading with nextpnr's beta: beta 0.7 cost vc707-litex-romlinux 13% (81.87 MHz against 94.65 with timing
        // weight 60); it is for a HeAP that stalls (below), not for a dense design.
        if (dense && !cmd.long_opts.count("--placer-heap-congestion-spread")) {
            w1.push_back({"heap-spread", {"--placer", "heap", "--placer-heap-congestion-spread"},
                          "dense design: congestion-driven spreading"});
            if (!cmd.long_opts.count("--placer-heap-timingweight")) {
                w1.back().extra.push_back("--placer-heap-timingweight");
                w1.back().extra.push_back("60");
                w1.back().why += ", timing weight 60";
            }
        }
        if (caps.placers.count("static")) {
            if (caps.has("static-legaliser") && caps.has("static-refine")) {
                w1.push_back({"static-dp+sa", {"--placer", "static"}, "static placer, window legaliser, dp+sa refinement"});
                add_vopt(w1.back().extra, "static-legaliser=window");
                add_vopt(w1.back().extra, "static-refine=dp+sa");
                if (dense) {  // the fast one, for a dense design where dp+sa may not finish in time
                    w1.push_back({"static-dp", {"--placer", "static"}, "static placer, window legaliser, dp refinement (fastest)"});
                    add_vopt(w1.back().extra, "static-legaliser=window");
                    add_vopt(w1.back().extra, "static-refine=dp");
                }
            } else
                w1.push_back({"static", {"--placer", "static"}, "static placer"});
        }
    } else
        w1.push_back({"given", {}, "the command's own placer"});
    // Wave 1 has until 60% of the budget; if by then nothing has placed in under 35% of it (so a second wave could not
    // run), the placers still going run on to the end: on a design that takes minutes to place, the better placer is
    // worth more than the flips.
    const double w1_share = 0.60;
    auto w1_soft = t0 + std::chrono::milliseconds((long)(budget * 1000 * w1_share));
    auto w1_hard = end_all - std::chrono::milliseconds((long)(budget * 1000 * 0.02));
    toolio::out("autotune: wave 1, %zu placer setups, until %.0f s (or %.0f s if none is quick)\n", w1.size(), budget * w1_share,
                budget * 0.98);
    // the cores shared by the setups that run at once (two on a sparse design: each gets half)
    const int w1_threads = std::max(1, cores / std::min(jobs, (int)w1.size()));
    run_probes(w1, base, adir, jobs, w1_threads, w1_hard, caps.has("place-metrics"), w1_soft, [&] {
        for (auto& p : w1)
            if (p.rc == 0 && p.secs < 0.35 * budget) return false;
        return true;
    });
    const Probe* b1 = best(w1);
    // HeAP not done in the budget says nothing against it on a sparse design (vc707-litex-linux, 4% of the LUTs: HeAP and
    // its refinement take three minutes with 8 threads, and the only setup done in time, static dp, routed 101.57 MHz
    // against HeAP's 127.91). On a dense one it is the sign the Sonata builds gave, so there the scores decide.
    // It must have reached HeAP's main loop, though: litex-linux, rocket and cdc6000, kept so, had done 6 to 31
    // iterations at the deadline. vc707-heavyhash4 (109k cells) had done none, its first legalisation still running;
    // one iteration there takes about 130 s, and the default schedule ran 65 of them (8641 s, against 263 s with
    // congestion spreading and beta 0.7, the demos gate's setting for it). A HeAP that failed is never kept.
    const Probe* heap_probe = nullptr;
    for (auto& p : w1)
        if (p.name == "heap") heap_probe = &p;
    bool heap_kept = false, heap_stalled = false;
    int heap_iters = 0;
    if (!dense && heap_probe && heap_probe->rc == -1 && b1 != heap_probe) {
        heap_iters = heap_iterations(heap_probe->log);
        if (heap_iters > 0) {
            b1 = heap_probe;
            heap_kept = true;
        } else
            heap_stalled = true;
    }

    // 4. wave 2: the options that act before routing, flipped one at a time on the best placer
    std::vector<Probe> w2;
    Args chosen;
    std::vector<std::string> reasons;
    double base_score = 0;
    if (b1) {
        chosen = b1->extra;
        if (heap_kept)
            reasons.push_back("placer: heap (" + b1->why + "): not placed within the budget, which on a sparse design is no sign "
                              "against it (" + std::to_string(heap_iters) + " HeAP iterations done); kept");
        else
            reasons.push_back("placer: " + b1->name + " (" + b1->why + "), estimate " + b1->fmax_text);
        // when the ranking overrode the estimate, say which setup the estimate preferred and why it lost
        if (!heap_kept)
            for (auto& p : w1) {
                std::string why;
                if (&p != b1 && p.rc == 0 && p.score > b1->score && ranks_above(*b1, p, 0.0, &why))
                    reasons.push_back("  over " + p.name + " (estimate " + p.fmax_text + "): " + why);
            }
        base_score = b1->score;
        struct Flip { std::string opt, on_val, off_val; bool relevant; std::string why; };
        std::vector<Flip> flips = {
            {"carry-di-bypass", "on", "off", f.carry4 > 0, "carry DI inputs on the bypass pin"},
            {"ff-routethru", "on", "off", f.ffs > 0, "flip-flops fed through an idle LUT (cost vc707-dsp 7.7%)"},
            {"sparse-refine", "on", "off", f.dsp + f.bram >= 8, "DSP and block RAM sites refined after placement"},
            {"replicate", "on", "off", f.nets_fanout_over_64 > 0, "flip-flops split towards spread-apart sinks"},
            {"carry-s-keep", "1", "0", carry_heavy, "Vivado's carry packing: S LUTs keep their position"},
            {"carry-co-out", "1", "0", carry_heavy, "carry nets leave by CO"},
            {"carry-cyinit-const", "1", "0", carry_heavy, "constant carry-in from PRECYINIT"},
            {"carry-di-const-bypass", "1", "0", carry_heavy && b1->name.rfind("static", 0) == 0,
             "constant carry DI on the bypass pin (does not route with HeAP on hnv)"},
        };
        // A design that places in seconds is routed in each probe of this wave, so an option whose cost or gain only shows
        // in the routing (ff-routethru on vc707-dsp: the same estimate, 746.83 MHz routed against 809.06) is judged by
        // the router's Fmax; the reference is the best placer routed, and the join rule becomes one of the flips.
        const bool routed = b1->secs < 0.05 * budget;
        if (routed) {
            Probe ref;
            ref.name = "reference";
            ref.extra = chosen;
            ref.why = "the best placer, routed: what each flip is measured against";
            ref.route = true;
            w2.push_back(ref);
            flips.push_back({"join-rule", "on", "off", true, "router2's join rule"});
        }
        for (auto& fl : flips) {
            if (!fl.relevant || !caps.has(fl.opt) || user_sets(fl.opt)) continue;
            bool on = caps.vopt_default_on.count(fl.opt) && caps.vopt_default_on.at(fl.opt);
            Probe p;
            p.name = fl.opt + "=" + (on ? fl.off_val : fl.on_val);
            p.extra = chosen;
            add_vopt(p.extra, p.name);
            p.why = fl.why;
            p.route = routed;
            w2.push_back(p);
        }
        auto w2_deadline = end_all - std::chrono::milliseconds((long)(budget * 1000 * 0.02));
        if (!w2.empty() && Clock::now() + std::chrono::seconds((long)std::max(1.0, b1->secs)) < w2_deadline) {
            toolio::out("autotune: wave 2, %zu runs on %s%s, until %.0f s\n", w2.size(), b1->name.c_str(),
                        routed ? ", routed (it places in seconds)" : "", budget * 0.98);
            run_probes(w2, base, adir, jobs, threads, w2_deadline, caps.has("place-metrics"));
            if (routed) {
                base_score = w2[0].rc == 0 ? w2[0].score : 0;
                if (base_score > 0) reasons.push_back("routed reference " + w2[0].fmax_text);
            }
            // routed: against the routed reference, by the router's Fmax; placed only: against the best placer, by RANKING
            Probe ref_scored;
            if (routed) ref_scored = w2[0];
            else ref_scored = *b1;
            ref_scored.score = base_score;
            for (auto& p : w2) {
                std::string why;
                if (p.name != "reference" && p.rc == 0 && base_score > 0 && ranks_above(p, ref_scored, margin, &why)) {
                    add_vopt(chosen, p.name);
                    reasons.push_back(p.name + ": " + p.why + " (" + why + ")");
                }
            }
        } else if (!w2.empty())
            toolio::out("autotune: wave 2 skipped: %s took %.0f s to place, more than the budget left\n", b1->name.c_str(), b1->secs);
    } else {
        // Nothing scored: a setup still placing at the deadline may be taken, one that failed never (the static placer
        // asserts on vc707-litex-romlinux, placer_static.cc:917, after two minutes). In order: on a dense design the
        // static placer (HeAP + router2 did not converge on the dense Sonata builds), then HeAP with congestion
        // spreading; otherwise HeAP.
        toolio::out("autotune: no placement finished in the budget; the placer by rule, among the setups that did not fail\n");
        if (heap_stalled && !cmd.long_opts.count("--placer-heap-congestion-spread") && !cmd.long_opts.count("--placer-heap-beta")) {
            // HeAP did not get through one iteration: its default schedule would take hours (see heap_kept above)
            chosen = {"--placer", "heap", "--placer-heap-congestion-spread", "--placer-heap-beta", "0.7"};
            char b[256];
            snprintf(b, sizeof b, "placer: heap with congestion spreading and beta 0.7, by rule: plain HeAP did not finish one "
                     "iteration in %.0f s, so its default schedule would take hours (vc707-heavyhash4: 8641 s against 263 s)",
                     heap_probe->secs);
            reasons.push_back(b);
        }
        std::vector<std::string> order;
        if (!chosen.empty()) {}  // decided above
        else if (dense) order = {"static-dp+sa", "static-dp", "heap-spread", "heap"};
        else order = {"heap", "static-dp+sa"};
        for (auto& name : order) {
            const Probe* p = nullptr;
            for (auto& q : w1)
                if (q.name == name) p = &q;
            if (!p || p->rc != -1) continue;  // not tried, or failed
            chosen = p->extra;
            reasons.push_back("placer: " + p->name + " (" + p->why + "), by rule: still placing at the deadline" +
                              (dense ? " on a dense design" : ""));
            break;
        }
        for (auto& q : w1)
            if (q.rc > 0) reasons.push_back(q.name + " failed (exit " + std::to_string(q.rc) + "; " + q.log + "): not taken");
    }

    // 5. the route-stage options, by rule
    bool join_measured = false;
    for (auto& p : w2)
        if (p.route && starts_with(p.name, "join-rule=") && p.rc == 0) join_measured = true;
    if (caps.has("join-rule") && !user_sets("join-rule") && !join_measured) {
        add_vopt(chosen, "join-rule=on");
        reasons.push_back("join-rule=on: +0.15% to +4.6% Fmax on 8/8 stretch SoCs; it drops itself if the route stops converging");
    }

    // the record
    {
        std::ofstream o(adir + "/autotune.json");
        o << "{\n  \"budget\": " << budget << ", \"seconds\": " << secs_since(t0) << ",\n  \"features\": {"
          << "\"cells\": " << f.cells << ", \"luts\": " << f.luts << ", \"ffs\": " << f.ffs << ", \"carry4\": " << f.carry4
          << ", \"carry_chains\": " << f.carry_chains << ", \"longest_carry\": " << f.longest_carry << ", \"dsp\": " << f.dsp
          << ", \"bram\": " << f.bram << ", \"max_fanout\": " << f.max_fanout << ", \"nets_fanout_over_64\": " << f.nets_fanout_over_64
          << ", \"util_lut\": " << u_lut << ", \"util_ff\": " << u_ff << ", \"util_carry\": " << u_carry << ", \"util_bram\": " << u_bram
          << ", \"util_dsp\": " << u_dsp << ", \"dense\": " << (dense ? "true" : "false") << ", \"carry_heavy\": "
          << (carry_heavy ? "true" : "false") << ", \"dsp_heavy\": " << (dsp_heavy ? "true" : "false") << "},\n  \"probes\": [";
        bool first = true;
        for (auto* wave : {&w1, &w2})
            for (auto& p : *wave) {
                o << (first ? "\n" : ",\n") << "    {\"wave\": " << (wave == &w1 ? 1 : 2) << ", \"name\": " << json_str(p.name)
                  << ", \"options\": " << json_str(join(p.extra)) << ", \"rc\": " << p.rc << ", \"seconds\": " << p.secs
                  << ", \"score\": " << p.score << ", \"routed\": " << (p.route ? "true" : "false") << ", \"mean_tiles\": " << p.mean_tiles << ", \"fmax\": " << json_str(p.fmax_text);
                if (p.fom)
                    o << ", \"hot\": " << p.hot << ", \"over250\": " << p.over250 << ", \"turn\": " << p.turn << ", \"revs\": " << p.revs
                      << ", \"cl_crit\": " << p.cl_crit;
                o << "}";
                first = false;
            }
        o << "\n  ],\n  \"chosen\": " << json_str(join(chosen)) << ",\n  \"reasons\": [";
        for (size_t k = 0; k < reasons.size(); k++) o << (k ? ", " : "") << json_str(reasons[k]);
        o << "]\n}\n";
    }
    toolio::out("autotune: chose %s (%.0f s)\n", chosen.empty() ? "(nothing beyond the command)" : join(chosen).c_str(), secs_since(t0));
    for (auto& r : reasons) toolio::out("autotune:   %s\n", r.c_str());
    if (dry) return 0;

    Args final_cmd = cmd.argv;
    final_cmd.insert(final_cmd.end(), chosen.begin(), chosen.end());
    toolio::out("autotune: running %s\n", join(final_cmd).c_str());
    int rc = run_through(final_cmd);
    if (rc != 0 && !chosen.empty()) {
        // never worse than not tuning: the command as it was given
        toolio::out("autotune: the run with the chosen options failed (exit %d); running the command as given\n", rc);
        rc = run_through(cmd.argv);
    }
    return rc;
}
