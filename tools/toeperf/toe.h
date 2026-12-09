// SPDX-License-Identifier: MIT
// toe.h -- talking to the VC707 offload engine (eth_toe) from Linux user space:
// the control channel, the registers, and handing a TCP connection over.
#pragma once

#include <arpa/inet.h>
#include <cerrno>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <ifaddrs.h>
#include <linux/if_packet.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

#ifndef TCP_REPAIR_WINDOW
#define TCP_REPAIR_WINDOW 29
struct tcp_repair_window {
    uint32_t snd_wl1, snd_wnd, max_window, rcv_wnd, rcv_wup;
};
#endif

namespace toe {

// the engine's registers (toe_flow.sv)
enum : uint8_t {
    R_CTRL = 0x00, R_CMD = 0x01, R_REM_IP = 0x02, R_LOC_IP = 0x03, R_PORTS = 0x04,
    R_MAC_HI = 0x05, R_MAC_LO = 0x06, R_ISS = 0x07, R_IRS = 0x08, R_SEG = 0x09,
    R_SND_WND = 0x0A, R_CSUM = 0x0B, R_RATE = 0x0C, R_RCV_WND = 0x0D, R_RTO = 0x0E,
    R_CWND = 0x0F, R_CWND_MAX = 0x10,
};
enum : uint32_t { CTRL_EN = 1, CTRL_UDP = 2, CTRL_TX = 4, CTRL_CLOSE = 8, CTRL_HOLD = 16 };
enum : uint32_t { ST_FIN_RCVD = 8, ST_FIN_SENT = 16, ST_FIN_ACKED = 32, ST_RST = 64 };

inline bool verbose = false;

inline double now() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

inline void vlog(const char* fmt, ...) {
    if (!verbose) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

inline bool readN(int fd, void* buf, size_t n, int timeoutMs = 10000) {
    auto* p = static_cast<char*>(buf);
    while (n) {
        pollfd pf = {fd, POLLIN, 0};
        if (poll(&pf, 1, timeoutMs) <= 0) return false;
        const ssize_t r = read(fd, p, n);
        if (r <= 0) {
            if (r < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            return false;
        }
        p += r;
        n -= static_cast<size_t>(r);
    }
    return true;
}

inline bool writeN(int fd, const void* buf, size_t n) {
    auto* p = static_cast<const char*>(buf);
    while (n) {
        const ssize_t r = write(fd, p, n);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            if (r < 0 && errno == EAGAIN) {
                pollfd pf = {fd, POLLOUT, 0};
                poll(&pf, 1, 1000);
                continue;
            }
            return false;
        }
        p += r;
        n -= static_cast<size_t>(r);
    }
    return true;
}


inline uint32_t be32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}

// a partial ones' complement sum, folded to 16 bits and not inverted
inline uint16_t sum16(std::initializer_list<uint32_t> words) {
    uint32_t s = 0;
    for (const uint32_t w : words) s += w;
    while (s >> 16) s = (s & 0xFFFF) + (s >> 16);
    return static_cast<uint16_t>(s);
}

// ------------------------------------------------------------------ the engine

struct FlowState {
    uint32_t flags, sndUna, sndNxt, sndMax, rcvNxt, sndWnd, cwnd;
    uint64_t rxBytes, txBytes;
    uint32_t rxPkts, txPkts, rtxOrLost, ooo, fastRtxOrJitter, rtoOrMaxp, ssthreshOrTxCount;
    uint32_t sec, usec, bad, dropped;
    int nflows;
};

struct Write {
    uint8_t flow, reg;
    uint32_t value;
};

class Engine {
public:
    ~Engine() { close(); }
    void close() {
        if (m_fd >= 0) ::close(m_fd);
        m_fd = -1;
    }
    bool open(const char* ifname) {
        close();
        m_fd = socket(AF_PACKET, SOCK_RAW, htons(0x88B5));
        if (m_fd < 0) {
            vlog("toeperf: packet socket: %s\n", strerror(errno));
            return false;
        }
        ifreq ifr = {};
        snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
        if (ioctl(m_fd, SIOCGIFINDEX, &ifr) < 0) return false;
        m_ifindex = ifr.ifr_ifindex;
        if (ioctl(m_fd, SIOCGIFHWADDR, &ifr) < 0) return false;
        memcpy(m_mac, ifr.ifr_hwaddr.sa_data, 6);
        sockaddr_ll sll = {};
        sll.sll_family = AF_PACKET;
        sll.sll_protocol = htons(0x88B5);
        sll.sll_ifindex = m_ifindex;
        if (bind(m_fd, reinterpret_cast<sockaddr*>(&sll), sizeof(sll)) < 0) return false;
        m_ifname = ifname;
        return true;
    }
    const std::string& ifname() const { return m_ifname; }

