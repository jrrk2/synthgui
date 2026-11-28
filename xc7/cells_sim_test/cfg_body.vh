// The checks of one configuration, included into each cfg_<name> module gen_tb.py writes.
// That module declares the localparams (ABITS, TW, TP, widths, modes, IMG0/IMG1 contents),
// the stimulus regs, and the outputs dut_*L of its last (or only) instance; with CASC the
// pair is LOWER (IMG0) and UPPER (IMG1), and the UPPER's outputs cover the 64K x1 space.

localparam integer NB = 1 << ABITS;
localparam integer WIDE = TW == 32 ? 72 : 36;
localparam A_WIDE = RWA == WIDE;
localparam integer NH = CASC ? 2 : 1;
localparam integer LAT_A = DOA_REG ? 2 : 1, LAT_B = DOB_REG ? 2 : 1;

// bits a read of width rd shows: rd data bits and rd/8 parity bits of {par, data}
function [2*TW+2*TP-1:0] mask_of(input integer rd);
    integer i;
    begin
        mask_of = 0;
        for (i = 0; i < rd; i = i + 1) mask_of[i] = 1'b1;
        for (i = 0; i < rd / 8; i = i + 1) mask_of[2*TW+i] = 1'b1;
    end
endfunction
localparam [2*TW+2*TP-1:0] MA = mask_of(RDA), MB = mask_of(RDB);
localparam [TW-1:0] MDA = MA[TW-1:0];
localparam [TW-1:0] MDB = A_WIDE ? MA[2*TW-1:TW] : MB[TW-1:0];
localparam [TP-1:0] MPA = MA[2*TW +: TP];
localparam [TP-1:0] MPB = A_WIDE ? MA[2*TW+TP +: TP] : MB[2*TW +: TP];

// the expected contents, updated by every write the directed check makes
reg [NB-1:0] shd0 = IMG0, shd1 = IMG1;
reg [NB/8-1:0] shp0 = IMGP0, shp1 = IMGP1;

// word w of a port of rd data bits ({par, data})
function [2*TW+2*TP-1:0] rd_exp(input integer rd, input integer w);
    integer i, base;
    reg hi;
    begin
        rd_exp = 0;
        hi = CASC && w * rd >= NB;
        base = (w * rd) % NB;
        for (i = 0; i < rd; i = i + 1) rd_exp[i] = hi ? shd1[base+i] : shd0[base+i];
        for (i = 0; i < rd / 8; i = i + 1) rd_exp[2*TW+i] = hi ? shp1[base/8+i] : shp0[base/8+i];
    end
endfunction
// the address pins for word w of a port of wd data bits
function [15:0] addr_of(input integer wd, input integer w);
    reg [16:0] a;
    begin
        a = w * wd;
        addr_of = a[15:0];
        if (!CASC) addr_of[15] = 1'b1;  // as the mapper ties it
    end
endfunction
// write word w (wd data bits) into the shadow, byte lane k enabled by we[k] (we[0] below 8 bits)
task sh_write(input integer wd, input integer w, input [2*TW-1:0] d, input [2*TP-1:0] p, input [2*TP-1:0] we);
    integer i, base;
    reg hi;
    begin
        hi = CASC && w * wd >= NB;
        base = (w * wd) % NB;
        for (i = 0; i < wd; i = i + 1)
            if (we[wd < 8 ? 0 : i / 8]) begin
                if (hi) shd1[base+i] = d[i];
                else shd0[base+i] = d[i];
            end
        for (i = 0; i < wd / 8; i = i + 1)
            if (we[i]) begin
                if (hi) shp1[base/8+i] = p[i];
                else shp0[base/8+i] = p[i];
            end
    end
endtask
// byte enables: random lanes (at least one), the pattern repeated over the pins; all below 8 bits
function [2*TP-1:0] we_of(input integer wd, input integer npins, input [31:0] r);
    integer i, lanes;
    reg [7:0] l;
    begin
        lanes = wd < 8 ? 1 : wd / 8;
        l = r[7:0];
        if (wd < 8 || (l & ((1 << lanes) - 1)) == 0) l = 8'hff;
        we_of = 0;
        for (i = 0; i < npins; i = i + 1) we_of[i] = l[i % lanes];
    end
endfunction

wire [2*TW+2*TP-1:0] got_a = A_WIDE ? {dut_dopbL, dut_dopaL, dut_dobL, dut_doaL}
                                    : {{TP{1'b0}}, dut_dopaL, {TW{1'b0}}, dut_doaL};
