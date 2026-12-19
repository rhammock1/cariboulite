# Dual-channel RX (S1G + HiF at the same time)

The CaribouLite has one AT86RF215 with two transceivers: RF09 (sub-GHz, S1G
port) and RF24 (2.4 GHz, which also drives the RFFC5072 mixer for the HiF
port). Stock gateware streams one of them at a time. The opt-in dual-RX build
streams both at once, over the same SMI bus, and lets the HiF channel be
retuned while S1G keeps streaming without a gap.

The default build is unchanged. The library embeds both images and loads the
stock one unless the process runs with `CARIBOULITE_FPGA=dual`.

| piece | where |
|---|---|
| gateware (`DUAL_RX` define) | `firmware/rx_dual_mux.v`, `top.v`, `smi_ctrl.v`, `lvds_rx.v`, `complex_fifo.v` |
| build, timing, tests | `firmware/fpga-build.sh`, `timing-report.sh`, `Makefile`, `sim/` |
| image | `firmware/top_dual.bin`, `software/libcariboulite/src/cariboulite_fpga_firmware_dual.h` |
| driver | `smi_stream_rx_both` state, `SMI_STREAM_IOC_GET_RX_FIFO_LEN`, `SMI_STREAM_IOC_GET_VERSION` (driver 0.2.0, ioctl version 1.1) |
| library | `cariboulite_dual.h` (API), `caribou_smi/caribou_smi_demux.*`, `caribou_smi/caribou_dual_core.*` |
| SoapySDR | `soapy_api/CaribouliteDual.*` (`mode=dual`, 2 RX channels) |
| host tests | `software/libcariboulite/test/dual/` |

## 1. Datasheet answers (AT86RF215, Atmel-42415E)

**Does the LVDS data-word rate follow RXDFE.SR?** Yes. §4.5.5 "Sample Rate":
"The sample rate of the I/Q data stream at RXD09 and RXD24 is the same as the
receive sample rate configured in register RXDFE.SR", with SR−1 32-bit zero
words between data words (§4.5.3: the link itself always runs at 4 Mword/s,
64 MHz DDR, §4.5.1). The receive front end decimates with a filter whose
cut-off follows SR (RXDFE.RCUT, §6.2.2), so the FPGA needs no decimator: each
channel's rate is set on its own transceiver (RXDFE.SR 0x1 = 4000, 0x2 = 2000,
0x3 = 4000/3, 0x4 = 1000, 0x5 = 800, 0x6 = 2000/3, 0x8 = 500, 0xA = 400 kHz).
lvds_rx already ignores zero words, so it pushes exactly SR words per second.

**Can both transceivers be in I/Q mode at once?** Yes. Table 4-17 / Table 5-1:
`IQIFC1.CHPM = RF_MODE_RF (0x1)` = "RF enabled, baseband disabled, I/Q IF
enabled", with RXD09 and RXD24 both on; Figure 5-2 is the system setup "using
I/Q radio mode for both radios". `at86rf215_setup_iq_if()` already writes
CHPM = 1 when both `radio09_mode` and `radio24_mode` are `at86rf215_iq_if_mode`.

Other facts the design relies on:

- One RXCLK for both data lines (§4.5.6): both lvds_rx instances run on the
  same clock, so the two channels cannot drift against each other.
- The RX link of a transceiver is enabled in state RX; TRXOFF disables that
  transceiver's I/Q driver (§4.5.6). What RXD24 shows while RF24 is in TRXOFF
  during a retune is not specified: lvds_rx only pushes words with valid
  I_SYNC/Q_SYNC, but this is a hardware item.
- `{I,Q}_DATA[0]` is always 0 on RX (§4.5.4 "Word Format"), which is what frees bit 0 for
  the stock 'S' sync bit and now for the channel tag.
- SKEWDRV may only change while the link is off: the library writes the I/Q
  interface configuration with both transceivers in TRXOFF.

Board facts (schematic rev2, BOM): U25 (SG-8018CG, 125.000 MHz) drives FPGA
pin A29 (`i_glob_clock`), halved to `w_clock_sys` = **62.5 MHz** (the old
io.pcf said 64). RF09 goes straight to the S1G SMA (J2); the LNAs, RF switches
and the mixer are only on the RF24/HiF path (J3), so `io_ctrl` front-end modes
and the mixer reference (CLKOUT) used by a HiF retune do not touch S1G.

## 2. Gateware

Both lvds_rx outputs go to `rx_dual_mux` in front of the single 1024-word RX
FIFO (8 of the 16 BRAMs, unchanged).

- **off** (`ioc_dual_ctrl` = 0, reset value): only the SPI-selected channel is
  written, bit 0 = its 'S' input. The word stream is bit-identical to the
  stock design (proven in simulation, section 5).