    // Send the writes and read back one flow's state.  Every command is
    // answered, so a lost frame shows as a timeout and the command is repeated;
    // the writes are idempotent except CMD's load, which callers send once.
    bool command(const std::vector<Write>& writes, int flow, FlowState* st, int tries = 5) {
        if (m_fd < 0) return false;
        uint8_t f[1514] = {};
        const uint8_t dst[6] = {0x02, 0x54, 0x4F, 0x45, 0x00, 0x01};
        memcpy(f, dst, 6);
        memcpy(f + 6, m_mac, 6);
        f[12] = 0x88; f[13] = 0xB5; f[14] = 'T'; f[15] = 'O';
        f[17] = static_cast<uint8_t>(flow);
        f[18] = static_cast<uint8_t>(writes.size());
        size_t n = 20;
        for (const Write& w : writes) {
            f[n] = w.flow; f[n + 1] = w.reg;
            f[n + 4] = w.value >> 24; f[n + 5] = w.value >> 16; f[n + 6] = w.value >> 8; f[n + 7] = w.value;
            n += 8;
        }
        if (n < 60) n = 60;
        sockaddr_ll sll = {};
        sll.sll_family = AF_PACKET;
        sll.sll_ifindex = m_ifindex;
        sll.sll_halen = 6;
        memcpy(sll.sll_addr, dst, 6);
        for (int t = 0; t < tries; ++t) {
            f[16] = ++m_tag;
            if (sendto(m_fd, f, n, 0, reinterpret_cast<sockaddr*>(&sll), sizeof(sll)) < 0) return false;
            const double deadline = now() + m_timeout;
            for (;;) {
                const double left = deadline - now();
                if (left <= 0) break;
                pollfd pf = {m_fd, POLLIN, 0};
                if (poll(&pf, 1, static_cast<int>(left * 1000) + 1) <= 0) continue;
                uint8_t r[256];
                sockaddr_ll from = {};
                socklen_t fl = sizeof(from);
                const ssize_t len = recvfrom(m_fd, r, sizeof(r), 0, reinterpret_cast<sockaddr*>(&from), &fl);
                if (len < 108 || from.sll_pkttype == PACKET_OUTGOING) continue;
                if (r[12] != 0x88 || r[13] != 0xB5 || r[14] != 'T' || r[15] != 'O' || r[16] != m_tag) continue;
                if (st) parse(r, st);
                return true;
            }
        }
        return false;
    }

    void setTimeout(double s) { m_timeout = s; }

private:
    static void parse(const uint8_t* r, FlowState* st) {
        st->nflows = r[19];
        st->sec = be32(r + 20);
        st->usec = be32(r + 24);
        st->bad = be32(r + 28);
        st->dropped = be32(r + 32);
        const uint8_t* d = r + 36;
        auto w = [d](int i) { return be32(d + 4 * i); };
        st->flags = w(0); st->sndUna = w(1); st->sndNxt = w(2); st->sndMax = w(3);
        st->rcvNxt = w(4); st->sndWnd = w(5); st->cwnd = w(6);
        st->rxBytes = (uint64_t(w(7)) << 32) | w(8);
        st->txBytes = (uint64_t(w(9)) << 32) | w(10);
        st->rxPkts = w(11); st->txPkts = w(12); st->rtxOrLost = w(13); st->ooo = w(14);
        st->fastRtxOrJitter = w(15); st->rtoOrMaxp = w(16); st->ssthreshOrTxCount = w(17);
    }

    int m_fd = -1;
    int m_ifindex = 0;
    uint8_t m_mac[6] = {};
    uint8_t m_tag = 0;
    double m_timeout = 0.25;
    std::string m_ifname;
};

// ---------------------------------------------------------------- the network

inline bool ifnameOf(uint32_t localIpNet, std::string& name) {
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) < 0) return false;
    bool found = false;
    for (ifaddrs* a = list; a; a = a->ifa_next) {
        if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET) continue;
        if (reinterpret_cast<sockaddr_in*>(a->ifa_addr)->sin_addr.s_addr == localIpNet) {
            name = a->ifa_name;
            found = true;
            break;
        }
    }
    freeifaddrs(list);
    return found;
}

inline bool arpLookup(const std::string& ifname, uint32_t ipNet, uint8_t mac[6]) {
    const int s = socket(AF_INET, SOCK_DGRAM, 0);
    arpreq req = {};
    auto* sin = reinterpret_cast<sockaddr_in*>(&req.arp_pa);
    sin->sin_family = AF_INET;
    sin->sin_addr.s_addr = ipNet;
    snprintf(req.arp_dev, sizeof(req.arp_dev), "%s", ifname.c_str());
    const bool ok = ioctl(s, SIOCGARP, &req) == 0 && (req.arp_flags & ATF_COM);
    close(s);
    if (ok) memcpy(mac, req.arp_ha.sa_data, 6);
    return ok;
}

