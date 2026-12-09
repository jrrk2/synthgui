#!/bin/sh
# SPDX-License-Identifier: MIT
# Compare the engine's RTL with its synthesized netlist on a recorded trace.
#   sim/cosim.sh <build directory> <trace from toe_sim --trace>
# Synthesizes eth_toe on its own with the mapper (VERILATOR_SYNTH= the
# verilator_bin with --map-only-*, default build-deps/prefix/bin/verilator_bin),
# Verilates the RTL and the netlist (the primitives' models are xc7/cells_sim.v;
# its RAMB36E1 is a black box, so a behavioural one stands in), and replays.
set -e
here=$(cd "$(dirname "$0")" && pwd)
root=$here/../../..
rtl=$root/projects/vc707_romlinux_toe-src
out=$(mkdir -p "${1:?build directory}" && cd "$1" && pwd)
trace=${2:?trace}
vs=${VERILATOR_SYNTH:-$root/build-deps/prefix/bin/verilator_bin}
VERILATOR_ROOT=$(dirname "$(dirname "$vs")")/share/verilator "$vs" -Wno-fatal --quiet -DSYNTHESIS --top-module eth_toe \
    --map-only-output "$out/eth_toe.json" --map-only-verilog "$out/eth_toe_mapped.v" --Mdir "$out/synth" \
    "$root/xc7/cells_sim.v" "$root/xc7/cells_xtra.v" "$rtl"/eth_toe.sv "$rtl"/toe_*.sv > "$out/synth.log" 2>&1
awk '/^module RAMB36E1/{skip=1} !skip{print} /^endmodule/{skip=0}' "$root/xc7/cells_sim.v" > "$out/cells.v"
opts="--cc -O3 --x-assign 0 --x-initial 0 -Wno-fatal --top-module eth_toe"
verilator $opts --prefix Vrtl --Mdir "$out/rtl" "$rtl"/eth_toe.sv "$rtl"/toe_*.sv > /dev/null 2>&1
verilator $opts --prefix Vgate --Mdir "$out/gate" "$out/eth_toe_mapped.v" "$out/cells.v" "$here/ramb36e1_model.v" > /dev/null 2>&1
make -C "$out/rtl" -f Vrtl.mk -j"$(nproc)" > /dev/null
make -C "$out/gate" -f Vgate.mk -j"$(nproc)" > /dev/null
vr=$(verilator --getenv VERILATOR_ROOT)
${CXX:-g++} -O2 -std=c++17 -I"$vr/include" -I"$out/rtl" -I"$out/gate" "$here/toe_cosim.cpp" "$out/rtl/Vrtl__ALL.a" \
    "$out/gate/Vgate__ALL.a" "$vr/include/verilated.cpp" "$vr/include/verilated_threads.cpp" -pthread -latomic -o "$out/toe_cosim"
"$out/toe_cosim" "$trace"
