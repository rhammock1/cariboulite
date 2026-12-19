// System-level testbench for the CaribouLite gateware RX path (stock and
// DUAL_RX builds). Simulates the real top.v with yosys's iCE40 cell models:
//
//   - an AT86RF215 RX I/Q model: one 64 MHz DDR RX clock (with a ppm offset
//     against the 125 MHz FPGA oscillator) and two serial data pairs
//     (RXD09 positive logic, RXD24 driven on the negated pin, as on the PCB),
//     32-bit words at 4 Mword/s with (SR-1) zero words between data words
//     (AT86RF215 datasheet 4.5.5), per-channel rate and word-grid offset;
//   - an SPI master (registers: SMI direction / channel, sync source, dual);
//   - an SMI read model: one 32-bit word = 4 SOE strobes, started only while
//     o_smi_read_req is high, at a configurable byte rate (MB/s).
//
// Test data: data word k of a channel carries I = k mod 8192 and
// Q = sig(ch, k) (a channel-specific hash), so the checker can tell a
// mislabelled or corrupted word from a lost one.
//
// Plusargs: +dual=0|1 +chan=0|1 (off-mode channel) +div09=1|2|4 +div24=1|2|4
// (4 MS/s / div) +n=<data words on the faster channel> +mbps=<SMI MB/s>
// +ppm=<LVDS clock offset, ppm> +offset=<RX24 word-grid offset, clocks>
// +pmodsync=0|1 (S from the PMOD inputs, toggled pseudo-randomly) +dump=<file>
//
// The test prints "TB PASS" or "TB FAIL: ..." and a summary line.
`timescale 1ps/1ps

module tb;
  // ------------------------------------------------------------------ config
  integer dual, chan, div09, div24, nwords, mbps, ppm, offset, pmodsync;
  reg [1023:0] dumpfile;
  integer dump_fd;

  // ------------------------------------------------------------------ DUT IO
  reg glob_clk = 0;
  reg rst_b = 1;
  reg lvds_clk = 0;
  reg rx09_p = 0;
  reg rx24_n = 1;   // negated pin: logical 0 = high
  reg mosi = 0, sck = 0, ss = 1;
  wire miso;
  reg soe = 1, swe = 1;
  wire [7:0] smi_data;
  wire smi_read_req, smi_write_req;
  reg [3:0] pmod_in = 0;
  wire [3:0] pmod_out;

  top dut (
      .i_glob_clock(glob_clk), .i_rst_b(rst_b),
      .o_rx_h_tx_l(), .o_rx_h_tx_l_b(), .o_tr_vc1(), .o_tr_vc1_b(), .o_tr_vc2(),
      .o_shdn_rx_lna(), .o_shdn_tx_lna(),
      .o_iq_tx_p(), .o_iq_tx_n(), .o_iq_tx_clk_p(), .o_iq_tx_clk_n(),
      .i_iq_rx_09_p(rx09_p), .i_iq_rx_24_n(rx24_n), .i_iq_rx_clk_p(lvds_clk),
      .o_mixer_fm(), .o_mixer_en(),
      .i_config(4'b1111), .i_button(1'b1), .io_pmod_out(pmod_out), .io_pmod_in(pmod_in),
      .o_led0(), .o_led1(),
      .i_smi_a2(1'b1), .i_smi_a3(1'b0),
      .i_smi_soe_se(soe), .i_smi_swe_srw(swe), .io_smi_data(smi_data),
      .o_smi_write_req(smi_write_req), .o_smi_read_req(smi_read_req),
      .i_mosi(mosi), .i_sck(sck), .i_ss(ss), .o_miso(miso));

  // 125 MHz oscillator
  always #4000 glob_clk = ~glob_clk;

  // ------------------------------------------------------------ test pattern
  function [12:0] sig;
    input integer ch;
    input integer k;
    reg [31:0] x;
    begin
      x = k * (ch ? 32'd2654435761 : 32'd40503) + (ch ? 32'd977 : 32'd131);
      sig = x[25:13] ^ x[12:0];
    end
  endfunction

  function [31:0] modem_word;   // AT86RF215 word format (datasheet table 4-10)
    input integer ch;
    input integer k;
    reg [12:0] i, q;
    begin
      i = k[12:0];
      q = sig(ch, k);
      modem_word = {2'b10, i, 1'b0, 2'b01, q, 1'b0};
    end
  endfunction

  // --------------------------------------------------- AT86RF215 RX I/Q model
  integer gen09 = 0, gen24 = 0;          // data words sent per channel
  integer n09, n24;                      // scored data words per channel
  // Words sent but not scored, per channel: HEAD leading words (start-up: in
  // the RTL models the first FIFO read after reset returns X, an artifact of
  // the uninitialised simulation memory; the gate-level model does not show
  // it) and TAIL trailing words (smi_ctrl keeps the last word in its prefetch
  // register until another word arrives).
  localparam HEAD = 4;
  localparam TAIL = 8;
  integer bit09 = 0, bit24 = 0;          // serial bit index per channel
  reg [31:0] w09 = 0, w24 = 0;           // current word per channel
  reg run_lvds = 0, send_data = 0;
  real half_ps;

  // bit n of a channel's serial stream (MSB first, one word per 32 bits)
  task next_bit;
    input integer ch;
    output reg b;
    integer idx, slot, div;
    begin
      idx = ch ? bit24 - 2 * offset : bit09;
      div = ch ? div24 : div09;
      b = 1'b0;
      if (idx >= 0) begin
        slot = idx / 32;
        if (idx % 32 == 0) begin
          // new word: data on every div-th slot once sending, zero otherwise
          if (send_data && (slot % div == 0) && (ch ? gen24 < n24 + HEAD + TAIL : gen09 < n09 + HEAD + TAIL)) begin
            if (ch) begin w24 = modem_word(1, gen24); gen24 = gen24 + 1; end
            else    begin w09 = modem_word(0, gen09); gen09 = gen09 + 1; end
          end else begin
            if (ch) w24 = 0; else w09 = 0;
          end
        end
        b = ch ? w24[31 - idx % 32] : w09[31 - idx % 32];
      end
      if (ch) bit24 = bit24 + 1; else bit09 = bit09 + 1;
    end
  endtask

  // Clock and data: data changes a quarter period before each sampling edge
  // (d0 sampled on the rising edge, d1 on the falling edge).
  reg b0, b1;
  initial begin
    wait (run_lvds);
    forever begin
      next_bit(0, b0); next_bit(1, b1);
      rx09_p = b0; rx24_n = ~b1;
      #(half_ps / 2) lvds_clk = 1;
      #(half_ps / 2);
      next_bit(0, b0); next_bit(1, b1);
      rx09_p = b0; rx24_n = ~b1;
      #(half_ps / 2) lvds_clk = 0;
      #(half_ps / 2);
    end
  end

  // pseudo-random PMOD sync inputs (S bit source in off mode)
  reg [15:0] lfsr = 16'hACE1;
  always #3777000 if (pmodsync) begin
    lfsr = {lfsr[14:0], lfsr[15] ^ lfsr[13] ^ lfsr[12] ^ lfsr[10]};
    pmod_in[3:2] = lfsr[1:0];
  end

  // ------------------------------------------------------------------- SPI
  localparam SPI_HALF = 125000;   // 4 MHz
  task spi_byte;
    input [7:0] tx;
    output [7:0] rx;
    integer i;
    begin
      for (i = 7; i >= 0; i = i - 1) begin
        mosi = tx[i];
        #(SPI_HALF) sck = 1; rx[i] = miso;
        #(SPI_HALF) sck = 0;
      end
    end
  endtask

  task spi_write;   // opcode {rw=1, mid[1:0], ioc[4:0]}
    input [1:0] mid;
    input [4:0] ioc;
    input [7:0] data;
    reg [7:0] dummy;
    begin
      ss = 0; #(SPI_HALF);
      spi_byte({1'b1, mid, ioc}, dummy);
      #(4 * SPI_HALF);
      spi_byte(data, dummy);
      #(SPI_HALF) ss = 1; #(8 * SPI_HALF);
    end
  endtask

  task spi_read;
    input [1:0] mid;
    input [4:0] ioc;
    output [7:0] data;
    reg [7:0] dummy;
    begin
      ss = 0; #(SPI_HALF);
      spi_byte({1'b0, mid, ioc}, dummy);
      #(4 * SPI_HALF);
      spi_byte(8'h00, data);
      #(SPI_HALF) ss = 1; #(8 * SPI_HALF);
    end
  endtask

  // ------------------------------------------------------------ SMI reader
  integer byte_ps;
  reg run_smi = 0;
  reg [31:0] word;
  integer nread = 0;
  integer i;

  // checker state
  integer started = 0, junk = 0, framing = 0, badsig = 0, missed09 = 0, missed24 = 0;
  integer got09 = 0, got24 = 0;
  integer tail09 = 0, tail24 = 0;   // trailing (unscored) words received
  integer exp09 = HEAD, exp24 = HEAD;   // next expected k (mod 8192)
  integer tag, k, gap;
  reg [12:0] wi, wq;

  task check_word;
    input [31:0] w;
    begin
      if (dump_fd) $fdisplay(dump_fd, "%08x", w);
      if ((^w === 1'bx) || ((w & 32'hC001C000) !== 32'h80004000)) begin
        if (!started) junk = junk + 1;
        else framing = framing + 1;
      end else begin
        started = 1;
        tag = dual ? w[0] : chan;
        wi = w[29:17];
        wq = w[13:1];
        if (wq !== sig(tag, wi)) begin
          badsig = badsig + 1;
          if (badsig < 5) $display("bad word %08x (tag %0d)", w, tag);
        end else if (wi < HEAD || wi >= (tag ? n24 : n09) + HEAD) begin
          // leading / trailing words (not scored)
          if (wi >= HEAD) begin
            if (tag) tail24 = tail24 + 1; else tail09 = tail09 + 1;
          end
        end else if (tag == 0) begin
          gap = (wi - exp09) & 8191;
          missed09 = missed09 + gap;
          got09 = got09 + 1;
          exp09 = (wi + 1) & 8191;
        end else begin
          gap = (wi - exp24) & 8191;
          missed24 = missed24 + gap;
          got24 = got24 + 1;
          exp24 = (wi + 1) & 8191;
        end
      end
    end
  endtask

  initial begin
    wait (run_smi);
    forever begin
      // the reader stops with run_smi: the read count must not depend on how
      // long the end-of-test SPI accesses take (the dual build reads more
      // registers there)
      if (!run_smi) wait (run_smi);
      if (!smi_read_req) begin
        @(posedge smi_read_req);
        #(byte_ps);
      end
      for (i = 0; i < 4; i = i + 1) begin
        soe = 0;
        #(byte_ps / 2);
        word[8*i +: 8] = smi_data;   // sampled at the end of the strobe
        soe = 1;
        #(byte_ps - byte_ps / 2);
      end
      nread = nread + 1;
      check_word(word);
    end
  end

  // ------------------------------------------------------------------ main
  reg [7:0] r_lo, r_hi, r_hi2, r_ver;
  integer ovf09, ovf24, in_mbps_x10, fail, lost09, lost24, t_data_us;
  time t_end;

  initial begin
    if (!$value$plusargs("dual=%d", dual)) dual = 0;
    if (!$value$plusargs("chan=%d", chan)) chan = 0;
    if (!$value$plusargs("div09=%d", div09)) div09 = 1;
    if (!$value$plusargs("div24=%d", div24)) div24 = 1;
    if (!$value$plusargs("n=%d", nwords)) nwords = 1500;
    if (!$value$plusargs("mbps=%d", mbps)) mbps = 40;
    if (!$value$plusargs("ppm=%d", ppm)) ppm = 0;
    if (!$value$plusargs("offset=%d", offset)) offset = 0;
    if (!$value$plusargs("pmodsync=%d", pmodsync)) pmodsync = 0;
    dump_fd = 0;
    if ($value$plusargs("dump=%s", dumpfile)) dump_fd = $fopen(dumpfile, "w");

    // data words per channel: the faster channel sends nwords
    n09 = (div09 <= div24) ? nwords : nwords * div24 / div09;
    n24 = (div24 <= div09) ? nwords : nwords * div09 / div24;
    if (!dual) begin   // off mode: only the selected channel matters
      if (chan) n09 = n24; else n24 = n09;
    end
    half_ps = 7812.5 / (1.0 + ppm * 1.0e-6);    // half period of 64 MHz * (1 + ppm)
    byte_ps = 1000000 / mbps;                    // 1e6 ps per us / (MB/s)

    // the RX clock runs during reset (as on the board), so the SB_IO input
    // registers hold defined values before lvds_rx leaves reset
    run_lvds = 1;
    #50000 rst_b = 0;      // a reset pulse, as caribou_fpga_soft_reset() gives
    #200000 rst_b = 1;
    #2000000;
    spi_read(2'd2, 5'd0, r_ver);                 // smi_ctrl module version
    spi_write(2'd2, 5'd3, 8'd1);                 // SMI direction: FPGA -> Pi
    spi_write(2'd2, 5'd2, chan[7:0]);            // channel (off mode)
    if (pmodsync) spi_write(2'd0, 5'd6, 8'h30);  // RX sync source: PMOD (both)
    if (dual) spi_write(2'd2, 5'd4, 8'd1);       // dual on
    #2000000;
    run_smi = 1;
    send_data = 1;

    // wait for all data words, then drain
    wait (gen09 >= n09 + HEAD + TAIL && gen24 >= n24 + HEAD + TAIL);
    #300000000;
    // keep reading until the FIFO is empty: no word read during a window of
    // 50 us + 8 byte times (a slow reader takes ms to drain a full FIFO, and
    // the words behind an overflow are the ones worth comparing)
    begin : drain
      integer last_nread;
      last_nread = -1;
      while (nread != last_nread) begin
        last_nread = nread;
        #(50000000 + 8 * byte_ps);
      end
    end
    run_smi = 0;
    #2000000;

    ovf09 = 0; ovf24 = 0;
    if (r_ver == 8'd2) begin
      spi_read(2'd2, 5'd6, r_hi); spi_read(2'd2, 5'd5, r_lo); spi_read(2'd2, 5'd6, r_hi2);
      if (r_hi2 != r_hi) spi_read(2'd2, 5'd5, r_lo);
      ovf09 = {r_hi2, r_lo};
      spi_read(2'd2, 5'd8, r_hi); spi_read(2'd2, 5'd7, r_lo); spi_read(2'd2, 5'd8, r_hi2);
      if (r_hi2 != r_hi) spi_read(2'd2, 5'd7, r_lo);
      ovf24 = {r_hi2, r_lo};
    end

    // ---------------------------------------------------------- verdict
    fail = 0;
    in_mbps_x10 = 0;
    if (dual || chan == 0) in_mbps_x10 = in_mbps_x10 + 160 / div09;
    if (dual || chan == 1) in_mbps_x10 = in_mbps_x10 + 160 / div24;

    $display("TB SUMMARY ver=%0d dual=%0d chan=%0d rates(S1G/HiF MS/s)=%0d/%0d mbps=%0d ppm=%0d offset=%0d sent09=%0d sent24=%0d got09=%0d got24=%0d lost09=%0d lost24=%0d ovf09=%0d ovf24=%0d junk=%0d framing=%0d badsig=%0d read=%0d gaps09=%0d gaps24=%0d",
             r_ver, dual, chan, 4 / div09, 4 / div24, mbps, ppm, offset, n09, n24, got09, got24,
             n09 - got09, n24 - got24, ovf09, ovf24, junk, framing, badsig, nread, missed09, missed24);

    if (framing != 0) begin $display("TB FAIL: framing errors"); fail = 1; end
    if (badsig != 0) begin $display("TB FAIL: corrupted or mislabelled words"); fail = 1; end
    // lost = sent - received; gaps seen inside the stream must not exceed it
    lost09 = (dual || chan == 0) ? n09 - got09 : 0;
    lost24 = (dual || chan == 1) ? n24 - got24 : 0;
    if (missed09 > lost09 || missed24 > lost24 || lost09 < 0 || lost24 < 0) begin
      $display("TB FAIL: duplicated or reordered words"); fail = 1;
    end
    if (!dual) begin
      if ((chan == 0 ? got24 : got09) != 0) begin $display("TB FAIL: unselected channel leaked"); fail = 1; end
    end
    if (dual) begin
      // the counters also count dropped trailing words; of the trailing words
      // not received, at most one (in all) is held in smi_ctrl's prefetch
      // register instead of dropped
      if (ovf09 < lost09 || ovf09 > lost09 + TAIL - tail09 ||
          ovf24 < lost24 || ovf24 > lost24 + TAIL - tail24 ||
          ovf09 + ovf24 < lost09 + lost24 + 2 * TAIL - tail09 - tail24 - 1) begin
        $display("TB FAIL: overflow counters (%0d/%0d) do not match the lost words (%0d/%0d, trailing words received %0d/%0d)",
                 ovf09, ovf24, lost09, lost24, tail09, tail24);
        fail = 1;
      end
    end
    // the read model is "fast" if it beats the input by 25%
    if (mbps * 10 * 4 >= in_mbps_x10 * 5) begin
      if (lost09 != 0 || lost24 != 0) begin $display("TB FAIL: lost words with a fast reader"); fail = 1; end
    end
    // a slow reader must overflow if its deficit exceeds the FIFO (1024 words)
    // with margin: deficit [words] = (in - read) [MB/s] / 4 * data time [us]
    t_data_us = (dual ? ((n09 * div09 > n24 * div24) ? n09 * div09 : n24 * div24)
                      : (chan ? n24 * div24 : n09 * div09)) / 4;
    if ((in_mbps_x10 - mbps * 10) * t_data_us / 40 > 1500) begin
      if (lost09 + lost24 == 0) begin $display("TB FAIL: slow reader but no overflow"); fail = 1; end
    end
    if (fail == 0) $display("TB PASS");
    if (dump_fd) $fclose(dump_fd);
    $finish;
  end

  // watchdog: 2 ms plus twice the time a slow reader needs to drain a full
  // FIFO (1024 words + trailing words)
  initial begin
    #1;
    #(2000000000.0 + 2.0 * 1100 * 4 * byte_ps * 1000.0);
    $display("TB FAIL: watchdog");
    $finish;
  end
endmodule
