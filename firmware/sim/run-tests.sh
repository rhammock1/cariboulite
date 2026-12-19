#!/bin/bash
# Run the dual-RX testbench matrix (see tb_dual_rx.v) on the models built by
# the Makefile, in parallel. Writes out/results.txt; exit status 1 on failure.
#
#   dual mode:  rates (HiF+S1G MS/s) 4+4, 4+2, 4+1, 2+2  x  SMI 16/20/24/32/40 MB/s,
#               LVDS clock +-100 ppm, RX24 word-grid offsets 0..15 clocks
#               (0 = both channels push in the same clock), RTL model; plus a
#               subset on the post-synthesis netlist (dual-gl)
#   off mode:   ref (frozen stock RTL) vs stock (default build) vs dual build
#               with dual off (RTL and gate level), S from the PMOD inputs:
#               the word streams, S included, must be identical; including
#               slow-reader cases (*-ovf) where the RX FIFO overflows; the
#               reader drains the FIFO, and each *-ovf stream must contain a
#               counter gap (words from behind an overflow are compared)
set -uo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")" || exit 1
OUT=out
N="${TB_WORDS:-1500}"
JOBS="${TB_JOBS:-$(nproc 2>/dev/null || echo 4)}"
mkdir -p "$OUT/runs"
rm -f "$OUT"/runs/*

tests=()
# --- dual mode (name model args)
offs=(0 1 5 8 15)
i=0
for rate in "1 1" "2 1" "4 1" "2 2"; do      # div09 div24: S1G rate = 4/div09, HiF = 4/div24
    set -- $rate
    for mbps in 16 20 24 32 40; do
        ppm=$(( (i % 2) ? -100 : 100 ))
        off=${offs[$(( i % 5 ))]}
        tests+=("dual-$((4/$2))+$((4/$1))-${mbps}MBs dual +dual=1 +div09=$1 +div24=$2 +mbps=${mbps} +ppm=${ppm} +offset=${off}")
        i=$((i + 1))
    done
done
for rate in "1 1" "2 1" "4 1" "2 2"; do
    set -- $rate
    tests+=("gl-dual-$((4/$2))+$((4/$1))-40MBs dual-gl +dual=1 +div09=$1 +div24=$2 +mbps=40 +ppm=-100 +offset=0")
done
tests+=("gl-dual-4+4-16MBs dual-gl +dual=1 +div09=1 +div24=1 +mbps=16 +ppm=100 +offset=8")
# --- off mode: same stimulus on every model
offcases=("c0-4 +chan=0 +div09=1 +div24=1 +mbps=24" "c1-4 +chan=1 +div09=1 +div24=1 +mbps=24"
          "c0-2 +chan=0 +div09=2 +div24=1 +mbps=24" "c1-2 +chan=1 +div09=1 +div24=2 +mbps=24"
          "c1-4-16MBs +chan=1 +div09=1 +div24=1 +mbps=16"
          "c0-4-ovf +chan=0 +div09=1 +div24=1 +mbps=2" "c1-4-ovf +chan=1 +div09=1 +div24=1 +mbps=2"
          "c1-2-ovf +chan=1 +div09=1 +div24=2 +mbps=1 +n=3000")
for c in "${offcases[@]}"; do
    name="${c%% *}"; args="${c#* }"
    for m in ref stock dual dual-gl; do
        tests+=("off-${name}-${m} ${m} +dual=0 ${args} +pmodsync=1 +ppm=100 +offset=3 +dump=${OUT}/runs/off-${name}-${m}.words")
    done
done

run_one() {
    local name="$1" model="$2"; shift 2
    # case arguments first: $value$plusargs takes the first match, so a case
    # may override +n
    vvp -n "out/${model}.vvp" "$@" +n="${N}" > "out/runs/${name}.log" 2>&1
}
export -f run_one
export N

start=$(date +%s)
printf '%s\n' "${tests[@]}" | xargs -P "$JOBS" -I{} bash -c 'run_one {}'
elapsed=$(( $(date +%s) - start ))

# words from the first one with I >= 4 on (defined words only)
scored() {
    python3 -I -c '
import sys
on = False
for line in open(sys.argv[1]):
    t = line.strip()
    if "x" in t.lower():
        continue
    w = int(t, 16)
    if not on and (w & 0xC001C000) == 0x80004000 and ((w >> 17) & 0x1FFF) >= 4:
        on = True
    if on:
        print(t)
' "$1"
}

fail=0
{
    echo "tb_dual_rx: ${#tests[@]} runs, ${N} words on the faster channel, ${elapsed} s"
    for t in "${tests[@]}"; do
        name="${t%% *}"
        log="out/runs/${name}.log"
        if grep -q "TB PASS" "$log"; then res=PASS; else res=FAIL; fail=1; fi
        sum="$(grep 'TB SUMMARY' "$log" | sed -E 's/TB SUMMARY //; s/ ver=[0-9x]+//')"
        # an overflow case must compare words from behind an overflow: the
        # received stream needs at least one counter gap
        why=""
        case "$name" in
            off-*-ovf-*)
                g09="$(sed -nE 's/.* gaps09=([0-9]+).*/\1/p' <<< "$sum")"
                g24="$(sed -nE 's/.* gaps24=([0-9]+).*/\1/p' <<< "$sum")"
                if [ $(( ${g09:-0} + ${g24:-0} )) -eq 0 ]; then
                    res=FAIL; fail=1; why="no counter gap: no word from behind an overflow was compared"
                fi ;;
        esac
        printf '%-28s %s  %s\n' "$name" "$res" "$sum"
        [ -n "$why" ] && echo "    $why"
        [ "$res" = FAIL ] && grep 'TB FAIL' "$log" | sed 's/^/    /'
    done
    echo
    echo "off mode, bit-identical word streams (S in bit 0 included):"
    for c in "${offcases[@]}"; do
        name="${c%% *}"
        ref="out/runs/off-${name}-ref.words"
        for m in stock dual; do
            if cmp -s "$ref" "out/runs/off-${name}-${m}.words"; then r=IDENTICAL; else r=DIFFERENT; fail=1; fi
            printf '  %-14s ref vs %-8s %s (%s words)\n' "$name" "$m" "$r" "$(wc -l < "$ref")"
        done
        # gate level: the start-up words differ (the RTL models read X from the
        # uninitialised FIFO memory first), so compare from the scored window
        # on (I field >= HEAD = 4)
        if cmp -s <(scored "$ref") <(scored "out/runs/off-${name}-dual-gl.words"); then
            r=IDENTICAL; else r=DIFFERENT; fail=1; fi
        printf '  %-14s ref vs %-8s %s (%s words from k=4)\n' "$name" "dual-gl" "$r" "$(scored "$ref" | wc -l)"
    done
    echo
    if [ "$fail" = 0 ]; then echo "RESULT: PASS"; else echo "RESULT: FAIL"; fi
    # this block runs in a subshell (pipeline): pass the result out as its status
    exit "$fail"
} | tee "$OUT/results.txt"
exit "${PIPESTATUS[0]}"