// The next hop for a peer: the peer itself on the local network, else the
// default gateway.
inline bool nextHopMac(const std::string& ifname, uint32_t peerNet, uint8_t mac[6]) {
    if (arpLookup(ifname, peerNet, mac)) return true;
    FILE* f = fopen("/proc/net/route", "r");
    if (!f) return false;
    char line[256];
    bool ok = false;
    while (fgets(line, sizeof(line), f)) {
        char dev[32];
        unsigned dest, gw, flags;
        if (sscanf(line, "%31s %x %x %x", dev, &dest, &gw, &flags) != 4) continue;
        if (ifname == dev && dest == 0 && (flags & 2) && arpLookup(ifname, gw, mac)) {
            ok = true;
            break;
        }
    }
    fclose(f);
    return ok;
}

inline void writeProc(const char* path, const char* value) {
    const int fd = open(path, O_WRONLY);
    if (fd < 0) return;
    if (write(fd, value, strlen(value)) < 0) vlog("toeperf: %s: %s\n", path, strerror(errno));
    close(fd);
}

// the DMA master's registers (toe_dma.sv), addressed as flow F0
const uint8_t DMA = 0xF0;
enum : uint8_t { D_CTRL = 0x00, D_CMD = 0x01, D_RX_CAP = 0x02, D_TX_LEN = 0x03, D_PT_INDEX = 0x04, D_PT_DATA = 0x05,
               D_RX_START = 0x06 };
enum : uint32_t { DMA_RX_EN = 1, DMA_TX_EN = 2, DMA_RX_STOP = 4, DMA_CMD_RX = 1, DMA_CMD_TX = 2 };

struct DmaState {
    uint32_t flags, rxCap, rxAccepted, rxWritten, rxOffset, rxSpace, txLen, txHead, txFetched, fifoWords, segments,
        linesWritten, linesRead;
};
inline DmaState dmaState(const FlowState& s) {
    // toe_dma's 18 words arrive in the places of a flow's
    return {s.flags, s.sndUna, s.sndNxt, s.sndMax, s.rcvNxt, s.sndWnd, s.cwnd, uint32_t(s.rxBytes >> 32),
            uint32_t(s.rxBytes), uint32_t(s.txBytes >> 32), uint32_t(s.txBytes), s.rxPkts, s.txPkts};
}

struct Takeover {
    uint32_t iss = 0, irs = 0, mss = 0, sndWnd = 0;
    unsigned sndWscale = 0, rcvWscale = 0;
    uint16_t localPort = 0, peerPort = 0;
};

