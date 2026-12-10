// project.h - a project file and the steps it makes.  QtCore only: shared by synthgui and synthcli.
#pragma once

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStringList>

#include "options.h"


// A project file: what to build and how.  Command templates use {name}
// placeholders for any of the string fields and for derived paths
// ({work}, {json}, {edif}, {fasm}, {placement}, {bit}, {sources}, {incdirs},
// {defines}, {blackboxes}).
struct Step {
    QString id, label, command;
    // writes the board's non-volatile memory (a UF2 copied to its USB drive): Run all leaves it out unless Settings says
    // otherwise. A project step says so with "nonvolatile": true; program_uf2 is one without having to.
    bool nonvolatile = false;
    bool operator==(const Step& o) const { return id == o.id; }
};
// How a ROM (a memory the synthesis put in block RAMs, see the ROMs tab of the Block RAMs window) gets its contents after place
// and route: the image to use in place of the file it was synthesized from, and optionally the command that builds that image
// from source ({srcdir}, {work}, {root}... as in a step, plus {rom} and {image}).
struct RomSetup {
    QString image;    // overrides the $readmemh file; empty: the synthesized one
    QString build;    // shell command, empty: none
    QString dir;      // where the command runs; empty: the project's directory
    QString output;   // what the command writes (becomes the image)
    bool isEmpty() const { return image.isEmpty() && build.isEmpty() && dir.isEmpty() && output.isEmpty(); }
};
struct Project {
    QString path, dir, name, top, work, device, part, xdc;
    QMap<QString, RomSetup> roms;  // by memory name
    QStringList sources, incdirs, defines, blackboxes;
    QMap<QString, QString> vars;  // every string field, for templates
    QList<Step> steps;
    QMap<QString, int> capacity;  // device resources for utilisation
    QMap<QString, QString> options;  // the tool options that are on (options.h), and each stage's extra flags

