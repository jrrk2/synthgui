// SPDX-License-Identifier: MIT
// toe_ltx -- Linux's transmit stream, and the control channel inside it.
//
// Linux talks to the engine with Ethernet frames of type 0x88B5 that start
// "TO".  They are taken out of the stream here and never reach the MAC:
//
//   byte 12..15  88 B5 'T' 'O'
//   byte 16..19  tag (echoed in the reply), flow whose state the reply
//                reports, number of register writes that follow, 0
//   then, each   flow, register, 0, 0, value (4 bytes, big endian)
//
// Every command frame is answered by one reply frame (toe_reply); its source
// address is remembered as the local MAC address.
//
// Any other frame is Linux's own traffic.  Its first four words are held while
// that is decided, then it goes to the MAC as soon as the engine's frame
// generator is between frames.
`default_nettype none
module toe_ltx (
	input  wire        clk,
	input  wire        rst,

	input  wire        s_valid,
	output wire        s_ready,
	input  wire [31:0] s_data,
	input  wire  [3:0] s_be,
	input  wire        s_last,

	input  wire        gen_busy,    // the frame generator owns the MAC
	output wire        lnx_busy,    // a Linux frame is waiting or going out
	output wire        lnx_sel,     // the MAC's input is this module's
	output wire        m_valid,
	input  wire        m_ready,
	output wire [31:0] m_data,
	output wire  [3:0] m_be,
	output wire        m_last,

	output reg         wr_stb,
	output reg   [7:0] wr_flow,
	output reg   [7:0] wr_reg,
	output reg  [31:0] wr_data,
	output reg         reply_req,
	output reg   [7:0] reply_tag,
	output reg   [7:0] reply_flow,
	output reg  [47:0] local_mac
);
	localparam [2:0] L_HEAD = 3'd0, L_CMD = 3'd1, L_WAIT = 3'd2, L_REPLAY = 3'd3, L_PASS = 3'd4;
	reg  [2:0] st;
	reg [36:0] b0, b1, b2, b3;     // {last, be, data}
	reg  [2:0] cnt;                // words held
	reg  [2:0] ridx;
	reg        had_last;
	reg        c_first, c_data;
	reg  [7:0] left;

	wire [36:0] rword = (ridx == 3'd0) ? b0 : (ridx == 3'd1) ? b1 : (ridx == 3'd2) ? b2 : b3;
	assign s_ready  = (st == L_HEAD) || (st == L_CMD) || (st == L_PASS && m_ready);
	assign lnx_busy = (st == L_WAIT) || (st == L_REPLAY) || (st == L_PASS);
	assign lnx_sel  = (st == L_REPLAY) || (st == L_PASS);
	assign m_valid  = (st == L_REPLAY) || (st == L_PASS && s_valid);
	assign m_data   = (st == L_REPLAY) ? rword[31:0]  : s_data;
	assign m_be     = (st == L_REPLAY) ? rword[35:32] : s_be;
	assign m_last   = (st == L_REPLAY) ? rword[36]    : s_last;

	wire [31:0] s_be32 = {s_data[7:0], s_data[15:8], s_data[23:16], s_data[31:24]};

	always @(posedge clk) begin
		wr_stb    <= 1'b0;
		reply_req <= 1'b0;
		if (rst) begin
			st <= L_HEAD; cnt <= 3'd0;
			local_mac <= 48'h02_00_00_00_00_01;
		end else begin
			case (st)
				L_HEAD:
					if (s_valid) begin
						case (cnt)
							3'd0: b0 <= {s_last, s_be, s_data};
							3'd1: b1 <= {s_last, s_be, s_data};
							3'd2: b2 <= {s_last, s_be, s_data};
							default: b3 <= {s_last, s_be, s_data};
						endcase
						cnt <= cnt + 3'd1;
						if (cnt == 3'd3 && !s_last && s_data == 32'h4F54_B588) begin
							st      <= L_CMD;
							c_first <= 1'b1;
							c_data  <= 1'b0;
							left    <= 8'd0;
							local_mac <= {b1[23:16], b1[31:24], b2[7:0], b2[15:8], b2[23:16], b2[31:24]};
						end else if (cnt == 3'd3 || s_last) begin
							st       <= L_WAIT;
							had_last <= s_last;
						end
					end
				L_CMD:
					if (s_valid) begin
						if (c_first) begin
							reply_tag  <= s_data[7:0];
							reply_flow <= s_data[15:8];
							left       <= s_data[23:16];
							c_first    <= 1'b0;
						end else if (left != 8'd0) begin
							if (!c_data) begin
								wr_flow <= s_data[7:0];
								wr_reg  <= s_data[15:8];
								c_data  <= 1'b1;
							end else begin
								wr_data <= s_be32;
								wr_stb  <= 1'b1;
								c_data  <= 1'b0;
								left    <= left - 8'd1;
							end
						end
						if (s_last) begin
							reply_req <= 1'b1;
							st  <= L_HEAD;
							cnt <= 3'd0;
						end
					end
				L_WAIT:
					if (!gen_busy) begin
						st   <= L_REPLAY;
						ridx <= 3'd0;
					end
				L_REPLAY:
					if (m_ready) begin
						ridx <= ridx + 3'd1;
						if (ridx + 3'd1 == cnt) begin
							st  <= had_last ? L_HEAD : L_PASS;
							cnt <= 3'd0;
						end
					end
				L_PASS:
					if (s_valid && m_ready && s_last) st <= L_HEAD;
				default: st <= L_HEAD;
			endcase
		end
	end
endmodule
`default_nettype wire
