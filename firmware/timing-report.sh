#!/bin/bash
# Build stock and dual gateware for a set of nextpnr seeds (exploration builds,
# --timing-allow-fail, so every seed reports) and print a Markdown table of
# utilisation and post-route Fmax per clock, plus the icetime worst path.
#
#   firmware/timing-report.sh [seed ...]       # default seeds: 1 2 3 4 5 16
#
# Builds go to firmware/build/<design>-s<seed>/ (git-ignored).
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SEEDS=("$@")
[ ${#SEEDS[@]} -eq 0 ] && SEEDS=(1 2 3 4 5 16)

pids=()
for d in stock dual; do
    for s in "${SEEDS[@]}"; do
        flag=""; [ "$d" = dual ] && flag="--dual"
        "${HERE}/fpga-build.sh" $flag --seed "$s" --explore > /dev/null 2>&1 &
        pids+=($!)
    done
done
for p in "${pids[@]}"; do wait "$p"; done

# clock label: nextpnr net name -> io.pcf name and target
clk() {
    case "$1" in
        lvds_clock*) echo "lvds_clock_buf (64)" ;;
        r_counter*) echo "w_clock_sys (62.5)" ;;
        smi_ctrl_ins.soe_and_reset*) echo "soe_and_reset (16)" ;;
        smi_ctrl_ins.swe_and_reset*) echo "swe_and_reset (16)" ;;
        i_sck*) echo "i_sck (5)" ;;
        i_glob_clock*) echo "i_glob_clock (125)" ;;
        *) echo "$1" ;;
    esac
}
ORDER=("lvds_clock_buf (64)" "w_clock_sys (62.5)" "soe_and_reset (16)" "swe_and_reset (16)" "i_sck (5)" "i_glob_clock (125)")

printf '| design | seed | LCs | BRAM | %s | icetime worst path |\n' "$(IFS='|'; echo "${ORDER[*]}" | sed 's/|/ | /g')"
printf '|---|---|---|---|%s---|\n' "$(for _ in "${ORDER[@]}"; do printf -- '---|'; done)"
for d in stock dual; do
    for s in "${SEEDS[@]}"; do
        r="${HERE}/build/${d}-s${s}/report.txt"
        lc="$(grep -oE 'ICESTORM_LC: +[0-9]+' "$r" | grep -oE '[0-9]+$')"
        ram="$(grep -oE 'ICESTORM_RAM: +[0-9]+' "$r" | grep -oE '[0-9]+$')"
        declare -A f=()
        while read -r line; do
            name="$(sed -E "s/.*clock +'([^']+)'.*/\1/" <<< "$line")"
            mhz="$(sed -E 's/.*: ([0-9.]+) MHz.*/\1/' <<< "$line")"
            res="$(grep -oE '(PASS|FAIL)' <<< "$line")"
            f["$(clk "$name")"]="${mhz}$([ "$res" = FAIL ] && echo ' FAIL')"
        done < <(grep 'Max frequency' "$r")
        it="$(grep -oE '[0-9.]+ ns \([0-9.]+ MHz\)' "$r" | head -1)"
        row="| ${d} | ${s} | ${lc} | ${ram} |"
        for c in "${ORDER[@]}"; do row+=" ${f[$c]:-n/a} |"; done
        echo "${row} ${it} |"
        unset f
    done
done