    QString abs(const QString& p) const { return QDir::isAbsolutePath(p) ? p : QDir(dir).filePath(p); }
    // {root} is the checkout, {deps} the submodules, {prefix} where scripts/build-deps.sh installs; both sit
    // next to build/ like sta/ and projects/
    // --work DIR: the work directory of whichever project is loaded, in place of its own (used by scripts/ci-flow.sh)
    static inline QString workOverride;
    // Inside synthgui.app (Contents/MacOS/synthgui) the same tree lives in Contents/Resources.
    static QString repoRoot() {
        const QString app = QCoreApplication::applicationDirPath();
        if (app.endsWith("/Contents/MacOS")) return QDir(app + "/../Resources").absolutePath();
        QDir d(app);
#ifdef Q_OS_WIN
        // multi-config generators (Visual Studio) put the exe in build/Release
        static const QStringList configs{"Release", "Debug", "RelWithDebInfo", "MinSizeRel"};
        if (configs.contains(d.dirName(), Qt::CaseInsensitive)) d.cdUp();
#endif
        return QDir(d.absolutePath() + "/..").absolutePath();
    }
    // Inside synthgui.app the tools sit in Contents/Resources/build-deps (scripts/bundle-tools.py): steps run with
    // them first on PATH.
    static bool bundled() { return QCoreApplication::applicationDirPath().endsWith("/Contents/MacOS"); }
    static QProcessEnvironment bundledEnvironment() {
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        const QString b = repoRoot() + "/build-deps";
        env.insert("PATH", b + "/prefix/bin:" + env.value("PATH", "/usr/bin:/bin:/usr/sbin:/sbin"));
        env.insert("TCL_LIBRARY", b + "/prefix/lib/tcl8.6");
        return env;
    }
    static QString expandHome(QString s) {
        if (s.startsWith("~/")) s = QDir::homePath() + s.mid(1);
        s.replace("{root}", repoRoot());
        s.replace("{deps}", repoRoot() + "/deps");
        s.replace("{prefix}", repoRoot() + "/build-deps/prefix");
        s.replace("{builds}", repoRoot() + "/build-deps");
        return s;
    }
    bool load(const QString& file, QString& err) {
        QFile f(file);
        if (!f.open(QIODevice::ReadOnly)) { err = "cannot open " + file; return false; }
        QJsonParseError pe;
        const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &pe);
        if (doc.isNull()) { err = pe.errorString(); return false; }
        const QJsonObject o = doc.object();
        path = QFileInfo(file).absoluteFilePath();
        dir = QFileInfo(file).absolutePath();
        for (auto it = o.begin(); it != o.end(); ++it)
            if (it.value().isString()) vars[it.key()] = expandHome(it.value().toString());
        if (!workOverride.isEmpty()) vars["work"] = workOverride;
        name = vars.value("name", QFileInfo(file).baseName());
        top = vars.value("top");
        work = abs(vars.value("work", "build"));
        device = vars.value("device");
        part = vars.value("part");
        xdc = vars.contains("xdc") ? abs(vars.value("xdc")) : QString();
        auto list = [&](const char* k) {
            QStringList l;
            for (const auto& v : o.value(k).toArray()) l << expandHome(v.toString());
            return l;
        };
        for (const QString& s : list("sources")) sources << abs(s);
        for (const QString& s : list("incdirs")) incdirs << abs(s);
        defines = list("defines");
        blackboxes = list("blackboxes");
        for (const auto& v : o.value("steps").toArray()) {
            const QJsonObject s = v.toObject();
            Step st{s.value("id").toString(), s.value("label").toString(), s.value("command").toString()};
            st.nonvolatile = s.value("nonvolatile").toBool(st.id == "program_uf2");
            // the Synthesis panel's options go at the end of the synthesis command
            if (st.id == "synth" && !st.command.contains("{synth_options}")) st.command += " {synth_options}";
            steps << st;
        }
        // Options: the panels' own record, or (a project from before them) the
        // nextpnr flags read back into options, what is not one kept as typed
        const QJsonObject oo = o.value("options").toObject();
        for (auto it = oo.begin(); it != oo.end(); ++it) options[it.key()] = it.value().toString();
        bool anyPnr = false;
        for (auto it = options.begin(); it != options.end(); ++it) anyPnr |= it.key().startsWith("pnr.");
        if (!anyPnr) parseOptionArgs("pnr", o.value("nextpnr_flags").toString(), options);
        applyOptions();
        const QJsonObject rs = o.value("roms").toObject();
        for (auto it = rs.begin(); it != rs.end(); ++it) {
            const QJsonObject r = it.value().toObject();
            roms[it.key()] = RomSetup{r.value("image").toString(), r.value("build").toString(), r.value("dir").toString(),
                                      r.value("output").toString()};
        }
        const QJsonObject cap = o.value("capacity").toObject();
        for (auto it = cap.begin(); it != cap.end(); ++it) capacity[it.key()] = it.value().toInt();
        vars["root"] = repoRoot();
        vars["deps"] = repoRoot() + "/deps";
        vars["prefix"] = repoRoot() + "/build-deps/prefix";
        vars["builds"] = repoRoot() + "/build-deps";
        vars["work"] = work;
        vars["json"] = work + "/" + top + ".json";
        vars["edif"] = work + "/" + top + ".edf";
        vars["fasm"] = work + "/" + top + ".fasm";
        vars["placement"] = work + "/" + top + "_placement.json";
        vars["bit"] = work + "/" + top + ".bit";
        vars["routed"] = work + "/" + top + "_routed.json";
        vars["meminit"] = work + "/" + top + "_meminit.json";   // verilator --map-only-meminit: the ROMs the synthesis made
        vars["sdf"] = work + "/" + top + ".sdf";
        vars["xdc"] = xdc;
        // the tools built into this program (tools/) are run in-process: a step's command names one as @name
        for (const char* tool : {"fasm2frames", "bit2uf2", "sta_prep", "bram_fom", "pr_partial", "pr_block_json", "pin_cells", "at_gen", "at_decode", "autotune"})
            if (!vars.contains(tool)) vars[tool] = QString("@") + tool;
        if (!vars.contains("frames2bit")) vars["frames2bit"] = repoRoot() + "/build-deps/prjxray/tools/xc7frames2bit";
        // commands run through bash: quote anything the shell would read (32'h... in a define)
        auto q = [](const QString& w) {
            static const QRegularExpression plain("^[A-Za-z0-9_./+=:,@%-]+$");
            if (plain.match(w).hasMatch()) return w;
            QString e = w;
            return "'" + e.replace("'", "'\\''") + "'";
        };
        QStringList src, inc, def, bb;
        for (const QString& f : sources) src << q(f);
        vars["sources"] = src.join(' ');
        for (const QString& i : incdirs) inc << q("-I" + i);
        for (const QString& d : defines) def << q("+define+" + d);
        for (const QString& b : blackboxes) bb << "--struct-only-blackbox " + b;
        vars["incdirs"] = inc.join(' ');
        vars["defines"] = def.join(' ');
        vars["blackboxes"] = bb.join(' ');
        return true;
    }
    void applyOptions() {
        vars["synth_options"] = expandHome(optionArgs("synth", options));
        // timing analysis reads the XDC; a project without one is timed at the plain period, if given
        if (xdc.isEmpty()) vars["synth_options"].remove("--map-only-sdc {xdc} ");
        vars["nextpnr_flags"] = expandHome(optionArgs("pnr", options));
        // the figure of merit prices routes with the placer's delay matrix: the
        // file when the Delay model names one, else nextpnr's fallback formula
        const QString dm = options.value("pnr.delay_matrix");
        const bool dm_is_a_file = !dm.isEmpty() && dm != "build" && dm != "off";
        vars["delay_matrix_file"] = dm_is_a_file ? expandHome(dm) : "formula";
    }
    // Write the options back into the project file, leaving the rest of it as it is
    bool saveOptions(QString& err) const {
        QFile in(path);
        if (!in.open(QIODevice::ReadOnly)) { err = "cannot read " + path; return false; }
        QJsonObject o = QJsonDocument::fromJson(in.readAll()).object();
        in.close();
        QJsonObject oo;
        for (auto it = options.begin(); it != options.end(); ++it) oo[it.key()] = it.value();
        o["options"] = oo;
        o["nextpnr_flags"] = optionArgs("pnr", options);  // for anything that reads the flags directly
        QSaveFile out(path);
        if (!out.open(QIODevice::WriteOnly)) { err = "cannot write " + path; return false; }
        out.write(QJsonDocument(o).toJson(QJsonDocument::Indented));
        if (!out.commit()) { err = "cannot write " + path; return false; }
        return true;
    }
    // Write the ROM setups back into the project file, leaving the rest of it as it is
    bool saveRoms(QString& err) const {
        QFile in(path);
        if (!in.open(QIODevice::ReadOnly)) { err = "cannot read " + path; return false; }
        QJsonObject o = QJsonDocument::fromJson(in.readAll()).object();
        in.close();
        QJsonObject rs;
        for (auto it = roms.begin(); it != roms.end(); ++it) {
            if (it.value().isEmpty()) continue;
            QJsonObject r;
            if (!it.value().image.isEmpty()) r["image"] = it.value().image;
            if (!it.value().build.isEmpty()) r["build"] = it.value().build;
            if (!it.value().dir.isEmpty()) r["dir"] = it.value().dir;
            if (!it.value().output.isEmpty()) r["output"] = it.value().output;
            rs[it.key()] = r;
        }
        if (rs.isEmpty()) o.remove("roms"); else o["roms"] = rs;
        QSaveFile out(path);
        if (!out.open(QIODevice::WriteOnly)) { err = "cannot write " + path; return false; }
        out.write(QJsonDocument(o).toJson(QJsonDocument::Indented));
        if (!out.commit()) { err = "cannot write " + path; return false; }
        return true;
    }
    QString expand(QString t) const {
        for (int pass = 0; pass < 3; ++pass)  // templates may refer to each other
            for (auto it = vars.begin(); it != vars.end(); ++it) t.replace("{" + it.key() + "}", it.value());
        return t;
    }
    QString logPath(const QString& stepId) const { return work + "/" + stepId + ".log"; }
};
