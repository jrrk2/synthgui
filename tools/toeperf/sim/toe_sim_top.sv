// SPDX-License-Identifier: MIT
// toe_sim_top -- eth_toe and toe_ddr_arb as they are joined in the SoC, for
// toe_sim: the MAC's and Linux's packet streams, the wishbone bridge's side of
// the memory port, and LiteDRAM's side of it.
`default_nettype none
module toe_sim_top (
	input  wire         clk,
	input  wire         rst,
	input  wire         rx_valid,
	output wire         rx_ready,
	input  wire         rx_last,
	input  wire  [31:0] rx_data,
	input  wire   [3:0] rx_last_be,
	input  wire   [3:0] rx_error,
	output wire         tx_valid,
	input  wire         tx_ready,
	output wire         tx_last,
	output wire  [31:0] tx_data,
	output wire   [3:0] tx_last_be,
	output wire   [3:0] tx_error,
	output wire         lrx_valid,
	input  wire         lrx_ready,
	output wire         lrx_last,
	output wire  [31:0] lrx_data,
	output wire   [3:0] lrx_last_be,
	output wire   [3:0] lrx_error,
	input  wire         ltx_valid,
	output wire         ltx_ready,
	input  wire         ltx_last,
	input  wire  [31:0] ltx_data,
	input  wire   [3:0] ltx_last_be,

	input  wire         b_cmd_valid,
	output wire         b_cmd_ready,
	input  wire         b_cmd_we,
	input  wire  [23:0] b_cmd_addr,
	input  wire         b_wdata_valid,
	output wire         b_wdata_ready,
	input  wire [511:0] b_wdata_data,
	input  wire  [63:0] b_wdata_we,
	output wire         b_rdata_valid,

	output wire         p_cmd_valid,
	input  wire         p_cmd_ready,
	output wire         p_cmd_we,
	output wire  [23:0] p_cmd_addr,
	output wire         p_wdata_valid,
	input  wire         p_wdata_ready,
	output wire [511:0] p_wdata_data,
	output wire  [63:0] p_wdata_we,
	input  wire         p_rdata_valid,
	input  wire [511:0] p_rdata_data
);
	wire         d_req, d_cmd_valid, d_cmd_ready, d_cmd_we, d_wdata_valid, d_wdata_ready, d_rdata_valid;
	wire  [23:0] d_cmd_addr;
	wire [511:0] d_wdata_data;
	wire  [63:0] d_wdata_we;

	eth_toe u_toe (
		.clk(clk), .rst(rst),
		.rx_valid(rx_valid), .rx_ready(rx_ready), .rx_last(rx_last), .rx_data(rx_data),
		.rx_last_be(rx_last_be), .rx_error(rx_error),
		.tx_valid(tx_valid), .tx_ready(tx_ready), .tx_last(tx_last), .tx_data(tx_data),
		.tx_last_be(tx_last_be), .tx_error(tx_error),
		.lrx_valid(lrx_valid), .lrx_ready(lrx_ready), .lrx_last(lrx_last), .lrx_data(lrx_data),
		.lrx_last_be(lrx_last_be), .lrx_error(lrx_error),
		.ltx_valid(ltx_valid), .ltx_ready(ltx_ready), .ltx_last(ltx_last), .ltx_data(ltx_data),
		.ltx_last_be(ltx_last_be),
		.ddr_req(d_req), .ddr_cmd_valid(d_cmd_valid), .ddr_cmd_ready(d_cmd_ready), .ddr_cmd_we(d_cmd_we),
		.ddr_cmd_addr(d_cmd_addr), .ddr_wdata_valid(d_wdata_valid), .ddr_wdata_ready(d_wdata_ready),
		.ddr_wdata_data(d_wdata_data), .ddr_wdata_we(d_wdata_we),
		.ddr_rdata_valid(d_rdata_valid), .ddr_rdata_data(p_rdata_data));

	toe_ddr_arb u_arb (
		.clk(clk), .rst(rst),
		.b_cmd_valid(b_cmd_valid), .b_cmd_ready(b_cmd_ready), .b_cmd_we(b_cmd_we), .b_cmd_addr(b_cmd_addr),
		.b_wdata_valid(b_wdata_valid), .b_wdata_ready(b_wdata_ready), .b_wdata_data(b_wdata_data),
		.b_wdata_we(b_wdata_we), .b_rdata_valid(b_rdata_valid),
		.d_req(d_req), .d_cmd_valid(d_cmd_valid), .d_cmd_ready(d_cmd_ready), .d_cmd_we(d_cmd_we),
		.d_cmd_addr(d_cmd_addr), .d_wdata_valid(d_wdata_valid), .d_wdata_ready(d_wdata_ready),
		.d_wdata_data(d_wdata_data), .d_wdata_we(d_wdata_we), .d_rdata_valid(d_rdata_valid),
		.p_cmd_valid(p_cmd_valid), .p_cmd_ready(p_cmd_ready), .p_cmd_we(p_cmd_we), .p_cmd_addr(p_cmd_addr),
		.p_wdata_valid(p_wdata_valid), .p_wdata_ready(p_wdata_ready), .p_wdata_data(p_wdata_data),
		.p_wdata_we(p_wdata_we), .p_rdata_valid(p_rdata_valid));
endmodule
`default_nettype wire
