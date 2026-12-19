#!/bin/bash
# Compile-check the CaribouLite SMI driver (every installed Raspberry Pi
# arm64 kernel header set), its DKMS package and the userspace (libcariboulite,
# the Soapy module and the tools) in a Raspberry Pi OS trixie-like container.
# A second, bookworm-based container builds the module against older header
# sets (6.1 and 6.6), so every LINUX_VERSION_CODE guard branch is compiled.
#
#   ci/compile-check.sh            # on the host: docker build + docker run
#
# Build args are passed through, e.g.
#   EXTRA_KERNELS="6.18.50+rpt-rpi-v8 6.18.60+rpt-rpi-v8" ci/compile-check.sh
#   OLD_KERNELS="6.1.0-rpi8-rpi-v8 6.6.74+rpt-rpi-v8" ci/compile-check.sh
#   OLD_KERNELS="" ci/compile-check.sh        # skip the bookworm container
#   GATEWARE=0 ci/compile-check.sh            # skip the gateware container
#
# A third container (ci/Dockerfile.gateware: yosys, nextpnr-ice40, icestorm,
# iverilog, verilator) runs the dual-RX gateware testbenches and lint
# (firmware/sim) and rebuilds top_dual.bin with timing enforced, checking it
# against the committed image.
#
# Exit status is non-zero if anything fails to build.
set -uo pipefail

IMAGE="${IMAGE:-cariboulite-ci:trixie-arm64}"
GW_IMAGE="${GW_IMAGE:-cariboulite-ci:gateware}"
GATEWARE="${GATEWARE:-1}"
OLD_IMAGE="${OLD_IMAGE:-cariboulite-ci:bookworm-arm64}"
OLD_KERNELS="${OLD_KERNELS-6.1.0-rpi8-rpi-v8 6.6.74+rpt-rpi-v8}"
MODE="${CARIBOULITE_CI_MODE:-full}"
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

# ------------------------------------------------------------------ host side
if [ "${CARIBOULITE_CI_IN_CONTAINER:-0}" != 1 ]; then
    set -e
    build_args=()
    [ -n "${EXTRA_KERNELS:-}" ] && build_args+=(--build-arg "EXTRA_KERNELS=${EXTRA_KERNELS}")
    docker build ${build_args[@]+"${build_args[@]}"} -f "${REPO}/ci/Dockerfile.trixie-arm64" -t "${IMAGE}" "${REPO}/ci"
    old_rc=0
    if [ -n "${OLD_KERNELS}" ]; then
        docker build --build-arg "KERNELS=${OLD_KERNELS}" \
            -f "${REPO}/ci/Dockerfile.bookworm-arm64" -t "${OLD_IMAGE}" "${REPO}/ci"
        set +e
        docker run --rm -e CARIBOULITE_CI_IN_CONTAINER=1 -e CARIBOULITE_CI_MODE=modules \
            -v "${REPO}":/src -w /src "${OLD_IMAGE}" bash /src/ci/compile-check.sh
        old_rc=$?
    fi
    gw_rc=0
    if [ "${GATEWARE}" != 0 ]; then
        set -e
        docker build -f "${REPO}/ci/Dockerfile.gateware" -t "${GW_IMAGE}" "${REPO}/ci"
        set +e
        docker run --rm -e CARIBOULITE_CI_IN_CONTAINER=1 -e CARIBOULITE_CI_MODE=gateware \
            -v "${REPO}":/src -w /src "${GW_IMAGE}" bash /src/ci/compile-check.sh
        gw_rc=$?
    fi
    set +e
    docker run --rm -e CARIBOULITE_CI_IN_CONTAINER=1 -v "${REPO}":/src -w /src "${IMAGE}" \
        bash /src/ci/compile-check.sh
    rc=$?
    if [ "${old_rc}" != 0 ]; then
        echo "RESULT (older kernels, bookworm container): FAIL"
        [ "${rc}" != 0 ] || rc=1
    fi
    if [ "${gw_rc}" != 0 ]; then
        echo "RESULT (gateware container): FAIL"
        [ "${rc}" != 0 ] || rc=1
    fi
    exit "${rc}"
