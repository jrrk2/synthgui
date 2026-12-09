// SPDX-License-Identifier: MIT
// toe_dma -- the engine's DMA master: TCP payload to and from DDR memory.
//
// Receive.  The parser hands over the payload of each segment of the bound
// flow as it arrives; the words wait in a store until the flow has accepted
// the segment (in order, checksums right, room in the buffer), and are dropped
// otherwise.  Accepted bytes are packed into 64-byte lines and written at the
// buffer's next offset.  The flow advertises the buffer's free space as its
// window.
//
// Transmit.  The bound flow's payload is read from the buffer ahead of need,
// a segment at a time, with each segment's ones' complement sum, into a FIFO
// the frame generator drains.  The buffer is also the retransmission store:
// when the flow goes back, the FIFO is flushed and reading restarts there.
//
// A buffer is a list of 4 KB pages (the page tables below), because that is
// what Linux user space can pin and name.  Memory is reached through LiteDRAM's
// native port: 512-bit lines, addressed in lines from the start of main RAM.
//
// Registers (flow number F0 in toe_ltx's commands):
//   00 CTRL     0 receive enable   1 transmit enable
//               2 receive stop: accept nothing more (space reads 0), so that
//               what has been accepted can be read out and receive restarted
//               11:8 receive flow  15:12 transmit flow
//   01 CMD      0 restart receive at offset RX_START   1 restart transmit
//   02 RX_CAP   receive buffer bytes     03 TX_LEN  bytes to send
//   04 PT_INDEX 9:0 entry, 10 table (0 receive, 1 transmit)
//   05 PT_DATA  the page's line address >> 6 (page frame number minus main
//               RAM's); the index then advances
//   06 RX_START 11:0 where in the buffer receive starts: the bytes before it
//               are left alone, so a stream need not begin on a page boundary
`default_nettype none
module toe_dma (
	input  wire         clk,
	input  wire         rst,

	input  wire         wr_stb,
	input  wire   [7:0] wr_reg,
	input  wire  [31:0] wr_data,

	// payload of the frame being received for the receive flow
	input  wire         px_valid,
	input  wire  [31:0] px_data,
	input  wire   [2:0] px_nb,        // bytes in this word, 1..4
	input  wire         px_commit,    // the flow accepted the frame
	input  wire         px_drop,      // or did not
	output wire         px_ovf,       // the store could not hold the frame

	// to the flows
	output reg          rx_en,
	output reg    [3:0] rx_flow,
	output reg   [31:0] rx_space,
	output reg          rx_kick,
	output reg          tx_en,
	output reg    [3:0] tx_flow,
	output reg   [31:0] tx_len,
	// the transmit flow's position and segment size
	input  wire  [31:0] tx_off,
	input  wire         tx_off_valid,
	input  wire  [10:0] mss,

	// to the frame generator
	output wire         seg_ready,
	output wire  [31:0] seg_off,
	output wire  [10:0] seg_len,
	output wire  [15:0] seg_sum,
	input  wire         seg_pop,
	input  wire         seg_busy,     // a segment's words are being taken
	output wire  [31:0] pw_data,
	input  wire         pw_pop,

	// LiteDRAM native port, through toe_ddr_arb
	output wire         d_req,
	output wire         d_cmd_valid,
	input  wire         d_cmd_ready,
	output wire         d_cmd_we,
	output wire  [23:0] d_cmd_addr,
	output wire         d_wdata_valid,
	input  wire         d_wdata_ready,
	output wire [511:0] d_wdata_data,
	output wire  [63:0] d_wdata_we,
	input  wire         d_rdata_valid,
	input  wire [511:0] d_rdata_data,

	output wire [575:0] dump
);
	// ------------------------------------------------------------ registers
	reg [31:0] rx_cap;
	reg [11:0] rx_start;
	reg        rx_restart, tx_restart, rx_stop;
	reg [10:0] pt_idx;
	reg        pt_we;
	reg [17:0] pt_wdata;
	reg [10:0] pt_waddr;

	always @(posedge clk) begin
		rx_restart <= 1'b0;
		tx_restart <= 1'b0;
		pt_we      <= 1'b0;
		if (rst) begin
			rx_en <= 1'b0; tx_en <= 1'b0; rx_stop <= 1'b0; rx_flow <= 4'd0; tx_flow <= 4'd0;
			rx_cap <= 32'd0; tx_len <= 32'd0; pt_idx <= 11'd0; rx_start <= 12'd0;
		end else if (wr_stb) begin
			case (wr_reg)
				8'h00: begin
					rx_en <= wr_data[0]; tx_en <= wr_data[1]; rx_stop <= wr_data[2];
					rx_flow <= wr_data[11:8]; tx_flow <= wr_data[15:12];
				end
				8'h01: begin rx_restart <= wr_data[0]; tx_restart <= wr_data[1]; end
				8'h02: rx_cap <= wr_data;
				8'h03: tx_len <= wr_data;
				8'h04: pt_idx <= wr_data[10:0];
				8'h05: begin
					pt_we    <= 1'b1;
					pt_wdata <= wr_data[17:0];
					pt_waddr <= pt_idx;
					pt_idx   <= pt_idx + 11'd1;
				end
				8'h06: rx_start <= wr_data[11:0];
				default: ;
			endcase
		end
	end

	// page tables: 1024 pages (4 MB) each way
	reg [17:0] pt_rx [0:1023];
	reg [17:0] pt_tx [0:1023];
	reg [17:0] pt_rx_q, pt_tx_q;
	wire [9:0] pt_rx_addr, pt_tx_addr;
	always @(posedge clk) begin
		if (pt_we && !pt_waddr[10]) pt_rx[pt_waddr[9:0]] <= pt_wdata;
		pt_rx_q <= pt_rx[pt_rx_addr];
	end
	always @(posedge clk) begin
		if (pt_we && pt_waddr[10]) pt_tx[pt_waddr[9:0]] <= pt_wdata;
		pt_tx_q <= pt_tx[pt_tx_addr];
	end

	// --------------------------------------------------------- port master
	// One operation at a time; the receive writer and the transmit reader
	// take turns.
	reg          wop_req, rop_req;      // set by the clients below
	reg  [23:0]  wop_addr, rop_addr;
	reg  [511:0] wline;
	reg  [63:0]  wbe;
	reg          wop_done, rop_done;
	reg  [511:0] rline;

	localparam [2:0] M_IDLE = 3'd0, M_WCMD = 3'd1, M_WDAT = 3'd2, M_RCMD = 3'd3, M_RDAT = 3'd4;
	reg [2:0] mst;
	reg       last_w;
	assign d_req         = (mst != M_IDLE) || wop_req || rop_req;
	assign d_cmd_valid   = (mst == M_WCMD) || (mst == M_RCMD);
	assign d_cmd_we      = (mst == M_WCMD);
	assign d_cmd_addr    = (mst == M_WCMD) ? wop_addr : rop_addr;
	assign d_wdata_valid = (mst == M_WCMD) || (mst == M_WDAT);   // LiteDRAM wants the data ready by its turn
	assign d_wdata_data  = wline;
	assign d_wdata_we    = wbe;
	reg [31:0] n_wr, n_rd;

	always @(posedge clk) begin
		wop_done <= 1'b0;
		rop_done <= 1'b0;
		if (rst) begin
			mst <= M_IDLE; last_w <= 1'b0; n_wr <= 32'd0; n_rd <= 32'd0;
		end else begin
			case (mst)
				M_IDLE:
					if (wop_req && !wop_done && (!rop_req || rop_done || !last_w)) begin
						mst <= M_WCMD; last_w <= 1'b1;
					end else if (rop_req && !rop_done) begin
						mst <= M_RCMD; last_w <= 1'b0;
					end
				M_WCMD: if (d_cmd_ready) mst <= M_WDAT;
				M_WDAT:
					if (d_wdata_ready) begin
						mst <= M_IDLE; wop_done <= 1'b1; n_wr <= n_wr + 32'd1;
					end
				M_RCMD: if (d_cmd_ready) mst <= M_RDAT;
				M_RDAT:
					if (d_rdata_valid) begin
						rline <= d_rdata_data;
						mst <= M_IDLE; rop_done <= 1'b1; n_rd <= n_rd + 32'd1;
					end
				default: mst <= M_IDLE;
			endcase
		end
	end

	// ------------------------------------------------------- receive store
	// 1024 payload words; a frame's words count only once it is committed.
	reg [34:0] rs_mem [0:1023];
	reg [34:0] rs_q;
	reg  [9:0] rs_w, rs_c, rs_r;
	reg        rs_ovf;
	reg [11:0] fbytes;                  // bytes of the frame in the store
	wire [9:0] rs_w_n   = rs_w + 10'd1;
	wire       rs_full  = (rs_w_n == rs_r);
	wire       rs_do_wr = px_valid && !rs_full && !rs_ovf;
	wire       rs_take;
	wire [9:0] rs_raddr = rs_take ? rs_r + 10'd1 : rs_r;
	assign px_ovf = rs_ovf;
	always @(posedge clk) begin
		if (rs_do_wr) rs_mem[rs_w] <= {px_nb, px_data};
		rs_q <= rs_mem[rs_raddr];
	end

	reg [31:0] rx_acc;                  // bytes accepted
	always @(posedge clk) begin
		rx_kick <= 1'b0;
		if (rst || rx_restart) begin
			rs_w <= 10'd0; rs_c <= 10'd0; rs_ovf <= 1'b0; fbytes <= 12'd0;
			rx_acc <= {20'd0, rx_start};
			rx_kick <= rx_restart;
		end else begin
			if (px_valid) begin
				if (rs_do_wr) begin
					rs_w   <= rs_w_n;
					fbytes <= fbytes + {9'd0, px_nb};
				end else begin
					rs_ovf <= 1'b1;
				end
			end
			if (px_commit) begin
				rs_c   <= rs_w;
				rx_acc <= rx_acc + {20'd0, fbytes};
				fbytes <= 12'd0;
				rs_ovf <= 1'b0;
			end else if (px_drop) begin
				rs_w   <= rs_c;
				fbytes <= 12'd0;
				rs_ovf <= 1'b0;
			end
		end
		rx_space <= (rx_cap > rx_acc && !rx_stop) ? rx_cap - rx_acc : 32'd0;
	end

	// ------------------------------------------------------ receive writer
	localparam [2:0] W_IDLE = 3'd0, W_PUT = 3'd1, W_PT = 3'd2, W_OP = 3'd3, W_REM = 3'd4;
	reg  [2:0] wst;
	reg [31:0] woff;                    // next byte's offset in the buffer
	reg [31:0] rx_written;              // bytes that have reached memory
	reg [25:0] cur_line;                // the line being filled
	reg [31:0] in_w;                    // the word being placed
	reg  [2:0] in_n;
	reg  [2:0] in_skip;                 // its bytes already placed
	reg        rs_vld;                  // rs_q is the store's head
	wire       rs_have = (rs_r != rs_c);
	assign rs_take = (wst == W_IDLE) && rs_vld && rs_have;
	assign pt_rx_addr = cur_line[15:6];

	wire [5:0] wp     = woff[5:0];
	wire [6:0] room   = 7'd64 - {1'b0, wp};
	wire [2:0] left_n = in_n - in_skip;
	wire [2:0] put_n  = ({4'd0, left_n} > room) ? room[2:0] : left_n;
	wire [31:0] in_sh = in_w >> {in_skip[1:0], 3'b000};

	integer wi;
	reg [5:0] wd;
	always @(posedge clk) begin
		if (rst || rx_restart) begin
			wst <= W_IDLE; woff <= {20'd0, rx_start}; rx_written <= {20'd0, rx_start}; wbe <= 64'd0;
			wop_req <= 1'b0; rs_vld <= 1'b0; rs_r <= 10'd0;
		end else begin
			rs_vld <= 1'b1;
			case (wst)
				W_IDLE:
					if (rs_take) begin
						in_w    <= rs_q[31:0];
						in_n    <= rs_q[34:32];
						in_skip <= 3'd0;
						rs_r    <= rs_r + 10'd1;
						rs_vld  <= 1'b0;
						wst     <= W_PUT;
					end else if (!rs_have && wbe != 64'd0) begin
						wst <= W_PT;                 // nothing more for now: write what there is
					end
				W_PUT: begin
					if (wbe == 64'd0) cur_line <= woff[31:6];
					for (wi = 0; wi < 64; wi = wi + 1) begin
						wd = wi[5:0] - wp;
						if (wd < {3'd0, put_n}) begin
							wline[wi*8 +: 8] <= in_sh[wd[1:0]*8 +: 8];
							wbe[wi]          <= 1'b1;
						end
					end
					woff    <= woff + {29'd0, put_n};
					in_skip <= in_skip + put_n;
					if ({4'd0, put_n} == room) wst <= W_PT;          // the line is full
					else wst <= W_IDLE;
				end
				W_PT: wst <= W_OP;                   // the page table's read
				W_OP: begin
					wop_addr <= {pt_rx_q, cur_line[5:0]};
					wop_req  <= 1'b1;
					if (wop_done) begin
						wop_req    <= 1'b0;
						wbe        <= 64'd0;
						rx_written <= woff;
						wst        <= (left_n != 3'd0) ? W_REM : W_IDLE;
					end
				end
				W_REM: wst <= W_PUT;                 // the rest of a word that crossed lines
				default: wst <= W_IDLE;
			endcase
		end
	end

	// --------------------------------------------------- transmit prefetch
	reg [31:0] pf_mem [0:1023];
	reg [31:0] pf_q;
	reg [10:0] pf_w, pf_r;              // one extra bit: fill level
	wire [10:0] pf_fill  = pf_w - pf_r;
	wire [9:0]  pf_raddr = pw_pop ? pf_r[9:0] + 10'd1 : pf_r[9:0];
	reg         pf_wr;
	reg  [31:0] pf_wdata;
	always @(posedge clk) begin
		if (pf_wr) pf_mem[pf_w[9:0]] <= pf_wdata;
		pf_q <= pf_mem[pf_raddr];
	end
	assign pw_data = pf_q;

	// up to four segments described: offset, length, sum
	reg [58:0] rec0, rec1, rec2, rec3;
	reg  [2:0] rec_n;
	reg        flushing;
	wire       mismatch;
	assign seg_ready = (rec_n != 3'd0) && !flushing && !mismatch;
	assign seg_off   = rec0[58:27];
	assign seg_len   = rec0[26:16];
	assign seg_sum   = rec0[15:0];

	localparam [3:0] P_IDLE = 4'd0, P_PT = 4'd1, P_RD = 4'd2, P_EX = 4'd3, P_TAIL = 4'd4,
	                 P_F1 = 4'd5, P_F2 = 4'd6, P_REC = 4'd7;
	reg  [3:0] pst;
	reg [31:0] head_off;                // offset of the first byte in the FIFO
	reg [31:0] pf_off;                  // next byte to read from memory
	reg [31:0] s_off;
	reg [10:0] s_len, s_left;
	reg [25:0] have_line;               // the line held in rline
	reg        have_vld;
	reg [55:0] gacc;                    // bytes gathered toward a word
	reg  [2:0] gcnt;
	reg [25:0] sacc;                    // room for a full segment's carries
	reg [16:0] sf1;
	wire [31:0] remain  = tx_len - pf_off;
	wire [10:0] next_len = (remain < {21'd0, mss}) ? remain[10:0] : mss;
	assign      mismatch = tx_en && tx_off_valid && (tx_off != head_off) && !seg_busy;
	assign pt_tx_addr = pf_off[21:12];

	// the word of the held line at the read position, and how much of it is wanted
	wire [3:0]  lw      = pf_off[5:2];
	wire [1:0]  lskip   = pf_off[1:0];
	wire [31:0] lword   = rline[lw*32 +: 32] >> {lskip, 3'b000};
	wire [2:0]  lavail  = 3'd4 - {1'b0, lskip};
	wire [2:0]  ltake   = ({8'd0, lavail} > s_left) ? s_left[2:0] : lavail;
	wire [31:0] lmask   = (ltake == 3'd4) ? 32'hFFFFFFFF : (ltake == 3'd3) ? 32'h00FFFFFF
	                    : (ltake == 3'd2) ? 32'h0000FFFF : (ltake == 3'd1) ? 32'h000000FF : 32'd0;
	wire [55:0] gnew    = gacc | ({24'd0, lword & lmask} << {gcnt, 3'b000});
	wire [3:0]  gtot    = {1'b0, gcnt} + {1'b0, ltake};
	wire [15:0] e_h0    = {pf_wdata[7:0], pf_wdata[15:8]};
	wire [15:0] e_h1    = {pf_wdata[23:16], pf_wdata[31:24]};

	always @(posedge clk) begin
		pf_wr <= 1'b0;
		if (pf_wr) begin
			pf_w <= pf_w + 11'd1;
			sacc <= sacc + {10'd0, e_h0} + {10'd0, e_h1};
		end
		if (pw_pop) pf_r <= pf_r + 11'd1;
		if (seg_pop && rec_n != 3'd0) begin
			head_off <= head_off + {21'd0, rec0[26:16]};
			rec0 <= rec1; rec1 <= rec2; rec2 <= rec3;
			rec_n <= rec_n - 3'd1;
		end

		if (rst || tx_restart || !tx_en) begin
			pst <= P_IDLE; rop_req <= 1'b0; have_vld <= 1'b0; flushing <= 1'b0;
			pf_w <= 11'd0; pf_r <= 11'd0; rec_n <= 3'd0;
			head_off <= 32'd0; pf_off <= 32'd0;
		end else if (flushing || (mismatch && pst == P_IDLE)) begin
			// the flow is somewhere else: start again from where it is
			if (!seg_busy && !(pst == P_RD && rop_req && !rop_done)) begin
				pst <= P_IDLE; rop_req <= 1'b0; flushing <= 1'b0;
				pf_w <= pf_r; rec_n <= 3'd0;
				head_off <= tx_off; pf_off <= tx_off;
			end
		end else begin
			if (mismatch) flushing <= 1'b1;
			case (pst)
				P_IDLE:
					if (pf_off != tx_len && pf_fill < 11'd640 && rec_n != 3'd4 && !(seg_pop && rec_n != 3'd0)) begin
						s_off  <= pf_off;
						s_len  <= next_len;
						s_left <= next_len;
						gacc   <= 56'd0;
						gcnt   <= 3'd0;
						sacc   <= 26'd0;
						pst    <= P_PT;
					end
				P_PT:                              // is the line already here?
					if (have_vld && have_line == pf_off[31:6]) pst <= P_EX;
					else pst <= P_RD;
				P_RD: begin
					rop_addr <= {pt_tx_q, pf_off[11:6]};
					rop_req  <= 1'b1;
					if (rop_done) begin
						rop_req   <= 1'b0;
						have_line <= pf_off[31:6];
						have_vld  <= 1'b1;
						pst       <= P_EX;
					end
				end
				P_EX: begin
					// one word of the line a cycle into the gatherer
					if (gtot >= 4'd4) begin
						pf_wr    <= 1'b1;
						pf_wdata <= gnew[31:0];
						gacc     <= {32'd0, gnew[55:32]};
						gcnt     <= gtot[2:0] - 3'd4;
					end else begin
						gacc <= gnew;
						gcnt <= gtot[2:0];
					end
					pf_off <= pf_off + {29'd0, ltake};
					s_left <= s_left - {8'd0, ltake};
					if (s_left == {8'd0, ltake}) pst <= P_TAIL;
					else if (lw == 4'd15) pst <= P_PT;          // next line
				end
				P_TAIL: begin
					if (gcnt != 3'd0) begin
						pf_wr    <= 1'b1;
						pf_wdata <= gacc[31:0];
					end
					pst <= P_F1;
				end
				P_F1: pst <= P_F2;                 // the last word's sum lands
				P_F2: begin
					sf1 <= {1'b0, sacc[15:0]} + {7'd0, sacc[25:16]};
					pst <= P_REC;
				end
				P_REC: begin
					case (rec_n - ((seg_pop && rec_n != 3'd0) ? 3'd1 : 3'd0))
						3'd0: rec0 <= {s_off, s_len, sf1[15:0] + {15'd0, sf1[16]}};
						3'd1: rec1 <= {s_off, s_len, sf1[15:0] + {15'd0, sf1[16]}};
						3'd2: rec2 <= {s_off, s_len, sf1[15:0] + {15'd0, sf1[16]}};
						default: rec3 <= {s_off, s_len, sf1[15:0] + {15'd0, sf1[16]}};
					endcase
					rec_n <= rec_n + ((seg_pop && rec_n != 3'd0) ? 3'd0 : 3'd1);
					pst <= P_IDLE;
				end
				default: pst <= P_IDLE;
			endcase
		end
	end

	wire [31:0] w_flags = {10'd0, tx_flow, rx_flow, 3'd0, flushing, pst[2:0], 2'd0, wst, tx_en, rx_en};
	assign dump = {w_flags, rx_cap, rx_acc, rx_written, woff, rx_space, tx_len, head_off, pf_off,
	               {21'd0, pf_fill}, {29'd0, rec_n}, n_wr, n_rd, {22'd0, rs_w - rs_r}, 32'd0, 32'd0, 32'd0, 32'd0};
endmodule
`default_nettype wire
