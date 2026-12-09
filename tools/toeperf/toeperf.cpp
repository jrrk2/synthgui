// SPDX-License-Identifier: MIT
// toeperf -- an iperf3 server for the VC707 offload engine (eth_toe).
//
// An unmodified iperf3 client connects to it.  The control connection and the
// connection setup are Linux's; once a test's streams exist they are handed to
// the engine, which generates, acknowledges and counts the traffic in logic:
//
//   TCP   the stream's socket is frozen with TCP_REPAIR, its sequence numbers
//         and window are loaded into a flow, and the socket is dropped without
//         a FIN or RST.  The engine carries on from the same sequence numbers.
//   UDP   Linux answers iperf3's connect datagram; the flow then counts
//         datagrams, loss and jitter, or sends at the requested rate.
//
// The engine is reached with Ethernet frames of type 0x88B5 on the interface
// the client connected through (a packet socket; no driver, no /dev/mem).
// Streams the engine has no flow for, and everything with --soft, go through
// Linux's sockets instead, which is also the baseline to compare against.
//
// Usage: toeperf [-p port] [-1] [--soft] [--flows n] [--rto microseconds] [-v]

#include "toe.h"

namespace {

using namespace toe;

// iperf3's control states
enum : signed char {
    TEST_START = 1, TEST_RUNNING = 2, TEST_END = 4, PARAM_EXCHANGE = 9, CREATE_STREAMS = 10,
    SERVER_TERMINATE = 11, CLIENT_TERMINATE = 12, EXCHANGE_RESULTS = 13, DISPLAY_RESULTS = 14,
    IPERF_DONE = 16, ACCESS_DENIED = -1,
};
const int COOKIE_SIZE = 37;
const uint32_t UDP_CONNECT_REPLY_LEGACY = 987654321;   // every client version accepts it

bool sendState(int fd, signed char s) { return writeN(fd, &s, 1); }

bool jsonRead(int fd, std::string& out) {
    uint32_t n;
    if (!readN(fd, &n, 4)) return false;
    n = ntohl(n);
    if (n > (1u << 20)) return false;
    out.resize(n);
    return readN(fd, &out[0], n);
}

bool jsonWrite(int fd, const std::string& s) {
    const uint32_t n = htonl(static_cast<uint32_t>(s.size()));
    return writeN(fd, &n, 4) && writeN(fd, s.data(), s.size());
}

// iperf3's parameter object is flat: a key's value is found by name.
bool jsonFind(const std::string& j, const char* key, const char*& v) {
    const std::string k = std::string("\"") + key + "\"";
    const size_t at = j.find(k);
    if (at == std::string::npos) return false;
    size_t i = at + k.size();
    while (i < j.size() && (j[i] == ' ' || j[i] == ':')) ++i;
    v = j.c_str() + i;
    return true;
}
double jsonNum(const std::string& j, const char* key, double dflt) {
    const char* v;
    return jsonFind(j, key, v) ? strtod(v, nullptr) : dflt;
}
bool jsonBool(const std::string& j, const char* key) {
    const char* v;
    return jsonFind(j, key, v) && (*v == 't' || (*v >= '1' && *v <= '9'));
}


// ------------------------------------------------------------------- a stream

struct Stream {
    int id = 0;
    int fd = -1;          // Linux's socket: the soft path, or UDP's placeholder
    int flow = -1;        // the engine's flow, or -1 for the soft path
    bool udp = false;
    uint32_t iss = 0;
    // soft path
    uint64_t bytes = 0;
    uint64_t packets = 0, lost = 0, ooo = 0, maxSeq = 0;
    double jitter = 0, prevTransit = 0;
    bool first = true;
    double sendNext = 0;
    // results
    uint64_t rBytes = 0;
    int64_t rRetrans = -1, rErrors = 0, rPackets = 0;
    double rJitter = 0;
    uint64_t lastBytes = 0;
    uint64_t firstBytes = 0;
    double engT0 = 0, engT1 = 0;   // the engine's clock at the first and the latest reading
};

struct Params {
    bool udp = false, reverse = false, bidir = false, counters64 = false;
    int parallel = 1;
    int len = 0;
    double rate = 0;     // bits per second, 0 unlimited
    double time = 10;
};

struct Options {
    int port = 5201;
    bool once = false;
    bool soft = false;
    int maxFlows = 255;
    uint32_t rtoUs = 200000;
};

class Server {
public:
    explicit Server(const Options& o) : m_opt(o) {}
    int run();

private:
    bool test(int ctrl, const sockaddr_in& peer);
    bool createStreams(int ctrl, const char* cookie);
    int udpListener();
    bool takeoverTcp(Stream& s, int fd);
    bool setupUdp(Stream& s, const sockaddr_in& from);
    void softIo(double t0);
    void collect(bool final);
    void report(double t0, double t1, bool final);
    void releaseAll();
    std::string results(double duration);

