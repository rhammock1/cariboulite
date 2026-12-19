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
| driver | `smi_stream_rx_both` state, `SMI_STREAM_IOC_GET_RX_FIFO_LEN`, `SMI_STREAM_IOC_GET_VERSION` (driver 0.2.0, ioctl version 1.2) |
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
57-run testbench matrix on the real `top` (yosys-elaborated RTL, because
iverilog cannot parse parts of the upstream RTL, plus the synthesized
gate-level netlist): LVDS model at 64 MHz ±100 ppm against the 125 MHz system
clock, word-grid offsets, SPI master, SMI reader at 1-40 MB/s (it drains
the FIFO before the test ends), overflow counter checks.

Result: **57/57 PASS**. Dual mode: no junk, framing errors or wrong samples;
nothing lost whenever the reader is fast enough; when it is not, the per-
channel overflow counters match the losses. Off mode: the stock RTL (frozen in
`sim/ref_stock`), the new RTL without `DUAL_RX`, the dual build with dual off,
and the dual gate-level netlist produce bit-identical word streams, sync bit
included (gate level from the 5th word; the first words differ only in the
RTL start-up model). This holds with the RX FIFO overflowing too (`*-ovf` cases: a 1-2 MB/s
reader against 2-4 MS/s, 1500 words, about 20% lost). The reader drains the
FIFO before the test ends, so each `*-ovf` stream (1207 data words) runs past
the overflow: 42 words were written while the FIFO toggled between full and
not full (one free slot at a time), each following a counter gap (291
missing words in all). run-tests.sh fails an `*-ovf` case without a counter
gap. Those 42 post-overflow words are identical in ref, stock, dual and
dual-gl too.

Off mode and FIFO-full gating: in off mode the lvds_rx instances gate their
push with the FIFO-full flag exactly as in stock (`o_fifo_push <= ~full`, one
clock before the write), and rx_dual_mux also masks its push with the current
`full`. The extra mask never changes anything in off mode: `full` can only
rise in the clock after a write, and off mode writes at most one word every
16 LVDS clocks, so `full` cannot change from low to high between lvds_rx's
sample and the write. The overflow cases above check exactly this regime (every post-overflow write
happens in the clock after `full` falls) on the RTL and the netlist. (The
testbench reader stops before the end-of-test register reads, which take
longer on the dual build; reading through them made the read counts differ.)

Not modelled: the real SMI timing on the Pi, the BCM2835 DMA, LVDS skew.

## 6. Driver

- `smi_stream_rx_both = 4`: an RX stream with the channel-0 SMI address (the
  FPGA takes dual mode from SPI, not from the address lines). Out-of-range
  states return `-EINVAL`.
