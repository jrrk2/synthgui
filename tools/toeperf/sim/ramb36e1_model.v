// SPDX-License-Identifier: MIT
// behavioural RAMB36E1 for toe_cosim: 36-bit true dual port, no output register
module RAMB36E1 #(parameter RAM_MODE = "TDP", WRITE_MODE_A = "READ_FIRST", WRITE_MODE_B = "READ_FIRST",
    parameter integer READ_WIDTH_A = 36, WRITE_WIDTH_A = 36, READ_WIDTH_B = 36, WRITE_WIDTH_B = 0, DOA_REG = 0, DOB_REG = 0) (
    input CLKARDCLK, CLKBWRCLK, ENARDEN, ENBWREN, REGCEAREGCE, REGCEB, RSTRAMARSTRAM, RSTRAMB, RSTREGARSTREG, RSTREGB,
    input [3:0] WEA, input [7:0] WEBWE, input [15:0] ADDRARDADDR, ADDRBWRADDR,
    input [31:0] DIADI, DIBDI, input [3:0] DIPADIP, DIPBDIP,
    output reg [31:0] DOADO, DOBDO, output reg [3:0] DOPADOP, DOPBDOP);
    reg [35:0] mem [0:1023];
    wire [9:0] aa = ADDRARDADDR[14:5], ab = ADDRBWRADDR[14:5];
    integer i;
    always @(posedge CLKARDCLK) if (ENARDEN) begin
        {DOPADOP, DOADO} <= mem[aa];
        for (i = 0; i < 4; i = i + 1) if (WEA[i]) begin mem[aa][8*i +: 8] <= DIADI[8*i +: 8]; mem[aa][32+i] <= DIPADIP[i]; end
    end
    always @(posedge CLKBWRCLK) if (ENBWREN) {DOPBDOP, DOBDO} <= mem[ab];
endmodule
