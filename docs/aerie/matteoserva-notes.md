# matteoserva/cariboulite: evaluation notes (aerie M0)

Branch `spike/matteoserva-main` = `matteoserva/main` `3b3d9f1` (2026-11-28) plus one commit with
the kernel compatibility guards. **Not merged and not to be merged without a decision** (aerie
M7). The fork's `stable` (upstream `b98ee08` + fixes) stays the default.

Merge base with upstream main: `4577e41b`; the branch is 195 commits ahead of it.

## Compile result (2026-12-18, Debian trixie arm64 container, `ci/` image from `stable`)

| part | command | result |
|---|---|---|
| driver, 6.18.65+rpt-rpi-v8 | `make -C driver KDIR=/usr/src/linux-headers-6.18.65+rpt-rpi-v8 modules` | OK, vermagic `6.18.65+rpt-rpi-v8`, 1 warning |
| driver, 6.18.60+rpt-rpi-v8 | same, with that KDIR | OK, vermagic `6.18.60+rpt-rpi-v8`, 1 warning |
| libcariboulite, flash_fpga, rx_test, tx_test, Soapy module | `make -C software MODE=native SOAPY=1 MAKE_JOBS=4` | OK, 31 compiler warnings, `libcariboulite.so` exports `cariboulite_init`, `cariboulite_radio_read_samples`, `cariboulite_flush_pipeline`; `libSoapyCariboulite.so` built |
| firmware `top.bin` | `make firmware` | not tried: needs yosys / nextpnr-ice40 / icepack, which are not in the image |
| top-level `make` | | not used: it is written for an x86_64 host cross-building with a sysroot mirrored from a Pi (`TARGET=pi@sdrpy`); the native sub-makes above are the equivalent |

Without the compat commit the driver fails on 6.18: it still calls `class_create(THIS_MODULE, …)`
and its `remove` returns `int`. The commit adds the same `LINUX_VERSION_CODE` guards as `stable`
(6.4: one-argument `class_create`; 6.11: `void` remove). It uses `kvmalloc`/`kvfree`, so the
`<linux/vmalloc.h>` fix from `stable` is not needed here.

The warning: `print_smil_registers_ext` has no prototype (also present on `stable`).

## What it changes for RX

- **FPGA:** one shared "megafifo" (2304 × 26 bit, about 0.5 ms at 4 MSPS) for all paths, a
  rewritten SMI slave interface for higher rates without losses, I/Q swap fixed per channel, most
  modules moved to the system clock domain.
- **Driver:** no kfifo any more. Samples live in a scatter-gather ring of DMA bounce buffers; the
  SMI transfer is re-armed from an interrupt and the DMA from callbacks; sample framing is done
  in the driver; SMI timings were tightened.
- **Library / tools:** `rx_test`, `tx_test`, `flash_fpga`, and a separate Soapy module
  (`software/libsoapycariboulite`, its own Makefile).
- **TX:** full TX support and a TX flush (not relevant to aerie v1).

### Flushing is different (important for caribou-iqd)

- `read(fd, NULL, 0)` returns 0 and does nothing, and `SMI_STREAM_IOC_FLUSH_FIFO` is a no-op.
  So `cariboulite_flush_pipeline()` succeeds but **does not discard anything** on this branch.
- The ring is rewound only by a transfer stop/start (`set_state()` to idle and back, i.e.
  `cariboulite_radio_activate_channel(…, false)` then `true`).
- So with this branch aerie must retune as deactivate → tune → activate (or discard a measured
  number of samples), not tune → flush. The amount of stale data is much smaller than on
  `stable` (the ring and the 0.5 ms megafifo, instead of a 3 MiB kfifo).
- Its Soapy `activateStream()` also sleeps a fixed 20 ms and does not flush.

## What was dropped

- **Sample rates below 400 kS/s.** The supported rates are 4000, 2000, 1333, 1000, 800, 666, 500
  and 400 kS/s. The iir1 decimation filters were removed with the `src/iir` dependency
  (`USE_IIR=1` in the Soapy module brings them back, if an aarch64 libiir is built). aerie's tasks
  run at 4, 2 or 2.4 MSPS (resampled), so this does not block anything in the current spec.

## Sample scaling (would need a new aerie spectrum epoch)

- Upstream (`stable`) extracts 13-bit I/Q, so samples are within ±4095 (`caribou_smi.c`,
  `& 0x1FFF`).
- This branch outputs **full-scale int16**: the 13-bit value in the top bits, the 3 low bits
  always zero, `NATIVE_FULL_SCALE = 32768` (`libsoapycariboulite/src/CaribouliteStream.hpp`).
- If adopted, aerie needs a new `full_scale` value (32768 instead of 4096) and a new spectrum
  epoch (spec R16), so stored power history is not compared across the change.

## The bitstream question

- Upstream ships a prebuilt `firmware/top.bin` and embeds it in the library
  (`software/libcariboulite/src/cariboulite_fpga_firmware.h`), which is programmed at init.
- This branch **untracks `top.bin`** (commit `c104c82`) and drops the embedded header: the
  bitstream is built from `firmware/` (`make firmware`, needs the icestorm toolchain) and loaded
  with `flash_fpga`. The driver/library protocol and the gateware must match: the upstream
  bitstream will not work with this driver (megafifo framing), nor the reverse.
- For M7 this means building `top.bin` from the spike's `firmware/` (yosys + nextpnr-ice40 +
  icepack; a container recipe would be needed), recording its hash, and switching back to
  `stable` means reflashing upstream's bitstream (or letting libcariboulite reprogram it).
- M-DUAL (dual RX gateware) would have to be redone on top of whichever gateware is chosen.

## M7 A/B test (on hardware)

Same Pi, same antenna, same frequencies; once with `stable` (+ upstream bitstream), once with
this branch (+ its bitstream):

1. **Sample continuity:** stream 4 MSPS for 10 minutes and count lost or duplicated samples
   (driver `counter_missed` / dmesg, plus a continuity check on a CW tone: phase jumps of a
   clean tone at a known offset reveal dropped samples). Repeat with the Pi under aerie's
   expected CPU load.
2. **Retune latency and stale data:** retune → (flush on `stable` / deactivate-activate on this
   branch) → measure how many samples still belong to the old frequency (step between two strong
   carriers). This sets caribou-iqd's settle discard.
3. **Channel switch S1G ↔ HiF:** time to first valid sample.
4. **Noise floor and spurs:** the same sweep on both, at the same gain, comparing in dBFS (after
   the full-scale correction).
5. **Stability:** 24 h of the aerie schedule without a driver error or a stall.

Adopt only if continuity is clearly better and nothing in 2–5 is worse.
