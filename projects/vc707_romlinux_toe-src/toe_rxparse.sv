// SPDX-License-Identifier: MIT
// toe_rxparse -- classify received frames against the flow table and check
// them.  A frame whose IPv4 5-tuple matches an enabled flow is "claimed": it
// never reaches Linux.  At the end of a claimed frame an event carries the
// transport header fields to the flow, with ev_ok saying that the MAC saw no
// error, and that the IP header checksum, the TCP/UDP checksum and the lengths
// were all right.
//
// The stream is LiteEth's: 32-bit words, the frame's first byte in bits 7:0.
// Every header field of interest is 16-bit aligned in it.
`default_nettype none
module toe_rxparse #(
	parameter integer NFLOWS = 4
) (
	input  wire        clk,
	input  wire        rst,

	input  wire        s_valid,    // a word (valid and ready)
	input  wire [31:0] s_data,
	input  wire  [3:0] s_be,       // with s_last: one-hot, the last byte
	input  wire        s_last,
	input  wire        s_err,      // with s_last: the MAC's error flag

	input  wire [NFLOWS-1:0]    cfg_en,
	input  wire [NFLOWS-1:0]    cfg_udp,
	input  wire [NFLOWS*32-1:0] cfg_rem_ip,
	input  wire [NFLOWS*32-1:0] cfg_loc_ip,
	input  wire [NFLOWS*16-1:0] cfg_rem_port,
	input  wire [NFLOWS*16-1:0] cfg_loc_port,

	output reg                  claimed,   // valid from word 12 to the frame's end
	output reg                  ev_valid,
	output reg                  ev_ok,
	output reg  [NFLOWS-1:0]    ev_hit,
	output reg  [31:0]          ev_f0,     // TCP seq
	output reg  [31:0]          ev_f1,     // TCP ack              / iperf seconds
	output reg  [31:0]          ev_f2,     // TCP off,flags,window / iperf microseconds
	output reg  [31:0]          ev_f3,     //                        iperf packet count
	output reg  [10:0]          ev_plen,   // payload bytes

	// TCP payload of frames for the flows in cap_mask, as 32-bit words in
	// stream order (first byte in bits 7:0), for toe_dma
	input  wire [NFLOWS-1:0]    cap_mask,
	output reg                  px_valid,
	output reg  [31:0]          px_data,
	output reg  [2:0]           px_nb      // bytes in the word, 1..4
);
	wire [15:0] h0 = {s_data[7:0],   s_data[15:8]};     // bytes 4w, 4w+1
	wire [15:0] h1 = {s_data[23:16], s_data[31:24]};    // bytes 4w+2, 4w+3

	reg  [9:0] w;                 // word index
	reg        ipv4, ihl_ok, frag_ok, is_udp, is_tcp;
	reg [15:0] tl;
	reg [31:0] sip, dip;
	reg [15:0] sport, dport;
	reg [31:0] f0, f1, f2, f3;
	reg [19:0] acc_ip;
	reg [25:0] acc_l4;
	reg [15:0] rem;               // bytes of the IP datagram from this word on
	reg [NFLOWS-1:0] hit;
	reg        w9_seen, hit_seen;

	wire        tl_ok  = (tl[15:11] == 5'd0) && (tl[10:0] >= 11'd28);
	wire [15:0] l4len  = tl - 16'd20;
	wire [11:0] ip_end = tl[11:0] + 12'd14;

	// the datagram ends inside this word: bytes past its length are not summed
	wire [15:0] h0m = {(rem != 16'd0) ? s_data[7:0]   : 8'h00, (rem > 16'd1) ? s_data[15:8]  : 8'h00};
	wire [15:0] h1m = {(rem > 16'd2)  ? s_data[23:16] : 8'h00, (rem > 16'd3) ? s_data[31:24] : 8'h00};

	wire [NFLOWS-1:0] hit_c;
	genvar g;
	generate
		for (g = 0; g < NFLOWS; g = g + 1) begin : g_hit
			assign hit_c[g] = cfg_en[g]
				&& (cfg_udp[g] ? is_udp : is_tcp)
				&& (sip   == cfg_rem_ip[g*32 +: 32])
				&& (dip   == cfg_loc_ip[g*32 +: 32])
				&& (sport == cfg_rem_port[g*16 +: 16])
				&& (dport == cfg_loc_port[g*16 +: 16]);
		end
	endgenerate

	// end-of-frame pipeline
	reg        e1, e2, e3;
	reg        ok0;
	reg [11:0] rlen;              // bytes received
	reg [16:0] s_ip1, s_l41;
	reg [15:0] s_ip2, s_l42;
	reg [15:0] hdr4;
	reg [15:0] plen_c;
	reg        len_ok;
	wire [2:0] nb = s_be[3] ? 3'd4 : s_be[2] ? 3'd3 : s_be[1] ? 3'd2 : 3'd1;

	// Payload capture.  The TCP header starts at byte 34 and is a multiple of
	// four bytes, so the payload always starts in the upper half of a word:
	// a payload word is that half and the lower half of the next.
	reg  [9:0] pstart;            // the word the payload starts in
	reg [15:0] prem;              // payload bytes still to come
	reg [15:0] plo;               // the half carried to the next word
	reg  [1:0] plo_n;             // its bytes
	reg        cap;
	wire [1:0] pa = (prem >= 16'd2) ? 2'd2 : prem[1:0];                    // from the lower half
	wire [15:0] prem_a = prem - {14'd0, pa};
	wire [1:0] pb = (prem_a >= 16'd2) ? 2'd2 : prem_a[1:0];                // from the upper half
	wire [15:0] lo_m = {(pa == 2'd2) ? s_data[15:8] : 8'h00, (pa != 2'd0) ? s_data[7:0] : 8'h00};
	wire [15:0] hi_m = {(pb == 2'd2) ? s_data[31:24] : 8'h00, (pb != 2'd0) ? s_data[23:16] : 8'h00};
	wire [1:0] pb0 = (prem >= 16'd2) ? 2'd2 : prem[1:0];
	wire [15:0] hi0 = {(pb0 == 2'd2) ? s_data[31:24] : 8'h00, (pb0 != 2'd0) ? s_data[23:16] : 8'h00};

	always @(posedge clk) begin
		px_valid <= 1'b0;
		if (rst) begin
			cap <= 1'b0; plo_n <= 2'd0;
		end else if (s_valid) begin
			if (w == 10'd0) begin
				cap   <= 1'b0;
				plo_n <= 2'd0;
			end
			if (w == 10'd11) begin
				pstart <= 10'd8 + {6'd0, s_data[23:20]};
				prem   <= l4len - {10'd0, s_data[23:20], 2'b00};
			end
			if (w == 10'd12) cap <= claimed && is_tcp && ((hit & cap_mask) != {NFLOWS{1'b0}});
			if ((cap || w == 10'd12) && w >= 10'd12) begin
				if (w == pstart) begin
					if (w != 10'd12 || (claimed && is_tcp && ((hit & cap_mask) != {NFLOWS{1'b0}}))) begin
						plo   <= hi0;
						plo_n <= pb0;
						prem  <= prem - {14'd0, pb0};
					end
				end else if (w > pstart && cap) begin
					if (plo_n != 2'd0) begin
						px_valid <= 1'b1;
						px_data  <= {lo_m, plo};
						px_nb    <= {1'b0, plo_n} + {1'b0, pa};
					end
					plo   <= hi_m;
					plo_n <= pb;
					prem  <= prem_a - {14'd0, pb};
				end
			end
		end else if (cap && plo_n != 2'd0 && prem == 16'd0) begin
			// the payload ended in an upper half: its last, short word
			px_valid <= 1'b1;
			px_data  <= {16'd0, plo};
			px_nb    <= {1'b0, plo_n};
			plo_n    <= 2'd0;
		end
	end

	always @(posedge clk) begin
		ev_valid <= 1'b0;
		e1 <= 1'b0; e2 <= e1; e3 <= e2;
		w9_seen <= 1'b0; hit_seen <= w9_seen;
		if (rst) begin
			w <= 10'd0; claimed <= 1'b0; hit <= {NFLOWS{1'b0}};
			e1 <= 1'b0; e2 <= 1'b0; w9_seen <= 1'b0; hit_seen <= 1'b0;
		end else begin
			if (w9_seen)  hit <= hit_c;
			if (hit_seen) claimed <= (|hit) && ipv4 && ihl_ok && frag_ok && tl_ok;

			if (s_valid) begin
				if (w != 10'd1023) w <= w + 10'd1;
				case (w)
					10'd0: begin
						claimed <= 1'b0;
						hit     <= {NFLOWS{1'b0}};
						ipv4 <= 1'b0; ihl_ok <= 1'b0; frag_ok <= 1'b0;
						is_udp <= 1'b0; is_tcp <= 1'b0;
						tl <= 16'd0;
					end
					10'd3: begin
						ipv4   <= (h0 == 16'h0800);
						ihl_ok <= (s_data[23:16] == 8'h45);
						acc_ip <= {4'd0, h1};
					end
					10'd4: begin
						tl     <= h0;
						acc_ip <= acc_ip + {4'd0, h0} + {4'd0, h1};
					end
					10'd5: begin
						frag_ok <= (h0[13:0] == 14'd0);
						is_tcp  <= (s_data[31:24] == 8'd6);
						is_udp  <= (s_data[31:24] == 8'd17);
						acc_ip  <= acc_ip + {4'd0, h0} + {4'd0, h1};
						// the pseudo-header's protocol and length
						acc_l4  <= {18'd0, s_data[31:24]} + {10'd0, l4len};
						rem     <= tl - 16'd10;        // bytes from byte 24 on
					end
					10'd6: begin
						sip[31:16] <= h1;
						acc_ip <= acc_ip + {4'd0, h0} + {4'd0, h1};
						acc_l4 <= acc_l4 + {10'd0, h1m};
					end
					10'd7: begin
						sip[15:0]  <= h0;
						dip[31:16] <= h1;
						acc_ip <= acc_ip + {4'd0, h0} + {4'd0, h1};
					end
					10'd8: begin
						dip[15:0] <= h0;
						sport     <= h1;
						acc_ip <= acc_ip + {4'd0, h0};
					end
					10'd9: begin
						dport     <= h0;
						f0[31:16] <= h1;
						w9_seen   <= 1'b1;
					end
					10'd10: begin f0[15:0] <= h0; f1[31:16] <= h1; end
					10'd11: begin f1[15:0] <= h0; f2[31:16] <= h1; end
					10'd12: begin f2[15:0] <= h0; f3[31:16] <= h1; end
					10'd13: begin f3[15:0] <= h0; end
					default: ;
				endcase
				if (w >= 10'd7) acc_l4 <= acc_l4 + {10'd0, h0m} + {10'd0, h1m};
				if (w >= 10'd6) rem <= (rem > 16'd4) ? rem - 16'd4 : 16'd0;

				if (s_last) begin
					w    <= 10'd0;
					e1   <= 1'b1;
					ok0  <= !s_err && ipv4 && ihl_ok && frag_ok && tl_ok;
					rlen <= {w, 2'b00} + {9'd0, nb};
				end
			end

			if (e1) begin
				s_ip1  <= {1'b0, acc_ip[15:0]} + {13'd0, acc_ip[19:16]};
				s_l41  <= {1'b0, acc_l4[15:0]} + {7'd0, acc_l4[25:16]};
				hdr4   <= is_udp ? 16'd8 : {10'd0, f2[31:28], 2'b00};
				len_ok <= (rlen >= ip_end);
			end
			if (e2) begin
				s_ip2  <= s_ip1[15:0] + {15'd0, s_ip1[16]};
				s_l42  <= s_l41[15:0] + {15'd0, s_l41[16]};
				plen_c <= l4len - hdr4;
				len_ok <= len_ok && (is_udp ? (l4len >= 16'd20) && (f0[31:16] == l4len)
				                            : (f2[31:28] >= 4'd5) && (l4len >= hdr4));
			end
			if (e3) begin
				ev_valid <= |hit;
				ev_hit   <= hit;
				ev_ok    <= ok0 && len_ok && (s_ip2 == 16'hFFFF)
				            && ((s_l42 == 16'hFFFF) || (is_udp && f0[15:0] == 16'h0000));
				ev_f0    <= f0;
				ev_f1    <= f1;
				ev_f2    <= f2;
				ev_f3    <= f3;
				ev_plen  <= plen_c[10:0];
			end
		end
	end
endmodule
`default_nettype wire