fi

# ------------------------------------------------------------- container side
SRC=/src
WORK="$(mktemp -d)"
FAIL=0
SUMMARY=()
WARN_LOG="${WORK}/warnings.txt"
: > "${WARN_LOG}"

section() { printf '\n==== %s ====\n' "$*"; }

# 0. gateware container: dual-RX testbenches, lint, timing-enforced build -----
if [ "${MODE}" = gateware ]; then
    fw="${WORK}/firmware"
    cp -a "${SRC}/firmware" "${fw}"
    rm -rf "${fw}/build" "${fw}/sim/out"

    section "gateware testbenches + lint (firmware/sim)"
    if make -C "${fw}/sim" all 2>&1 | tee "${WORK}/sim.log" | tail -25 \
       && grep -q "RESULT: PASS" "${fw}/sim/out/results.txt"; then st=OK; else st=FAIL; FAIL=1; fi
    SUMMARY+=("$(printf '%-28s %-8s %s' "gateware testbenches" "$st" "$(head -1 "${fw}/sim/out/results.txt" 2>/dev/null)")")

    section "top_dual.bin acceptance build (timing enforced)"
    seed="$(sed -n 's/^DUAL_SEED ?= *//p' "${fw}/Makefile")"
    if (cd "${fw}" && ./fpga-build.sh --dual --seed "${seed}" --out "${WORK}/dual"); then
        if cmp -s "${WORK}/dual/top.bin" "${SRC}/firmware/top_dual.bin"; then st=OK; note="seed ${seed}, identical to committed top_dual.bin"
        else st=FAIL; note="seed ${seed}, differs from committed top_dual.bin"; fi
    else
        st=FAIL; note="seed ${seed}, nextpnr failed (timing?)"
    fi
    [ "$st" = OK ] || FAIL=1
    SUMMARY+=("$(printf '%-28s %-8s %s' "top_dual.bin build" "$st" "${note}")")

    section "summary (gateware)"
    printf '%-28s %-8s %s\n' "check" "result" "notes"
    printf '%s\n' "${SUMMARY[@]}"
    if [ "$FAIL" = 0 ]; then echo "RESULT (gateware): OK"; else echo "RESULT (gateware): FAIL"; fi
    exit "$FAIL"
fi

# 1. kernel module against every rpi-v8 header set ---------------------------
KERNELS=()
for d in /usr/src/linux-headers-*-rpi-v8; do
    [ -d "$d" ] && KERNELS+=("${d#/usr/src/linux-headers-}")
done
if [ ${#KERNELS[@]} -eq 0 ]; then
    echo "no /usr/src/linux-headers-*-rpi-v8 found" >&2
    exit 1
fi
mapfile -t KERNELS < <(printf '%s\n' "${KERNELS[@]}" | sort -V)
NEWEST="${KERNELS[-1]}"

for k in "${KERNELS[@]}"; do
    section "smi_stream_dev.ko for ${k}"
    b="${WORK}/driver-${k}"
    mkdir -p "$b"
    cp "${SRC}"/driver/{Kbuild,Makefile,smi_stream_dev.c,smi_stream_dev.h,bcm2835_smi.h} "$b/"
    status=FAIL
    if make -C "$b" KDIR="/usr/src/linux-headers-${k}" modules 2>&1 | tee "$b/build.log"; then
        vm="$(modinfo -F vermagic "$b/smi_stream_dev.ko" 2>/dev/null || true)"
        echo "vermagic: ${vm}"
        case "$vm" in
            "${k} "*) status=OK ;;
            *) echo "vermagic does not start with ${k}" ;;
        esac
    fi
    nwarn="$(grep -c 'warning:' "$b/build.log" || true)"
    grep 'warning:' "$b/build.log" | sed "s|^|[${k}] |" >> "${WARN_LOG}" || true
    [ "$status" = OK ] || FAIL=1
    SUMMARY+=("$(printf '%-28s %-8s %s' "module ${k}" "$status" "${nwarn} warnings")")