- **dual** (`ioc_dual_ctrl` = 1): every word of both channels is written, bit
  0 = tag (0 = RX09/S1G, 1 = RX24/HiF). A same-clock tie writes RX09 first and
  RX24 one clock later (pushes are at least 16 clocks apart per channel). A
  word that finds the FIFO full is dropped and counted for its channel.
  **Consequence:** RX09 wins ties, so when the SMI reader is too slow the HiF
  channel loses words first (simulation: 4+4 Msps at 20 MB/s lost 0 S1G and
  106 HiF words). The tag also means there is no external PMOD sync bit in
  dual mode.

SPI registers (smi_ctrl, module id 2), dual build only:

| ioc | name | access |
|---|---|---|
| 0x00 | module version: 2 in the dual build, 1 in stock | R |
| 0x04 | dual control, bit 0 = dual on | R/W |
| 0x05 / 0x06 | RX09 overflow count [7:0] / [15:8] | R |
| 0x07 / 0x08 | RX24 overflow count [7:0] / [15:8] | R |

The counters wrap and are not latched: read hi, lo, hi and repeat if hi
changed (`caribou_fpga_get_smi_ovf_counters`). The library extends them to 64
bits.

Two stock modules change, both only under `DUAL_RX`:

- `lvds_rx.v` keeps the finished word on `o_fifo_data` for two more clocks
  instead of clearing it in the idle state, so the mux needs no 32-bit hold
  register (saves about 30 LCs; the first placement without this failed at 85%
  LC use).
- `complex_fifo.v`: the TX FIFO's `empty_o` next-state logic is split into two
  `(* keep *)` wires. In the dual netlist abc9 mapped the half-cycle path
  (r_pulled, posedge, to empty_o, negedge) to 5 LUT levels, which capped
  `lvds_clock` at 63.5 MHz on every seed; with the cut it is 68-83 MHz.

io.pcf now constrains `i_glob_clock` 125, `w_clock_sys` 62.5 and
`smi_ctrl_ins.swe_and_reset` 16 by name (the `i_smi_swe_srw` constraint did not
reach the derived net and nextpnr defaulted it to 12 MHz).

## 3. Timing and resources

Flow: yosys 0.52 `synth_ice40` (abc9), nextpnr-ice40 0.7 `--opt-timing
--parallel-refine`, icetime. Debian trixie container `ci/Dockerfile.gateware`.
`firmware/timing-report.sh [seeds]` regenerates the table. Targets are io.pcf;
"+10%" margin targets: lvds 70.4, sys 68.75, SMI 17.6, sck 5.5, glob 137.5 MHz.

Baseline: the original stable sources with the original Makefile flow and old
io.pcf (seed 16): 803 LC, 8/16 BRAM, 51 SB_IO, 8/8 SB_GB; lvds_clock 52.30 MHz,
failing its 64 MHz constraint (the upstream Makefile passes
`--timing-allow-fail`). The committed stock `top.bin` is not rebuilt by this
work; the library keeps embedding the original image.

Final RTL, corrected io.pcf, same seeds for both designs (MHz, post-route):

