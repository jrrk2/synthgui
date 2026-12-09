// SPDX-License-Identifier: MIT
// toe_ddr_arb -- shares LiteDRAM's one native port between the SoC's
// wishbone bridge (the CPU, through the L2 cache) and the engine's DMA master.
//
// Both masters do one operation at a time: a command, then its write data or
// its read data.  The port is parked on the bridge, whose path stays
// combinational.  When both want it they alternate, an operation each, and the
// owner changes only when nothing is outstanding.
`default_nettype none
module toe_ddr_arb (
	input  wire         clk,
	input  wire         rst,

	// the wishbone bridge
	input  wire         b_cmd_valid,
	output wire         b_cmd_ready,
	input  wire         b_cmd_we,
	input  wire  [23:0] b_cmd_addr,
	input  wire         b_wdata_valid,
	output wire         b_wdata_ready,
	input  wire [511:0] b_wdata_data,
	input  wire  [63:0] b_wdata_we,
	output wire         b_rdata_valid,

	// the DMA master
	input  wire         d_req,
	input  wire         d_cmd_valid,
	output wire         d_cmd_ready,
	input  wire         d_cmd_we,
	input  wire  [23:0] d_cmd_addr,
	input  wire         d_wdata_valid,
	output wire         d_wdata_ready,
	input  wire [511:0] d_wdata_data,
	input  wire  [63:0] d_wdata_we,
	output wire         d_rdata_valid,

	// LiteDRAM's port (read data goes to both masters directly)
	output wire         p_cmd_valid,
	input  wire         p_cmd_ready,
	output wire         p_cmd_we,
	output wire  [23:0] p_cmd_addr,
	output wire         p_wdata_valid,
	input  wire         p_wdata_ready,
	output wire [511:0] p_wdata_data,
	output wire  [63:0] p_wdata_we,
	input  wire         p_rdata_valid
);
	reg owner;                 // 1: the DMA master
	reg b_out, b_out_we;       // an operation of the bridge's is outstanding
	reg d_out, d_out_we;
	reg served;                // the owner has had a command accepted since it got the port

	// Hold a master's next command back when it is the other one's turn.  A
	// master that wants the port keeps it for one operation at least, or the
	// two would hand it back and forth without either using it.
	wire to_dma    = !owner && d_req && !b_out && (served || !b_cmd_valid);
	wire to_bridge = owner && !d_out && ((b_cmd_valid && served) || !d_req);

	assign p_cmd_valid   = owner ? (d_cmd_valid && !to_bridge) : (b_cmd_valid && !to_dma);
	assign p_cmd_we      = owner ? d_cmd_we      : b_cmd_we;
	assign p_cmd_addr    = owner ? d_cmd_addr    : b_cmd_addr;
	assign p_wdata_valid = owner ? d_wdata_valid : b_wdata_valid;
	assign p_wdata_data  = owner ? d_wdata_data  : b_wdata_data;
	assign p_wdata_we    = owner ? d_wdata_we    : b_wdata_we;

	assign b_cmd_ready   = !owner && !to_dma && p_cmd_ready;
	assign b_wdata_ready = !owner && p_wdata_ready;
	assign b_rdata_valid = !owner && p_rdata_valid;
	assign d_cmd_ready   = owner && !to_bridge && p_cmd_ready;
	assign d_wdata_ready = owner && p_wdata_ready;
	assign d_rdata_valid = owner && p_rdata_valid;

	always @(posedge clk) begin
		if (rst) begin
			owner <= 1'b0; b_out <= 1'b0; d_out <= 1'b0; served <= 1'b0;
		end else begin
			if (b_cmd_valid && b_cmd_ready) begin
				b_out    <= 1'b1;
				b_out_we <= b_cmd_we;
			end else if (b_out && (b_out_we ? (b_wdata_valid && b_wdata_ready) : b_rdata_valid)) begin
				b_out <= 1'b0;
			end
			if (d_cmd_valid && d_cmd_ready) begin
				d_out    <= 1'b1;
				d_out_we <= d_cmd_we;
			end else if (d_out && (d_out_we ? (d_wdata_valid && d_wdata_ready) : d_rdata_valid)) begin
				d_out <= 1'b0;
			end
			if (to_dma) begin
				owner <= 1'b1; served <= 1'b0;
			end else if (to_bridge) begin
				owner <= 1'b0; served <= 1'b0;
			end else if (p_cmd_valid && p_cmd_ready) begin
				served <= 1'b1;
			end
		end
	end
endmodule
`default_nettype wire