    Options m_opt;
    int m_listen = -1;
    Engine m_eng;
    int m_nflows = 0;
    Params m_p;
    std::vector<Stream> m_streams;
    sockaddr_in m_local = {}, m_peer = {};
    uint8_t m_peerMac[6] = {};
    std::vector<char> m_buf;
    int m_udpFirst = -1;
};

// Hand an established TCP connection to the engine.
bool Server::takeoverTcp(Stream& s, int fd) {
    if (s.flow < 0) return false;
    Takeover t;
    if (!takeover(m_eng, fd, s.flow, m_peerMac, m_opt.rtoUs, &t)) return false;
    s.iss = t.iss;
    return true;
}

bool Server::setupUdp(Stream& s, const sockaddr_in& from) {
    if (s.flow < 0 || m_p.len > 1472 || m_p.len < 16 || m_p.counters64) return false;
    const uint32_t lip = ntohl(m_local.sin_addr.s_addr), rip = ntohl(from.sin_addr.s_addr);
    const uint32_t lport = static_cast<uint32_t>(m_opt.port), rport = ntohs(from.sin_port);
    uint32_t rate = 0xFFFFFFFF;
    if (m_p.rate > 0) {
        const double r = m_p.rate / 8e6 * 65536.0;       // bytes per microsecond, 16.16
        rate = r >= 4294967294.0 ? 0xFFFFFFFE : static_cast<uint32_t>(r + 0.5);
        if (rate == 0) rate = 1;
    }
    const uint8_t f = static_cast<uint8_t>(s.flow);
    const std::vector<Write> w = {
        {f, R_CTRL, 0},
        {f, R_REM_IP, rip}, {f, R_LOC_IP, lip}, {f, R_PORTS, (rport << 16) | lport},
        {f, R_MAC_HI, (uint32_t(m_peerMac[0]) << 8) | m_peerMac[1]},
        {f, R_MAC_LO, be32(m_peerMac + 2)},
        {f, R_SEG, static_cast<uint32_t>(m_p.len)},
        {f, R_CSUM, uint32_t(sum16({0x4500, 0x4000, 0x4011, lip >> 16, lip & 0xFFFF, rip >> 16, rip & 0xFFFF})) << 16},
        {f, R_RATE, rate},
    };
    FlowState st;
    if (!m_eng.command(w, s.flow, &st) || !m_eng.command({{f, R_CMD, 1}}, s.flow, &st, 1)
        || !m_eng.command({{f, R_CTRL, CTRL_EN | CTRL_UDP}}, s.flow, &st)) {
        m_eng.command({{f, R_CTRL, 0}}, s.flow, nullptr);
        return false;
    }
    vlog("toeperf: flow %d: UDP %u -> %u, %d bytes, rate %08x\n", s.flow, rport, lport, m_p.len, rate);
    return true;
}

// A UDP socket on the test port, for the next stream's first datagram.
int Server::udpListener() {
    const int s = socket(AF_INET, SOCK_DGRAM, 0);
    const int on = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<uint16_t>(m_opt.port));
    if (bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) < 0) {
        perror("toeperf: bind (UDP)");
        close(s);
        return -1;
    }
    return s;
}

