// rx_dual_mux: RX FIFO write-side multiplexer with an optional dual-channel
// (tagged interleaving) mode. Used only in DUAL_RX builds (see top.v and
// firmware/docs/dual-rx.md).
//
// Both lvds_rx instances run on the same LVDS clock (the AT86RF215 has a
// single RXCLK for RXD09 and RXD24), so no clock crossing is needed between
// the two channels. Each lvds_rx pushes at most one word every 16 clocks
// (4 Mword/s at 64 MHz); the FIFO write port takes one word per clock.
//
// In DUAL_RX builds lvds_rx keeps a finished word on o_fifo_data for the push
// clock and the two clocks after it, and only bits 31:30 of it are stale
// afterwards (lvds_rx.v). lvds_rx pushes only words whose I_SYNC ('10',
// bits 31:30) and Q_SYNC ('01', bits 15:14) fields matched, so those four
// bits are written as constants here.
//
// i_dual = 0 ("off"): only the channel selected by i_channel is written, in
//   the clock it is pushed, with bit 0 = that channel's per-sample sync input
//   'S': the same word stream as the stock 2:1 mux. The lvds_rx instances do
//   their own FIFO-full gating, as in the stock design.
// i_dual = 1: every word of both channels is written, bit 0 replaced by the
//   channel tag (0 = RX09/S1G, 1 = RX24/HiF). When both push in the same clock,
//   RX09 is written first and RX24 one clock later (pushes are >= 16 clocks
//   apart, so this never piles up). A word that finds the FIFO full is dropped
//   here and reported by toggling its channel's overflow line (the system
//   clock domain counts the toggles). A drop on one channel never affects the
//   other: every word carries its own tag.
module rx_dual_mux (
    input i_clk,
    input i_rst_b,
    input i_dual,      // synchronised to i_clk
    input i_channel,   // stock channel select (off mode only)

    // bits 31:30 and 15:14 of the data inputs are not used (constant framing)
    /* verilator lint_off UNUSEDSIGNAL */
    input        i_push_09,
    input [31:0] i_data_09,
    input        i_push_24,
    input [31:0] i_data_24,
    /* verilator lint_on UNUSEDSIGNAL */

    input         i_fifo_full,
    output        o_fifo_push,
    output [31:0] o_fifo_data,

    output reg    o_ovf_09_toggle,
    output reg    o_ovf_24_toggle
);

  reg r_pend_24;   // RX24 word pushed in the previous clock, still to write

  wire w_en_09 = i_dual | ~i_channel;
  wire w_en_24 = i_dual | i_channel;
  wire w_wr_09 = i_push_09 & w_en_09;
  wire w_wr_24 = (i_push_24 & w_en_24 | r_pend_24) & ~w_wr_09;

  // {I[29:16], Q[13:1], S}
  wire [27:0] w_sel = w_wr_09 ? {i_data_09[29:16], i_data_09[13:0]} : {i_data_24[29:16], i_data_24[13:0]};
  wire w_bit0 = i_dual ? ~w_wr_09 : w_sel[0];

  assign o_fifo_push = (w_wr_09 | w_wr_24) & ~i_fifo_full;
  assign o_fifo_data = {2'b10, w_sel[27:14], 2'b01, w_sel[13:1], w_bit0};

  always @(posedge i_clk or negedge i_rst_b) begin
    if (i_rst_b == 1'b0) begin
      r_pend_24 <= 1'b0;
      o_ovf_09_toggle <= 1'b0;
      o_ovf_24_toggle <= 1'b0;
    end else begin
      r_pend_24 <= i_push_24 & w_en_24 & w_wr_09;

      if (i_dual & i_fifo_full & w_wr_09) o_ovf_09_toggle <= ~o_ovf_09_toggle;
      if (i_dual & i_fifo_full & w_wr_24) o_ovf_24_toggle <= ~o_ovf_24_toggle;
    end
  end

endmodule
