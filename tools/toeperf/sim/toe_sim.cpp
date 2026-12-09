// SPDX-License-Identifier: MIT
// toe_sim -- eth_toe between two real Linux kernels.
//
// The engine's RTL (Verilated) sits where it sits in the SoC: LiteEth's MAC
// core on one side, its packet interface on the other.  Each side is a datagram
// socket carrying Ethernet frames to a user-mode Linux instance:
//
//   "peer"   the PC: stock iperf3 client, on the wire side
//   "board"  the VC707's Linux: toeperf, behind the engine
//
// so the engine is exercised by Linux's own TCP, by TCP_REPAIR, and by the real
// iperf3 client, without a board and without privileges.  The MAC is modelled
// at line rate: a word every 3.2 clock cycles in, the same out, with the
// preamble, FCS and gap accounted for.  Frames can be dropped on the wire in
// either direction to exercise retransmission.
//
// Memory is LiteDRAM's native port, modelled on a file (<dir>/ddr.bin, sparse,
// 64 MB) that the board's side can read and write: toexfer --mem-file.  A
// stand-in for the CPU does random reads and writes through the other side of
// toe_ddr_arb all the while, and checks what it reads back.  With --mem uml the
// memory is the board kernel's own (the file user-mode Linux keeps its physical
// memory in), so page frame numbers from that kernel are addresses here: what
// the toepages driver needs (toexfer --ram-base 0).
//
// Usage: toe_sim --uml <linux> --initrd <cpio> --dir <shared directory>
//                [--loss-in p] [--loss-out p] [--pcap prefix] [--timeout seconds] [--seed n]
//                [--trace file]    the engine's inputs, cycle by cycle, for toe_cosim
//                [--mem uml]

#include "Vtoe_sim_top.h"
#include "verilated.h"

#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <map>
#include <string>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {

using Frame = std::vector<uint8_t>;

struct Pcap {
    FILE* f = nullptr;
    void open(const std::string& path) {
        f = fopen(path.c_str(), "wb");
        if (!f) return;
        const uint32_t hdr[6] = {0xa1b2c3d4, 0x00040002, 0, 0, 65535, 1};
        fwrite(hdr, 4, 6, f);
    }
    void write(const Frame& fr, uint64_t cycle) {
        if (!f) return;
        const uint64_t us = cycle / 100;
        const uint32_t h[4] = {uint32_t(us / 1000000), uint32_t(us % 1000000), uint32_t(fr.size()), uint32_t(fr.size())};
        fwrite(h, 4, 4, f);
        fwrite(fr.data(), 1, fr.size(), f);
    }
    ~Pcap() {
        if (f) fclose(f);
    }
};

