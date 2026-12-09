// SPDX-License-Identifier: MIT
// toe_txgen -- builds the engine's datagrams: IPv4 and TCP or UDP headers from
// the granted flow's fields behind an Ethernet header, and a payload of zeros.
// The MAC adds padding, FCS, preamble and the inter-frame gap.
//
// The payload being zeros is what lets the TCP checksum be finished before the
// header is sent: it covers the pseudo-header and the header only.  UDP is sent
// with checksum 0 (none), which IPv4 allows.  A flow bound to the DMA master
// sends real data instead: toe_dma has the segment's words and their sum ready
// before the flow may ask.  Flows that have something to send
// take turns (round robin); Linux's own frames go first.
`default_nettype none
module toe_txgen #(
	parameter integer NFLOWS = 4,
	parameter integer HDR_W  = 284
) (
	input  wire        clk,
	input  wire        rst,

	input  wire [NFLOWS-1:0]       req,
	output wire [NFLOWS-1:0]       grant,
	input  wire [NFLOWS*HDR_W-1:0] hdrs,
	input  wire [47:0] local_mac,
	input  wire [31:0] sec,
	input  wire [31:0] usec,

	// payload from memory (toe_dma), for the flows in dma_mask
	input  wire [NFLOWS-1:0] dma_mask,
	input  wire [15:0] seg_sum,
	output wire        seg_pop,
	output wire        seg_busy,
	input  wire [31:0] pw_data,
	output wire        pw_pop,

	input  wire        lnx_busy,
	output wire        busy,
	output reg         m_valid,
	input  wire        m_ready,
	output reg  [31:0] m_data,
	output reg   [3:0] m_be,
	output reg         m_last
);
	// the granted flow's fields; the layout is toe_flow's tx_hdr
	reg [HDR_W-1:0] h;
	wire [47:0] h_dmac  = h[283:236];
	wire [31:0] h_sip   = h[235:204];
	wire [31:0] h_dip   = h[203:172];
	wire [15:0] h_sport = h[171:156];
	wire [15:0] h_dport = h[155:140];
	wire [31:0] h_seq   = h[139:108];   // UDP: iperf packet count
	wire [31:0] h_ack   = h[107:76];
	wire  [7:0] h_flags = h[75:68];
	wire [15:0] h_wnd   = h[67:52];
	wire [10:0] h_len   = h[51:41];
	wire        h_udp   = h[40];
	wire [15:0] h_ipb   = h[39:24];
	wire [15:0] h_l4b   = h[23:8];

	localparam [1:0] S_IDLE = 2'd0, S_PREP = 2'd1, S_SEND = 2'd2;
	reg  [1:0] st;
	reg  [3:0] cnt;
	reg [NFLOWS-1:0] last;       // one-hot: the flow granted last
	assign busy = (st != S_IDLE);

	// round robin: the first requesting flow after the last one granted
	wire [NFLOWS-1:0] above  = ~(last | (last - 1'b1));
	wire [NFLOWS-1:0] req_hi = req & above;
	wire [NFLOWS-1:0] pick   = (req_hi != {NFLOWS{1'b0}}) ? (req_hi & (~req_hi + 1'b1)) : (req & (~req + 1'b1));
	wire can_grant = (st == S_IDLE) && !lnx_busy;
	assign grant = can_grant ? pick : {NFLOWS{1'b0}};

	reg [HDR_W-1:0] h_mux;
	integer k;
	always @* begin
		h_mux = {HDR_W{1'b0}};
		for (k = 0; k < NFLOWS; k = k + 1)
			if (pick[k]) h_mux = hdrs[k*HDR_W +: HDR_W];
	end

	reg [15:0] ipid;
	reg [15:0] totlen, l4len;
	reg [11:0] flen;             // frame bytes
	reg  [9:0] nw_m1;            // words - 1
	reg [19:0] acc, ipacc;
	reg [16:0] f1, ipf1;
	reg [15:0] csum, ipcsum;
	reg [31:0] t_sec, t_usec;
	reg [15:0] term;
	reg        is_dma;
	reg [15:0] psum, carry;
	reg  [9:0] npw;              // payload words
	reg  [9:0] widx;

	always @* begin
		case (cnt)
			4'd1: term = l4len;
			4'd2: term = h_seq[31:16];
			4'd3: term = h_seq[15:0];
			4'd4: term = h_ack[31:16];
			4'd5: term = h_ack[15:0];
			4'd6: term = {8'h50, h_flags};
			4'd7: term = h_wnd;
			4'd8: term = is_dma ? psum : 16'd0;
			default: term = 16'd0;
		endcase
	end

	// The header as 16-bit fields in network order; word n carries fields 2n
	// and 2n+1, first byte in bits 7:0.
	wire [15:0] udplen = {5'd0, h_len} + 16'd8;
	reg  [15:0] ha, hb;
	wire  [9:0] wsel = (m_valid && m_ready) ? widx + 10'd1 : widx;
	always @* begin
		ha = 16'd0; hb = 16'd0;
		case (wsel)
			10'd0:  begin ha = h_dmac[47:32];    hb = h_dmac[31:16]; end
			10'd1:  begin ha = h_dmac[15:0];     hb = local_mac[47:32]; end
			10'd2:  begin ha = local_mac[31:16]; hb = local_mac[15:0]; end
			10'd3:  begin ha = 16'h0800;         hb = 16'h4500; end
			10'd4:  begin ha = totlen;           hb = ipid; end
			10'd5:  begin ha = 16'h4000;         hb = {8'h40, h_udp ? 8'd17 : 8'd6}; end
			10'd6:  begin ha = ipcsum;           hb = h_sip[31:16]; end
			10'd7:  begin ha = h_sip[15:0];      hb = h_dip[31:16]; end
			10'd8:  begin ha = h_dip[15:0];      hb = h_sport; end
			10'd9:  begin ha = h_dport;          hb = h_udp ? udplen : h_seq[31:16]; end
			10'd10: begin ha = h_udp ? 16'd0 : h_seq[15:0];
			              hb = h_udp ? t_sec[31:16] : h_ack[31:16]; end
			10'd11: begin ha = h_udp ? t_sec[15:0] : h_ack[15:0];
			              hb = h_udp ? t_usec[31:16] : {8'h50, h_flags}; end
			10'd12: begin ha = h_udp ? t_usec[15:0] : h_wnd;
			              hb = h_udp ? h_seq[31:16] : csum; end
			10'd13: begin ha = h_udp ? h_seq[15:0] : 16'd0; hb = 16'd0; end
			default: ;
		endcase
	end
	// a word of a DMA segment's payload region: the stream is two bytes out of
	// step with the frame's words, so half of each payload word is carried
	wire        in_pl   = is_dma && (wsel >= 10'd13);
	wire        pl_have = (wsel - 10'd13) < npw;
	wire [31:0] dword   = {pl_have ? pw_data[15:0] : 16'd0, (wsel == 10'd13) ? 16'd0 : carry};
	wire [31:0] word    = in_pl ? dword : {hb[7:0], hb[15:8], ha[7:0], ha[15:8]};
	wire        load    = (st == S_PREP && cnt == 4'd12) || (st == S_SEND && m_ready && !m_last);
	assign pw_pop   = load && in_pl && pl_have;
	assign seg_pop  = (st == S_IDLE) && ((grant & dma_mask) != {NFLOWS{1'b0}}) && (h_mux[51:41] != 11'd0) && !h_mux[40];
	assign seg_busy = is_dma && (st != S_IDLE);

	always @(posedge clk) begin
		if (rst) begin
			st <= S_IDLE; cnt <= 4'd0; last <= {1'b1, {(NFLOWS-1){1'b0}}};
			ipid <= 16'd0; m_valid <= 1'b0; m_last <= 1'b0; widx <= 10'd0;
		end else begin
			case (st)
				S_IDLE:
					if (grant != {NFLOWS{1'b0}}) begin
						h      <= h_mux;
						is_dma <= seg_pop;
						psum   <= seg_sum;
						npw    <= {1'b0, h_mux[51:43]} + {9'd0, (h_mux[42:41] != 2'd0)};
						last   <= grant;
						t_sec  <= sec;
						t_usec <= usec;
						st     <= S_PREP;
						cnt    <= 4'd0;
					end
				S_PREP: begin
					// the checksums, one term a cycle
					cnt <= cnt + 4'd1;
					if (cnt == 4'd0) begin
						l4len  <= (h_udp ? 16'd8 : 16'd20) + {5'd0, h_len};
						totlen <= (h_udp ? 16'd28 : 16'd40) + {5'd0, h_len};
						acc    <= {4'd0, h_l4b};
						ipacc  <= {4'd0, h_ipb};
					end else begin
						acc <= acc + {4'd0, term};
						if (cnt == 4'd1) ipacc <= ipacc + {4'd0, totlen};
						if (cnt == 4'd2) ipacc <= ipacc + {4'd0, ipid};
					end
					if (cnt == 4'd1)  flen   <= totlen[11:0] + 12'd14;
					if (cnt == 4'd2)  nw_m1  <= flen[11:2] - {9'd0, (flen[1:0] == 2'd0)};
					if (cnt == 4'd3)  ipf1   <= {1'b0, ipacc[15:0]} + {13'd0, ipacc[19:16]};
					if (cnt == 4'd4)  ipcsum <= ~(ipf1[15:0] + {15'd0, ipf1[16]});
					if (cnt == 4'd9)  f1     <= {1'b0, acc[15:0]} + {13'd0, acc[19:16]};
					if (cnt == 4'd10) csum   <= ~(f1[15:0] + {15'd0, f1[16]});
					if (cnt == 4'd11) widx   <= 10'd0;
					if (cnt == 4'd12) begin
						st      <= S_SEND;
						m_valid <= 1'b1;
						m_data  <= word;
						m_last  <= 1'b0;
						m_be    <= 4'b0000;
					end
				end
				S_SEND:
					if (m_ready) begin
						if (pw_pop) carry <= pw_data[31:16];
						widx   <= widx + 10'd1;
						m_data <= word;
						if (widx + 10'd1 == nw_m1) begin
							m_last <= 1'b1;
							case (flen[1:0])
								2'd1: m_be <= 4'b0001;
								2'd2: m_be <= 4'b0010;
								2'd3: m_be <= 4'b0100;
								default: m_be <= 4'b1000;
							endcase
						end
						if (m_last) begin
							m_valid <= 1'b0;
							m_last  <= 1'b0;
							st      <= S_IDLE;
							ipid    <= ipid + 16'd1;
						end
					end
				default: st <= S_IDLE;
			endcase
		end
	end
endmodule
`default_nettype wire
