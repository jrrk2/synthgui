// SPDX-License-Identifier: MIT
// toe_pktfifo -- store-and-forward frame FIFO on LiteEth's 32-bit packet stream.
//
// A frame's words are written as they arrive and become visible to the reader
// only when the frame is committed (its last word with wr_keep); otherwise the
// write pointer rewinds and the frame is gone.  That is how offloaded frames
// and frames the MAC flagged as bad disappear from Linux's receive path.  The
// reader shares its output with the reply generator through hold/pending/active.
`default_nettype none
module toe_pktfifo #(
	parameter integer ADDR_W = 10
) (
	input  wire        clk,
	input  wire        rst,

	input  wire        wr_valid,
	input  wire [31:0] wr_data,
	input  wire  [3:0] wr_be,
	input  wire        wr_last,
	input  wire        wr_keep,     // with the last word
	output reg         dropped,     // one cycle: a wanted frame was lost for want of room

	input  wire        hold,        // do not start a frame
	output wire        pending,     // a committed frame is waiting
	output wire        active,      // a frame is on the output
	output wire        m_valid,
	input  wire        m_ready,
	output wire [31:0] m_data,
	output wire  [3:0] m_be,
	output wire        m_last
);
	reg [ADDR_W-1:0] wptr, cptr, rptr;
	reg              ovf;
	wire [ADDR_W-1:0] wptr_n = wptr + 1'b1;
	wire             full  = (wptr_n == rptr);
	wire             do_wr = wr_valid && !full && !ovf;

	reg [36:0] mem [0:(1<<ADDR_W)-1];
	reg [36:0] rd_q;
	always @(posedge clk)
		if (do_wr) mem[wptr] <= {wr_last, wr_be, wr_data};
	always @(posedge clk)
		rd_q <= mem[rptr];

	always @(posedge clk) begin
		dropped <= 1'b0;
		if (rst) begin
			wptr <= {ADDR_W{1'b0}}; cptr <= {ADDR_W{1'b0}}; ovf <= 1'b0;
		end else if (wr_valid) begin
			if (wr_last) begin
				if (wr_keep && do_wr) begin
					wptr <= wptr_n;
					cptr <= wptr_n;
				end else begin
					wptr    <= cptr;
					dropped <= wr_keep;
				end
				ovf <= 1'b0;
			end else if (do_wr) begin
				wptr <= wptr_n;
			end else begin
				ovf <= 1'b1;
			end
		end
	end

	// The RAM's read is registered, so a word takes two cycles: one to read it,
	// one (or more) to hand it over.
	reg vld, in_frame;
	assign pending = (rptr != cptr);
	assign active  = in_frame || vld;
	assign m_valid = vld;
	assign m_data  = rd_q[31:0];
	assign m_be    = rd_q[35:32];
	assign m_last  = rd_q[36];

	always @(posedge clk) begin
		if (rst) begin
			rptr <= {ADDR_W{1'b0}}; vld <= 1'b0; in_frame <= 1'b0;
		end else if (vld) begin
			if (m_ready) begin
				vld      <= 1'b0;
				rptr     <= rptr + 1'b1;
				in_frame <= !rd_q[36];
			end
		end else if (pending && (in_frame || !hold)) begin
			vld <= 1'b1;
		end
	end
endmodule
`default_nettype wire
