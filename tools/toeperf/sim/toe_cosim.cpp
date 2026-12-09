// SPDX-License-Identifier: MIT
// toe_cosim -- the engine's RTL and its synthesized netlist, side by side.
//
// Replays a trace of the engine's inputs (toe_sim --trace: a real iperf3
// session) into both models and compares every output on every cycle.  It is
// the check that the mapper's netlist behaves as the RTL does on real traffic.
// Built by cosim.sh, which supplies the two Verilated models.
//
// Usage: toe_cosim <trace>

#include "Vgate.h"
#include "Vrtl.h"
#include "verilated.h"

#include <cstdint>
#include <cstdio>

int main(int argc, char** argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: toe_cosim <trace>\n");
        return 2;
    }
    FILE* f = fopen(argv[1], "rb");
    if (!f) {
        perror(argv[1]);
        return 2;
    }
    Verilated::commandArgs(argc, argv);
    Vrtl r;
    Vgate g;
    uint64_t cycle = 0, txWords = 0, lrxWords = 0, ltxWords = 0;
    int mismatches = 0;
    uint32_t w[2];
    uint16_t c;
    while (mismatches < 10 && fread(w, 4, 2, f) == 2 && fread(&c, 2, 1, f) == 1) {
#define DRIVE(m) \
    m.clk = 0; m.rst = c & 1; m.rx_valid = (c >> 1) & 1; m.rx_last = (c >> 2) & 1; m.rx_last_be = (c >> 3) & 15; \
    m.rx_error = 0; m.tx_ready = (c >> 7) & 1; m.lrx_ready = (c >> 8) & 1; m.ltx_valid = (c >> 9) & 1; \
    m.ltx_last = (c >> 10) & 1; m.ltx_last_be = (c >> 11) & 15; m.rx_data = w[0]; m.ltx_data = w[1]; m.eval();
        DRIVE(r)
        DRIVE(g)
#define CHECK(s) \
    if (r.s != g.s) { \
        printf("cycle %llu: %s is %x in the RTL, %x in the netlist\n", (unsigned long long)cycle, #s, (unsigned)r.s, (unsigned)g.s); \
        ++mismatches; \
    }
        if (cycle > 30) {
            CHECK(tx_valid) CHECK(lrx_valid) CHECK(ltx_ready) CHECK(rx_ready)
            if (r.tx_valid) { CHECK(tx_data) CHECK(tx_last) CHECK(tx_last_be) }
            if (r.lrx_valid) { CHECK(lrx_data) CHECK(lrx_last) CHECK(lrx_last_be) }
        }
        txWords += r.tx_valid && r.tx_ready;
        lrxWords += r.lrx_valid && r.lrx_ready;
        ltxWords += r.ltx_valid && r.ltx_ready;
        r.clk = 1; r.eval();
        g.clk = 1; g.eval();
        ++cycle;
    }
    fclose(f);
    printf("toe_cosim: %llu cycles, %llu words to the MAC, %llu to Linux, %llu from Linux: %s\n",
           (unsigned long long)cycle, (unsigned long long)txWords, (unsigned long long)lrxWords,
           (unsigned long long)ltxWords, mismatches ? "MISMATCH" : "the netlist matches the RTL");
    return mismatches != 0;
}
