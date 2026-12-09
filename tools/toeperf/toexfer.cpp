// SPDX-License-Identifier: MIT
// toexfer -- move a TCP stream between the network and memory with the VC707
// offload engine's DMA master.
//
//   toexfer recv [-p port] [-o file]     accept one connection and receive it
//   toexfer send [-p port] -i file       accept one connection and send the file
//
// Linux accepts the connection; the engine then takes it over (as toeperf
// does) and its DMA master writes the payload into, or reads it from, a
// buffer in this process: pages pinned in memory, whose physical addresses the
// engine is given.  Linux touches the data only to copy it to or from the
// file.  Receiving has real flow control, the advertised window being the
// buffer's free space, so a stream of any length works; a file to send must fit
// the buffer.
//
// With the toepages driver in the kernel (kernel/toepages.c) and the output on
// tmpfs, receiving does not copy either: the engine is given the file's own
// pages, 4 MB of the file at a time, and what it writes is the file.  --copy
// keeps to the buffer.
//
// The CPU's caches know nothing of the DMA master.  Before the engine reads
// the buffer, what the CPU wrote must have reached memory, and before the CPU
// reads what the engine wrote, its stale copies must go.  Both are done by
// reading other memory that maps onto every line of the SoC's 128 KB
// direct-mapped L2 cache (scrub()).
//
// Options: --buf <MB> (default 4, the most the engine's page tables hold),
//   --rto <microseconds>, --copy, -v, --ram-base <address of main RAM, default
//   0x40000000>, and for the simulator, where "memory" is a file:
//   --mem-file <path> --mem-base <offset>

#include "toe.h"

#include "kernel/toepages.h"
#include <sys/mman.h>

