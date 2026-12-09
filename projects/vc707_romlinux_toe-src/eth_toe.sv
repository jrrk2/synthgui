// SPDX-License-Identifier: MIT
// eth_toe -- a TCP and UDP offload engine for LiteEth.
//
// It sits above the MAC, where LiteEth joins its MAC core (preamble, FCS,
// padding, the crossing into the system clock) to its wishbone packet
// interface (the slots Linux's driver reads and writes).  Both sides are
// LiteEth packet streams: 32-bit words, valid/ready/last, last_be, error.
//
//              MAC core                                 wishbone interface
//                              +---------------------+
//   rx  core.source  --------> | parse --+--> FIFO --+--> interface.sink
//                              |         |           ^
//                              |      events      replies
//                              |         v           |
//                              |       flows <-- registers
//                              |         |           ^
//                              |      requests    commands
//                              |         v           |
//   tx  core.sink    <-------- | datagram gen. <-+-- toe_ltx <-- interface.source
//                              +---------------------+
//
// What it works on is IPv4: a received datagram whose addresses, protocol and
// ports match an offloaded flow is checked and consumed here, and the engine's
// own datagrams are built here.  Everything else -- ARP, ICMP, the connections
// Linux keeps -- passes through to Linux untouched, so the interface is still
// Linux's.  The engine has no bus interface: Linux controls it with Ethernet
// frames of type 0x88B5 (toe_ltx), so the device tree and the kernel are
// unchanged.
`default_nettype none
module eth_toe #(
	parameter integer NFLOWS = 4,
	parameter integer US_DIV = 100        // clock cycles per microsecond
) (
	input  wire        clk,
	input  wire        rst,

	// from the MAC core (core.source)
	input  wire        rx_valid,
	output wire        rx_ready,
	input  wire        rx_last,
	input  wire [31:0] rx_data,
	input  wire  [3:0] rx_last_be,
	input  wire  [3:0] rx_error,
	// to the MAC core (core.sink)
	output wire        tx_valid,
	input  wire        tx_ready,
	output wire        tx_last,
	output wire [31:0] tx_data,
	output wire  [3:0] tx_last_be,
	output wire  [3:0] tx_error,

	// to Linux (interface.sink)
	output wire        lrx_valid,
	input  wire        lrx_ready,
	output wire        lrx_last,
	output wire [31:0] lrx_data,
	output wire  [3:0] lrx_last_be,
	output wire  [3:0] lrx_error,
	// from Linux (interface.source)
	input  wire        ltx_valid,
	output wire        ltx_ready,
	input  wire        ltx_last,
	input  wire [31:0] ltx_data,
	input  wire  [3:0] ltx_last_be,

	// DMA master: LiteDRAM's native port, through toe_ddr_arb
	output wire         ddr_req,
	output wire         ddr_cmd_valid,
	input  wire         ddr_cmd_ready,
	output wire         ddr_cmd_we,
	output wire  [23:0] ddr_cmd_addr,
	output wire         ddr_wdata_valid,
	input  wire         ddr_wdata_ready,
	output wire [511:0] ddr_wdata_data,
	output wire  [63:0] ddr_wdata_we,
	input  wire         ddr_rdata_valid,
	input  wire [511:0] ddr_rdata_data
);
	localparam integer HDR_W  = 284;
	localparam integer DUMP_W = 576;

	// ------------------------------------------------------------------ time
	reg  [7:0] us_div;
	reg        us_tick;
	reg [31:0] us_now, sec;
	reg [19:0] usec;
	always @(posedge clk) begin
		us_tick <= 1'b0;
		if (rst) begin
			us_div <= 8'd0; us_now <= 32'd0; sec <= 32'd0; usec <= 20'd0;
		end else if (us_div == US_DIV[7:0] - 8'd1) begin
			us_div  <= 8'd0;
			us_tick <= 1'b1;
			us_now  <= us_now + 32'd1;
			if (usec == 20'd999999) begin
				usec <= 20'd0;
				sec  <= sec + 32'd1;
			end else begin
				usec <= usec + 20'd1;
			end
		end else begin
			us_div <= us_div + 8'd1;
		end
	end

	// --------------------------------------------------------- receive path
	// The engine never makes the MAC wait.
	assign rx_ready = 1'b1;
	wire rx_err = |rx_error;

	wire [NFLOWS-1:0]    cfg_en, cfg_udp;
	wire [NFLOWS*32-1:0] cfg_rem_ip, cfg_loc_ip;
	wire [NFLOWS*16-1:0] cfg_rem_port, cfg_loc_port;
	wire                 claimed, ev_valid, ev_ok;
	wire [NFLOWS-1:0]    ev_hit;
	wire [31:0]          ev_f0, ev_f1, ev_f2, ev_f3;
	wire [10:0]          ev_plen;
	wire                 px_valid;
	wire [31:0]          px_data;
	wire  [2:0]          px_nb;
	wire                 dma_rx_en, dma_tx_en;
	wire  [3:0]          dma_rx_flow, dma_tx_flow;
	wire [NFLOWS-1:0]    dma_rx_mask, dma_tx_mask;
	toe_rxparse #(.NFLOWS(NFLOWS)) u_parse (
		.clk(clk), .rst(rst),
		.s_valid(rx_valid), .s_data(rx_data), .s_be(rx_last_be), .s_last(rx_last), .s_err(rx_err),
		.cfg_en(cfg_en), .cfg_udp(cfg_udp), .cfg_rem_ip(cfg_rem_ip), .cfg_loc_ip(cfg_loc_ip),
		.cfg_rem_port(cfg_rem_port), .cfg_loc_port(cfg_loc_port),
		.claimed(claimed), .ev_valid(ev_valid), .ev_ok(ev_ok), .ev_hit(ev_hit),
		.ev_f0(ev_f0), .ev_f1(ev_f1), .ev_f2(ev_f2), .ev_f3(ev_f3), .ev_plen(ev_plen),
		.cap_mask(dma_rx_mask), .px_valid(px_valid), .px_data(px_data), .px_nb(px_nb));

	wire        rf_pending, rf_active, rf_dropped;
	wire        rf_valid, rf_last, rp_valid, rp_last, rp_active;
	wire [31:0] rf_data, rp_data;
	wire  [3:0] rf_be, rp_be;
	toe_pktfifo u_rxfifo (
		.clk(clk), .rst(rst),
		.wr_valid(rx_valid), .wr_data(rx_data), .wr_be(rx_last_be), .wr_last(rx_last),
		.wr_keep(!rx_err && !claimed), .dropped(rf_dropped),
		.hold(rp_active), .pending(rf_pending), .active(rf_active),
		.m_valid(rf_valid), .m_ready(lrx_ready && !rp_active), .m_data(rf_data), .m_be(rf_be),
		.m_last(rf_last));

	assign lrx_valid   = rp_active ? rp_valid : rf_valid;
	assign lrx_data    = rp_active ? rp_data  : rf_data;
	assign lrx_last_be = rp_active ? rp_be    : rf_be;
	assign lrx_last    = rp_active ? rp_last  : rf_last;
	assign lrx_error   = 4'd0;

	// -------------------------------------------------------- transmit path
	wire        tg_busy, lnx_busy, lnx_sel;
	wire        lx_valid, lx_last, tg_valid, tg_last;
	wire [31:0] lx_data, tg_data;
	wire  [3:0] lx_be, tg_be;
	wire        wr_stb, reply_req;
	wire  [7:0] wr_flow, wr_reg, reply_tag, reply_flow;
	wire [31:0] wr_data;
	wire [47:0] local_mac;
	toe_ltx u_ltx (
		.clk(clk), .rst(rst),
		.s_valid(ltx_valid), .s_ready(ltx_ready), .s_data(ltx_data), .s_be(ltx_last_be),
		.s_last(ltx_last),
		.gen_busy(tg_busy), .lnx_busy(lnx_busy), .lnx_sel(lnx_sel),
		.m_valid(lx_valid), .m_ready(tx_ready && lnx_sel), .m_data(lx_data), .m_be(lx_be),
		.m_last(lx_last),
		.wr_stb(wr_stb), .wr_flow(wr_flow), .wr_reg(wr_reg), .wr_data(wr_data),
		.reply_req(reply_req), .reply_tag(reply_tag), .reply_flow(reply_flow),
		.local_mac(local_mac));

	assign tx_valid   = lnx_sel ? lx_valid : tg_valid;
	assign tx_data    = lnx_sel ? lx_data  : tg_data;
	assign tx_last_be = lnx_sel ? lx_be    : tg_be;
	assign tx_last    = lnx_sel ? lx_last  : tg_last;
	assign tx_error   = 4'd0;

	// ---------------------------------------------------------------- flows
	wire [NFLOWS-1:0]        tx_req, tx_grant;
	wire [NFLOWS*HDR_W-1:0]  tx_hdrs;
	wire [NFLOWS*DUMP_W-1:0] dumps;
	wire [DUMP_W-1:0]        dma_dump;
	wire [NFLOWS-1:0]        f_rx_commit, f_rx_drop, f_off_valid;
	wire [NFLOWS*32-1:0]     f_tx_off;
	wire [NFLOWS*11-1:0]     f_mss;
	wire [31:0]              rx_space, dma_tx_len, seg_off, pw_data;
	wire                     rx_ovf, rx_kick, seg_ready, seg_pop, seg_busy, pw_pop;
	wire [10:0]              seg_len;
	wire [15:0]              seg_sum;
	genvar g;
	generate
		for (g = 0; g < NFLOWS; g = g + 1) begin : g_flow
			toe_flow u_flow (
				.clk(clk), .rst(rst), .us_tick(us_tick), .us_now(us_now),
				.wr_stb(wr_stb && wr_flow == g), .wr_reg(wr_reg), .wr_data(wr_data),
				.cfg_en(cfg_en[g]), .cfg_udp(cfg_udp[g]),
				.cfg_rem_ip(cfg_rem_ip[g*32 +: 32]), .cfg_loc_ip(cfg_loc_ip[g*32 +: 32]),
				.cfg_rem_port(cfg_rem_port[g*16 +: 16]), .cfg_loc_port(cfg_loc_port[g*16 +: 16]),
				.ev_valid(ev_valid && ev_ok && ev_hit[g]),
				.ev_f0(ev_f0), .ev_f1(ev_f1), .ev_f2(ev_f2), .ev_f3(ev_f3), .ev_plen(ev_plen),
				.tx_req(tx_req[g]), .tx_grant(tx_grant[g]), .tx_hdr(tx_hdrs[g*HDR_W +: HDR_W]),
				.dma_rx(dma_rx_mask[g]), .rx_space(rx_space), .rx_ovf(rx_ovf), .rx_kick(rx_kick && dma_rx_mask[g]),
				.rx_commit(f_rx_commit[g]), .rx_drop(f_rx_drop[g]),
				.dma_tx(dma_tx_mask[g]), .tx_len(dma_tx_len), .seg_ready(seg_ready), .seg_off(seg_off),
				.tx_off(f_tx_off[g*32 +: 32]), .tx_off_valid(f_off_valid[g]), .mss_o(f_mss[g*11 +: 11]),
				.dump(dumps[g*DUMP_W +: DUMP_W]));
			assign dma_rx_mask[g] = dma_rx_en && (dma_rx_flow == g);
			assign dma_tx_mask[g] = dma_tx_en && (dma_tx_flow == g);
		end
	endgenerate

	// --------------------------------------------------------- DMA master
	reg [31:0] sel_tx_off;
	reg [10:0] sel_mss;
	reg        sel_off_valid;
	integer    k;
	always @* begin
		sel_tx_off = 32'd0; sel_mss = 11'd1460; sel_off_valid = 1'b0;
		for (k = 0; k < NFLOWS; k = k + 1)
			if (dma_tx_mask[k]) begin
				sel_tx_off    = f_tx_off[k*32 +: 32];
				sel_mss       = f_mss[k*11 +: 11];
				sel_off_valid = f_off_valid[k];
			end
	end
	// a frame for the receive flow that never became an event for it is dropped too
	wire px_bad = ev_valid && !ev_ok && ((ev_hit & dma_rx_mask) != {NFLOWS{1'b0}});
	toe_dma u_dma (
		.clk(clk), .rst(rst),
		.wr_stb(wr_stb && wr_flow == 8'hF0), .wr_reg(wr_reg), .wr_data(wr_data),
		.px_valid(px_valid), .px_data(px_data), .px_nb(px_nb),
		.px_commit(|f_rx_commit), .px_drop((|f_rx_drop) || px_bad), .px_ovf(rx_ovf),
		.rx_en(dma_rx_en), .rx_flow(dma_rx_flow), .rx_space(rx_space), .rx_kick(rx_kick),
		.tx_en(dma_tx_en), .tx_flow(dma_tx_flow), .tx_len(dma_tx_len),
		.tx_off(sel_tx_off), .tx_off_valid(sel_off_valid), .mss(sel_mss),
		.seg_ready(seg_ready), .seg_off(seg_off), .seg_len(seg_len), .seg_sum(seg_sum),
		.seg_pop(seg_pop), .seg_busy(seg_busy), .pw_data(pw_data), .pw_pop(pw_pop),
		.d_req(ddr_req), .d_cmd_valid(ddr_cmd_valid), .d_cmd_ready(ddr_cmd_ready), .d_cmd_we(ddr_cmd_we),
		.d_cmd_addr(ddr_cmd_addr), .d_wdata_valid(ddr_wdata_valid), .d_wdata_ready(ddr_wdata_ready),
		.d_wdata_data(ddr_wdata_data), .d_wdata_we(ddr_wdata_we),
		.d_rdata_valid(ddr_rdata_valid), .d_rdata_data(ddr_rdata_data),
		.dump(dma_dump));

	toe_txgen #(.NFLOWS(NFLOWS), .HDR_W(HDR_W)) u_txgen (
		.clk(clk), .rst(rst),
		.req(tx_req), .grant(tx_grant), .hdrs(tx_hdrs),
		.local_mac(local_mac), .sec(sec), .usec({12'd0, usec}),
		.dma_mask(dma_tx_mask), .seg_sum(seg_sum), .seg_pop(seg_pop), .seg_busy(seg_busy),
		.pw_data(pw_data), .pw_pop(pw_pop),
		.lnx_busy(lnx_busy), .busy(tg_busy),
		.m_valid(tg_valid), .m_ready(tx_ready && !lnx_sel), .m_data(tg_data), .m_be(tg_be),
		.m_last(tg_last));

	// ------------------------------------------------------------- counters
	reg [31:0] g_bad, g_drop;
	always @(posedge clk) begin
		if (rst) begin
			g_bad <= 32'd0; g_drop <= 32'd0;
		end else begin
			if (ev_valid && !ev_ok) g_bad <= g_bad + 32'd1;
			if (rf_dropped) g_drop <= g_drop + 32'd1;
		end
	end

	toe_reply #(.NFLOWS(NFLOWS), .DUMP_W(DUMP_W)) u_reply (
		.clk(clk), .rst(rst),
		.req(reply_req), .tag(reply_tag), .flow(reply_flow), .local_mac(local_mac),
		.sec(sec), .usec({12'd0, usec}), .g_bad(g_bad), .g_drop(g_drop), .dumps(dumps), .dma_dump(dma_dump),
		.fifo_pending(rf_pending), .fifo_active(rf_active), .active(rp_active),
		.m_valid(rp_valid), .m_ready(lrx_ready), .m_data(rp_data), .m_be(rp_be), .m_last(rp_last));
endmodule
`default_nettype wire