bool Server::createStreams(int ctrl, const char* cookie) {
    m_streams.clear();
    int udpSock = m_udpFirst;
    m_udpFirst = -1;
    for (int i = 0; i < m_p.parallel; ++i) {
        Stream s;
        s.id = i == 0 ? 1 : i + 2;       // iperf3 numbers its streams 1, 3, 4, ...
        s.udp = m_p.udp;
        s.flow = (!m_opt.soft && i < m_nflows) ? i : -1;
        if (m_p.udp) {
            // iperf3's way: one socket per stream, bound to the port and then
            // connected to whoever sent the first datagram
            if (udpSock < 0) udpSock = udpListener();
            if (udpSock < 0) return false;
            pollfd pf = {udpSock, POLLIN, 0};
            if (poll(&pf, 1, 10000) <= 0) { close(udpSock); return false; }
            uint32_t msg;
            sockaddr_in from = {};
            socklen_t fl = sizeof(from);
            if (recvfrom(udpSock, &msg, sizeof(msg), 0, reinterpret_cast<sockaddr*>(&from), &fl) < 0) {
                close(udpSock);
                return false;
            }
            connect(udpSock, reinterpret_cast<sockaddr*>(&from), sizeof(from));
            s.fd = udpSock;
            // The next client's first datagram may come as soon as this one is
            // answered: its socket must be there, or Linux answers "unreachable".
            udpSock = i + 1 < m_p.parallel ? udpListener() : -1;
            const uint32_t reply = UDP_CONNECT_REPLY_LEGACY;
            if (write(s.fd, &reply, sizeof(reply)) < 0) perror("toeperf: UDP connect reply");
            if (!setupUdp(s, from)) s.flow = -1;
            fcntl(s.fd, F_SETFL, O_NONBLOCK);
        } else {
            pollfd pf = {m_listen, POLLIN, 0};
            if (poll(&pf, 1, 10000) <= 0) return false;
            const int fd = accept(m_listen, nullptr, nullptr);
            if (fd < 0) return false;
            char ck[COOKIE_SIZE];
            if (!readN(fd, ck, COOKIE_SIZE) || memcmp(ck, cookie, COOKIE_SIZE) != 0) {
                sendState(fd, ACCESS_DENIED);
                close(fd);
                --i;
                continue;
            }
            if (!takeoverTcp(s, fd)) {
                s.flow = -1;
                s.fd = fd;
                fcntl(fd, F_SETFL, O_NONBLOCK);
            }
        }
        m_streams.push_back(s);
    }
    if (udpSock >= 0) close(udpSock);
    (void)ctrl;
    return true;
}

