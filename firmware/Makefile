PROG = ../software/libcariboulite/build/test/ice40programmer
filename = top
pcf_file = ./io.pcf

# nextpnr placer seeds (firmware/docs/dual-rx.md, "Timing"). The dual build
# fails if any io.pcf clock misses its target. The stock build keeps upstream's
# --timing-allow-fail (via --explore): stock RTL misses lvds_clock_buf 64 MHz
# on every seed tried, as it did upstream.
SEED ?= 16
DUAL_SEED ?= 10

BLOB_TOOL = ../software/utils/generate_bin_blob

# Stock gateware (the default; single RX channel at a time). Note: the library
# embeds the committed top.bin blob (h-files/cariboulite_fpga_firmware.h);
# 'make build' regenerates it from this build.
top.bin: $(wildcard *.v) io.pcf fpga-build.sh
	./fpga-build.sh --explore --seed $(SEED) --out build/stock
	cp build/stock/top.bin top.bin

# Dual-RX gateware (DUAL_RX: tagged interleaving of both RX channels,
# firmware/docs/dual-rx.md). Opt-in at runtime: CARIBOULITE_FPGA=dual.
top_dual.bin: $(wildcard *.v) io.pcf fpga-build.sh
	./fpga-build.sh --dual --seed $(DUAL_SEED) --out build/dual
	cp build/dual/top.bin top_dual.bin

build: top.bin
	echo "Generating code blob"
	$(BLOB_TOOL) ./top.bin cariboulite_firmware ./h-files/cariboulite_fpga_firmware.h

	echo "Copying firmware blob to the software lib"
	cp ./h-files/cariboulite_fpga_firmware.h ../software/libcariboulite/src/

build-dual: top_dual.bin
	$(BLOB_TOOL) ./top_dual.bin cariboulite_firmware_dual ./h-files/cariboulite_fpga_firmware_dual.h
	cp ./h-files/cariboulite_fpga_firmware_dual.h ../software/libcariboulite/src/

# exploration: every seed reports, timing failures included
explore:
	./fpga-build.sh --seed $(SEED) --explore
	./fpga-build.sh --dual --seed $(DUAL_SEED) --explore

# stock vs dual over several seeds (Markdown table)
timing-report:
	./timing-report.sh

# simulation testbenches and lint (firmware/sim)
sim:
	$(MAKE) -C sim

prog: build
	 $(PROG) $(filename).bin

prog_only:
	$(PROG) $(filename).bin

clean:
	rm -rf $(filename).json $(filename).blif $(filename).asc build
	$(MAKE) -C sim clean

.PHONY: build build-dual explore timing-report sim prog prog_only clean
