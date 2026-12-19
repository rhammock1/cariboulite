#!/bin/bash
# Install the CaribouLite SMI stream driver (smi_stream_dev) with DKMS, so it
# is rebuilt automatically for every kernel installed later.
#
#   sudo ./dkms-install.sh [options] [mtu_mult dir_offs ch_offs]
#
#   -k <kernelver>   build/install for this kernel (default: uname -r)
#   --build-only     dkms add + build only; do not install or touch /etc
#   --uninstall      remove the DKMS module and the /etc configuration
#
# mtu_mult dir_offs ch_offs are the module parameters (default 6 2 3), as for
# ./install.sh. Safe to run repeatedly: any registered cariboulite-smi version
# is removed first, then the sources are copied again and rebuilt.
set -euo pipefail

PKG=cariboulite-smi
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
VER="$(tr -d '[:space:]' < "${HERE}/VERSION")"
SRC="/usr/src/${PKG}-${VER}"
KVER="$(uname -r)"
MODE=install
POSITIONAL=()

while [ $# -gt 0 ]; do
    case "$1" in
        -k) KVER="$2"; shift 2 ;;
        --build-only) MODE=build; shift ;;
        --uninstall) MODE=uninstall; shift ;;
        -h|--help) sed -n '2,15p' "$0"; exit 0 ;;
        *) POSITIONAL+=("$1"); shift ;;
    esac
done
MTU_MULT="${POSITIONAL[0]:-6}"
DIR_OFFS="${POSITIONAL[1]:-2}"
CH_OFFS="${POSITIONAL[2]:-3}"

if [ "$(id -u)" != 0 ]; then
    echo "Please run as root (sudo $0 ...)" >&2
    exit 100
fi
command -v dkms >/dev/null || { echo "dkms is not installed (apt install dkms)" >&2; exit 1; }

# Remove every registered version of the package (idempotent).
remove_registered() {
    local v
    for v in $(dkms status -m "${PKG}" 2>/dev/null | sed -n "s|^${PKG}/\([^,:]*\).*|\1|p" | sort -u); do
        echo "Removing registered ${PKG}/${v}"
        dkms remove -m "${PKG}" -v "${v}" --all || true
        rm -rf "/usr/src/${PKG}-${v}"
    done
}

if [ "${MODE}" = uninstall ]; then
    remove_registered
    rm -f /etc/modprobe.d/blacklist-bcm_smi.conf \
          /etc/modules-load.d/smi_stream_mod.conf \
          /etc/modprobe.d/smi_stream_mod_cariboulite.conf \
          /etc/udev/rules.d/40-cariboulite.rules
    depmod -a
    echo "Uninstalled ${PKG}."
    exit 0
fi

remove_registered

echo "Copying sources to ${SRC}"
mkdir -p "${SRC}"
cp "${HERE}/Kbuild" "${HERE}/Makefile" "${HERE}/VERSION" \
   "${HERE}/smi_stream_dev.c" "${HERE}/smi_stream_dev.h" "${HERE}/bcm2835_smi.h" "${SRC}/"
sed "s/^PACKAGE_VERSION=.*/PACKAGE_VERSION=\"${VER}\"/" "${HERE}/dkms.conf" > "${SRC}/dkms.conf"

dkms add -m "${PKG}" -v "${VER}"
dkms build -m "${PKG}" -v "${VER}" -k "${KVER}"

if [ "${MODE}" = build ]; then
    echo "Built ${PKG}/${VER} for ${KVER} (not installed)."
    exit 0
fi

# Old non-DKMS installs (driver/install.sh) put smi_stream_dev.ko.xz next to
# bcm2835_smi_dev; remove those for this kernel so only the DKMS copy is used.
find "/lib/modules/${KVER}" -name 'smi_stream_dev.ko*' -not -path '*/updates/dkms/*' -print -delete || true

dkms install -m "${PKG}" -v "${VER}" -k "${KVER}"

echo "# blacklist the broadcom default smi module to replace with smi_stream_dev" > /etc/modprobe.d/blacklist-bcm_smi.conf
echo "blacklist bcm2835_smi_dev" >> /etc/modprobe.d/blacklist-bcm_smi.conf
echo "# load SMI stream driver on startup" > /etc/modules-load.d/smi_stream_mod.conf
echo "smi_stream_dev" >> /etc/modules-load.d/smi_stream_mod.conf
echo "# SMI STREAM DEV specific options" > /etc/modprobe.d/smi_stream_mod_cariboulite.conf
echo "options smi_stream_dev fifo_mtu_multiplier=${MTU_MULT} addr_dir_offset=${DIR_OFFS} addr_ch_offset=${CH_OFFS}" >> /etc/modprobe.d/smi_stream_mod_cariboulite.conf

install -m 0644 "${HERE}/udev/40-cariboulite.rules" /etc/udev/rules.d/40-cariboulite.rules
if command -v udevadm >/dev/null; then
    udevadm control --reload-rules && udevadm trigger || true
fi

depmod -a "${KVER}"
echo "Installed ${PKG}/${VER} for ${KVER}. Reboot (or modprobe smi_stream_dev) to load it."