// The streams Linux carries: read and discard, or write zeros.
void Server::softIo(double t0) {
    if (m_buf.empty()) m_buf.assign(128 * 1024, 0);
    const double t = now();
    for (Stream& s : m_streams) {
        if (s.flow >= 0 || s.fd < 0) continue;
        if (!s.udp) {
            for (int k = 0; k < 16; ++k) {
                const ssize_t r = m_p.reverse ? write(s.fd, m_buf.data(), m_buf.size())
                                              : read(s.fd, m_buf.data(), m_buf.size());
                if (r <= 0) break;
                s.bytes += static_cast<uint64_t>(r);
            }
        } else if (m_p.reverse) {
            if (s.sendNext == 0) s.sendNext = t;
            for (int k = 0; k < 64 && (m_p.rate <= 0 || s.sendNext <= t); ++k) {
                timespec ts;
                clock_gettime(CLOCK_REALTIME, &ts);
                uint32_t h[3] = {htonl(static_cast<uint32_t>(ts.tv_sec)), htonl(static_cast<uint32_t>(ts.tv_nsec / 1000)),
                                 htonl(static_cast<uint32_t>(s.packets + 1))};
                memcpy(m_buf.data(), h, 12);
                if (write(s.fd, m_buf.data(), static_cast<size_t>(m_p.len)) < 0) break;
                ++s.packets;
                s.bytes += static_cast<uint64_t>(m_p.len);
                if (m_p.rate > 0) s.sendNext += m_p.len * 8.0 / m_p.rate;
            }
            memset(m_buf.data(), 0, 12);
        } else {
            for (int k = 0; k < 64; ++k) {
                const ssize_t r = read(s.fd, m_buf.data(), m_buf.size());
                if (r < 12) break;
                timespec ts;
                clock_gettime(CLOCK_REALTIME, &ts);
                const auto* p = reinterpret_cast<const uint8_t*>(m_buf.data());
                const uint64_t seq = m_p.counters64 ? ((uint64_t(be32(p + 8)) << 32) | be32(p + 12)) : be32(p + 8);
                s.bytes += static_cast<uint64_t>(r);
                ++s.packets;
                if (seq >= s.maxSeq + 1) {
                    if (seq > s.maxSeq + 1) s.lost += seq - 1 - s.maxSeq;
                    s.maxSeq = seq;
                } else {
                    ++s.ooo;
                    if (s.lost > 0) --s.lost;
                }
                const double transit = (ts.tv_sec - double(be32(p))) + (ts.tv_nsec / 1000 - double(be32(p + 4))) * 1e-6;
                if (s.first) s.prevTransit = transit;
                s.first = false;
                s.jitter += (fabs(transit - s.prevTransit) - s.jitter) / 16.0;
                s.prevTransit = transit;
            }
        }
    }
    (void)t0;
}

// Read the counters into the streams' results.
void Server::collect(bool final) {
    for (Stream& s : m_streams) {
        if (s.flow < 0) {
            s.rBytes = s.bytes;
            s.rPackets = static_cast<int64_t>(s.udp && !m_p.reverse ? s.maxSeq : s.packets);
            s.rErrors = static_cast<int64_t>(s.lost);
            s.rJitter = s.jitter;
            if (!s.udp && m_p.reverse && s.fd >= 0) {
                tcp_info ti = {};
                socklen_t len = sizeof(ti);
                if (getsockopt(s.fd, IPPROTO_TCP, TCP_INFO, &ti, &len) == 0) s.rRetrans = ti.tcpi_total_retrans;
            }
            continue;
        }
        FlowState st;
        if (!m_eng.command({}, s.flow, &st)) {
            if (final) fprintf(stderr, "toeperf: flow %d does not answer\n", s.flow);
            continue;
        }
        s.engT1 = st.sec + st.usec * 1e-6;
        const bool firstReading = s.engT0 == 0;
        if (firstReading) s.engT0 = s.engT1;
        if (s.udp) {
            if (m_p.reverse) {
                s.rBytes = st.txBytes;
                s.rPackets = st.ssthreshOrTxCount;
            } else {
                s.rBytes = st.rxBytes;
                s.rPackets = st.rtoOrMaxp;
                s.rErrors = st.rtxOrLost;
                s.rJitter = st.fastRtxOrJitter / 16.0 * 1e-6;
            }
        } else if (m_p.reverse) {
            s.rBytes = st.txBytes + (st.sndMax - st.sndUna);
            s.rRetrans = st.rtxOrLost;
        } else {
            s.rBytes = st.rxBytes;
        }
        if (firstReading) s.firstBytes = s.rBytes;
        if (final)
            vlog("toeperf: flow %d: flags %x una %u nxt %u max %u rcv %u wnd %u cwnd %u rx %llu tx %llu pkts %u/%u"
                 " rtx %u ooo %u fast %u rto %u bad %u dropped %u\n",
                 s.flow, st.flags, st.sndUna, st.sndNxt, st.sndMax, st.rcvNxt, st.sndWnd, st.cwnd,
                 static_cast<unsigned long long>(st.rxBytes), static_cast<unsigned long long>(st.txBytes),
                 st.rxPkts, st.txPkts, st.rtxOrLost, st.ooo, st.fastRtxOrJitter, st.rtoOrMaxp, st.bad, st.dropped);
        if (final && s.engT1 > s.engT0)
            vlog("toeperf: flow %d: %.2f Mbits/sec over %.6f s by the engine's clock\n", s.flow,
                 (s.rBytes - s.firstBytes) * 8e-6 / (s.engT1 - s.engT0), s.engT1 - s.engT0);
    }
}

