# Container compile-check

`ci/compile-check.sh` builds everything that can be built without the
hardware, in a Debian trixie arm64 container with the Raspberry Pi archive
(the same packages as Raspberry Pi OS trixie, 64-bit):

1. `smi_stream_dev.ko` with plain Kbuild against every installed
   `/usr/src/linux-headers-*-rpi-v8` (the newest from `linux-headers-rpi-v8`,
   plus `EXTRA_KERNELS`), checking that `vermagic` matches each kernel;
2. the CMake driver build (`-DKERNEL_RELEASE=<newest>`);
3. `driver/dkms-install.sh --build-only -k <newest>`, twice (idempotency);
4. libcariboulite (static and shared), the Soapy module, `cariboulite_test_app`
   and `cariboulite_util`; `nm -D libcariboulite.so` must export
   `cariboulite_init`, `cariboulite_radio_read_samples` and
   `cariboulite_flush_pipeline`;
5. in a second, bookworm-based container (`ci/Dockerfile.bookworm-arm64`), the
   module against older header sets (`OLD_KERNELS`, default `6.1.0-rpi8-rpi-v8`
   and `6.6.74+rpt-rpi-v8`), so every `LINUX_VERSION_CODE` guard branch is
   compiled: < 6.4, 6.4 to 6.10, and >= 6.11 (the trixie kernels);
6. `bash -n` on the install scripts, with the shellcheck finding count
   (informational only).

It prints all compiler warnings and a summary table. The exit status is
non-zero if anything fails.

## Running

On an arm64 host (Apple Silicon with colima, or Linux arm64), from the repo
root, with the submodule checked out:

```sh
git submodule update --init --recursive
colima start            # macOS only
ci/compile-check.sh
colima stop             # macOS only
```

The script runs `docker build` (image `cariboulite-ci:trixie-arm64`) and then
re-runs itself in `docker run --rm -v "$PWD":/src`. Builds happen in a temp
directory inside the container, so the source tree is not modified.

Extra pinned header sets (default `6.18.60+rpt-rpi-v8`), and the older
bookworm sets (empty skips the bookworm container):

```sh
EXTRA_KERNELS="6.18.50+rpt-rpi-v8 6.18.60+rpt-rpi-v8" ci/compile-check.sh
OLD_KERNELS="6.1.0-rpi8-rpi-v8 6.6.74+rpt-rpi-v8" ci/compile-check.sh
```

On an x86_64 host, add `--platform linux/arm64` (QEMU emulation, slow).

## Raspberry Pi archive key

The image installs the archive's own `raspberrypi-archive-keyring` package,
pinned by SHA-256, and checks that the key inside has the primary fingerprint
`CF8A1AF502A2AA2D763BAE7E82B129927FA3303E` (Raspberry Pi Archive Signing Key).
The loose `raspberrypi.gpg.key` file is not used: its self-signature uses
SHA-1, which apt in trixie rejects since 2026-02-01. When the keyring package
is updated, bump `RPI_KEYRING_DEB` and `RPI_KEYRING_SHA256` in both Dockerfiles.

**The pin breaks when the archive pool drops `2025.1+rpt1`:** the image build
then fails at the `curl` of the keyring package (HTTP 404). Fetch the new
`raspberrypi-archive-keyring_*_all.deb` from
`https://archive.raspberrypi.com/debian/pool/main/r/raspberrypi-archive-keyring/`,
check that the key inside still has the fingerprint above (the build checks it
too), and update the file name and SHA-256.

## Before a kernel upgrade on the Pi

Kernel packages are held on the Pi. Before upgrading, run this check with the
new version in `EXTRA_KERNELS` (or after the archive's `linux-headers-rpi-v8`
moves to it), and only then `apt-mark unhold` and upgrade; DKMS rebuilds the
module on the Pi.