pid_t spawnUml(const std::string& uml, const std::string& initrd, const std::string& dir, const char* role,
               const char* mac, int sock) {
    const pid_t pid = fork();
    if (pid != 0) return pid;
    dup2(sock, 3);
    const std::string con = dir + "/" + role + ".console";
    const int out = open(con.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    const int in = open("/dev/null", O_RDONLY);
    dup2(in, 0);
    dup2(out, 1);
    dup2(out, 2);
    for (int fd = 4; fd < 64; ++fd) close(fd);
    const std::string a1 = "initrd=" + initrd, a2 = std::string("role=") + role, a3 = "hostdir=" + dir,
                      a4 = std::string("vec0:transport=fd,fd=3,mac=") + mac, a5 = std::string("umid=toe-") + role + "-" + std::to_string(getpid());
    setenv("TMPDIR", dir.c_str(), 1);
    execl(uml.c_str(), uml.c_str(), "mem=192M", a1.c_str(), "con=null", "con0=fd:0,fd:1", "ssl=null", a4.c_str(),
          a2.c_str(), a3.c_str(), a5.c_str(), "quiet", static_cast<char*>(nullptr));
    perror("exec uml");
    _exit(127);
}

// Receive whatever frames are waiting, up to a queue limit.
void pump(int sock, std::deque<Frame>& q, size_t limit, double loss = 0, uint64_t* dropped = nullptr) {
    while (q.size() < limit) {
        uint8_t buf[2048];
        const ssize_t n = recv(sock, buf, sizeof(buf), MSG_DONTWAIT);
        if (n <= 0) break;
        if (n < 14) continue;
        if (loss > 0 && rand() / (RAND_MAX + 1.0) < loss) {
            ++*dropped;
            continue;
        }
        Frame f(buf, buf + n);
        if (f.size() < 60) f.resize(60, 0);
        q.push_back(std::move(f));
    }
}

uint32_t wordAt(const Frame& f, size_t i) {
    uint32_t w = 0;
    for (size_t k = 0; k < 4 && 4 * i + k < f.size(); ++k) w |= uint32_t(f[4 * i + k]) << (8 * k);
    return w;
}

void appendWord(Frame& f, uint32_t w, bool last, unsigned be) {
    const int n = !last ? 4 : (be & 8) ? 4 : (be & 4) ? 3 : (be & 2) ? 2 : 1;
    for (int k = 0; k < n; ++k) f.push_back(uint8_t(w >> (8 * k)));
}

// The kernels are slower than the simulated wire: when a socket is full, wait.
void sendFrame(int sock, const Frame& f) {
    for (int tries = 0; tries < 2000; ++tries) {
        if (send(sock, f.data(), f.size(), MSG_DONTWAIT) >= 0 || (errno != EAGAIN && errno != ENOBUFS)) return;
        pollfd pf = {sock, POLLOUT, 0};
        poll(&pf, 1, 5);
    }
}

double rnd() { return rand() / (RAND_MAX + 1.0); }

// The file a user-mode Linux process keeps its physical memory in (offset =
// physical address): one of its descriptors, an unlinked file in TMPDIR at
// least as large as the memory.
int umlMemory(pid_t pid, size_t bytes) {
    const std::string fds = "/proc/" + std::to_string(pid) + "/fd";
    for (int tries = 0; tries < 100; ++tries) {
        if (DIR* d = opendir(fds.c_str())) {
            while (const dirent* e = readdir(d)) {
                char link[256] = {};
                const std::string p = fds + "/" + e->d_name;
                struct stat st = {};
                if (readlink(p.c_str(), link, sizeof(link) - 1) > 0 && strstr(link, " (deleted)") && !strstr(link, "memfd:")
                    && stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode) && size_t(st.st_size) >= bytes) {
                    closedir(d);
                    return open(p.c_str(), O_RDWR);
                }
            }
            closedir(d);
        }
        usleep(100000);
    }
    return -1;
}

}  // namespace