void Server::report(double t0, double t1, bool final) {
    uint64_t sum = 0;
    for (Stream& s : m_streams) {
        const uint64_t b = final ? s.rBytes : s.rBytes - s.lastBytes;
        sum += b;
        printf("[%3d] %6.2f-%-6.2f sec  %8.2f MBytes  %8.2f Mbits/sec  %s%s\n", s.id, t0, t1, b / 1048576.0,
               t1 > t0 ? b * 8e-6 / (t1 - t0) : 0.0, s.flow >= 0 ? "engine" : "linux",
               final ? (m_p.reverse ? "  sender" : "  receiver") : "");
        s.lastBytes = s.rBytes;
    }
    if (m_streams.size() > 1)
        printf("[SUM] %6.2f-%-6.2f sec  %8.2f MBytes  %8.2f Mbits/sec\n", t0, t1, sum / 1048576.0,
               t1 > t0 ? sum * 8e-6 / (t1 - t0) : 0.0);
    fflush(stdout);
}

std::string Server::results(double duration) {
    char b[512];
    std::string j = "{\"cpu_util_total\":0,\"cpu_util_user\":0,\"cpu_util_system\":0,";
    snprintf(b, sizeof(b), "\"sender_has_retransmits\":%d,\"congestion_used\":\"%s\",\"streams\":[",
             (m_p.reverse && !m_p.udp) ? 1 : -1, m_opt.soft ? "linux" : "toe");
    j += b;
    bool first = true;
    for (const Stream& s : m_streams) {
        snprintf(b, sizeof(b),
                 "%s{\"id\":%d,\"bytes\":%llu,\"retransmits\":%lld,\"jitter\":%.9f,\"errors\":%lld,"
                 "\"omitted_errors\":0,\"packets\":%lld,\"omitted_packets\":0,\"start_time\":0,\"end_time\":%.6f}",
                 first ? "" : ",", s.id, static_cast<unsigned long long>(s.rBytes), static_cast<long long>(s.rRetrans),
                 s.rJitter, static_cast<long long>(s.rErrors), static_cast<long long>(s.rPackets), duration);
        j += b;
        first = false;
    }
    j += "]}";
    return j;
}

void Server::releaseAll() {
    if (m_udpFirst >= 0) close(m_udpFirst);
    m_udpFirst = -1;
    for (Stream& s : m_streams) {
        if (s.flow >= 0) m_eng.command({{static_cast<uint8_t>(s.flow), R_CTRL, 0}}, s.flow, nullptr);
        if (s.fd >= 0) close(s.fd);
        s.fd = -1;
        s.flow = -1;
    }
    m_streams.clear();
}