| design | seed | LCs | BRAM | lvds (64) | sys (62.5) | soe (16) | swe (16) | sck (5) | glob (125) | icetime worst |
|---|---|---|---|---|---|---|---|---|---|---|
| stock | 1 | 816 | 8 | 59.94 FAIL | 86.17 | 146.54 | 222.17 | 135.14 | 463.61 | 11.61 ns |
| stock | 2 | 816 | 8 | 53.40 FAIL | 90.51 | 161.42 | 272.11 | 145.71 | 463.61 | 11.73 ns |
| stock | 3 | 816 | 8 | 56.25 FAIL | 78.88 | 165.86 | 233.54 | 154.06 | 463.61 | 12.72 ns |
| stock | 4 | 816 | 8 | 63.30 FAIL | 80.64 | 159.59 | 222.27 | 139.63 | 463.61 | 12.13 ns |
| stock | 5 | 816 | 8 | 55.74 FAIL | 83.07 | 160.38 | 207.51 | 156.54 | 463.61 | 11.98 ns |
| stock | 6 | 816 | 8 | 56.25 FAIL | 86.87 | 146.54 | 272.11 | 178.48 | 463.61 | 12.65 ns |
| stock | 7 | 816 | 8 | 63.48 FAIL | 82.56 | 153.07 | 272.11 | 162.60 | 463.61 | 12.07 ns |
| stock | 8 | 816 | 8 | 56.25 FAIL | 81.31 | 146.54 | 222.27 | 135.14 | 463.61 | 12.54 ns |
| stock | 9 | 816 | 8 | 56.77 FAIL | 89.51 | 172.35 | 253.04 | 153.07 | 463.61 | 12.84 ns |
| stock | 10 | 816 | 8 | 59.35 FAIL | 81.59 | 175.56 | 207.51 | 156.54 | 463.61 | 13.44 ns |
| stock | 16 | 816 | 8 | 63.48 FAIL | 86.40 | 172.68 | 222.27 | 156.54 | 463.61 | 11.68 ns |
| dual | 1 | 879 | 8 | 73.88 | 80.87 | 149.25 | 272.11 | 153.07 | 463.61 | 13.52 ns |
| dual | 2 | 879 | 8 | 69.18 | 87.65 | 148.10 | 189.25 | 164.80 | 463.61 | 12.48 ns |
| dual | 3 | 879 | 8 | 82.64 | 83.49 | 159.31 | 247.89 | 141.24 | 463.61 | 12.43 ns |
| dual | 4 | 879 | 8 | 79.91 | 85.71 | 159.31 | 247.89 | 156.54 | 463.61 | 12.28 ns |
| dual | 5 | 879 | 8 | 67.72 | 73.37 | 146.09 | 222.27 | 164.80 | 463.61 | 13.94 ns |
| dual | 6 | 879 | 8 | 81.73 | 83.95 | 129.53 | 195.01 | 170.91 | 463.61 | 12.47 ns |
| dual | 7 | 879 | 8 | 76.14 | 82.08 | 137.84 | 181.46 | 141.24 | 463.61 | 12.99 ns |
| dual | 8 | 879 | 8 | 78.75 | 69.74 | 149.25 | 247.89 | 178.48 | 463.61 | 15.19 ns |
| dual | 9 | 879 | 8 | 79.33 | 80.80 | 159.31 | 207.51 | 164.80 | 463.61 | 12.87 ns |
| dual | **10** | 879 | 8 | **80.71** | **87.99** | 141.18 | 222.27 | 151.17 | 463.61 | 12.27 ns |
| dual | 16 | 879 | 8 | 79.45 | 72.67 | 159.85 | 272.11 | 164.80 | 463.61 | 13.31 ns |

Summary: dual is 879 LC (+63, 69% of 1280), 8 BRAM (unchanged). lvds_clock
median 56.8 MHz stock vs 79.3 MHz dual (best 63.5 vs 82.6); w_clock_sys median
83.1 vs 82.1. Every dual seed meets every constraint; seeds 3, 4, 6, 9, 10
meet +10% on every clock. **Seed 10 is the committed `top_dual.bin`**
(`DUAL_SEED` in the Makefile; `make top_dual.bin` fails on any timing
violation). Stock misses lvds 64 MHz on every seed with the corrected
constraints, as it did upstream; the dual design is faster only because of the
complex_fifo cut, which applies to the dual build alone. The binding stock
paths are the half-cycle TX FIFO and DDR `D_IN_1` paths. Silicon margins are a
hardware item.

## 4. SMI throughput and rate options

Every sample is one 32-bit word, so the bus carries 4 × (S1G rate + HiF rate)
bytes per second. The stock product streams 4 Msps = 16 MB/s, which is the
only rate proven on hardware. The library therefore caps the sum of both
rates at 4 Msps by default (`max_combined_sps`, or `CARIBOULITE_DUAL_MAX_SPS`
to raise it once a higher rate is measured):

| S1G + HiF (Msps) | bus MB/s | default allowed |
|---|---|---|
| 2 + 2 (default) | 16 | yes |
| 4/3 + 2/3, 2 + 1, 1 + 1, 2 + 0.5, ... | ≤ 16 | yes |
| 4 + 1, 2 + 4, 4 + 4 | 20, 24, 32 | needs a measured SMI rate |

The FPGA FIFO (1024 words) only absorbs bursts: the simulation passes 4+4 at
24 MB/s for its short runs only because the FIFO had not filled yet.

## 5. Simulation (firmware/sim)

`make -C firmware/sim` (or `make sim`): verilator lint (rx_dual_mux clean under
`-Wall`; 3 UNOPTFLAT warnings from upstream code in the elaborated top) and a
45-run testbench matrix on the real `top` (yosys-elaborated RTL, because
iverilog cannot parse parts of the upstream RTL, plus the synthesized
gate-level netlist): LVDS model at 64 MHz ±100 ppm against the 125 MHz system
clock, word-grid offsets, SPI master, SMI reader at 16-40 MB/s, overflow
counter checks.

Result: **45/45 PASS**. Dual mode: no junk, framing errors or wrong samples;
nothing lost whenever the reader is fast enough; when it is not, the per-
channel overflow counters match the losses. Off mode: the stock RTL (frozen in
`sim/ref_stock`), the new RTL without `DUAL_RX`, the dual build with dual off,
and the dual gate-level netlist produce bit-identical word streams, sync bit
included (gate level from the 5th word; the first words differ only in the
RTL start-up model).

Not modelled: the real SMI timing on the Pi, the BCM2835 DMA, LVDS skew.