- `SMI_STREAM_IOC_GET_RX_FIFO_LEN` fills `struct smi_stream_rx_fifo_info`
  (kfifo length and size, DMA period size and count, the dmaengine residue of
  the cyclic transfer, missed chunks, state) and `dma_pending`: the bytes the
  DMA has written to the bounce buffer that are not in the kfifo yet, i.e.
  completed periods whose callback has not run plus the partial period. From
  the residue: `pos = BUF - residue`, `consumed = (read_chunk % 4) * chunk`,
  `pending = (pos - consumed) mod BUF`, with `read_chunk` the callback's
  period counter. Read order: counter, `smp_rmb`, kfifo length, `smp_rmb`,
  residue; the callback does `smp_wmb` between its `kfifo_in` and the counter
  increment. A pending period is therefore counted in the kfifo or in
  `dma_pending` (possibly both, never neither); a period that completes after
  the residue read is still in the FIFO terms of the bound. The ioctl takes
  the read lock, so no read() is copying out of the kfifo while it samples.
  `dma_pending_valid` is 0 when the residue is not available. The figure is
  taken modulo the 4-period buffer, so it aliases if the callback lags the
  DMA by 4 or more periods (then the DMA has overwritten undelivered data
  anyway, and the driver's missed-chunk path applies); at a lag below 4
  periods it is exact.
- `SMI_STREAM_IOC_GET_VERSION`: version 1.2 and feature bits (1.2 added
  `dma_pending`, feature bit `RX_DMA_PENDING`); older drivers return
  `-ENOTTY`, which the library reports as "driver too old". With a 1.1 driver
  the library zeroes the struct before the ioctl, so `dma_pending_valid` reads
  0 and the 2-chunk fallback applies.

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
   `N = ceil((kfifo_len + reader_in_flight + dma_pending + demux_residue) / 4)
   + 1024 (FPGA FIFO) + 64 (SMI FIFO) + stale_margin_words`;
4. drop every word of that channel among the next N words of the combined
   stream, then `settle_samples` more words of that channel.

Counting combined words needs no assumption about the ratio of the two rates.
`dma_pending` is the driver's exact figure (section 6). The SMI DMA is cyclic
over 4 periods of 128 KiB and the driver moves a period into the kfifo in the
period's completion callback, so a completed period can wait for its callback
while the next one fills: up to about two chunks are in flight between the
DMA and the kfifo. Without a driver figure (older driver, residue not
available) the library uses 2 chunks, which holds as long as a callback runs
within one period (32 ms at 1 MS/s combined, 8 ms at 4 MS/s) of its period's
completion. If dmaengine ever coalesced two cyclic callbacks, the driver
would lose a period (existing driver behaviour, counted as a missed chunk)
and the fallback bound would be one chunk short; the exact figure stays
correct. Hardware item: confirm on the Pi that `dma_pending` stays below 2
chunks plus a few KiB under load.

`reader_in_flight` is set before each read() and cleared under the lock after
the feed, so a read that took bytes out of the kfifo before the snapshot is
still counted. If the fifo ioctl fails, a full kfifo and 2 chunks are
assumed. `stale_margin_words` defaults to 0: with the exact figure every term
is an upper bound already (the simulation shows a bound 8 words short leaks,
section 8).

**settle_samples** (default 256, per retune, of the retuned channel; 0
disables it). The PLLs are locked before RX is commanded, so what remains
after the stale window is the receiver settling: the AGC averages 32 samples
per update (the library's AGCC setting) and needs several updates after a
step, so 8 x 32 = 256 is the default. This is an estimate to confirm on
hardware (it is 64 us at 4 MS/s, 128 us at 2 MS/s). Callers with their own
requirement (aerie) pass it per retune; with AGC off, a smaller value is
reasonable.

**SPI traffic of a HiF retune.** `cariboulite_radio_tune_only()` on the full
board writes the RF24 channel registers and RF24_CMD, the RFFC5072 mixer
(calibration, LO, lock readback) and the FPGA io_ctrl front-end mode. It also
calls `cariboulite_radio_ext_ref()`, which writes RF_CLKO (0x0007), a common
modem register. RF_CLKO only sets the CLKO pin (frequency and drive), which
is the mixer's reference; RF09 does not use it. The library now remembers the
value it last wrote and skips the write when it is unchanged (a modem reset
through `at86rf215_reset()` or `at86rf215_chip_reset_with_spi()` after that
write makes it unknown again: the modem struct counts resets), and in dual mode
the 2.4 GHz bypass region keeps CLKO at 32 MHz instead of switching it off
(`cariboulite_radio_find_best_ref_freq()` always returns 32 MHz). So after the
first retune following init no HiF retune touches a common register; the
first one writes RF_CLKO once, with the value it already has after init
(32 MHz), which is harmless to RF09. `test_dual_tune` checks this on the real
code path (section 8).

Statistics, per channel: words, delivered, dropped by retunes (total, and
"last_drop" for the latest retune with `drop_active`), retunes, ring
overflows, FPGA overflows. Global: framing errors, resyncs, skipped bytes,
missed driver chunks. Tag errors are undetectable (every bit 0 value is a
valid tag), and a framing error cannot be attributed to a channel.

**What a retune costs.** The window is mostly bytes in flight (the DMA
periods not yet delivered plus what sits in the kfifo), so its duration
shrinks as the combined rate grows. From the host sweep simulation (HiF
retuned every 20 ms for 10 s, callbacks up to one period late, 25% of the
retunes taking no time, settle 200 samples):

| S1G + HiF | window, exact DMA figure (mean / max) | HiF kept, 20 ms dwell | window, 2-chunk fallback (mean / max) | HiF kept |
|---|---|---|---|---|
| 4 + 4 Msps | 48k / 88k words, 6.0 / 11.0 ms | 66% | 85k / 132k words, 10.7 / 16.5 ms | 43-44% |
| 2 + 2 Msps | 41k / 77k words, 10.2 / 19.2 ms | 45-46% | 76k / 132k words, 19 / 33 ms | 9% |
| 2 + 0.5 Msps | 38-39k / 72k words, 15.5 / 28.6 ms | 23-24% | 73k / 132k words, 29 / 53 ms | 0.5% |
| 1 + 1 Msps | 37k / 70k words, 18.7 / 35 ms | 15-16% | 72k / 99k words, 36 / 50 ms | 0% |
| 4/3 + 2/3 Msps | 37-38k / 71k words, 18.7 / 35.5 ms | 14-16% | 71-72k / 128k words, 36 / 64 ms | 0% |
| 2 + 2 Msps, 100 ms dwell | - | 89% | - | 80% |

S1G lost no samples in any run, and no pre-retune or unsettled HiF sample got
through. A HiF dwell has to be longer than the window to yield samples. The
previous bound counted one chunk for the DMA; with callback latency modelled
it is short by up to a chunk, and these windows are larger than the
previously published ones for the same reason.

## 8. Tests

- `firmware/sim`: section 5.
- `software/libcariboulite/test/dual` (`make run`, any Linux host, run by
  `ci/compile-check.sh`):
  - decode: matches the stock decode for every corner value;
  - split/alignment: random chunking down to 1 byte, a byte slip and a corrupt
    word;
  - bound arithmetic: exact DMA figure, the 2-chunk fallback, and the fifo
    query failure;
  - modem state mapping: HiF TRXOFF/RX go to RF24_CMD only, S1G to RF09_CMD;
  - `test_dual_tune`: the real retune path (`cariboulite_dual_hw_ops` ->
    `caribou_dual_core_retune` -> `cariboulite_radio_tune_only` ->
    at86rf215 / rffc507x / caribou_fpga) with only `io_utils_spi_transmit`
    stubbed (a register model of the modem: STATE follows CMD, PLL reports
    lock; the mixer and FPGA read 0xFF). 3 sweeps over 8 HiF frequencies in
    all three conversion regions on the full board. Per retune: RF24_CMD
    TRXOFF and RX; no RF09, baseband or FPGA SMI-control access. With RF_CLKO
    at its init value: no common register access at all (420 SPI
    transactions: RF24 192, mixer 180, FPGA io_ctrl 48). With RF_CLKO
    unknown: exactly one RF_CLKO write (32 MHz);
  - pipeline model (sweep): chunk-aligned DMA periods, each callback up to
    one period late (so two completed periods can wait, observed up to 2.03
    chunks pending), FIFO fill at its 1088-word maximum a quarter of the
    time, random reader sizes, retunes in the middle of a read, 25% zero-time
    retunes (no S1G-only gap to hide an error);
  - negative control: zero-time retunes, exact figure, bound 8 words short
    (SMI FIFO 56 instead of 64): 307 unsettled HiF words detected; the
    correct bound and the 2-chunk fallback: none;
  - sweep: 5 rate pairs x 3 seeds with the exact figure and x 2 seeds with
    the fallback, 500 retunes each. Results: zero S1G gaps, zero leaks, zero
    unsettled;
  - `dual_demux_file --selftest`: demux of a file capture; the same tool
    splits a real capture into two CS16 files.