bool Server::test(int ctrl, const sockaddr_in& peer) {
    char cookie[COOKIE_SIZE];
    if (!readN(ctrl, cookie, COOKIE_SIZE)) return false;
    m_peer = peer;
    socklen_t len = sizeof(m_local);
    getsockname(ctrl, reinterpret_cast<sockaddr*>(&m_local), &len);

    // the engine, on the interface this client came in through
    m_nflows = 0;
    std::string ifname;
    if (!m_opt.soft && ifnameOf(m_local.sin_addr.s_addr, ifname) && m_eng.open(ifname.c_str())) {
        FlowState st;
        if (m_eng.command({}, 0, &st) && nextHopMac(ifname, peer.sin_addr.s_addr, m_peerMac)) {
            m_nflows = st.nflows < m_opt.maxFlows ? st.nflows : m_opt.maxFlows;
            for (int f = 0; f < st.nflows; ++f)
                m_eng.command({{static_cast<uint8_t>(f), R_CTRL, 0}}, f, nullptr);
        }
    }
    if (!m_opt.soft && m_nflows == 0)
        fprintf(stderr, "toeperf: no offload engine answers on %s; this test goes through Linux\n",
                ifname.empty() ? "the interface" : ifname.c_str());

    std::string pj;
    if (!sendState(ctrl, PARAM_EXCHANGE) || !jsonRead(ctrl, pj)) return false;
    vlog("toeperf: parameters %s\n", pj.c_str());
    m_p = Params();
    m_p.udp = jsonBool(pj, "udp");
    m_p.reverse = jsonBool(pj, "reverse");
    m_p.bidir = jsonBool(pj, "bidirectional");
    m_p.counters64 = jsonBool(pj, "udp_counters_64bit");
    m_p.parallel = static_cast<int>(jsonNum(pj, "parallel", 1));
    m_p.len = static_cast<int>(jsonNum(pj, "len", m_p.udp ? 1460 : 131072));
    m_p.rate = jsonNum(pj, "bandwidth", 0);
    m_p.time = jsonNum(pj, "time", 10);
    if (m_p.bidir || m_p.parallel < 1 || m_p.parallel > 128 || jsonBool(pj, "sctp")) {
        fprintf(stderr, "toeperf: bidirectional and SCTP tests are not supported\n");
        sendState(ctrl, ACCESS_DENIED);
        return false;
    }
    char peerName[32];
    inet_ntop(AF_INET, &peer.sin_addr, peerName, sizeof(peerName));
    printf("Test from %s: %s%s, %d stream%s\n", peerName, m_p.udp ? "UDP" : "TCP",
           m_p.reverse ? ", reverse (this end sends)" : "", m_p.parallel, m_p.parallel == 1 ? "" : "s");
    fflush(stdout);

    // The client sends a UDP stream's first datagram as soon as it is told to
    // create streams, so the socket for it is bound first.
    if (m_p.udp && (m_udpFirst = udpListener()) < 0) return false;
    if (!sendState(ctrl, CREATE_STREAMS) || !createStreams(ctrl, cookie)) return false;
    if (!sendState(ctrl, TEST_START) || !sendState(ctrl, TEST_RUNNING)) return false;

    if (m_p.reverse)
        for (Stream& s : m_streams)
            if (s.flow >= 0)
                m_eng.command({{static_cast<uint8_t>(s.flow), R_CTRL, CTRL_EN | CTRL_TX | (s.udp ? uint32_t(CTRL_UDP) : 0u)}},
                              s.flow, nullptr);

    const double t0 = now();
    double tReport = t0 + 1.0, tPrev = t0;
    bool soft = false;
    for (const Stream& s : m_streams) soft = soft || s.flow < 0;
    signed char state = 0;
    for (;;) {
        pollfd pf = {ctrl, POLLIN, 0};
        if (poll(&pf, 1, soft ? 0 : 50) > 0) {
            if (read(ctrl, &state, 1) != 1) state = CLIENT_TERMINATE;
            break;
        }
        if (soft) {
            softIo(t0);
            if (m_p.udp && m_p.reverse && m_p.rate > 0) usleep(200);
        }
        const double t = now();
        if (t >= tReport) {
            collect(false);
            report(tPrev - t0, t - t0, false);
            tPrev = t;
            tReport += 1.0;
        }
    }
    const double t1 = now();
    if (state != TEST_END) {
        fprintf(stderr, "toeperf: the client ended the test early\n");
        return false;
    }

    // Stop sending; let what is in flight be acknowledged.
    if (m_p.reverse) {
        for (Stream& s : m_streams)
            if (s.flow >= 0)
                m_eng.command({{static_cast<uint8_t>(s.flow), R_CTRL, CTRL_EN | (s.udp ? uint32_t(CTRL_UDP) : 0u)}}, s.flow,
                              nullptr);
        if (!m_p.udp) {
            const double until = now() + 2.0;
            for (bool busy = true; busy && now() < until;) {
                busy = false;
                for (Stream& s : m_streams) {
                    FlowState st;
                    if (s.flow >= 0 && m_eng.command({}, s.flow, &st) && st.sndUna != st.sndMax
                        && !(st.flags & ST_RST))
                        busy = true;
                }
                if (busy) usleep(10000);
            }
        }
    } else if (soft) {
        softIo(t0);
    }
    collect(true);

    std::string cj;
    if (!sendState(ctrl, EXCHANGE_RESULTS) || !jsonRead(ctrl, cj) || !jsonWrite(ctrl, results(t1 - t0))
        || !sendState(ctrl, DISPLAY_RESULTS))
        return false;
    report(0, t1 - t0, true);
    readN(ctrl, &state, 1, 5000);            // IPERF_DONE

    // The client closes its TCP streams now; the engine answers the FINs.
    if (!m_p.udp) {
        const double until = now() + 2.0;
        for (bool busy = true; busy && now() < until;) {
            busy = false;
            for (Stream& s : m_streams) {
                FlowState st;
                if (s.flow >= 0 && m_eng.command({}, s.flow, &st) && !(st.flags & (ST_FIN_ACKED | ST_RST)))
                    busy = true;
            }
            if (busy) usleep(10000);
        }
        for (Stream& s : m_streams) {
            FlowState st;
            if (s.flow >= 0 && m_eng.command({}, s.flow, &st))
                vlog("toeperf: flow %d closed: %s%s%s%s\n", s.flow, st.flags & ST_FIN_RCVD ? "FIN received " : "",
                     st.flags & ST_FIN_SENT ? "FIN sent " : "", st.flags & ST_FIN_ACKED ? "and acknowledged" : "",
                     st.flags & ST_RST ? "reset by the peer" : "");
        }
    }
    return true;
}

