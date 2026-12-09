// options.h - the tool options the Synthesis and Place & route panels set.
//
// Each option knows its command-line form; a project file keeps the ones that
// are turned on ("options": {"pnr.router": "router2", ...}) and the panels
// build {synth_options} and {nextpnr_flags} from them.  Options marked qor
// change what the tools produce (area, Fmax, routability); the rest change
// only what is written or kept.
#pragma once

#include <QMap>
#include <QRegularExpression>
#include <QString>
#include <QStringList>
#include <vector>

struct OptionSpec {
    enum Kind { Bool, Int, Real, Choice, Text };
    const char* key;     // "<stage>.<name>", as kept in the project file
    const char* label;
    Kind kind;
    const char* def;     // the value offered when the option is turned on
    const char* flag;    // command-line form; {} is the value
    bool qor;
    const char* tip;
    const char* choices = "";  // Choice: "value|label\nvalue|label" (an ABC script has ';' in it)
    double lo = 0, hi = 1e9;   // Int/Real range

    QString stage() const { return QString(key).section('.', 0, 0); }
    bool isWarning() const { return QString(key).section('.', 1, 1) == "warn"; }
    QList<QPair<QString, QString>> choiceList() const {
        QList<QPair<QString, QString>> l;
        for (const QString& c : QString(choices).split('\n', Qt::SkipEmptyParts))
            l << qMakePair(c.section('|', 0, 0), c.section('|', 1));
        return l;
    }
};

