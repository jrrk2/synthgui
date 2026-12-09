// SPDX-License-Identifier: MIT
// toe_flow -- one offloaded flow: an established TCP connection taken over from
// Linux, or a UDP stream in iperf3's format.
//
// TCP.  Linux does the handshake; the control program then reads the sequence
// numbers out of the socket (TCP_REPAIR) and loads them here.  From then on:
//   receive   in-order segments advance rcv_nxt and are counted, anything else
//             is answered with a duplicate ACK; the data itself is discarded
//   transmit  while tx_en, full segments of zeros inside min(peer window, cwnd);
//             three duplicate ACKs or the retransmission timer go back to
//             snd_una (no data is stored, so retransmission needs no buffer)
//   close     the peer's FIN is acknowledged and answered with FIN once
//             transmission has stopped and everything sent is acknowledged
// Timestamps and SACK are not spoken; the program turns them off in Linux
// before the connection is made, and the peer's options are skipped.
//
// UDP.  Received datagrams are counted and their iperf3 header (seconds,
// microseconds, packet count) gives loss, reordering and RFC 1889 jitter as
// iperf3 computes them.  Transmission is at a programmed rate.
//
// Registers (write only; the state is read through toe_reply):
//   00 CTRL     0 enable   1 UDP   2 transmit enable   3 close (send FIN first)
//               4 hold: claim the flow's frames and drop them, send nothing
//               (while Linux's side of a connection drains before takeover)
//   01 CMD      0 load: take ISS/IRS, clear the state and the counters
//   02 REM_IP   03 LOC_IP   04 PORTS remote[31:16] local[15:0]
//   05 REM_MAC[47:32]   06 REM_MAC[31:0]
//   07 ISS      08 IRS
//   09 SEG      mss or datagram payload [10:0], peer's window shift [19:16],
//               our window shift [23:20] (used with the DMA receive buffer)
//   0A SND_WND  the peer's window in bytes at takeover
//   0B CSUM     IP header partial sum [31:16], pseudo-header and ports [15:0]
//   0C RATE     UDP bytes per microsecond, 16.16; all ones is unlimited
//   0D RCV_WND  the 16-bit window to advertise
//   0E RTO      retransmission timeout, microseconds
//   0F CWND     initial congestion window, bytes
//   10 CWND_MAX
`default_nettype none
module toe_flow (
	input  wire        clk,
	input  wire        rst,
	input  wire        us_tick,
	input  wire [31:0] us_now,

	input  wire        wr_stb,
	input  wire  [7:0] wr_reg,
	input  wire [31:0] wr_data,

	output wire        cfg_en,
	output wire        cfg_udp,
	output wire [31:0] cfg_rem_ip,
	output wire [31:0] cfg_loc_ip,
	output wire [15:0] cfg_rem_port,
	output wire [15:0] cfg_loc_port,

	input  wire        ev_valid,   // a good frame for this flow
	input  wire [31:0] ev_f0,
	input  wire [31:0] ev_f1,
	input  wire [31:0] ev_f2,
	input  wire [31:0] ev_f3,
	input  wire [10:0] ev_plen,

	output wire        tx_req,
	input  wire        tx_grant,
	output wire [283:0] tx_hdr,

	// DMA (toe_dma), when this flow is bound to it
	input  wire        dma_rx,
	input  wire [31:0] rx_space,
	input  wire        rx_ovf,
	input  wire        rx_kick,
	output reg         rx_commit,
	output reg         rx_drop,
	input  wire        dma_tx,
	input  wire [31:0] tx_len,
	input  wire        seg_ready,
	input  wire [31:0] seg_off,
	output wire [31:0] tx_off,
	output wire        tx_off_valid,
	output wire [10:0] mss_o,

	output wire [575:0] dump
);
	// ---------------------------------------------------------------- config
	reg        en, udp, tx_en, close_req, hold;
	reg [31:0] rem_ip, loc_ip;
	reg [15:0] rem_port, loc_port;
	reg [47:0] rem_mac;
	reg [31:0] iss, irs;
	reg [10:0] mss;
	reg  [3:0] wscale, rws;
	reg [31:0] wnd_init;
	reg [15:0] ipb, l4b;
	reg [31:0] rate;
	reg [15:0] rwnd16;
	reg [31:0] rto_us;
	reg [31:0] cwnd_init, cwnd_max;
	reg        load;

	assign cfg_en = en;
	assign cfg_udp = udp;
	assign cfg_rem_ip = rem_ip;
	assign cfg_loc_ip = loc_ip;
	assign cfg_rem_port = rem_port;
	assign cfg_loc_port = loc_port;

	always @(posedge clk) begin
		load <= 1'b0;
		if (rst) begin
			en <= 1'b0; udp <= 1'b0; tx_en <= 1'b0; close_req <= 1'b0; hold <= 1'b0;
			mss <= 11'd1460; wscale <= 4'd0; rws <= 4'd0; rate <= 32'd0; rwnd16 <= 16'hFFFF;
			rto_us <= 32'd200000; cwnd_init <= 32'd14600; cwnd_max <= 32'h00400000;
		end else if (wr_stb) begin
			case (wr_reg)
				8'h00: begin en <= wr_data[0]; udp <= wr_data[1]; tx_en <= wr_data[2]; close_req <= wr_data[3]; hold <= wr_data[4]; end
				8'h01: load <= wr_data[0];
				8'h02: rem_ip <= wr_data;
				8'h03: loc_ip <= wr_data;
				8'h04: begin rem_port <= wr_data[31:16]; loc_port <= wr_data[15:0]; end
				8'h05: rem_mac[47:32] <= wr_data[15:0];
				8'h06: rem_mac[31:0]  <= wr_data;
				8'h07: iss <= wr_data;
				8'h08: irs <= wr_data;
				8'h09: begin mss <= wr_data[10:0]; wscale <= wr_data[19:16]; rws <= wr_data[23:20]; end
				8'h0A: wnd_init <= wr_data;
				8'h0B: begin ipb <= wr_data[31:16]; l4b <= wr_data[15:0]; end
				8'h0C: rate <= wr_data;
				8'h0D: rwnd16 <= wr_data[15:0];
				8'h0E: rto_us <= wr_data;
				8'h0F: cwnd_init <= wr_data;
				8'h10: cwnd_max <= wr_data;
				default: ;
			endcase
		end
	end

	wire [31:0] mss32  = {21'd0, mss};
	wire [31:0] mss2   = {20'd0, mss, 1'b0};

	// ----------------------------------------------------------------- state
	reg [31:0] snd_una, snd_nxt, snd_max, rcv_nxt;
	reg [31:0] snd_wnd, cwnd, ssthresh, cwnd_acc;
	reg  [2:0] dupacks;
	reg        ack_pending, fin_rcvd, fin_sent, fin_acked, rst_rcvd, probe_pend;
	reg [31:0] recover;          // NewReno: no second fast retransmit below this
	reg        in_rec;
	reg [31:0] rto_cnt;
	reg  [2:0] rto_shift;
	reg [31:0] rx_pkts, tx_pkts, rtx_segs, ooo, fast_rtx, rto_events;
	// UDP
	reg [31:0] maxp, lost, jit16, pcnt_tx;
	reg [31:0] prev_arr, prev_sec, prev_usec;
	reg        first;
	reg [31:0] tokens;
	reg        tick_pend;

	// 64-bit byte counters, the carry taken a cycle later
	reg [31:0] rxb_lo, rxb_hi, txb_lo, txb_hi;
	reg        rxb_c, txb_c;
	reg        rxb_add, txb_add;
	reg [31:0] rxb_inc, txb_inc;
	wire [32:0] rxb_sum = {1'b0, rxb_lo} + {1'b0, rxb_inc};
	wire [32:0] txb_sum = {1'b0, txb_lo} + {1'b0, txb_inc};

	// --------------------------------------------- transmit decision pipeline
	// Every term is a register and the result is used only when nothing has
	// changed for a few cycles (settle), so each stage is one adder or compare.
	reg [31:0] p_flight, p_weff, p_need, p_nxt, snd_max_p1, snd_max_m1, pcnt_p1;
	reg        p_can, p_adv, at_max, all_acked, tok_ok, rto_hit;
	reg [31:0] p_off, p_remain;
	reg [10:0] p_slen;
	reg        p_dok;
	reg [15:0] p_rwnd;
	wire [31:0] rx_space_sh = rx_space >> rws;
	wire [31:0] p_slen32 = {21'd0, p_slen};
	reg [31:0] rto_cur;
	wire [31:0] p_gap = snd_max - p_nxt;
	always @(posedge clk) begin
		p_flight   <= snd_nxt - snd_una;
		p_weff     <= (snd_wnd < cwnd) ? snd_wnd : cwnd;
		p_off      <= snd_nxt - iss;
		p_remain   <= tx_len - p_off;
		p_slen     <= (dma_tx && p_remain < mss32) ? p_remain[10:0] : mss;
		p_dok      <= !dma_tx || (p_remain != 32'd0 && seg_ready && seg_off == p_off);
		p_rwnd     <= (rx_space_sh > {16'd0, rwnd16}) ? rwnd16 : rx_space_sh[15:0];
		p_need     <= p_flight + p_slen32;
		p_can      <= (p_need <= p_weff);
		p_nxt      <= snd_nxt + p_slen32;
		p_adv      <= p_gap[31];
		at_max     <= (snd_nxt == snd_max);
		all_acked  <= (snd_una == snd_max);
		snd_max_p1 <= snd_max + 32'd1;
		snd_max_m1 <= snd_max - 32'd1;
		pcnt_p1    <= pcnt_tx + 32'd1;
		tok_ok     <= (rate == 32'hFFFFFFFF) || (tokens[31:16] >= {5'd0, mss});
		rto_cur    <= rto_us << rto_shift;
		rto_hit    <= (rto_cnt >= rto_cur);
	end

	// --------------------------------------------------------------- the FSM
	localparam [3:0] S_IDLE = 4'd0, S_E1 = 4'd1, S_E2 = 4'd2, S_E3 = 4'd3, S_E4 = 4'd4,
	                 S_T1 = 4'd5, S_T2 = 4'd6, S_U1 = 4'd7, S_U2 = 4'd8, S_U3 = 4'd9,
	                 S_U4 = 4'd10, S_U5 = 4'd11;
	reg  [3:0] st;
	reg  [2:0] settle;
	reg        e_pend;
	reg [31:0] e_f0, e_f1, e_f2, e_f3, e_arr;
	reg [10:0] e_len;
	wire [31:0] e_seq  = e_f0;
	wire [31:0] e_ack  = e_f1;
	wire        e_fin  = e_f2[16];
	wire        e_syn  = e_f2[17];
	wire        e_rstf = e_f2[18];
	wire        e_ackf = e_f2[20];
	wire [15:0] e_wnd  = e_f2[15:0];
	wire [31:0] e_len32 = {21'd0, e_len};

	reg [31:0] ack_delta, flight, nxt_delta, wnd_sc, ssth_new, rec_delta;
	reg        seq_ok, fin_ack_m, ack_new, ack_dup, nxt_behind, wnd_same, in_ss, fit;
	// UDP working registers
	reg        u_gt, u_skip;
	reg [31:0] u_gap, u_darr, u_dus, u_dsec, u_dsent, u_dd, u_abs, u_jtmp;

	wire       tcp_ok   = en && !udp && !rst_rcvd && !hold;
	wire       timer_on = tcp_ok && (!all_acked || (tx_en && !p_can && !fin_sent) || (fin_sent && !fin_acked));

	// what a grant would send
	wire sel_data  = tcp_ok && tx_en && !fin_sent && p_can && p_dok;
	wire sel_fin   = tcp_ok && !sel_data && (fin_rcvd || close_req) && !tx_en && all_acked && !fin_sent;
	wire sel_probe = !sel_data && !sel_fin && probe_pend;
	wire sel_udp   = en && udp && tx_en && tok_ok && !hold;
	wire want      = udp ? sel_udp : tcp_ok && (sel_data || sel_fin || sel_probe || ack_pending);
	wire quiet     = (st == S_IDLE) && (settle == 3'd0) && !e_pend && !ev_valid && !load && !wr_stb;
	assign tx_req  = want && quiet && en;

	wire        fin_flag = sel_fin || (fin_sent && !fin_acked);
	wire [31:0] seq_out  = udp ? pcnt_p1
	                     : sel_data ? snd_nxt
	                     : sel_probe ? snd_max_m1
	                     : fin_acked ? snd_max_p1 : snd_max;
	wire  [7:0] flags_out = {3'b000, 1'b1, sel_data, 2'b00, fin_flag};
	wire [10:0] len_out  = udp ? mss : sel_data ? p_slen : 11'd0;
	assign tx_off       = p_off;
	assign tx_off_valid = quiet;
	assign mss_o        = mss;
	assign tx_hdr = {rem_mac, loc_ip, rem_ip, loc_port, rem_port, seq_out, rcv_nxt,
	                 flags_out, dma_rx ? p_rwnd : rwnd16, len_out, udp, ipb, l4b, 8'd0};

	always @(posedge clk) begin
		rxb_add <= 1'b0;
		txb_add <= 1'b0;
		if (rxb_add) begin rxb_lo <= rxb_sum[31:0]; rxb_c <= rxb_sum[32]; end
		else if (rxb_c) begin rxb_hi <= rxb_hi + 32'd1; rxb_c <= 1'b0; end
		if (txb_add) begin txb_lo <= txb_sum[31:0]; txb_c <= txb_sum[32]; end
		else if (txb_c) begin txb_hi <= txb_hi + 32'd1; txb_c <= 1'b0; end

		if (settle != 3'd0) settle <= settle - 3'd1;
		rx_commit <= 1'b0;
		rx_drop   <= 1'b0;
		if (rx_kick) begin                       // the buffer was emptied: say so,
			ack_pending <= 1'b1;                 // once the new window has been worked out
			settle      <= 3'd7;
		end

		// the retransmission and persist timer
		if (!timer_on) rto_cnt <= 32'd0;
		else if (us_tick) rto_cnt <= rto_cnt + 32'd1;

		// UDP rate: tokens are bytes, 16.16
		if (us_tick) tick_pend <= 1'b1;
		if (tick_pend && !(tx_grant && udp)) begin
			tick_pend <= us_tick;
			if (tokens[31:16] < 16'd4096 && rate != 32'hFFFFFFFF) tokens <= tokens + rate;
		end

		if (ev_valid && hold) begin
			rx_drop <= dma_rx;
		end else if (ev_valid) begin
			e_pend <= 1'b1;
			e_f0 <= ev_f0; e_f1 <= ev_f1; e_f2 <= ev_f2; e_f3 <= ev_f3;
			e_len <= ev_plen;
			e_arr <= us_now;
		end

		if (tx_grant) begin
			settle  <= 3'd7;
			tx_pkts <= tx_pkts + 32'd1;
			if (udp) begin
				if (rate != 32'hFFFFFFFF) tokens <= tokens - {5'd0, mss, 16'd0};
				pcnt_tx <= pcnt_p1;
				txb_add <= 1'b1;
				txb_inc <= mss32;
			end else begin
				ack_pending <= 1'b0;
				if (sel_data) begin
					snd_nxt <= p_nxt;
					if (p_adv) snd_max <= p_nxt;
					if (!at_max) rtx_segs <= rtx_segs + 32'd1;
				end
				if (sel_fin) fin_sent <= 1'b1;
				if (sel_probe) probe_pend <= 1'b0;
			end
		end

		case (st)
			S_IDLE:
				if (e_pend && settle == 3'd0 && !tx_grant) begin
					e_pend <= 1'b0;
					st <= udp ? S_U1 : S_E1;
				end else if (rto_hit && timer_on && settle == 3'd0 && !tx_grant && !ev_valid) begin
					st <= S_T1;
				end
			// ---- TCP segment
			S_E1: begin
				ack_delta <= e_ack - snd_una;
				flight    <= snd_max - snd_una;
				nxt_delta <= snd_nxt - snd_una;
				seq_ok    <= (e_seq == rcv_nxt);
				wnd_sc    <= {16'd0, e_wnd} << wscale;
				fin_ack_m <= (e_ack == snd_max_p1);
				in_ss     <= (cwnd < ssthresh);
				rec_delta <= e_ack - recover;
				st <= S_E2;
			end
			S_E2: begin
				ack_new    <= (ack_delta != 32'd0) && (ack_delta <= flight);
				ack_dup    <= (ack_delta == 32'd0);
				nxt_behind <= (nxt_delta < ack_delta);
				wnd_same   <= (wnd_sc == snd_wnd);
				fit        <= !dma_rx || (!rx_ovf && {21'd0, e_len} <= rx_space);
				ssth_new   <= ({1'b0, flight[31:1]} < mss2) ? mss2 : {1'b0, flight[31:1]};
				st <= S_E3;
			end
			S_E3: begin
				if (dma_rx && e_len != 11'd0) begin
					if (!e_syn && !e_rstf && seq_ok && !fin_rcvd && fit) rx_commit <= 1'b1;
					else rx_drop <= 1'b1;
				end
				if (e_syn) begin
					// a retransmitted SYN: nothing to do with an established flow
				end else if (e_rstf) begin
					if (seq_ok) rst_rcvd <= 1'b1;
				end else begin
					if (e_ackf) begin
						if (ack_new) begin
							snd_una   <= e_ack;
							txb_add   <= 1'b1;
							txb_inc   <= ack_delta;
							dupacks   <= 3'd0;
							rto_cnt   <= 32'd0;
							rto_shift <= 3'd0;
							snd_wnd   <= wnd_sc;
							if (nxt_behind) snd_nxt <= e_ack;
							if (in_ss) cwnd <= cwnd + mss32;
							else cwnd_acc <= cwnd_acc + ack_delta;
							if (!rec_delta[31]) in_rec <= 1'b0;
						end else if (ack_dup && e_len == 11'd0 && !e_fin && flight != 32'd0 && wnd_same) begin
							if (dupacks != 3'd7) dupacks <= dupacks + 3'd1;
							if (dupacks == 3'd2 && !in_rec) begin
								snd_nxt  <= snd_una;
								recover  <= snd_max;
								in_rec   <= 1'b1;
								ssthresh <= ssth_new;
								cwnd     <= ssth_new;
								cwnd_acc <= 32'd0;
								fast_rtx <= fast_rtx + 32'd1;
								rto_cnt  <= 32'd0;
							end
						end else if (ack_dup) begin
							snd_wnd <= wnd_sc;
						end
						if (fin_sent && fin_ack_m) fin_acked <= 1'b1;
					end
					// a segment that carries nothing and is not where we are is a
					// keepalive or a zero-window probe: it is owed an answer
					if (e_len == 11'd0 && !e_fin && !seq_ok) ack_pending <= 1'b1;
					if (e_len != 11'd0 || e_fin) begin
						ack_pending <= 1'b1;
						if (seq_ok && !fin_rcvd && fit) begin
							rcv_nxt <= rcv_nxt + e_len32 + {31'd0, e_fin};
							rxb_add <= 1'b1;
							rxb_inc <= e_len32;
							rx_pkts <= rx_pkts + 32'd1;
							if (e_fin) fin_rcvd <= 1'b1;
						end else begin
							ooo <= ooo + 32'd1;
						end
					end
				end
				st <= S_E4;
			end
			S_E4: begin
				if (cwnd_acc >= cwnd) begin
					cwnd     <= cwnd + mss32;
					cwnd_acc <= 32'd0;
				end else if (cwnd > cwnd_max) begin
					cwnd <= cwnd_max;
				end
				settle <= 3'd7;
				st <= S_IDLE;
			end
			// ---- timer
			S_T1: begin
				flight <= snd_max - snd_una;
				st <= S_T2;
			end
			S_T2: begin
				if (flight != 32'd0) begin
					snd_nxt    <= snd_una;
					ssthresh   <= ({1'b0, flight[31:1]} < mss2) ? mss2 : {1'b0, flight[31:1]};
					cwnd       <= mss2;
					cwnd_acc   <= 32'd0;
					dupacks    <= 3'd0;
					rto_events <= rto_events + 32'd1;
					recover    <= snd_max;
					in_rec     <= 1'b1;
					if (rto_shift != 3'd4) rto_shift <= rto_shift + 3'd1;
				end else if (fin_sent) begin
					ack_pending <= 1'b1;      // send the FIN again
				end else begin
					probe_pend <= 1'b1;
				end
				rto_cnt <= 32'd0;
				settle  <= 3'd7;
				st <= S_IDLE;
			end
			// ---- UDP datagram
			S_U1: begin
				u_gt   <= (e_f3 > maxp);
				u_gap  <= e_f3 - maxp - 32'd1;
				u_darr <= e_arr - prev_arr;
				u_dus  <= e_f2 - prev_usec;
				u_dsec <= e_f1 - prev_sec;
				st <= S_U2;
			end
			S_U2: begin
				u_skip  <= first;
				u_dsent <= u_dus;
				if (u_dsec == 32'd1) u_dsent <= u_dus + 32'd1000000;
				else if (u_dsec == 32'hFFFFFFFF) u_dsent <= u_dus - 32'd1000000;
				else if (u_dsec != 32'd0) u_skip <= 1'b1;
				st <= S_U3;
			end
			S_U3: begin
				u_dd <= u_darr - u_dsent;
				st <= S_U4;
			end
			S_U4: begin
				u_abs  <= u_dd[31] ? (32'd0 - u_dd) : u_dd;
				u_jtmp <= jit16 - {4'd0, jit16[31:4]};
				st <= S_U5;
			end
			S_U5: begin
				rx_pkts <= rx_pkts + 32'd1;
				rxb_add <= 1'b1;
				rxb_inc <= e_len32;
				if (u_gt) begin
					lost <= lost + u_gap;
					maxp <= e_f3;
				end else begin
					ooo <= ooo + 32'd1;
					if (lost != 32'd0) lost <= lost - 32'd1;
				end
				if (!u_skip) jit16 <= u_jtmp + u_abs;
				prev_arr  <= e_arr;
				prev_sec  <= e_f1;
				prev_usec <= e_f2;
				first     <= 1'b0;
				st <= S_IDLE;
			end
			default: st <= S_IDLE;
		endcase

		if (rst || load) begin
			st <= S_IDLE; settle <= 3'd7; e_pend <= 1'b0;
			snd_una <= iss; snd_nxt <= iss; snd_max <= iss; rcv_nxt <= irs;
			snd_wnd <= wnd_init; cwnd <= cwnd_init; ssthresh <= 32'h7FFFFFFF; cwnd_acc <= 32'd0;
			dupacks <= 3'd0; ack_pending <= !udp; fin_rcvd <= 1'b0; fin_sent <= 1'b0;
			fin_acked <= 1'b0; rst_rcvd <= 1'b0; probe_pend <= 1'b0;
			rto_cnt <= 32'd0; rto_shift <= 3'd0; in_rec <= 1'b0; recover <= iss;
			rx_pkts <= 32'd0; tx_pkts <= 32'd0; rtx_segs <= 32'd0; ooo <= 32'd0;
			fast_rtx <= 32'd0; rto_events <= 32'd0;
			maxp <= 32'd0; lost <= 32'd0; jit16 <= 32'd0; pcnt_tx <= 32'd0;
			prev_arr <= 32'd0; prev_sec <= 32'd0; prev_usec <= 32'd0; first <= 1'b1;
			tokens <= 32'd0; tick_pend <= 1'b0;
			rxb_lo <= 32'd0; rxb_hi <= 32'd0; txb_lo <= 32'd0; txb_hi <= 32'd0;
			rxb_c <= 1'b0; txb_c <= 1'b0; rxb_add <= 1'b0; txb_add <= 1'b0;
		end
	end

	wire [31:0] w_flags = {22'd0, probe_pend, ack_pending, 1'b0, rst_rcvd, fin_acked, fin_sent,
	                       fin_rcvd, tx_en, udp, en};
	assign dump = {w_flags, snd_una, snd_nxt, snd_max, rcv_nxt, snd_wnd, cwnd,
	               rxb_hi, rxb_lo, txb_hi, txb_lo, rx_pkts, tx_pkts,
	               udp ? lost : rtx_segs, ooo, udp ? jit16 : fast_rtx,
	               udp ? maxp : rto_events, udp ? pcnt_tx : ssthresh};
endmodule
`default_nettype wire