done

if [ "${MODE}" = modules ]; then
    section "warnings"
    cat "${WARN_LOG}"
    section "summary (older kernels)"
    printf '%-28s %-8s %s\n' "check" "result" "notes"
    printf '%s\n' "${SUMMARY[@]}"
    if [ "$FAIL" = 0 ]; then echo "RESULT (older kernels): OK"; else echo "RESULT (older kernels): FAIL"; fi
    exit "$FAIL"
fi

# 1b. the CMake driver build (used by driver/install.sh), newest headers -----
section "CMake driver build (-DKERNEL_RELEASE=${NEWEST})"
cb="${WORK}/driver-cmake"
mkdir -p "${cb}/src"
cp "${SRC}"/driver/{CMakeLists.txt,smi_stream_dev.c,smi_stream_dev.h,bcm2835_smi.h} "${cb}/src/"
status=FAIL
if cmake -S "${cb}/src" -B "${cb}/build" -DKERNEL_RELEASE="${NEWEST}" \
   && make -C "${cb}/build" \
   && [ "$(modinfo -F vermagic "${cb}/build/smi_stream_dev.ko" | cut -d' ' -f1)" = "${NEWEST}" ]; then
    status=OK
fi
[ "$status" = OK ] || FAIL=1
SUMMARY+=("$(printf '%-28s %-8s %s' "cmake driver ${NEWEST}" "$status" "")")

# 2. DKMS build against the newest headers (twice, to check idempotency) ------
section "DKMS build for ${NEWEST}"
status=OK
for pass in 1 2; do
    echo "-- dkms-install.sh --build-only, pass ${pass}"
    if ! bash "${SRC}/driver/dkms-install.sh" --build-only -k "${NEWEST}"; then
        status=FAIL
        find /var/lib/dkms -name make.log -exec cat {} \; 2>/dev/null | tail -40
        break
    fi
done
if [ "$status" = OK ]; then
    ko="$(find "/var/lib/dkms/cariboulite-smi" -path "*${NEWEST}*" -name 'smi_stream_dev.ko*' | head -1)"
    echo "dkms built: ${ko}"
    [ -n "$ko" ] || status=FAIL
    dkms status -m cariboulite-smi
fi
[ "$status" = OK ] || FAIL=1
SUMMARY+=("$(printf '%-28s %-8s %s' "dkms ${NEWEST}" "$status" "")")

# 3+4. libcariboulite (static + shared), Soapy module, tools -----------------
section "libcariboulite + Soapy module + tools"
# Build from a copy so the bind-mounted tree stays clean.
lsrc="${WORK}/libsrc"
mkdir -p "${lsrc}"
cp -a "${SRC}/software/libcariboulite" "${lsrc}/"
if [ ! -f "${lsrc}/libcariboulite/src/iir/CMakeLists.txt" ]; then
    echo "software/libcariboulite/src/iir is empty: run 'git submodule update --init --recursive'" >&2
fi
lb="${WORK}/libbuild"
status=FAIL
if cmake -S "${lsrc}/libcariboulite" -B "${lb}" 2>&1 | tee "${WORK}/cmake.log" \
   && make -C "${lb}" -j"$(nproc)" 2>&1 | tee "${WORK}/lib.log"; then
    status=OK
fi
grep 'warning:' "${WORK}/lib.log" 2>/dev/null | sed 's|^|[userspace] |' >> "${WARN_LOG}" || true
uwarn="$(grep -c 'warning:' "${WORK}/lib.log" 2>/dev/null || true)"