inline const std::vector<OptionSpec>& optionSpecs() {
    static const std::vector<OptionSpec> specs = {
        // ---- synthesis: Verilator's --map-only-output (libabc for the LUTs)
        {"synth.abc_script", "LUT mapping script", OptionSpec::Choice, "strash; dc2; if -K 6",
         "--map-only-abc-script {}", true,
         "The ABC commands between reading the AIG and writing the LUT netlist; the last must map to 6-LUTs. "
         "Area trades depth for fewer LUTs, delay uses structural choices for shallower logic.",
         "strash; dc2; if -K 6|Balanced (the default)\n"
         "strash; dc2; if -K 6 -a|Area: fewest LUTs\n"
         "strash; dch -f; if -K 6|Delay: structural choices\n"
         "strash; resyn2; if -K 6|resyn2, then map\n"
         "strash; dch -f; if -K 6; mfs2|Delay, then don't-care resynthesis"},
        {"synth.bram_cascade", "Cascade deep block RAMs", OptionSpec::Bool, "1", "--map-only-bram-cascade", true,
         "Memories deeper than 32K words are built from 32K x1 RAMB36s; this pairs them over the column's "
         "cascade wires into 64K x1 memories (LOWER/UPPER, as Vivado does), halving the LUT multiplexer "
         "behind every data bit.  An odd number of blocks is padded with one.  Needs a nextpnr that places "
         "cascaded pairs (openXC7 main since #67)."},
        {"synth.bram_x2x4", "x2 and x4 block RAMs", OptionSpec::Bool, "1", "--map-only-bram-x2-x4", true,
         "A memory of 4097..8192 words takes RAMB36E1s in x4 mode and one of 8193..16384 words x2, a quarter "
         "and a half of the x1 blocks otherwise used (and of the loads on its address).  Proven through "
         "nextpnr and on the VC707 with legend64 (a x4 boot memory, a x2 packet FIFO); an older nextpnr got "
         "these widths wrong, hence the switch."},
        {"synth.wide_packed_mem", "Wide vectors as memories", OptionSpec::Bool, "1",
         "--struct-only-wide-packed-mem", true,
         "Treat packed vectors wider than 512 bits as flattened memories, so they can become block RAM."},
        {"synth.edif_flat", "Flat EDIF", OptionSpec::Bool, "1", "--map-only-edif-flat", false,
         "Write the EDIF as one flat cell rather than with the design's hierarchy."},
        {"synth.keep_temps", "Keep ABC's files", OptionSpec::Bool, "1", "--map-only-keep-temps", false,
         "Keep the AIGER and BLIF files handed to and from ABC beside the netlist."},
        {"synth.whole_program", "Whole-program LUT mapping", OptionSpec::Bool, "1", "--map-only-whole-program", true,
         "Hand ABC the whole design as one AIG rather than one partition per module instance (small "
         "instances folded into their parent).  LUTs can then span any instance boundary, at the cost "
         "of ABC's time and memory on the full design."},
        {"synth.partition_min", "Smallest mapped instance (AND nodes)", OptionSpec::Int, "1000",
         "--map-only-partition-min {}", true,
         "Per-instance mapping folds an instance with fewer AND nodes than this into its parent's "
         "partition, so LUTs can span the boundaries of small modules.", "", 0, 1e9},
        {"synth.timing", "Timing analysis against the XDC", OptionSpec::Bool, "1",
         "--map-only-sdc {xdc} --map-only-timing-report {work}/{top}_timing.rpt", true,
         "Read the XDC's create_clock, set_input_delay / set_output_delay, set_false_path, set_max_delay and "
         "set_multicycle_path and time the mapped netlist before placement (Tatum; 7-series cell delays, nets "
         "estimated from their fanout): a \"(synthesis)\" row per clock in the Timing tab, the worst paths in "
         "<top>_timing.rpt in the work directory.  Nets above the fanout limit are split over LUT and register "
         "copies.  MMCM / PLL outputs are propagated clocks, related to their input clock as Vivado times them."},
        {"synth.timing_iterations", "Timing-driven mapping passes", OptionSpec::Int, "1",
         "--map-only-timing-iterations {}", true,
         "Passes after the first that map again with the previous pass's arrival and required times handed to ABC, "
         "so it spends area on the paths that fail; the pass with the best worst slack is the one written.  One "
         "unless set; 0 keeps the first pass (analysis and fanout copies only).  Needs timing analysis on.",
         "", 0, 10},
        {"synth.max_fanout", "Largest net fanout", OptionSpec::Int, "32", "--map-only-max-fanout {}", true,
         "A LUT or register driving more loads than this is copied until none does (0: no limit).  "
         "32 when timing analysis is on and this is not set, else no limit.", "", 0, 100000},
        {"synth.retime", "Register retiming (rounds)", OptionSpec::Int, "4", "--map-only-retime {}", true,
         "After the timing-driven passes, move logic across flip-flops from the late side to the side with "
         "time in hand, forward (a LUT reading only flip-flops of one clock, enable and reset goes in front "
         "of them) or backward (a late flip-flop goes behind the LUT that drives it); each round is kept "
         "only if the analysis of the result is better.  Retimed flip-flops are named _fret / _bret and no "
         "longer pair by name with the source's registers.  Needs timing analysis on.", "", 0, 32},
        {"synth.timing_margin", "Timing margin (ns)", OptionSpec::Real, "1", "--map-only-timing-margin {}", true,
         "How much the timing-driven passes aim to beat the constraints by, leaving room for routing; "
         "a fifth of the period when not set.", "", 0, 100},
        {"synth.period", "Clock period without an XDC (ns)", OptionSpec::Real, "10", "--map-only-period {}", true,
         "Time every clock at this period when the XDC constrains none, or the project has no XDC.", "", 0.1, 1e6},
        {"synth.retime_dir", "Retiming direction", OptionSpec::Choice, "forward", "--map-only-retime-{}", true,
         "With register retiming on, restrict its moves to one direction (both when not set).",
         "forward|Forward only: a LUT reading only flip-flops goes in front of them\n"
         "backward|Backward only: a late flip-flop goes behind the LUT that drives it"},

        // ---- synthesis: Verilator's warnings, each one checked is not reported
        {"synth.warn.WIDTHTRUNC", "WIDTHTRUNC: value truncated to a narrower target", OptionSpec::Bool, "1", "-Wno-WIDTHTRUNC", false,
         "An assignment or connection drops the upper bits of a wider value."},
        {"synth.warn.WIDTHEXPAND", "WIDTHEXPAND: value extended to a wider target", OptionSpec::Bool, "1", "-Wno-WIDTHEXPAND", false,
         "An assignment or connection pads a narrower value to a wider one."},
        {"synth.warn.MULTIDRIVEN", "MULTIDRIVEN: signal driven from more than one block", OptionSpec::Bool, "1", "-Wno-MULTIDRIVEN", false,
         "Different always blocks assign the same variable."},
        {"synth.warn.BLKANDNBLK", "BLKANDNBLK: blocking and non-blocking writes to one variable", OptionSpec::Bool, "1", "-Wno-BLKANDNBLK", false,
         "A variable is assigned with both = and <=."},
        {"synth.warn.PINMISSING", "PINMISSING: instance pin not connected", OptionSpec::Bool, "1", "-Wno-PINMISSING", false,
         "A module or primitive instance leaves a port out of its connection list."},
        {"synth.warn.UNOPTFLAT", "UNOPTFLAT: logic loop Verilator cannot order", OptionSpec::Bool, "1", "-Wno-UNOPTFLAT", false,
         "Combinational logic that, flattened, reads a signal it drives."},
        {"synth.warn.TIMESCALEMOD", "TIMESCALEMOD: timescale on some modules only", OptionSpec::Bool, "1", "-Wno-TIMESCALEMOD", false,
         "Some source files set a `timescale and others do not."},
        {"synth.warn.SPECIFYIGN", "SPECIFYIGN: specify blocks ignored", OptionSpec::Bool, "1", "-Wno-SPECIFYIGN", false,
         "The primitive models' timing (specify) blocks, which synthesis has no use for; one line per primitive."},
        {"synth.warn.CASEINCOMPLETE", "CASEINCOMPLETE: case without every value or a default", OptionSpec::Bool, "1", "-Wno-CASEINCOMPLETE", false,
         "A case statement can fall through with no branch taken."},
        {"synth.warn.LATCH", "LATCH: combinational block infers a latch", OptionSpec::Bool, "1", "-Wno-LATCH", false,
         "A combinational always block leaves a variable unassigned on some path."},
        {"synth.warn.SELRANGE", "SELRANGE: bit select out of range", OptionSpec::Bool, "1", "-Wno-SELRANGE", false,
         "A constant bit or part select reaches outside the vector."},
        {"synth.warn.COMBDLY", "COMBDLY: non-blocking write in combinational logic", OptionSpec::Bool, "1", "-Wno-COMBDLY", false,
         "A <= assignment in a combinational block."},
        {"synth.warn.IMPLICIT", "IMPLICIT: implicitly declared net", OptionSpec::Bool, "1", "-Wno-IMPLICIT", false,
         "A net used without a declaration."},

        // ---- place and route: nextpnr-himbaechel (xilinx)
        {"pnr.placer", "Placer", OptionSpec::Choice, "heap", "--placer {}", true,
         "Analytic (HeAP) or simulated annealing.", "heap|HeAP (analytic)\nsa|Simulated annealing"},
        {"pnr.no_tmdriv", "No timing-driven placement", OptionSpec::Bool, "1", "--no-tmdriv", true,
         "Place for wirelength only."},
        {"pnr.timingweight", "Placer timing weight", OptionSpec::Int, "100", "--placer-heap-timingweight {}", true,
         "How hard HeAP pulls critical connections together (nextpnr's default is 10). "
         "The 1 GB LiteX SoC needs 100 with the measured delay matrix to reach 100 MHz.", "", 0, 1000},
        {"pnr.cong_spread", "Congestion spreading", OptionSpec::Bool, "1", "--placer-heap-congestion-spread", true,
         "Push cells out of regions whose routing is congested."},
        {"pnr.cong_weight", "Congestion weight", OptionSpec::Real, "1.0", "--placer-heap-congestion-weight {}", true,
         "How hard congested tiles are penalised under congestion spreading.", "", 0, 100},
        {"pnr.beta", "Placement density (HeAP beta)", OptionSpec::Real, "0.7", "--placer-heap-beta {}", true,
         "The most a region may be filled before HeAP spreads it (nextpnr's default is 0.9).  On the 4-lane "
         "miner 0.7 with congestion spreading cut wirelength below Vivado's and routed at 97.8 MHz, against "
         "90.6 with the spreading alone; without the spreading, 0.7 stalls in the legaliser.", "", 0.1, 1},
        {"pnr.delay_matrix", "Delay model", OptionSpec::Text, "build", "-o delay-matrix={}", true,
         "Interconnect delay estimates for placement: build (measure them), off (the tuned formula), "
         "or a file that caches the measured table."},
        {"pnr.timing_opt", "Timing optimisation (radius,rounds)", OptionSpec::Text, "2,30", "-o timing-opt={}", true,
         "After placing, move cells on critical paths within this radius for this many rounds. "
         "On the ROM-Linux SoC it undoes congestion spreading (91.58 MHz against 102.00)."},
        {"pnr.clock_tree", "Clock tree delay model", OptionSpec::Choice, "on", "-o clock-tree={}", true,
         "Add the global clock tree's insertion delay to every clock sink, so placement and timing see the "
         "skew across the die (nextpnr reports none without it).  On (the default) only where the die's "
         "clock delays are measured (xc7vx485t); force borrows the xc7vx485t's elsewhere.",
         "on|On (measured dies)\noff|Off: flat clock delay\nforce|Force: xc7vx485t rates on any die"},
        {"pnr.bram_place", "Block RAM placement by read-mux group", OptionSpec::Choice, "on", "-o bram-place={}",
         true,
         "After placing, group the block RAMs by the read multiplexers their outputs feed, place each group "
         "together next to the registers it reaches, and place everything else again around them.  What "
         "makes a deep ROM read correctly on the board; about doubles placement time.  On by default only "
         "where the clock delays are measured (xc7vx485t); force runs it on any die.",
         "on|On (measured dies)\noff|Off\nforce|Force: on any die"},
        {"pnr.no_replicate", "No flip-flop replication", OptionSpec::Bool, "1", "-o replicate=off", true,
         "Leave alone a flip-flop whose loads the placement spread apart, rather than splitting it into copies "
         "near each cluster (<cell>$dup<n>, proved by LVS).  The 4-lane miner routes with it off."},
        {"pnr.no_sparse_refine", "No DSP / block RAM site refinement", OptionSpec::Bool, "1",
         "-o sparse-refine=off", true,
         "Skip moving each DSP and block RAM to the nearest free site that shortens its nets, which on the miner "
         "brings DSPs to 9-11 tiles from their adders instead of 27-62."},
        {"pnr.no_carry_di_bypass", "No carry DI bypass", OptionSpec::Bool, "1", "-o carry-di-bypass=off", true,
         "Feed a CARRY4's DI inputs through a buffer LUT rather than on the bypass pin.  On cdc6000 the bypass "
         "made the block RAM placement pass worse (routed 55.9 MHz against 59.2 off, four seeds)."},
        {"pnr.no_ff_routethru", "No flip-flop route-throughs", OptionSpec::Bool, "1", "-o ff-routethru=off", true,
         "Never feed a flip-flop through an idle LUT; for comparison, it has measured no effect on timing."},
        {"pnr.router", "Router", OptionSpec::Choice, "router2", "--router {}", true,
         "router2 is the faster, congestion-negotiating router.", "router2|router2\nrouter1|router1"},
        {"pnr.tmg_ripup", "Timing-driven rip-up", OptionSpec::Bool, "1", "--tmg-ripup", true,
         "Let the router rip up and reroute nets to improve timing."},
        {"pnr.alt_weights", "router2 alternate weights", OptionSpec::Bool, "1", "--router2-alt-weights", true,
         "router2's alternate cost weights."},
        {"pnr.hold_fix", "Hold fixing (passes)", OptionSpec::Int, "8", "-o hold-fix={}", true,
         "After routing, fix hold violations by detours or feedthrough LUTs.", "", 1, 100},
        {"pnr.chipdb", "Chip database", OptionSpec::Text, "", "--chipdb {}", true,
         "A chip database to use in place of nextpnr's own for the device, e.g. one generated with the "
         "silicon-calibrated delays (xilinx_gen.py --timing-cal): typical delays of the part measured, for "
         "steering placement and routing, not for sign-off."},
        {"pnr.seed", "Seed", OptionSpec::Int, "1", "--seed {}", true,
         "Seed for the placer's random choices.", "", 0, 1e9},
        {"pnr.freq", "Target frequency (MHz)", OptionSpec::Real, "100", "--freq {}", true,
         "The clock target where the constraints give none.", "", 1, 2000},
        {"pnr.allow_fail", "Allow timing failure", OptionSpec::Bool, "1", "--timing-allow-fail", false,
         "Write the result even when a clock misses its target."},
    };
    return specs;
}

