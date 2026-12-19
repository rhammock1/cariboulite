module complex_fifo #(	
	parameter ADDR_WIDTH = 10,
	parameter DATA_WIDTH = 16 
)
(
	input wire 			            wr_rst_b_i,
	input wire 			            wr_clk_i,
	input wire 			            wr_en_i,
	input wire [2*DATA_WIDTH-1:0]	wr_data_i,

	input wire 			            rd_rst_b_i,
	input wire 			            rd_clk_i,
	input wire 			            rd_en_i,
	output reg [2*DATA_WIDTH-1:0]	rd_data_o,

	output reg 						full_o,
	output reg 						empty_o,
);

	reg [ADDR_WIDTH-1:0]	wr_addr;
	reg [ADDR_WIDTH-1:0]	wr_addr_gray;
	reg [ADDR_WIDTH-1:0]	wr_addr_gray_rd;
	reg [ADDR_WIDTH-1:0]	wr_addr_gray_rd_r;
	reg [ADDR_WIDTH-1:0]	rd_addr;
	reg [ADDR_WIDTH-1:0]	rd_addr_gray;
	reg [ADDR_WIDTH-1:0]	rd_addr_gray_wr;
	reg [ADDR_WIDTH-1:0]	rd_addr_gray_wr_r;

	// Initial conditions
	initial begin
		wr_addr <= 0;
		wr_addr_gray <= 0;
		full_o <= 0;
		rd_addr <= 0;
		rd_addr_gray <= 0;
		empty_o <= 1'b1;
	end

	function [ADDR_WIDTH-1:0] gray_conv;
		input [ADDR_WIDTH-1:0] in;
		begin
			gray_conv = {in[ADDR_WIDTH-1], in[ADDR_WIDTH-2:0] ^ in[ADDR_WIDTH-1:1]};
		end
	endfunction

	always @(posedge wr_clk_i/* or negedge wr_rst_b_i*/) begin
		if (wr_rst_b_i == 1'b0) begin
			wr_addr <= 0;
			wr_addr_gray <= 0;
		end else if (wr_en_i) begin
			wr_addr <= wr_addr + 1'b1;
			wr_addr_gray <= gray_conv(wr_addr + 1'b1);
		end
	end

	// synchronize read address to write clock domain
	always @(posedge wr_clk_i) begin
		rd_addr_gray_wr <= rd_addr_gray;
		rd_addr_gray_wr_r <= rd_addr_gray_wr;
	end

	always @(posedge wr_clk_i/* or negedge wr_rst_b_i*/) begin
		if (wr_rst_b_i == 1'b0) begin
			full_o <= 0;
		end else if (wr_en_i) begin
			full_o <= gray_conv(wr_addr + 2) == rd_addr_gray_wr_r;
		end else begin
			full_o <= full_o & (gray_conv(wr_addr + 1'b1) == rd_addr_gray_wr_r);
		end
	end

	always @(posedge rd_clk_i/* or negedge rd_rst_b_i*/) begin
		if (rd_rst_b_i == 1'b0) begin
			rd_addr <= 0;
			rd_addr_gray <= 0;
		end else if (rd_en_i) begin
			rd_addr <= rd_addr + 1'b1;
			rd_addr_gray <= gray_conv(rd_addr + 1'b1);
		end
	end

	// synchronize write address to read clock domain
	always @(posedge rd_clk_i) begin
		wr_addr_gray_rd <= wr_addr_gray;
		wr_addr_gray_rd_r <= wr_addr_gray_rd;
	end

`ifdef DUAL_RX
	// Same function as the block below. The two candidate next values are kept
	// as separate nets, so synthesis makes rd_en_i the last LUT in front of
	// empty_o. In the TX FIFO, rd_en_i comes from a posedge register and
	// empty_o is clocked on the negedge (a half-cycle path); without the cut,
	// abc9 sometimes maps rd_en_i at the start of a 4-LUT cone
	// (firmware/docs/dual-rx.md, timing).
	(* keep *) wire w_empty_if_read = (gray_conv(rd_addr + 1) == wr_addr_gray_rd_r);
	(* keep *) wire w_empty_if_idle = empty_o & (gray_conv(rd_addr) == wr_addr_gray_rd_r);
	always @(posedge rd_clk_i/* or negedge rd_rst_b_i*/) begin
		if (rd_rst_b_i == 1'b0) begin
			empty_o <= 1'b1;
		end else begin
			empty_o <= rd_en_i ? w_empty_if_read : w_empty_if_idle;
		end
	end
`else
	always @(posedge rd_clk_i/* or negedge rd_rst_b_i*/) begin
		if (rd_rst_b_i == 1'b0) begin
			empty_o <= 1'b1;
		end else if (rd_en_i) begin
			empty_o <= gray_conv(rd_addr + 1) == wr_addr_gray_rd_r;
		end else begin
			empty_o <= empty_o & (gray_conv(rd_addr) == wr_addr_gray_rd_r);
		end
	end
`endif

	always @(posedge rd_clk_i) begin
		if (rd_en_i) begin
			rd_data_o[15:0] <= mem_q[rd_addr][15:0];
			rd_data_o[31:16] <= mem_i[rd_addr][15:0];
		end
	end

	always @(posedge wr_clk_i) begin
		if (wr_en_i) begin
			mem_q[wr_addr] <= wr_data_i[15:0];
			mem_i[wr_addr] <= wr_data_i[31:16];
		end
	end

	reg [DATA_WIDTH-1:0] mem_i[(1<<ADDR_WIDTH)-1:0];
	reg [DATA_WIDTH-1:0] mem_q[(1<<ADDR_WIDTH)-1:0];

endmodule