int Server::run() {
    signal(SIGPIPE, SIG_IGN);
    // The engine does not speak TCP timestamps, so connections made from now
    // on do not negotiate them.
    if (!m_opt.soft) writeProc("/proc/sys/net/ipv4/tcp_timestamps", "0");

    m_listen = socket(AF_INET, SOCK_STREAM, 0);
    const int on = 1;
    setsockopt(m_listen, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<uint16_t>(m_opt.port));
    if (bind(m_listen, reinterpret_cast<sockaddr*>(&a), sizeof(a)) < 0 || listen(m_listen, 64) < 0) {
        perror("toeperf: listen");
        return 1;
    }
    printf("toeperf: iperf3 server on port %d%s\n", m_opt.port, m_opt.soft ? " (Linux sockets only)" : "");
    fflush(stdout);
    for (;;) {
        sockaddr_in peer = {};
        socklen_t len = sizeof(peer);
        const int ctrl = accept(m_listen, reinterpret_cast<sockaddr*>(&peer), &len);
        if (ctrl < 0) {
            if (errno == EINTR) continue;
            perror("toeperf: accept");
            return 1;
        }
        setsockopt(ctrl, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
        const bool ok = test(ctrl, peer);
        releaseAll();
        m_eng.close();
        close(ctrl);
        printf("%s\n", ok ? "Test complete" : "Test failed");
        fflush(stdout);
        if (m_opt.once) return ok ? 0 : 1;
    }
}

}  // namespace

int main(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "-p" && i + 1 < argc) o.port = atoi(argv[++i]);
        else if (a == "-1") o.once = true;
        else if (a == "--soft") o.soft = true;
        else if (a == "--flows" && i + 1 < argc) o.maxFlows = atoi(argv[++i]);
        else if (a == "--rto" && i + 1 < argc) o.rtoUs = static_cast<uint32_t>(atoi(argv[++i]));
        else if (a == "-v") verbose = true;
        else {
            fprintf(stderr, "usage: toeperf [-p port] [-1] [--soft] [--flows n] [--rto microseconds] [-v]\n"
                            "  an iperf3 server whose test streams run in the VC707 offload engine\n");
            return a == "-h" || a == "--help" ? 0 : 2;
        }
    }
    return Server(o).run();
}