// Hand an established TCP connection to a flow.
//
//   1. The flow is told the connection's addresses and put on hold: from then
//      on the engine takes the connection's segments off the path to Linux and
//      drops them (the peer will send them again).
//   2. After a moment nothing more can reach the socket.  What it had already
//      received and the program had not read is returned in *pending; without
//      that argument, unread data makes the takeover fail.  drained, if
//      given, is then called with it: the last moment to set up what depends
//      on how much there was.
//   3. The socket is frozen with TCP_REPAIR and its sequence numbers, window
//      and options are loaded into the flow, which is then let go.
//   4. The socket is closed, which in repair mode sends nothing.
//
// The engine carries on from the same sequence numbers.  The flow is left
// enabled and not transmitting.  On failure the socket is Linux's again.
template <class Drained>
bool takeover(Engine& eng, int fd, int flow, const uint8_t peerMac[6], uint32_t rtoUs, Takeover* out, std::string* pending,
              Drained drained) {
    tcp_info ti = {};
    socklen_t len = sizeof(ti);
    if (getsockopt(fd, IPPROTO_TCP, TCP_INFO, &ti, &len) < 0) return false;
    if (ti.tcpi_options & TCPI_OPT_TIMESTAMPS) {
        fprintf(stderr, "toe: the connection negotiated TCP timestamps; not offloaded\n");
        return false;
    }
    const uint8_t f = static_cast<uint8_t>(flow);
    sockaddr_in la = {}, ra = {};
    len = sizeof(la);
    if (getsockname(fd, reinterpret_cast<sockaddr*>(&la), &len) < 0) return false;
    len = sizeof(ra);
    if (getpeername(fd, reinterpret_cast<sockaddr*>(&ra), &len) < 0) return false;
    const uint32_t lip = ntohl(la.sin_addr.s_addr), rip = ntohl(ra.sin_addr.s_addr);
    const uint32_t lport = ntohs(la.sin_port), rport = ntohs(ra.sin_port);
    auto release = [&eng, f, flow] { eng.command({{f, R_CTRL, 0}}, flow, nullptr); };
    if (!eng.command({{f, R_CTRL, 0}, {f, R_REM_IP, rip}, {f, R_LOC_IP, lip}, {f, R_PORTS, (rport << 16) | lport},
                      {f, R_CTRL, CTRL_EN | CTRL_HOLD}}, flow, nullptr))
        return false;
    usleep(50000);                           // what was already on its way to Linux arrives
    for (;;) {
        char buf[4096];
        const ssize_t n = recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
        if (n <= 0) break;
        if (!pending) {
            fprintf(stderr, "toe: the connection has unread data; not offloaded\n");
            release();
            return false;
        }
        pending->append(buf, static_cast<size_t>(n));
    }
    if (!drained(pending ? *pending : std::string())) {
        release();
        return false;
    }
    int on = 1;
    if (setsockopt(fd, IPPROTO_TCP, TCP_REPAIR, &on, sizeof(on)) < 0) {
        release();
        fprintf(stderr, "toe: TCP_REPAIR: %s; not offloaded\n", strerror(errno));
        return false;
    }
    const int off = -1;                      // leaves repair mode without a window probe
    Takeover t;
    tcp_repair_window win = {};
    int q = TCP_SEND_QUEUE;
    bool ok = setsockopt(fd, IPPROTO_TCP, TCP_REPAIR_QUEUE, &q, sizeof(q)) == 0;
    len = sizeof(t.iss);
    ok = ok && getsockopt(fd, IPPROTO_TCP, TCP_QUEUE_SEQ, &t.iss, &len) == 0;
    q = TCP_RECV_QUEUE;
    ok = ok && setsockopt(fd, IPPROTO_TCP, TCP_REPAIR_QUEUE, &q, sizeof(q)) == 0;
    len = sizeof(t.irs);
    ok = ok && getsockopt(fd, IPPROTO_TCP, TCP_QUEUE_SEQ, &t.irs, &len) == 0;
    len = sizeof(win);
    ok = ok && getsockopt(fd, IPPROTO_TCP, TCP_REPAIR_WINDOW, &win, &len) == 0;
    if (!ok) {
        setsockopt(fd, IPPROTO_TCP, TCP_REPAIR, &off, sizeof(off));
        release();
        return false;
    }
    t.mss = ti.tcpi_snd_mss > 1460 ? 1460 : ti.tcpi_snd_mss;
    t.sndWnd = win.snd_wnd;
    t.sndWscale = ti.tcpi_snd_wscale;
    t.rcvWscale = ti.tcpi_rcv_wscale;
    t.localPort = static_cast<uint16_t>(lport);
    t.peerPort = static_cast<uint16_t>(rport);
    const uint32_t rcvWnd = t.rcvWscale ? ((4u << 20) >> t.rcvWscale) : 65535;
    const std::vector<Write> w = {
        {f, R_MAC_HI, (uint32_t(peerMac[0]) << 8) | peerMac[1]},
        {f, R_MAC_LO, be32(peerMac + 2)},
        {f, R_ISS, t.iss}, {f, R_IRS, t.irs},
        {f, R_SEG, (uint32_t(t.rcvWscale) << 20) | (uint32_t(t.sndWscale) << 16) | t.mss},
        {f, R_SND_WND, win.snd_wnd},
        {f, R_CSUM, (uint32_t(sum16({0x4500, 0x4000, 0x4006, lip >> 16, lip & 0xFFFF, rip >> 16, rip & 0xFFFF})) << 16)
                        | sum16({lip >> 16, lip & 0xFFFF, rip >> 16, rip & 0xFFFF, 6, lport, rport})},
        {f, R_RCV_WND, rcvWnd > 65535 ? 65535 : rcvWnd},
        {f, R_RTO, rtoUs}, {f, R_CWND, 10 * t.mss}, {f, R_CWND_MAX, 8u << 20},
    };
    FlowState st;
    if (!eng.command(w, flow, &st) || !eng.command({{f, R_CMD, 1}}, flow, &st, 1)
        || !eng.command({{f, R_CTRL, CTRL_EN}}, flow, &st)) {
        setsockopt(fd, IPPROTO_TCP, TCP_REPAIR, &off, sizeof(off));
        eng.command({{f, R_CTRL, 0}}, flow, nullptr);
        return false;
    }
    close(fd);                               // in repair mode: nothing is sent
    vlog("toe: flow %d: TCP %u -> %u, iss %u irs %u mss %u wnd %u wscale %u/%u\n", flow, rport, lport, t.iss, t.irs,
         t.mss, win.snd_wnd, t.sndWscale, t.rcvWscale);
    if (out) *out = t;
    return true;
}

inline bool takeover(Engine& eng, int fd, int flow, const uint8_t peerMac[6], uint32_t rtoUs, Takeover* out = nullptr,
                     std::string* pending = nullptr) {
    return takeover(eng, fd, flow, peerMac, rtoUs, out, pending, [](const std::string&) { return true; });
}

}  // namespace toe