## 6. Driver

- `smi_stream_rx_both = 4`: an RX stream with the channel-0 SMI address (the
  FPGA takes dual mode from SPI, not from the address lines). Out-of-range
  states return `-EINVAL`.
- `SMI_STREAM_IOC_GET_RX_FIFO_LEN` fills `struct smi_stream_rx_fifo_info`
  (kfifo length and size, DMA period size and count, the dmaengine residue of
  the cyclic transfer as information, missed chunks, state). It takes the read
  lock, so no read() is copying out of the kfifo while it samples.
- `SMI_STREAM_IOC_GET_VERSION`: version 1.1 and feature bits; older drivers
  return `-ENOTTY`, which the library reports as "driver too old".

## 7. Library

`cariboulite_dual_activate()`:

1. both transceivers TRXOFF, driver idle;
2. RXDFE.SR / RCUT per channel;
3. I/Q interface with both radios in I/Q mode (CHPM = RF_MODE_RF), skew as in
   stock RX;
4. FPGA RX direction, dual on (read back);
5. both PLLs locked (TXPREP), both RX;
6. driver `rx_both`, reader thread.

The reader thread moves bytes from the driver into the demux. The demux
aligns words with the stock framing mask (four consecutive words), splits
them by bit 0, decodes S1G and HiF words exactly as the stock path does (the
HiF I/Q swap included), and fills one ring per channel.

**Retune** (`cariboulite_dual_retune()`, and `cariboulite_radio_set_frequency()`
while dual RX is active) runs under the demux lock:

1. clear the channel's ring;
2. TRXOFF, program, RX on that transceiver only. The HiF path keeps its
   break-before-make front-end handling. No driver, FPGA channel or I/Q
   interface change;
3. after the commands complete, snapshot the bound
   `N = ceil((kfifo_len + reader_in_flight + dma_chunk + demux_residue) / 4)
   + 1024 (FPGA FIFO) + 64 (SMI FIFO) + stale_margin_words`;
4. drop every word of that channel among the next N words of the combined
   stream, then `settle_samples` more words of that channel.

Counting combined words needs no assumption about the ratio of the two rates.
The one-chunk term assumes the DMA callback runs within one DMA period
(128 KiB). `reader_in_flight` is set before each read() and cleared under the
lock after the feed, so a read that took bytes out of the kfifo before the
snapshot is still counted. If the fifo ioctl fails, a full kfifo is assumed.

Statistics, per channel: words, delivered, dropped by retunes (total, and
"last_drop" for the latest retune with `drop_active`), retunes, ring
overflows, FPGA overflows. Global: framing errors, resyncs, skipped bytes,
missed driver chunks. Tag errors are undetectable (every bit 0 value is a
valid tag), and a framing error cannot be attributed to a channel.

**What a retune costs.** The window is mostly fixed bytes (one DMA period
plus what sits in the kfifo), so its duration shrinks as the combined rate
grows. From the host sweep simulation (HiF retuned every 20 ms for 10 s):

| S1G + HiF | mean window | HiF samples kept at a 20 ms dwell |
|---|---|---|
| 2 + 2 Msps | 41k words, 10.3 ms | 44% |
| 1 + 1 Msps | 37k words, 18.6 ms | 3-6% |
| 4/3 + 2/3 Msps | 38k words, 19 ms | 4-6% |
| 2 + 0.5 Msps | 37-43k words, 15-17 ms | 13-24% |
| 2 + 2 Msps, 100 ms dwell | - | 89% |

S1G lost no samples in any run, and no pre-retune or unsettled HiF sample got
through. A HiF dwell has to be longer than the window to yield samples; the
DMA residue (now reported by the driver) could tighten the one-chunk term
once its semantics are checked on hardware.

## 8. Tests

- `firmware/sim`: section 5.
- `software/libcariboulite/test/dual` (`make run`, any Linux host, run by
  `ci/compile-check.sh`):
  - decode: matches the stock decode for every corner value;
  - split/alignment: random chunking down to 1 byte, a byte slip and a corrupt
    word;
  - bound arithmetic and the fallback when the fifo query fails;
  - SPI log: a HiF retune through the real `at86rf215_radio.c` writes only
    RF24 registers (RF24_CMD TRXOFF and RX), with no RF09 or common access;
  - negative control: an understated bound must leak, which shows the sweep
    test can detect leaks;
  - sweep: 5 rate pairs × 3 seeds, 500 retunes each, with randomised DMA
    residue up to one chunk, FPGA FIFO fill, reader sizes, retune duration
    (S1G keeps streaming during it) and retunes in the middle of a read.
    Results: zero S1G gaps, zero leaks;
  - `dual_demux_file --selftest`: demux of a file capture; the same tool
    splits a real capture into two CS16 files.
