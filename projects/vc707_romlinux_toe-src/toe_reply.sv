// SPDX-License-Identifier: MIT
// toe_reply -- the reply to a command frame, sent to Linux on the receive path.
// 28 words:
//
//   dst = the local MAC, src = 02:54:4F:45:00:01, type 0x88B5, 'T' 'O'
//   tag flow version nflows | seconds | microseconds | bad frames |
//   dropped frames | 18 words of the flow's state (toe_flow; flow F0 is
//   toe_dma) | 0
//
// The state is copied in one cycle, so the counters in a reply are consistent.
`default_nettype none
module toe_reply #(
	parameter integer NFLOWS = 4,
	parameter integer DUMP_W = 576
) (
	input  wire        clk,
	input  wire        rst,

	input  wire        req,
	input  wire  [7:0] tag,
	input  wire  [7:0] flow,
	input  wire [47:0] local_mac,
	input  wire [31:0] sec,
	input  wire [31:0] usec,
	input  wire [31:0] g_bad,
	input  wire [31:0] g_drop,
	input  wire [NFLOWS*DUMP_W-1:0] dumps,
	input  wire [DUMP_W-1:0] dma_dump,     // reported as flow F0

	input  wire        fifo_pending,
	input  wire        fifo_active,
	output wire        active,
	output wire        m_valid,
	input  wire        m_ready,
	output wire [31:0] m_data,
	output wire  [3:0] m_be,
	output wire        m_last
);
	localparam integer BODY_W = 28 * 32;

	reg [DUMP_W-1:0] dump_sel;
	integer k;
	always @* begin
		dump_sel = {DUMP_W{1'b0}};
		for (k = 0; k < NFLOWS; k = k + 1)
			if (flow == k[7:0]) dump_sel = dumps[k*DUMP_W +: DUMP_W];
		if (flow == 8'hF0) dump_sel = dma_dump;
	end

	localparam [1:0] S_IDLE = 2'd0, S_WAIT = 2'd1, S_SEND = 2'd2;
	reg  [1:0] st;
	reg  [4:0] cnt;
	reg [BODY_W-1:0] sr;          // bytes in transmission order, first at the top
	wire [31:0] top = sr[BODY_W-1 -: 32];
	assign active  = (st == S_SEND);
	assign m_valid = (st == S_SEND);
	assign m_data  = {top[7:0], top[15:8], top[23:16], top[31:24]};
	assign m_be    = 4'b1000;
	assign m_last  = (cnt == 5'd27);

	always @(posedge clk) begin
		if (rst) begin
			st <= S_IDLE; cnt <= 5'd0;
		end else begin
			case (st)
				S_IDLE:
					if (req) begin
						sr <= {local_mac, 48'h02_54_4F_45_00_01, 16'h88B5, 8'h54, 8'h4F,
						       tag, flow, 8'd1, NFLOWS[7:0],
						       sec, usec, g_bad, g_drop, dump_sel, 32'd0};
						st <= S_WAIT;
					end
				S_WAIT:
					if (!fifo_pending && !fifo_active) begin
						st  <= S_SEND;
						cnt <= 5'd0;
					end
				S_SEND:
					if (m_ready) begin
						sr  <= {sr[BODY_W-33:0], 32'd0};
						cnt <= cnt + 5'd1;
						if (cnt == 5'd27) st <= S_IDLE;
					end
				default: st <= S_IDLE;
			endcase
		end
	end
endmodule
`default_nettype wire