wire [2*TW+2*TP-1:0] got_b = {{TP{1'b0}}, dut_dopbL, {TW{1'b0}}, dut_dobL};

task check(input [8*8-1:0] what, input integer w, input [2*TW+2*TP-1:0] got,
           input [2*TW+2*TP-1:0] exp, input [2*TW+2*TP-1:0] m);
    begin
        if (((got ^ exp) & m) != 0) begin
            errs = errs + 1;
            if (errs <= 8) $display("%m: %0s word %0d: got %h, expected %h (mask %h)", what, w, got & m, exp & m, m);
        end
    end
endtask

reg cmp = 0;
integer w, j, nwa, nwb, nwwa, nwwb, lat;
integer wl [0:63];
reg [31:0] r;
reg [2*TW+2*TP-1:0] prev, exp;
reg [2*TW-1:0] wd;
reg [2*TP-1:0] wp, we;

initial begin
    done = 0;
    errs = 0;
    wait(go);
    @(negedge clk);
    // --- 0: before any enabled edge the outputs are INIT_A / INIT_B
    if (RDA != 0)
        check("init A", 0, got_a, A_WIDE ? {INIT_B[TW +: TP], INIT_A[TW +: TP], INIT_B[TW-1:0], INIT_A[TW-1:0]}
                                         : {{TP{1'b0}}, INIT_A[RDA +: TP], {TW{1'b0}}, INIT_A[TW-1:0]}, MA);
    if (RDB != 0) check("init B", 0, got_b, {{TP{1'b0}}, INIT_B[RDB +: TP], {TW{1'b0}}, INIT_B[TW-1:0]}, MB);
    cea = 1;
    ceb = 1;
    // --- 1: every word of the INIT image, on each port that reads
    nwa = RDA != 0 ? NH * NB / RDA : 0;
    nwb = RDB != 0 ? NH * NB / RDB : 0;
    lat = LAT_A > LAT_B ? LAT_A : LAT_B;
    for (w = 0; w < (nwa > nwb ? nwa : nwb); w = w + 1) begin
        ena = RDA != 0;
        enb = RDB != 0;
        if (RDA != 0) aa = addr_of(RDA, w % nwa);
        if (RDB != 0) ab = addr_of(RDB, w % nwb);
        repeat (lat) @(posedge clk);
        @(negedge clk);
        if (RDA != 0) check("init rdA", w % nwa, got_a, rd_exp(RDA, w % nwa), MA);
        if (RDB != 0) check("init rdB", w % nwb, got_b, rd_exp(RDB, w % nwb), MB);
    end
    ena = 0;
    enb = 0;
    // --- 2: writes on each port that writes; its output in the same cycle follows its write
    // mode (READ_FIRST: old word, WRITE_FIRST: new, NO_CHANGE: unchanged); then everything
    // written is read back on every port that reads.  (Only one port is active at a time.)
    nwwa = WDA != 0 ? NH * NB / WDA : 0;
    nwwb = WDB != 0 ? NH * NB / WDB : 0;
    if (WDA != 0) begin
        for (j = 0; j < 64; j = j + 1) begin
            r = $random;
            w = (j < 32 ? r[7:0] : r[23:8]) % nwwa;
            wl[j] = w;
            wd = {$random, $random};
            wp = $random;
            we = we_of(WDA, TP, $random);
            prev = got_a;
            if (RDA != 0) exp = rd_exp(RDA, w * WDA / RDA);  // READ_FIRST
            aa = addr_of(WDA, w);
            dia = wd[TW-1:0];
            dipa = wp[TP-1:0];
            wea = we[TP-1:0];
            ena = 1;
            @(posedge clk);
            #1;
            sh_write(WDA, w, wd, wp, we);
            ena = 0;
            wea = 0;
            if (LAT_A > 1) @(posedge clk);
            @(negedge clk);
            if (RDA != 0) begin
                if (WMA == "WRITE_FIRST") exp = rd_exp(RDA, w * WDA / RDA);
                if (WMA == "NO_CHANGE") exp = prev;
                check("wr A, A", w, got_a, exp, MA);
            end
        end
        for (j = 0; j < 64; j = j + 1) begin
            ena = RDA != 0;
            enb = RDB != 0;
            if (RDA != 0) aa = addr_of(RDA, wl[j] * WDA / RDA);
            if (RDB != 0) ab = addr_of(RDB, wl[j] * WDA / RDB);
            repeat (lat) @(posedge clk);
            @(negedge clk);
            if (RDA != 0) check("rdbk A", wl[j], got_a, rd_exp(RDA, wl[j] * WDA / RDA), MA);
            if (RDB != 0) check("rdbk B", wl[j], got_b, rd_exp(RDB, wl[j] * WDA / RDB), MB);
        end
        ena = 0;
        enb = 0;
    end
    if (WDB != 0) begin
        for (j = 0; j < 64; j = j + 1) begin
            r = $random;
            w = (j < 32 ? r[7:0] : r[23:8]) % nwwb;
            wl[j] = w;
            wd = {$random, $random};
            wp = $random;
            we = we_of(WDB, 2 * TP, $random);
            prev = got_b;
            if (RDB != 0) exp = rd_exp(RDB, w * WDB / RDB);
            ab = addr_of(WDB, w);
            if (WWB == WIDE) begin  // SDP: both halves
                dia = wd[TW-1:0];
                dib = wd[2*TW-1:TW];
                dipa = wp[TP-1:0];
                dipb = wp[2*TP-1:TP];
                web = we;
            end else begin
                dib = wd[TW-1:0];
                dipb = wp[TP-1:0];
                web = {{TP{1'b0}}, we[TP-1:0]};
                we[2*TP-1:TP] = 0;
            end
            enb = 1;
            @(posedge clk);
            #1;
            sh_write(WDB, w, wd, wp, we);
            enb = 0;
            web = 0;
            if (LAT_B > 1) @(posedge clk);
            @(negedge clk);
            if (RDB != 0) begin
                if (WMB == "WRITE_FIRST") exp = rd_exp(RDB, w * WDB / RDB);
                if (WMB == "NO_CHANGE") exp = prev;
                check("wr B, B", w, got_b, exp, MB);
            end
        end
        for (j = 0; j < 64; j = j + 1) begin
            ena = RDA != 0;
            enb = RDB != 0;
            if (RDA != 0) aa = addr_of(RDA, wl[j] * WDB / RDA);
            if (RDB != 0) ab = addr_of(RDB, wl[j] * WDB / RDB);
            repeat (lat) @(posedge clk);
            @(negedge clk);
            if (RDA != 0) check("rdbk A", wl[j], got_a, rd_exp(RDA, wl[j] * WDB / RDA), MA);
            if (RDB != 0) check("rdbk B", wl[j], got_b, rd_exp(RDB, wl[j] * WDB / RDB), MB);
        end
        ena = 0;
        enb = 0;
    end
`ifdef REF
    // --- 3: random traffic, the model against Xilinx's on every cycle (the always blocks
    // gen_tb.py adds compare at each falling edge while cmp is set).  The two ports never
    // touch the same 64-bit block in a cycle in which either writes: what the hardware does
    // on such a collision is not defined, and the models differ there.
    @(negedge clk);
    cmp = 1;
    for (j = 0; j < 20000; j = j + 1) begin
        r = $random;
        ena = r[2:0] != 0;
        enb = r[5:3] != 0;
        // No RSTRAM on a cascaded pair: after a reset cycle, Xilinx's model has the half
        // that ADDR[15] does not pick show the word read in that cycle (its output buffer
        // is copied out on every enabled edge); this model keeps SRVAL until the half reads
        rsta = !CASC && r[9:6] == 0;
        rstb = !CASC && r[13:10] == 0;
        rgra = r[17:14] == 0;
        rgrb = r[21:18] == 0;
        cea = r[23:22] != 0;
        ceb = r[25:24] != 0;
        aa = $random;
        ab = $random;
        if (r[26]) aa[ABITS-1:7] = 0;  // half the time a small window, for read-after-write
        if (r[27]) ab[ABITS-1:7] = 0;
        if (!CASC && TW == 32) begin
            aa[15] = 1'b1;
            ab[15] = 1'b1;
        end
        r = $random;
        wea = WDA != 0 && r[1:0] == 0 ? we_of(WDA, TP, $random) : 0;
        web = WDB != 0 && r[3:2] == 0 ? we_of(WDB, 2 * TP, $random) : 0;
        if (WWB != WIDE) web[2*TP-1:TP] = 0;
        dia = $random;
        dib = $random;
        dipa = $random;
        dipb = $random;
        if ((wea != 0 || web != 0) && aa[ABITS-1:6] == ab[ABITS-1:6] && (!CASC || aa[15] == ab[15]))
            ab[ABITS-1] = !ab[ABITS-1];
        @(negedge clk);
    end
    cmp = 0;
`endif
    done = 1;
end
