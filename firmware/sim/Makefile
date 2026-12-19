# Dual-RX gateware simulation (iverilog + yosys iCE40 cell models) and lint.
#
#   make -C firmware/sim          # build, lint and run every test (make -j4 is fine)
#   make -C firmware/sim lint     # verilator lint only
#
# Builds three simulation models of top.v:
#   ref   - the frozen stock RTL (ref_stock/, = upstream b98ee08)
#   stock - the current RTL without DUAL_RX (the default build)
#   dual  - the current RTL with DUAL_RX
# and runs tb_dual_rx.v against them (run-tests.sh). Results: out/results.txt.

CELLS ?= /usr/share/yosys/ice40/cells_sim.v
IVFLAGS = -g2012 -DNO_ICE40_DEFAULT_ASSIGNMENTS
OUT = out
RTL = top.v spi_if.v spi_slave.v sys_ctrl.v io_ctrl.v smi_ctrl.v lvds_rx.v lvds_tx.v complex_fifo.v

# The upstream RTL relies on yosys-only constructs (procedural assignment to
# wires, variable part-selects, trailing commas), so each model is elaborated
# by yosys's own Verilog frontend (proc + flatten, no optimisation) and the
# result is simulated: the same reading of the source that gets synthesised.
# Registers start at 0 (zero_init.py), as iCE40 flip-flops do after
# configuration. dual-gl is the post-synthesis (synth_ice40) netlist of the
# dual build.
ELAB = read_verilog -lib +/ice40/cells_sim.v; hierarchy -top top; proc; flatten; memory -nomap; opt_clean
define yosys_elab
	yosys -q -l $(3).log -p "read_verilog $(2) $(1)/top.v; $(ELAB); write_verilog $(3)" > /dev/null 2>&1 || (tail -5 $(3).log; false)
	python3 -I zero_init.py $(3)
endef

all: lint run

$(OUT):
	mkdir -p $(OUT)

$(OUT)/ref.v: $(addprefix ref_stock/,$(RTL)) Makefile zero_init.py | $(OUT)
	$(call yosys_elab,ref_stock,,$@)

$(OUT)/stock.v: $(addprefix ../,$(RTL)) Makefile zero_init.py | $(OUT)
	$(call yosys_elab,..,,$@)

$(OUT)/dual.v: $(addprefix ../,$(RTL)) ../rx_dual_mux.v Makefile zero_init.py | $(OUT)
	$(call yosys_elab,..,-DDUAL_RX,$@)

$(OUT)/dual-gl.v: $(addprefix ../,$(RTL)) ../rx_dual_mux.v Makefile | $(OUT)
	yosys -q -l $@.log -p "read_verilog -DDUAL_RX ../top.v; synth_ice40 -top top; write_verilog $@" > /dev/null 2>&1 || (tail -5 $@.log; false)

$(OUT)/%.vvp: $(OUT)/%.v tb_dual_rx.v yosys_prims.v
	iverilog $(IVFLAGS) -o $@ tb_dual_rx.v $< $(CELLS) yosys_prims.v

models: $(OUT)/ref.vvp $(OUT)/stock.vvp $(OUT)/dual.vvp $(OUT)/dual-gl.vvp

run: models
	./run-tests.sh

# rx_dual_mux is new code: lint it with every warning on. top.v (upstream
# style, many width warnings) is linted, as elaborated by yosys, for errors only.
# SB_IO is a port stub (lint_cells.v); ASSIGNIN is waived: PACKAGE_PIN is
# inout, while top.v's LVDS pins are inputs.
lint: $(OUT)/dual.v
	verilator --lint-only -Wall --top-module rx_dual_mux ../rx_dual_mux.v 2>&1 | tee $(OUT)/lint-rx_dual_mux.txt
	verilator --lint-only -Wno-fatal -Wno-lint -Wno-style -Wno-ASSIGNIN \
		--top-module top $(OUT)/dual.v lint_cells.v > $(OUT)/lint-top-dual.txt 2>&1; \
		rc=$$?; grep -c '%Warning' $(OUT)/lint-top-dual.txt | sed 's/^/top.v (DUAL_RX) verilator warnings: /'; \
		if grep -q '%Error' $(OUT)/lint-top-dual.txt; then grep '%Error' $(OUT)/lint-top-dual.txt | head; exit 1; fi; exit $$rc

clean:
	rm -rf $(OUT)

.PHONY: all models run lint clean