// A word as bash reads it: quoted unless it is plainly safe
inline QString shellWord(const QString& w) {
    static const QRegularExpression plain("^[A-Za-z0-9_./+=:,@%-]+$");
    if (plain.match(w).hasMatch()) return w;
    QString e = w;
    return "'" + e.replace("'", "'\\''") + "'";
}

// The command-line arguments for one stage: every option that is on, then the
// stage's additional flags (kept as typed)
inline QString optionArgs(const QString& stage, const QMap<QString, QString>& on) {
    QStringList out;
    for (const OptionSpec& s : optionSpecs()) {
        if (s.stage() != stage || !on.contains(s.key)) continue;
        QStringList words = QString(s.flag).split(' ');
        for (QString& w : words) {
            if (!w.contains("{}")) continue;
            w = shellWord(QString(w).replace("{}", on.value(s.key)));
        }
        out << words.join(' ');
    }
    const QString extra = on.value(stage + ".extra").trimmed();
    if (!extra.isEmpty()) out << extra;
    return out.join(' ');
}

// Read a flag string (a project's old nextpnr_flags) back into options: the
// words an option knows become that option, the rest the stage's extra flags
inline void parseOptionArgs(const QString& stage, const QString& flags, QMap<QString, QString>& on) {
    const QStringList w = flags.split(QRegularExpression("\\s+"), Qt::SkipEmptyParts);
    QStringList extra;
    for (int i = 0; i < w.size();) {
        bool matched = false;
        for (const OptionSpec& s : optionSpecs()) {
            if (s.stage() != stage) continue;
            const QStringList t = QString(s.flag).split(' ');
            if (i + t.size() > w.size()) continue;
            QString value = s.kind == OptionSpec::Bool ? "1" : QString();
            bool ok = true;
            for (int k = 0; k < t.size() && ok; ++k) {
                const int at = t[k].indexOf("{}");
                if (at < 0) { ok = w[i + k] == t[k]; continue; }
                const QString pre = t[k].left(at);
                if (w[i + k].startsWith(pre) && w[i + k].size() > pre.size()) value = w[i + k].mid(pre.size());
                else if (pre.endsWith('=') && w[i + k] == pre.chopped(1)) value = s.def;  // -o hold-fix: the default
                else ok = false;
            }
            if (!ok) continue;
            on[s.key] = value;
            i += t.size();
            matched = true;
            break;
        }
        if (!matched) extra << w[i++];
    }
    if (!extra.isEmpty()) on[stage + ".extra"] = extra.join(' ');
}
