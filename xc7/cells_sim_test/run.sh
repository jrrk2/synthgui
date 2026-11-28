#!/usr/bin/env bash
# run.sh [workdir] -- RAMB36E1/RAMB18E1 of ../cells_sim.v under Verilator (gen_tb.py says
# what is checked).  When Vivado's unisims are there (UNISIM_DIR, default the 2020.1 install)
# the models are also compared with Xilinx's own on random traffic; REF=0 skips that.
# VERILATOR=<path> picks the simulator (default: verilator on the PATH), SEED=<n> the contents.
# Prints PASS and exits 0 when every configuration agrees.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
work=${1:-$here/work}
VERILATOR=${VERILATOR:-verilator}
UNISIM_DIR=${UNISIM_DIR:-/opt/Xilinx/Vivado/2020.1/data/verilog/src}
mkdir -p "$work"
python3 "$here/gen_tb.py" "$work/tb_bram.v" "${SEED:-1}"
ref=()
if [ "${REF:-1}" != 0 ] && [ -f "$UNISIM_DIR/unisims/RAMB36E1.v" ]; then
  # Xilinx's models, renamed so that they sit beside the ones under test
  for m in RAMB36E1 RAMB18E1; do
    sed -E 's/^module (RAMB36E1|RAMB18E1|RB36_INTERNAL_VLOG|RB18_INTERNAL_VLOG)\b/module REF_\1/;
            s/^(\s*)(RB36_INTERNAL_VLOG|RB18_INTERNAL_VLOG)\b/\1REF_\2/' \
      "$UNISIM_DIR/unisims/$m.v" > "$work/REF_$m.v"
  done
  ref=(-DREF -Wno-BLKANDNBLK "$work/REF_RAMB36E1.v" "$work/REF_RAMB18E1.v" "$UNISIM_DIR/glbl.v")
  echo "reference: $UNISIM_DIR/unisims"
else
  echo "reference: none (directed checks only)"
fi
"$VERILATOR" --binary --timing -Wno-fatal -Wno-lint -Wno-style -Wno-MULTIDRIVEN \
  --top-module tb_bram --Mdir "$work/obj" -o tb_bram -I"$here" \
  "$here/../cells_sim.v" "${ref[@]}" "$work/tb_bram.v" > "$work/build.log" 2>&1 \
  || { grep -E '%Error' "$work/build.log" | head -20; exit 1; }
"$work/obj/tb_bram" | tee "$work/run.log"
grep -q '^PASS' "$work/run.log"
