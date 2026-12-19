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

all: test_dual dual_demux_file

test_dual: $(SOURCES) $(wildcard $(SRC)/caribou_smi/*.h) $(SRC)/cariboulite_dual_modem.h Makefile
	$(CC) $(CFLAGS) -o $@ $(SOURCES) -lm

dual_demux_file: dual_demux_file.c $(SRC)/caribou_smi/caribou_smi_demux.c $(SRC)/caribou_smi/caribou_smi_demux.h Makefile
	$(CC) $(CFLAGS) -o $@ dual_demux_file.c $(SRC)/caribou_smi/caribou_smi_demux.c

run: test_dual dual_demux_file
	./test_dual
	./dual_demux_file --selftest

clean:
	rm -f test_dual dual_demux_file

.PHONY: all run clean