namespace {

using namespace toe;

const size_t PAGE = 4096;
const size_t L2_COLOURS = 32;            // 128 KB of L2 / 4 KB

struct Options {
    bool send = false;
    int port = 5001;
    std::string file;
    size_t bufBytes = 4u << 20;
    uint32_t rtoUs = 200000;
    std::string memFile;
    uint64_t memBase = 16u << 20;
    bool copy = false;
    uint32_t ramBase = 0x40000000;
};

// Pinned pages and where they are.
class Pinned {
public:
    bool map(size_t bytes) {
        m_size = (bytes + PAGE - 1) / PAGE * PAGE;
        m_p = static_cast<uint8_t*>(mmap(nullptr, m_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        if (m_p == MAP_FAILED) return false;
        if (mlock(m_p, m_size) < 0) perror("toexfer: mlock");
        memset(m_p, 0, m_size);
        return true;
    }
    // each page's frame number, from /proc/self/pagemap
    bool locate() {
        const int fd = open("/proc/self/pagemap", O_RDONLY);
        if (fd < 0) {
            perror("toexfer: /proc/self/pagemap");
            return false;
        }
        m_pfn.resize(m_size / PAGE);
        bool ok = true;
        for (size_t i = 0; i < m_pfn.size() && ok; ++i) {
            uint64_t e = 0;
            const off_t at = static_cast<off_t>((reinterpret_cast<uintptr_t>(m_p) / PAGE + i) * 8);
            ok = pread(fd, &e, 8, at) == 8 && (e >> 63) && (e & ((1ull << 55) - 1));
            m_pfn[i] = static_cast<uint32_t>(e & ((1ull << 55) - 1));
        }
        close(fd);
        if (!ok) fprintf(stderr, "toexfer: cannot read the buffer's page frame numbers (not root?)\n");
        return ok;
    }
    uint8_t* data() const { return m_p; }
    size_t size() const { return m_size; }
    const std::vector<uint32_t>& pfn() const { return m_pfn; }

private:
    uint8_t* m_p = nullptr;
    size_t m_size = 0;
    std::vector<uint32_t> m_pfn;
};

class Xfer {
public:
    explicit Xfer(const Options& o) : m_opt(o) {}
    int run();

private:
    bool setupBuffer();
    void scrub();
    void toMemory(size_t n);
    void fromMemory(size_t n);
    bool tables(bool tx);
    bool directPossible();
    bool filePages(uint64_t pos);
    bool recv(int fd);
    bool send(int fd);
    bool waitClosed();

    Options m_opt;
    Engine m_eng;
    Pinned m_buf, m_scrub;
    std::vector<const uint8_t*> m_colour;    // a scrub page of each L2 colour
    std::vector<uint32_t> m_page;            // each buffer page's line address >> 6
    int m_mem = -1;                          // the simulator's memory file
    int m_out = -1;                          // the file being received
    int m_dev = -1;                          // /dev/toepages, when the file's pages are the buffer
    double m_tPages = 0, m_tTables = 0, m_tStopped = 0;
    uint8_t m_peerMac[6] = {};
    const int m_flow = 0;
};

bool Xfer::setupBuffer() {
    if (m_opt.bufBytes > (4u << 20)) m_opt.bufBytes = 4u << 20;
    m_page.resize((m_opt.bufBytes + PAGE - 1) / PAGE);
    if (m_dev >= 0) return true;             // the file's pages, and the driver sees to the caches
    if (!m_buf.map(m_opt.bufBytes)) return false;
    if (!m_opt.memFile.empty()) {
        m_mem = open(m_opt.memFile.c_str(), O_RDWR);
        if (m_mem < 0) {
            perror(m_opt.memFile.c_str());
            return false;
        }
        for (size_t i = 0; i < m_page.size(); ++i) m_page[i] = static_cast<uint32_t>(m_opt.memBase / PAGE + i);
        return true;
    }
    if (!m_buf.locate()) return false;
    for (size_t i = 0; i < m_page.size(); ++i) {
        if (m_buf.pfn()[i] < m_opt.ramBase / PAGE) return false;
        m_page[i] = m_buf.pfn()[i] - m_opt.ramBase / PAGE;
    }
    // scrub pages: enough that every L2 colour turns up
    if (!m_scrub.map(1u << 20) || !m_scrub.locate()) return false;
    m_colour.assign(L2_COLOURS, nullptr);
    size_t found = 0;
    for (size_t i = 0; i < m_scrub.pfn().size(); ++i) {
        const size_t c = m_scrub.pfn()[i] % L2_COLOURS;
        if (!m_colour[c]) {
            m_colour[c] = m_scrub.data() + i * PAGE;
            ++found;
        }
    }
    if (found != L2_COLOURS) {
        fprintf(stderr, "toexfer: no scrub page for %zu of the L2 cache's %zu colours\n", L2_COLOURS - found, L2_COLOURS);
        return false;
    }
    return true;
}

// Make memory and the CPU's caches agree about the buffer: read a page of
// every colour, which pushes every other line out of the L2 cache (writing the
// dirty ones to memory) and out of the data cache.
void Xfer::scrub() {
    if (m_mem >= 0) return;
    volatile uint32_t sink = 0;
    for (int pass = 0; pass < 2; ++pass)
        for (const uint8_t* p : m_colour)
            for (size_t i = 0; i < PAGE; i += 32) sink = sink + p[i];
}

void Xfer::toMemory(size_t n) {
    if (m_mem >= 0 && pwrite(m_mem, m_buf.data(), n, static_cast<off_t>(m_opt.memBase)) != static_cast<ssize_t>(n))
        perror("toexfer: memory file");
    scrub();
}

void Xfer::fromMemory(size_t n) {
    scrub();
    // (the simulator's file is changed from outside this kernel, which would otherwise serve its own cached pages)
    if (m_mem >= 0) writeProc("/proc/sys/vm/drop_caches", "1");
    if (m_mem >= 0 && pread(m_mem, m_buf.data(), n, static_cast<off_t>(m_opt.memBase)) != static_cast<ssize_t>(n))
        perror("toexfer: memory file");
}

bool Xfer::tables(bool tx) {
    const double t0 = now();
    for (size_t i = 0; i < m_page.size();) {
        std::vector<Write> w = {{DMA, D_PT_INDEX, static_cast<uint32_t>((tx ? 0x400 : 0) + i)}};
        for (int k = 0; k < 128 && i < m_page.size(); ++k, ++i) w.push_back({DMA, D_PT_DATA, m_page[i]});
        // the index advances with each entry, so a repeated frame would not do
        if (!m_eng.command(w, DMA, nullptr, 1)) return false;
    }
    m_tTables += now() - t0;
    return true;
}

// Can the engine write into the output file itself?  Tried on its first page.
bool Xfer::directPossible() {
    if (m_opt.copy || m_opt.send || m_out < 0 || !m_opt.memFile.empty()) return false;
    m_dev = open("/dev/toepages", O_RDWR);
    if (m_dev < 0) return false;
    uint32_t pfn = 0;
    toepages_get g = {m_out, 1, 0, reinterpret_cast<uintptr_t>(&pfn)};
    uint64_t none = 0;
    if (ioctl(m_dev, TOEPAGES_GET, &g) == 0 && ioctl(m_dev, TOEPAGES_DONE, &none) == 0) return true;
    fprintf(stderr, "toexfer: %s: %s; copying\n", m_opt.file.c_str(),
            errno == EOPNOTSUPP ? "not a tmpfs file" : strerror(errno));
    close(m_dev);
    m_dev = -1;
    return false;
}

// Point the engine's receive table at the file's pages from the one that
// holds byte pos on.  The driver adds them to the file uncleared and holds
// them until TOEPAGES_DONE.
bool Xfer::filePages(uint64_t pos) {
    const double t0 = now();
    std::vector<uint32_t> pfn(m_page.size());
    toepages_get g = {m_out, static_cast<uint32_t>(pfn.size()), pos / PAGE * PAGE, reinterpret_cast<uintptr_t>(pfn.data())};
    if (ioctl(m_dev, TOEPAGES_GET, &g) < 0) {
        perror("toexfer: TOEPAGES_GET");
        return false;
    }
    m_tPages += now() - t0;
    for (size_t i = 0; i < pfn.size(); ++i) {
        if (pfn[i] < m_opt.ramBase / PAGE) return false;
        m_page[i] = pfn[i] - m_opt.ramBase / PAGE;
    }
    return tables(false);
}

bool Xfer::waitClosed() {
    const double until = now() + 3.0;
    FlowState st = {};
    while (now() < until) {
        if (m_eng.command({}, m_flow, &st) && ((st.flags & ST_RST) || ((st.flags & ST_FIN_ACKED) && (st.flags & ST_FIN_RCVD))))
            break;
        usleep(10000);
    }
    vlog("toexfer: closed: flags %x\n", st.flags);
    return (st.flags & ST_FIN_ACKED) != 0;
}

bool Xfer::recv(int fd) {
    const bool direct = m_dev >= 0;
    const uint8_t f = static_cast<uint8_t>(m_flow);
    const uint32_t ctrl = DMA_RX_EN | (uint32_t(f) << 8);
    const uint32_t cap = static_cast<uint32_t>(m_page.size() * PAGE);
    auto save = [this](const void* p, size_t n) {
        if (m_out >= 0 && write(m_out, p, n) != static_cast<ssize_t>(n)) perror("toexfer: write");
    };
    // Where the stream has got to in the file.  The engine's buffer is whole
    // pages, so when they are the file's, receiving starts part way into the
    // first one: at start.
    uint64_t pos = 0;
    uint32_t start = 0;
    // Set the DMA master up once it is known how much Linux had received
    // before the engine took over (early): that much is in the file already.
    std::string early;
    auto setup = [&](const std::string& pending) {
        save(pending.data(), pending.size());
        pos = pending.size();
        start = direct ? static_cast<uint32_t>(pos % PAGE) : 0;
        if (!m_eng.command({{DMA, D_CTRL, 0}}, DMA, nullptr)) return false;
        if (direct ? !filePages(pos) : !tables(false)) return false;
        FlowState ds = {};
        if (!m_eng.command({{DMA, D_RX_START, start}, {DMA, D_RX_CAP, cap}, {DMA, D_CTRL, ctrl}}, DMA, nullptr)
            || !m_eng.command({{DMA, D_CMD, DMA_CMD_RX}}, DMA, nullptr, 1) || !m_eng.command({}, DMA, &ds))
            return false;
        if (dmaState(ds).rxOffset != start) {
            fprintf(stderr, "toexfer: this engine's DMA master cannot start within a page (no RX_START); use --copy\n");
            return false;
        }
        return true;
    };
    if (!direct) toMemory(0);                // the zeroes the kernel filled the buffer with must be in memory first
    Takeover t;
    if (!takeover(m_eng, fd, m_flow, m_peerMac, m_opt.rtoUs, &t, &early, setup)) return false;

    const double t0 = now();
    double nextLog = 0;
    for (;;) {
        FlowState fs = {}, ds = {};
        if (!m_eng.command({}, m_flow, &fs) || !m_eng.command({}, DMA, &ds)) {
            fprintf(stderr, "toexfer: the engine does not answer\n");
            return false;
        }
        const DmaState d = dmaState(ds);
        if (verbose && now() > nextLog) {
            nextLog = now() + 1.0;
            vlog("toexfer: dma flags %x accepted %u written %u offset %u space %u lines %u/%u; flow flags %x rcv %u\n", d.flags,
                 d.rxAccepted, d.rxWritten, d.rxOffset, d.rxSpace, d.linesWritten, d.linesRead, fs.flags, fs.rcvNxt);
        }
        const bool fin = fs.flags & (ST_FIN_RCVD | ST_RST);
        // little room left, or the peer has finished: stop accepting, so that
        // what the engine holds cannot change while it is dealt with
        if (fin || d.rxSpace < 2048) {
            const double tStop = now();
            if (!m_eng.command({{DMA, D_CTRL, ctrl | DMA_RX_STOP}}, DMA, nullptr)) return false;
            DmaState s = {};
            for (;;) {                       // the last accepted segment reaches memory
                FlowState again = {};
                if (!m_eng.command({}, DMA, &again)) return false;
                s = dmaState(again);
                if (s.rxWritten == s.rxAccepted) break;
                usleep(1000);
            }
            if (direct) {
                // these pages are the file now, up to where the engine got to
                uint64_t bytes = s.rxWritten;
                if (ioctl(m_dev, TOEPAGES_DONE, &bytes) < 0) {
                    perror("toexfer: TOEPAGES_DONE");
                    return false;
                }
            } else {
                fromMemory(s.rxWritten);
                save(m_buf.data(), s.rxWritten);
            }
            pos += s.rxWritten - start;
            vlog("toexfer: %u bytes %s, %llu so far\n", s.rxWritten - start, direct ? "in the file's pages" : "from memory",
                 static_cast<unsigned long long>(pos));
            // a FIN counts only if nothing was accepted after it was seen: ask the flow again
            FlowState f2 = {};
            if (!m_eng.command({}, m_flow, &f2)) return false;
            const bool done = (f2.flags & (ST_FIN_RCVD | ST_RST)) != 0;
            if (done && fin) break;
            // start again, which reopens the window: at the buffer's beginning,
            // or in the file's next pages (the first of them may be part full)
            if (direct) {
                start = static_cast<uint32_t>(pos % PAGE);
                if (!filePages(pos)) return false;
            }
            if (!m_eng.command({{DMA, D_RX_START, start}, {DMA, D_CMD, DMA_CMD_RX}, {DMA, D_CTRL, ctrl}}, DMA, nullptr, 1))
                return false;
            m_tStopped += now() - tStop;
            continue;
        }
        usleep(2000);
    }
    const double dt = now() - t0;
    if (m_out >= 0) close(m_out);
    waitClosed();
    vlog("toexfer: of that time: stopped between buffers %.2f s (getting pages %.2f s, loading tables %.2f s)\n", m_tStopped,
         m_tPages, m_tTables);
    printf("received %llu bytes in %.2f s, %.1f Mbit/s%s\n", static_cast<unsigned long long>(pos), dt, pos * 8e-6 / dt,
           direct ? ", into the file's pages" : "");
    return true;
}

bool Xfer::send(int fd) {
    FILE* in = fopen(m_opt.file.c_str(), "rb");
    if (!in) {
        perror(m_opt.file.c_str());
        return false;
    }
    const size_t n = fread(m_buf.data(), 1, m_buf.size(), in);
    const bool more = fgetc(in) != EOF;
    fclose(in);
    if (more) fprintf(stderr, "toexfer: the file is larger than the buffer; sending its first %zu bytes\n", n);
    const uint8_t f = static_cast<uint8_t>(m_flow);
    toMemory(n);
    if (!tables(true)
        || !m_eng.command({{DMA, D_CTRL, 0}, {DMA, D_TX_LEN, static_cast<uint32_t>(n)},
                           {DMA, D_CTRL, DMA_TX_EN | (uint32_t(f) << 12)}}, DMA, nullptr)
        || !m_eng.command({{DMA, D_CMD, DMA_CMD_TX}}, DMA, nullptr, 1))
        return false;
    Takeover t;
    if (!takeover(m_eng, fd, m_flow, m_peerMac, m_opt.rtoUs, &t)) return false;
    if (!m_eng.command({{f, R_CTRL, CTRL_EN | CTRL_TX}}, m_flow, nullptr)) return false;

    const double t0 = now();
    FlowState fs = {};
    for (;;) {
        if (!m_eng.command({}, m_flow, &fs)) {
            fprintf(stderr, "toexfer: the engine does not answer\n");
            return false;
        }
        if ((fs.flags & ST_RST) || fs.sndUna - t.iss == static_cast<uint32_t>(n)) break;
        usleep(2000);
    }
    const double dt = now() - t0;
    const bool reset = fs.flags & ST_RST;
    // everything is acknowledged: stop, and close from this end
    m_eng.command({{f, R_CTRL, CTRL_EN | CTRL_CLOSE}}, m_flow, nullptr);
    waitClosed();
    printf("%s %u of %zu bytes in %.2f s, %.1f Mbit/s, %u segments retransmitted\n", reset ? "reset by the peer after" : "sent",
           fs.sndUna - t.iss, n, dt, n * 8e-6 / dt, fs.rtxOrLost);
    return !reset;
}

int Xfer::run() {
    signal(SIGPIPE, SIG_IGN);
    writeProc("/proc/sys/net/ipv4/tcp_timestamps", "0");
    if (!m_opt.send && !m_opt.file.empty()) {
        m_out = open(m_opt.file.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644);
        if (m_out < 0) {
            perror(m_opt.file.c_str());
            return 1;
        }
    }
    directPossible();
    if (!setupBuffer()) return 1;

    const int ls = socket(AF_INET, SOCK_STREAM, 0);
    const int on = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<uint16_t>(m_opt.port));
    if (bind(ls, reinterpret_cast<sockaddr*>(&a), sizeof(a)) < 0 || listen(ls, 1) < 0) {
        perror("toexfer: listen");
        return 1;
    }
    printf("toexfer: %s on port %d, %zu KB %s\n", m_opt.send ? "sending" : "receiving", m_opt.port, m_page.size() * PAGE / 1024,
           m_dev >= 0 ? "of the file at a time" : "buffer");
    fflush(stdout);
    sockaddr_in peer = {};
    socklen_t len = sizeof(peer);
    const int fd = accept(ls, reinterpret_cast<sockaddr*>(&peer), &len);
    if (fd < 0) {
        perror("toexfer: accept");
        return 1;
    }
    close(ls);
    sockaddr_in local = {};
    len = sizeof(local);
    getsockname(fd, reinterpret_cast<sockaddr*>(&local), &len);
    std::string ifname;
    FlowState st;
    if (!ifnameOf(local.sin_addr.s_addr, ifname) || !m_eng.open(ifname.c_str()) || !m_eng.command({}, 0, &st)
        || !nextHopMac(ifname, peer.sin_addr.s_addr, m_peerMac)) {
        fprintf(stderr, "toexfer: no offload engine answers on %s\n", ifname.empty() ? "the interface" : ifname.c_str());
        return 1;
    }
    const bool ok = m_opt.send ? send(fd) : recv(fd);
    m_eng.command({{static_cast<uint8_t>(m_flow), R_CTRL, 0}}, m_flow, nullptr);
    m_eng.command({{DMA, D_CTRL, 0}}, DMA, nullptr);
    fflush(stdout);
    return ok ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    Options o;
    bool modeGiven = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "recv" || a == "send") { o.send = a == "send"; modeGiven = true; }
        else if (a == "-p" && i + 1 < argc) o.port = atoi(argv[++i]);
        else if ((a == "-o" || a == "-i") && i + 1 < argc) o.file = argv[++i];
        else if (a == "--buf" && i + 1 < argc) o.bufBytes = static_cast<size_t>(atof(argv[++i]) * 1048576);
        else if (a == "--rto" && i + 1 < argc) o.rtoUs = static_cast<uint32_t>(atoi(argv[++i]));
        else if (a == "--mem-file" && i + 1 < argc) o.memFile = argv[++i];
        else if (a == "--mem-base" && i + 1 < argc) o.memBase = strtoull(argv[++i], nullptr, 0);
        else if (a == "--ram-base" && i + 1 < argc) o.ramBase = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 0));
        else if (a == "--copy") o.copy = true;
        else if (a == "-v") verbose = true;
        else modeGiven = false, i = argc;
    }
    if (!modeGiven || (o.send && o.file.empty())) {
        fprintf(stderr, "usage: toexfer recv [-p port] [-o file]\n       toexfer send [-p port] -i file\n"
                        "  options: --buf <MB>, --rto <microseconds>, --copy, --ram-base <address>, -v;\n"
                        "  simulator: --mem-file <path> --mem-base <offset>\n");
        return 2;
    }
    return Xfer(o).run();
}
