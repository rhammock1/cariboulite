# Host unit tests for the dual-RX library support (Linux; no hardware).
#   make -C software/libcariboulite/test/dual run
SRC = ../../src
CFLAGS ?= -O2 -g
CFLAGS += -Wall -Wextra -Wno-unused-parameter -Wno-missing-braces -I$(SRC) -pthread
SOURCES = test_dual.c \
          $(SRC)/caribou_smi/caribou_smi_demux.c \
          $(SRC)/caribou_smi/caribou_dual_core.c \
          $(SRC)/cariboulite_dual_modem.c \
          $(SRC)/at86rf215/at86rf215_radio.c \
          $(SRC)/zf_log/zf_log.c

TUNE_SOURCES = test_dual_tune.c \
          $(SRC)/cariboulite_radio.c $(SRC)/cariboulite_dual.c $(SRC)/cariboulite_dual_modem.c \
          $(SRC)/caribou_smi/caribou_dual_core.c $(SRC)/caribou_smi/caribou_smi_demux.c \
          $(SRC)/caribou_smi/caribou_smi.c $(SRC)/caribou_smi/smi_utils.c \
          $(SRC)/at86rf215/at86rf215.c $(SRC)/at86rf215/at86rf215_radio.c \
          $(SRC)/at86rf215/at86rf215_baseband.c $(SRC)/at86rf215/at86rf215_events.c \
          $(SRC)/rffc507x/rffc507x.c $(SRC)/caribou_fpga/caribou_fpga.c $(SRC)/zf_log/zf_log.c

all: test_dual test_dual_tune dual_demux_file

test_dual: $(SOURCES) $(wildcard $(SRC)/caribou_smi/*.h) $(SRC)/cariboulite_dual_modem.h Makefile
	$(CC) $(CFLAGS) -o $@ $(SOURCES) -lm

# the production retune path with io_utils_spi_transmit stubbed (SPI log)
test_dual_tune: $(TUNE_SOURCES) Makefile
	$(CC) $(CFLAGS) -w -o $@ $(TUNE_SOURCES) -lm

dual_demux_file: dual_demux_file.c $(SRC)/caribou_smi/caribou_smi_demux.c $(SRC)/caribou_smi/caribou_smi_demux.h Makefile
	$(CC) $(CFLAGS) -o $@ dual_demux_file.c $(SRC)/caribou_smi/caribou_smi_demux.c

run: test_dual test_dual_tune dual_demux_file
	./test_dual
	./test_dual_tune
	./dual_demux_file --selftest

clean:
	rm -f test_dual test_dual_tune dual_demux_file

.PHONY: all run clean
