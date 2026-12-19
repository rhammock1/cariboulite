#!/bin/bash
# Build the CaribouLite iCE40 gateware (stock or dual-RX) and write the
# resource and timing reports. Needs yosys, nextpnr-ice40, icepack and icetime
# (ci/Dockerfile.gateware has them).
#
#   firmware/fpga-build.sh [--dual] [--seed N] [--explore] [--out DIR]
#
#   --dual      define DUAL_RX (tagged dual-channel RX, firmware/docs/dual-rx.md)
#   --seed N    nextpnr placer seed (default 16, as upstream's Makefile)
#   --explore   pass --timing-allow-fail (exploration only; the acceptance
#               build fails when any io.pcf clock misses its target)
#   --out DIR   output directory (default: firmware/build/<stock|dual>-s<seed>)
#   SYNTH_OPTS  extra synth_ice40 options (environment), for exploration
#
# Outputs in DIR: top.json, top.asc, top.bin, yosys.log, nextpnr.log,
# icetime.txt and report.txt (utilisation + "Max frequency" lines).
# Exit status: non-zero if synthesis/P&R fails or (without --explore) timing fails.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DUAL=0
SEED=16
EXPLORE=0
OUT=""
while [ $# -gt 0 ]; do
    case "$1" in
        --dual) DUAL=1 ;;
        --seed) SEED="$2"; shift ;;
        --explore) EXPLORE=1 ;;
        --out) OUT="$2"; shift ;;
        *) echo "unknown option $1" >&2; exit 2 ;;
    esac
    shift
done
NAME=$([ "$DUAL" = 1 ] && echo dual || echo stock)
OUT="${OUT:-${HERE}/build/${NAME}-s${SEED}}"
mkdir -p "$OUT"
OUT="$(cd "$OUT" && pwd)"

DEFINES=""
[ "$DUAL" = 1 ] && DEFINES="-DDUAL_RX"

cd "$HERE"
yosys -q -l "$OUT/yosys.log" \
    -p "read_verilog ${DEFINES} top.v; synth_ice40 -top top ${SYNTH_OPTS:-} -json $OUT/top.json; ice40_opt; fsm_opt" \
    > /dev/null 2>&1

PNR_ARGS=(--lp1k --package qn84 --json "$OUT/top.json" --pcf io.pcf --asc "$OUT/top.asc"
          --parallel-refine --opt-timing --seed "$SEED" -l "$OUT/nextpnr.log" -q)
[ "$EXPLORE" = 1 ] && PNR_ARGS+=(--timing-allow-fail)
pnr_rc=0
nextpnr-ice40 "${PNR_ARGS[@]}" > /dev/null 2>&1 || pnr_rc=$?

{
    echo "design: ${NAME}  seed: ${SEED}  explore: ${EXPLORE}  nextpnr rc: ${pnr_rc}"
    grep -E "(ICESTORM_LC|ICESTORM_RAM|SB_IO|SB_GB|ICESTORM_PLL): +[0-9]+/" "$OUT/nextpnr.log" | tail -5 | sed -E 's/^Info:[[:space:]]*//' || true
    # the last block of "Max frequency" lines is the post-route result
    grep -E "Max frequency for clock" "$OUT/nextpnr.log" | tail -n "$(grep -cE 'Max frequency for clock' "$OUT/nextpnr.log" | awk '{print int($1/2)}')" \
        | sed -E 's/^(Info|Warning|ERROR): *//' || true
} > "$OUT/report.txt"

if [ -f "$OUT/top.asc" ]; then
    icepack "$OUT/top.asc" "$OUT/top.bin"
    icetime -d lp1k -P qn84 -p io.pcf -t "$OUT/top.asc" > "$OUT/icetime.txt" 2>&1 || true
    grep -E "Total path delay" "$OUT/icetime.txt" | sed 's/^/icetime: /' >> "$OUT/report.txt" || true
fi
cat "$OUT/report.txt"
exit "$pnr_rc"