check_file() {
    local f
    f="$(find "${lb}" -name "$1" -not -path '*/CMakeFiles/*' | head -1)"
    if [ -n "$f" ]; then echo "found $1: ${f#"${lb}"/}"; else echo "MISSING $1"; return 1; fi
}
libs=OK
check_file libcariboulite.a || libs=FAIL
check_file libcariboulite.so || libs=FAIL
soapy="$(find "${lb}" -name '*SoapyCariboulite*.so' -not -path '*/CMakeFiles/*' | head -1)"
if [ -n "$soapy" ]; then echo "found Soapy module: ${soapy#"${lb}"/}"; else echo "MISSING Soapy module"; libs=FAIL; fi
tools=OK
check_file cariboulite_test_app || tools=FAIL
check_file cariboulite_util || tools=FAIL

so="$(find "${lb}" -name libcariboulite.so -not -path '*/CMakeFiles/*' | head -1)"
# (nm output is captured first: with pipefail, 'nm | grep -q' can fail on SIGPIPE)
so_syms="$([ -n "$so" ] && nm -D --defined-only "$so" | awk '{print $NF}')"
for sym in cariboulite_init cariboulite_radio_read_samples cariboulite_flush_pipeline cariboulite_dual_activate cariboulite_dual_retune; do
    if grep -qx "$sym" <<< "$so_syms"; then
        echo "nm -D libcariboulite.so: ${sym} exported"
    else
        echo "nm -D libcariboulite.so: ${sym} MISSING"; libs=FAIL
    fi
done
# The Soapy module flushes on activateStream() through caribou_smi_flush_fifo()
# (statically linked from libcariboulite.a).
soapy_syms="$([ -n "$soapy" ] && nm "$soapy" | awk '{print $NF}')"
if grep -qx caribou_smi_flush_fifo <<< "$soapy_syms"; then
    echo "Soapy module contains caribou_smi_flush_fifo"
else
    echo "Soapy module: caribou_smi_flush_fifo MISSING"; libs=FAIL
fi
[ "$status" = OK ] && [ "$libs" = OK ] && [ "$tools" = OK ] || FAIL=1
SUMMARY+=("$(printf '%-28s %-8s %s' "libcariboulite + Soapy" "$([ "$status" = OK ] && [ "$libs" = OK ] && echo OK || echo FAIL)" "${uwarn} warnings")")
SUMMARY+=("$(printf '%-28s %-8s %s' "test_app + util" "$tools" "")")

# 4b. dual-RX host unit tests (demux, retune bound, sweep simulation) ----------
section "dual-RX unit tests (software/libcariboulite/test/dual)"
if make -C "${lsrc}/libcariboulite/test/dual" run 2>&1 | tee "${WORK}/unit.log"; then st=OK; else st=FAIL; FAIL=1; fi
grep -q "RESULT: PASS" "${WORK}/unit.log" || { st=FAIL; FAIL=1; }
SUMMARY+=("$(printf '%-28s %-8s %s' "dual-RX unit tests" "$st" "")")

# 5. shell scripts -------------------------------------------------------------
section "install scripts (bash -n, shellcheck: informational)"
for s in install.sh driver/install.sh driver/dkms-install.sh ci/compile-check.sh firmware/fpga-build.sh firmware/timing-report.sh firmware/sim/run-tests.sh; do
    if bash -n "${SRC}/${s}"; then sn=OK; else sn=FAIL; FAIL=1; fi
    nsc="$(cd "${SRC}" && shellcheck -f gcc "${s}" 2>/dev/null | wc -l)"
    SUMMARY+=("$(printf '%-28s %-8s %s' "bash -n ${s}" "$sn" "${nsc} shellcheck findings")")
done

# summary ----------------------------------------------------------------------
section "warnings"
cat "${WARN_LOG}"
section "summary"
printf '%-28s %-8s %s\n' "check" "result" "notes"
printf '%s\n' "${SUMMARY[@]}"
if [ "$FAIL" = 0 ]; then echo "RESULT: OK"; else echo "RESULT: FAIL"; fi
exit "$FAIL"