int main(int argc, char** argv) {
    std::string uml, initrd, dir, pcap, trace, memKind = "file";
    double lossIn = 0, lossOut = 0, timeout = 600;
    unsigned seed = 1;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string a = argv[i];
        const char* v = argv[i + 1];
        if (a == "--uml") uml = v;
        else if (a == "--initrd") initrd = v;
        else if (a == "--dir") dir = v;
        else if (a == "--loss-in") lossIn = atof(v);
        else if (a == "--loss-out") lossOut = atof(v);
        else if (a == "--pcap") pcap = v;
        else if (a == "--trace") trace = v;
        else if (a == "--timeout") timeout = atof(v);
        else if (a == "--seed") seed = unsigned(atoi(v));
        else if (a == "--mem") memKind = v;
        else { fprintf(stderr, "toe_sim: unknown option %s\n", a.c_str()); return 2; }
    }
    if (uml.empty() || initrd.empty() || dir.empty()) {
        fprintf(stderr, "usage: toe_sim --uml <linux> --initrd <cpio> --dir <dir> [--loss-in p] [--loss-out p]"
                        " [--pcap prefix] [--timeout s] [--seed n]\n");
        return 2;
    }
    srand(seed);

    int wire[2], host[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, wire) < 0 || socketpair(AF_UNIX, SOCK_DGRAM, 0, host) < 0) {
        perror("socketpair");
        return 1;
    }
    for (int s : {wire[0], wire[1], host[0], host[1]}) {
        const int sz = 4 << 20;
        setsockopt(s, SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz));
        setsockopt(s, SOL_SOCKET, SO_RCVBUF, &sz, sizeof(sz));
    }
    pid_t peer = spawnUml(uml, initrd, dir, "peer", "02:00:00:00:00:0a", wire[1]);
    pid_t board = spawnUml(uml, initrd, dir, "board", "02:00:00:00:00:0b", host[1]);
    close(wire[1]);
    close(host[1]);

    Pcap capWire, capHost;
    if (!pcap.empty()) {
        capWire.open(pcap + "-wire.pcap");
        capHost.open(pcap + "-host.pcap");
    }

    FILE* traceFile = trace.empty() ? nullptr : fopen(trace.c_str(), "wb");

    VerilatedContext ctx;
    ctx.commandArgs(argc, argv);
    Vtoe_sim_top dut(&ctx);
    dut.clk = 0;
    dut.rst = 1;
    dut.rx_valid = 0; dut.rx_last = 0; dut.rx_data = 0; dut.rx_last_be = 0; dut.rx_error = 0;
    dut.tx_ready = 0; dut.lrx_ready = 1;
    dut.ltx_valid = 0; dut.ltx_last = 0; dut.ltx_data = 0; dut.ltx_last_be = 0;

    std::deque<Frame> rxq, ltxq;     // from the wire, from Linux
    size_t rxWord = 0, ltxWord = 0;
    int rxPhase = 0, rxGap = 0;
    Frame txFrame, lrxFrame;
    long txBacklog = 0;              // fifths of a cycle
    // memory: 64 MB of lines behind LiteDRAM's port, or the board kernel's 192 MB
    const bool memUml = memKind == "uml";
    const size_t memBytes = memUml ? 192u << 20 : 64u << 20;
    const int memFd = memUml ? umlMemory(board, memBytes) : open((dir + "/ddr.bin").c_str(), O_RDWR | O_CREAT | O_TRUNC, 0666);
    uint8_t* mem = static_cast<uint8_t*>(MAP_FAILED);
    if (memFd >= 0 && (memUml || ftruncate(memFd, memBytes) == 0))
        mem = static_cast<uint8_t*>(mmap(nullptr, memBytes, PROT_READ | PROT_WRITE, MAP_SHARED, memFd, 0));
    if (mem == MAP_FAILED) {
        fprintf(stderr, "toe_sim: no memory (%s)\n", memUml ? "the board kernel's" : "ddr.bin");
        kill(peer, SIGKILL);
        kill(board, SIGKILL);
        return 1;
    }
    // the CPU stand-in's lines are apart from it, at the top of the port's range
    const uint32_t cpuBase = 0xFFFC00;
    std::vector<uint8_t> cpuMem(512 * 64);
    auto line = [&](uint32_t addr) -> uint8_t* {
        if (addr >= cpuBase && addr < cpuBase + 512) return cpuMem.data() + size_t(addr - cpuBase) * 64;
        return size_t(addr) * 64 + 64 <= memBytes ? mem + size_t(addr) * 64 : nullptr;
    };
    struct Op { bool we; uint32_t addr; uint64_t at; };
    std::deque<Op> ops;
    uint64_t portWrites = 0, portReads = 0, portLate = 0;
    // the CPU's stand-in
    enum { B_IDLE, B_CMD, B_WAIT } bst = B_IDLE;
    bool bWe = false;
    uint32_t bAddr = 0, bWord = 0;
    std::map<uint32_t, uint32_t> bShadow;
    uint64_t bOps = 0, bBad = 0;
    dut.b_cmd_valid = 0; dut.b_wdata_valid = 0; dut.p_cmd_ready = 0; dut.p_wdata_ready = 0; dut.p_rdata_valid = 0;

    uint64_t cycle = 0;
    uint64_t nIn = 0, nOut = 0, nToLinux = 0, nFromLinux = 0, nDropIn = 0, nDropOut = 0;
    const time_t t0 = time(nullptr);
    bool peerDone = false, boardDone = false;

    for (;;) {
        if ((cycle & 31) == 0) {
            pump(wire[0], rxq, 256, lossIn, &nDropIn);
            pump(host[0], ltxq, 64);
        }
        if ((cycle & 0xFFFF) == 0) {
            int st;
            if (!peerDone && waitpid(peer, &st, WNOHANG) == peer) peerDone = true;
            if (!boardDone && waitpid(board, &st, WNOHANG) == board) boardDone = true;
            if (peerDone && boardDone) break;
            if (difftime(time(nullptr), t0) > timeout) {
                fprintf(stderr, "toe_sim: timeout\n");
                break;
            }
        }
        if (cycle == 20) dut.rst = 0;

        // the MAC's receive side: a word every 3.2 cycles, then the gap
        dut.rx_valid = 0;
        if (rxGap > 0) {
            --rxGap;
        } else if (!rxq.empty() && cycle > 40) {
            rxPhase += 5;
            if (rxPhase >= 16) {
                rxPhase -= 16;
                const Frame& f = rxq.front();
                const size_t words = (f.size() + 3) / 4;
                const bool last = rxWord + 1 == words;
                dut.rx_valid = 1;
                dut.rx_data = wordAt(f, rxWord);
                dut.rx_last = last;
                dut.rx_last_be = last ? 1u << ((f.size() - 1) & 3) : 0;
                dut.rx_error = 0;
                ++rxWord;
                if (last) {
                    capWire.write(f, cycle);
                    rxq.pop_front();
                    rxWord = 0;
                    rxGap = 20;      // FCS, gap and preamble: 24 byte times
                    ++nIn;
                }
            }
        }
        // the MAC's transmit side: its FIFO takes words while it has room
        if (txBacklog > 0) txBacklog -= 5;
        dut.tx_ready = txBacklog < 1024;
        // Linux's packet interface
        dut.lrx_ready = 1;
        dut.ltx_valid = !ltxq.empty() && cycle > 40;
        if (dut.ltx_valid) {
            const Frame& f = ltxq.front();
            const size_t words = (f.size() + 3) / 4;
            const bool last = ltxWord + 1 == words;
            dut.ltx_data = wordAt(f, ltxWord);
            dut.ltx_last = last;
            dut.ltx_last_be = last ? 1u << ((f.size() - 1) & 3) : 0;
        }

        if (traceFile) {
            // ten bytes a cycle: the two data words and the control inputs
            const uint32_t w[2] = {dut.rx_data, dut.ltx_data};
            const uint16_t c = uint16_t(dut.rst | (dut.rx_valid << 1) | (dut.rx_last << 2) | (dut.rx_last_be << 3)
                                        | (dut.tx_ready << 7) | (dut.lrx_ready << 8) | (dut.ltx_valid << 9)
                                        | (dut.ltx_last << 10) | (dut.ltx_last_be << 11));
            fwrite(w, 4, 2, traceFile);
            fwrite(&c, 2, 1, traceFile);
        }

        // LiteDRAM's port: commands queue; write data is taken, and read data
        // comes back, a few cycles later and in order
        dut.p_cmd_ready = ops.size() < 8 && (rand() & 3) != 0;
        dut.p_wdata_ready = 0;
        dut.p_rdata_valid = 0;
        if (!ops.empty() && cycle >= ops.front().at) {
            const Op& o = ops.front();
            if (o.we) {
                dut.p_wdata_ready = 1;
            } else {
                dut.p_rdata_valid = 1;
                for (int k = 0; k < 16; ++k) {
                    uint32_t v = 0;
                    if (const uint8_t* p = line(o.addr)) memcpy(&v, p + 4 * k, 4);
                    dut.p_rdata_data[k] = v;
                }
            }
        }
        // the CPU's stand-in
        if (bst == B_IDLE && cycle > 100 && (rand() % 23) == 0) {
            bWe = rand() & 1;
            bAddr = cpuBase + rand() % 512;
            bWord = uint32_t(rand());
            bst = B_CMD;
        }
        dut.b_cmd_valid = bst == B_CMD;
        dut.b_cmd_we = bWe;
        dut.b_cmd_addr = bAddr;
        dut.b_wdata_valid = bst != B_IDLE && bWe;
        for (int k = 0; k < 16; ++k) dut.b_wdata_data[k] = bWord + k;
        dut.b_wdata_we = ~0ull;

        dut.clk = 0;
        dut.eval();

        if (dut.p_cmd_valid && dut.p_cmd_ready) ops.push_back({bool(dut.p_cmd_we), dut.p_cmd_addr, cycle + 2 + rand() % 6});
        if (dut.p_wdata_ready) {
            if (!dut.p_wdata_valid) {
                ++portLate;                      // LiteDRAM would have written whatever was there
            } else {
                const Op o = ops.front();
                ops.pop_front();
                ++portWrites;
                if (uint8_t* p = line(o.addr))
                    for (int b = 0; b < 64; ++b)
                        if ((dut.p_wdata_we >> b) & 1) p[b] = uint8_t(dut.p_wdata_data[b / 4] >> (8 * (b % 4)));
            }
        }
        if (dut.p_rdata_valid) {
            ops.pop_front();
            ++portReads;
        }
        if (bst == B_CMD && dut.b_cmd_ready) bst = B_WAIT;
        else if (bst == B_WAIT && bWe && dut.b_wdata_ready) {
            bShadow[bAddr] = bWord;
            bst = B_IDLE;
            ++bOps;
        } else if (bst == B_WAIT && !bWe && dut.b_rdata_valid) {
            const auto it = bShadow.find(bAddr);
            if (it != bShadow.end())
                for (int k = 0; k < 16; ++k)
                    if (dut.p_rdata_data[k] != it->second + k) { ++bBad; break; }
            bst = B_IDLE;
            ++bOps;
        }

        if (dut.tx_valid && dut.tx_ready) {
            appendWord(txFrame, dut.tx_data, dut.tx_last, dut.tx_last_be);
            txBacklog += 16;
            if (dut.tx_last) {
                if (txFrame.size() < 60) {
                    txBacklog += long(60 - txFrame.size()) * 4;
                    txFrame.resize(60, 0);
                }
                txBacklog += 24 * 4;
                capWire.write(txFrame, cycle);
                ++nOut;
                if (rnd() < lossOut) ++nDropOut;
                else sendFrame(wire[0], txFrame);
                txFrame.clear();
            }
        }
        if (dut.lrx_valid && dut.lrx_ready) {
            appendWord(lrxFrame, dut.lrx_data, dut.lrx_last, dut.lrx_last_be);
            if (dut.lrx_last) {
                capHost.write(lrxFrame, cycle);
                ++nToLinux;
                sendFrame(host[0], lrxFrame);
                lrxFrame.clear();
            }
        }
        if (dut.ltx_valid && dut.ltx_ready) {
            ++ltxWord;
            if (dut.ltx_last) {
                capHost.write(ltxq.front(), cycle);
                ltxq.pop_front();
                ltxWord = 0;
                ++nFromLinux;
            }
        }
        dut.clk = 1;
        dut.eval();
        ++cycle;
    }
    if (traceFile) fclose(traceFile);
    kill(peer, SIGKILL);
    kill(board, SIGKILL);
    printf("toe_sim: memory port %llu writes, %llu reads, %llu late; CPU stand-in %llu operations, %llu wrong\n",
           (unsigned long long)portWrites, (unsigned long long)portReads, (unsigned long long)portLate,
           (unsigned long long)bOps, (unsigned long long)bBad);
    printf("toe_sim: %.3f s simulated in %.0f s; wire in %llu out %llu (dropped %llu/%llu), Linux in %llu out %llu\n",
           cycle / 1e8, difftime(time(nullptr), t0), (unsigned long long)nIn, (unsigned long long)nOut,
           (unsigned long long)nDropIn, (unsigned long long)nDropOut, (unsigned long long)nToLinux,
           (unsigned long long)nFromLinux);
    return 0;
}
