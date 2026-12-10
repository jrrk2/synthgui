// flow.h - running a project's steps.  QtCore only: shared by synthgui, which shows them in its window, and synthcli, which
// prints them.
#pragma once

#include <QDateTime>
#include <QProcess>
#include <QSettings>
#include <QStandardPaths>
#include <QThread>
#include <cstdio>
#include <cstring>
#include <functional>
#include <vector>

#include "project.h"
#include "tools/common/toolio.hpp"
#include "tools/embedded/embedded.hpp"

// tools/: the converters the pipeline steps run as `synthgui --tool NAME`
int fasm2frames_main(int argc, char** argv);
int bit2uf2_main(int argc, char** argv);
int sta_prep_main(int argc, char** argv);
int bram_fom_main(int argc, char** argv);
int pr_partial_main(int argc, char** argv);
int pr_block_json_main(int argc, char** argv);
int pin_cells_main(int argc, char** argv);
int at_gen_main(int argc, char** argv);
int at_decode_main(int argc, char** argv);
int bram_init_main(int argc, char** argv);
int autotune_main(int argc, char** argv);

// ---------------------------------------------------------------- built-in tools
// The converters in tools/ run inside this process, in a worker thread, with their output going to the step's log. A step's
// command names one as @name (the project variables {fasm2frames}, {bit2uf2}, {sta_prep}, {bram_fom}, {pr_partial},
// {pr_block_json}, {pin_cells}, {at_gen}, {at_decode}, {autotune} expand to that) and
// may chain it with && to other commands; the commands around it are run by bash as before, and a command that names
// none is passed to bash untouched.
struct Piece {
    bool builtin;
    QString text;
    bool direct = false;  // run by this program without a shell (directPieces)
};

// the command's parts between && outside quotes and parentheses
inline QStringList andSegments(const QString& cmd) {
    QStringList segs;
    QString cur;
    QChar q;
    int depth = 0;
    bool backtick = false;
    const int n = cmd.size();
    for (int i = 0; i < n; i++) {
        const QChar c = cmd[i];
        if (q == '\'') { cur += c; if (c == '\'') q = QChar(); continue; }
        if (q == '"') {
            cur += c;
            if (c == '\\' && i + 1 < n) cur += cmd[++i];
            else if (c == '"') q = QChar();
            continue;
        }
        if (c == '\\' && i + 1 < n) { cur += c; cur += cmd[++i]; continue; }
        if (c == '\'' || c == '"') { q = c; cur += c; continue; }
        if (c == '`') backtick = !backtick;
        if (c == '(') depth++;
        if (c == ')' && depth > 0) depth--;
        if (c == '&' && i + 1 < n && cmd[i + 1] == '&' && depth == 0 && !backtick) { segs << cur; cur.clear(); i++; continue; }
        cur += c;
    }
    segs << cur;
    return segs;
}

inline bool isBuiltin(const QString& s) { return s.size() > 1 && s[0] == '@' && s[1].isLetter(); }

// consecutive ordinary commands stay together so `cd x && prog` still works
inline QList<Piece> splitPieces(const QString& cmd) {
    const QStringList segs = andSegments(cmd);
    bool any = false;
    for (const QString& s : segs) any |= isBuiltin(s.trimmed());
    if (!any) return {{false, cmd}};
    QList<Piece> out;
    QStringList shell;
    auto flush = [&] { if (!shell.isEmpty()) { out.append({false, shell.join(" && ")}); shell.clear(); } };
    for (const QString& s : segs) {
        const QString t = s.trimmed();
        if (isBuiltin(t)) { flush(); out.append({true, t}); }
        else shell << t;
    }
    flush();
    return out;
}

// words the way a shell reads them (quotes and backslashes; no expansion)
inline QStringList shellWords(const QString& s) {
    QStringList out;
    QString cur;
    bool have = false;
    QChar q;
    for (int i = 0; i < s.size(); i++) {
        const QChar c = s[i];
        if (q == '\'') { if (c == '\'') q = QChar(); else cur += c; }
        else if (q == '"') {
            if (c == '"') q = QChar();
            else if (c == '\\' && i + 1 < s.size() && QString("\"\\$`").contains(s[i + 1])) cur += s[++i];
            else cur += c;
        }
        else if (c == '\'' || c == '"') { q = c; have = true; }
        else if (c == '\\' && i + 1 < s.size()) { cur += s[++i]; have = true; }
        else if (c.isSpace()) { if (have || !cur.isEmpty()) { out << cur; cur.clear(); have = false; } }
        else { cur += c; have = true; }
    }
    if (have || !cur.isEmpty()) out << cur;
    return out;
}

// words, quotes and VAR=value only: nothing a shell would expand, redirect or pipe
inline bool plainSegment(const QString& s) {
    QChar q;
    for (int i = 0; i < s.size(); i++) {
        const QChar c = s[i];
        if (q == '\'') { if (c == '\'') q = QChar(); continue; }
        if (c == '\\' && i + 1 < s.size()) { i++; continue; }
        if (q == '"') {
            if (c == '"') q = QChar();
            else if (c == '$' || c == '`') return false;
            continue;
        }
        if (c == '\'' || c == '"') { q = c; continue; }
        if (QString("|;<>&`$()*?[]~#!").contains(c)) return false;
    }
    return q.isNull();
}

// The step as pieces this program runs itself, one per && part (FlowRunner::runDirect), or nothing when some part needs a
// shell.  The project commands use no more than this, so on Windows the flow needs no bash.
inline QList<Piece> directPieces(const QString& cmd) {
    QList<Piece> out;
    for (const QString& s : andSegments(cmd)) {
        const QString t = s.trimmed();
        if (isBuiltin(t)) out.append({true, t});
        else if (!t.isEmpty() && plainSegment(t)) out.append({false, t, true});
        else return {};
    }
    return out;
}

// a built-in tool's entry point by name, or null
inline int (*builtinTool(const QString& name))(int, char**) {
    if (name == "fasm2frames") return fasm2frames_main;
    if (name == "bit2uf2") return bit2uf2_main;
    if (name == "sta-prep") return sta_prep_main;
    if (name == "bram-fom") return bram_fom_main;
    if (name == "pr-partial") return pr_partial_main;
    if (name == "pr-block-json") return pr_block_json_main;
    if (name == "pin-cells") return pin_cells_main;
    if (name == "at-gen") return at_gen_main;
    if (name == "at-decode") return at_decode_main;
    if (name == "bram-init") return bram_init_main;
    if (name == "autotune") return autotune_main;
    return nullptr;
}

// run a built-in tool by name; its output goes to the calling thread's toolio sink
inline int runBuiltinTool(const QString& name, const QStringList& args) {
    const auto fn = builtinTool(name);
    if (!fn) {
        toolio::err("synthgui: no built-in tool '%s'\n", name.toLocal8Bit().constData());
        return 127;
    }
    std::vector<QByteArray> store{name.toLocal8Bit()};
    for (const QString& a : args) store.push_back(a.toLocal8Bit());
    std::vector<char*> argv;
    for (auto& s : store) argv.push_back(s.data());
    argv.push_back(nullptr);
    try {
        return fn((int)store.size(), argv.data());
    } catch (const toolio::Exit& e) {
        return e.code;
    } catch (const std::exception& e) {
        toolio::err("synthgui: %s: %s\n", name.toLocal8Bit().constData(), e.what());
        return 1;
    }
}

// `PROGRAM --tool NAME args`: true if that is what was asked for, with the exit code in rc.  Before any Qt application
// object exists, so the tools are quick.
inline bool toolMain(const char* program, int argc, char** argv, int& rc) {
    if (argc < 3 || strcmp(argv[1], "--tool")) return false;
    char** targv = argv + 2;
    const int targc = argc - 2;
    // a third-party tool linked in (tools/embedded/): the flow starts it so, as a process of its own
    if (const embedded::Tool* t = embedded::forProgram(targv[0])) { rc = t->main(targc, targv); return true; }
    if (auto fn = builtinTool(targv[0])) { rc = fn(targc, targv); return true; }
    std::string linked;
    for (const embedded::Tool& t : embedded::tools()) linked += std::string(", ") + t.program;
    fprintf(stderr, "%s: no built-in tool '%s' (fasm2frames, bit2uf2, sta-prep, bram-fom, bram-init, pr-partial, pr-block-json, pin-cells, at-gen, at-decode, autotune%s)\n",
            program, targv[0], linked.c_str());
    rc = 2;
    return true;
}

// --set-option key=value ...: change the options and save them in the project file
inline bool setOptions(Project& p, const QStringList& kvs, QString& err) {
    for (const QString& kv : kvs) {
        const QString k = kv.section('=', 0, 0), v = kv.section('=', 1);
        if (v.isEmpty()) p.options.remove(k);
        else p.options[k] = v;
    }
    p.applyOptions();
    return p.saveOptions(err);
}

// --print-command STEP
inline int printCommand(const Project& p, const QString& id) {
    for (const Step& s : p.steps)
        if (s.id == id) { printf("%s\n", qPrintable(p.expand(s.command))); return 0; }
    fprintf(stderr, "no step %s\n", qPrintable(id));
    return 2;
}

// ---------------------------------------------------------------- settings
// Per user, not per project. SYNTHGUI_SETTINGS=file.ini keeps them in that file instead (for scripts and tests).
inline QSettings appSettings() {
    const QString file = qEnvironmentVariable("SYNTHGUI_SETTINGS");
    return file.isEmpty() ? QSettings() : QSettings(file, QSettings::IniFormat);
}
// Flow: which steps Run all (and --run all) calls, by step id, for every project. A step with no box ticked or cleared yet is
// on, except a non-volatile one (a UF2 copied to the board's USB drive, which writes its flash): that one follows uf2/writeOnRunAll,
// the setting this replaces, which is read but no longer written, and is off until somebody turns it on.
inline bool runAllStep(const QString& id, bool nonvolatile) {
    QSettings s = appSettings();
    const QString k = "flow/runAll/" + id;
    if (s.contains(k)) return s.value(k).toBool();
    return nonvolatile ? s.value("uf2/writeOnRunAll", false).toBool() : true;
}
inline void setRunAllStep(const QString& id, bool on) { appSettings().setValue("flow/runAll/" + id, on); }

// ---------------------------------------------------------------- runner
// Runs steps one after another, stopping at the first that fails: each in the work directory, its output to <work>/<step>.log
// and its result to <work>/<step>.status.  The owner hears of it through the callbacks.
class FlowRunner final : public QObject {
public:
    std::function<void(const Step&, const QString& cmd)> onStart;
    std::function<void(const QByteArray&)> onOutput;
    std::function<void(const Step&, int code, double secs)> onStepDone;
    std::function<void(bool ok)> onDone;  // every step ran, or one failed

    explicit FlowRunner(const Project& p) : m_p(p) {}
    ~FlowRunner() override {
        if (m_toolThread) {            // a built-in tool is still running: let it finish
            m_toolThread->wait();
            delete m_toolThread;
        }
    }
    bool busy() const { return m_proc || m_toolThread; }
    // the steps of Run all: those Settings > Flow ticks (left gets the labels of the others)
    static QList<Step> runAllSteps(const Project& p, QStringList* left = nullptr) {
        QList<Step> r;
        for (const Step& s : p.steps) {
            if (!runAllStep(s.id, s.nonvolatile)) { if (left) *left << s.label; continue; }
            r << s;
        }
        return r;
    }
    // the steps --run names (ids, or "all"), in the project's order
    static QList<Step> namedSteps(const Project& p, const QStringList& ids, const char* program) {
        QList<Step> steps;
        QStringList left;
        const QList<Step> all = runAllSteps(p, &left);
        for (const Step& s : p.steps)
            if (ids.contains(s.id) || (ids.contains("all") && all.contains(s))) steps << s;
        if (ids.contains("all") && !left.isEmpty())
            fprintf(stderr, "%s: --run all leaves out %s (Settings > Flow ticks the tools it calls, or name the step)\n",
                    program, qPrintable(left.join(", ")));
        return steps;
    }
    void run(const QList<Step>& steps) {
        if (busy()) return;
        m_queue = steps;
        next();
    }
    void stop() {
        m_queue.clear();
        m_pieces.clear();                      // a built-in tool in a worker thread is let finish; nothing follows it
        if (m_proc) m_proc->kill();
    }

private:
    void next() {
        if (m_queue.isEmpty()) {
            if (onDone) onDone(true);
            return;
        }
        m_cur = m_queue.takeFirst();
        const QString cmd = m_p.expand(m_cur.command);
        m_logFile.setFileName(m_p.logPath(m_cur.id));
        m_logFile.open(QIODevice::WriteOnly | QIODevice::Truncate);
        if (onStart) onStart(m_cur, cmd);
        m_t0 = QDateTime::currentMSecsSinceEpoch();
        m_pieces = splitPieces(cmd);
        // without a shell when the command allows it: then the flow needs no bash (and no MSYS) at all. Elsewhere too when
        // the third-party tools are linked in (tools/embedded/): a shell would look for their separate executables
#ifndef Q_OS_WIN
        if (!embedded::tools().empty())
#endif
        {
            m_cwd = m_p.work;
            if (const QList<Piece> d = directPieces(cmd); !d.isEmpty()) m_pieces = d;
        }
        runPiece();
    }
    void appendLog(const QByteArray& b) {
        m_logFile.write(b);
        m_logFile.flush();  // the file is read while the step runs (batch mode, tail -f)
        if (onOutput) onOutput(b);
    }
    // the next piece of the step's command: a built-in tool in this process, or commands for bash
    void runPiece() {
        if (m_pieces.isEmpty()) { finishStep(0); return; }
        const Piece p = m_pieces.takeFirst();
        if (p.builtin) runBuiltin(p.text);
        else if (p.direct) runDirect(p.text);
        else runShell(p.text);
    }
    void pieceDone(int code) {
        if (code || m_pieces.isEmpty()) finishStep(code);
        else runPiece();
    }
    void startProcess(const QString& exe, const QStringList& args, const QString& cwd, const QProcessEnvironment& env) {
        m_proc = new QProcess(this);
        m_proc->setProcessChannelMode(QProcess::MergedChannels);
        m_proc->setWorkingDirectory(cwd);
        m_proc->setProcessEnvironment(env);
        connect(m_proc, &QProcess::readyRead, this, [this] { appendLog(m_proc->readAll()); });
        connect(m_proc, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), this, [this](int code, QProcess::ExitStatus) {
            m_proc->deleteLater();
            m_proc = nullptr;
            pieceDone(code);
        });
        connect(m_proc, &QProcess::errorOccurred, this, [this, exe](QProcess::ProcessError e) {
            if (e != QProcess::FailedToStart) return;  // anything else ends in finished()
            m_proc->deleteLater();
            m_proc = nullptr;
            appendLog((exe + ": cannot run\n").toLocal8Bit());
            pieceDone(127);
        });
        m_proc->start(exe, args);
    }
    void runShell(const QString& cmd) { startProcess(bashPath(), {"-c", cmd}, m_p.work, toolEnvironment()); }
    static QProcessEnvironment toolEnvironment() {
        QProcessEnvironment env = Project::bundled() ? Project::bundledEnvironment() : QProcessEnvironment::systemEnvironment();
#ifdef Q_OS_WIN
        // The tools are MINGW64 programs (scripts/build-deps.sh).  scripts/package-windows.sh puts their DLLs beside them;
        // run from the checkout they come from MSYS2 (MSYS2_ROOT if not C:/msys64).
        const QString mingw = QDir::toNativeSeparators(env.value("MSYS2_ROOT", "C:/msys64") + "/mingw64/bin");
        if (QFileInfo::exists(mingw)) env.insert("PATH", mingw + ";" + env.value("PATH"));
#endif
        return env;
    }
    // one && part of a step (directPieces): VAR=value prefixes, then cd, mkdir [-p], cp or sync done here, or a program
    // started without a shell, in the directory the step has cd'd to
    void runDirect(const QString& text) {
        QStringList w = shellWords(text);
        QProcessEnvironment env = toolEnvironment();
        static const QRegularExpression assign("^[A-Za-z_][A-Za-z0-9_]*=");
        while (!w.isEmpty() && assign.match(w[0]).hasMatch()) {
            const int eq = w[0].indexOf('=');
            env.insert(w[0].left(eq), w[0].mid(eq + 1));
            w.removeFirst();
        }
        auto path = [this](const QString& p) { return QDir(m_cwd).absoluteFilePath(p); };
        auto fail = [this](const QString& msg) { appendLog((msg + "\n").toLocal8Bit()); pieceDone(1); };
        if (w.isEmpty()) { pieceDone(0); return; }
        const QString prog = w.takeFirst();
        if (prog == "cd") {
            const QString d = path(w.value(0, QDir::homePath()));
            if (!QFileInfo(d).isDir()) return fail("cd: " + d + ": no such directory");
            m_cwd = d;
            pieceDone(0);
            return;
        }
        if (prog == "mkdir") {
            for (const QString& a : w)
                if (a != "-p" && !QDir().mkpath(path(a))) return fail("mkdir: cannot create " + path(a));
            pieceDone(0);
            return;
        }
        if (prog == "cp") {
            if (w.size() < 2) return fail("cp: missing operand");
            const QString dst = path(w.takeLast());
            for (const QString& s : w) {
                const QString to = QFileInfo(dst).isDir() ? QDir(dst).filePath(QFileInfo(s).fileName()) : dst;
                QFile::remove(to);
                if (!QFile::copy(path(s), to)) return fail("cp: cannot copy " + path(s) + " to " + to);
            }
            pieceDone(0);
            return;
        }
        if (prog == "sync" || prog == "true") { pieceDone(0); return; }
        // a path as the step wrote it (CreateProcess adds .exe), or a name looked up on the tools' PATH
        QString exe = prog.contains('/') || prog.contains('\\') ? path(prog)
                    : QStandardPaths::findExecutable(prog, env.value("PATH").split(QDir::listSeparator(), Qt::SkipEmptyParts));
        // a third-party tool linked into this program (tools/embedded/): this program with --tool, in a process of
        // its own as the separate executable would be, so the package has one executable to sign
        if (const embedded::Tool* t = embedded::forProgram(prog.toStdString())) {
            appendLog(QString("(%1: the copy linked into synthgui)\n").arg(t->program).toLocal8Bit());
            exe = QCoreApplication::applicationFilePath();
            w.prepend(QString::fromUtf8(t->program));
            w.prepend("--tool");
            // OpenSTA: tcl86.dll looks for Tcl's script library beside itself, which is now synthgui's directory
            const QString tcl = Project::repoRoot() + "/build-deps/prefix/lib/tcl8.6";
            if (!strcmp(t->program, "sta") && !env.contains("TCL_LIBRARY") && QFileInfo::exists(tcl + "/init.tcl"))
                env.insert("TCL_LIBRARY", QDir::toNativeSeparators(tcl));
        }
        if (exe.isEmpty()) return fail(prog + ": command not found");
        startProcess(exe, w, m_cwd, env);
    }
    static QString bashPath() {
#ifdef Q_OS_WIN
        // bash from Git for Windows or MSYS2; System32\bash.exe is the WSL launcher, which sees other paths
        for (const QString& dir : qEnvironmentVariable("PATH").split(';', Qt::SkipEmptyParts)) {
            const QString exe = QDir(dir).filePath("bash.exe");
            if (QFileInfo(exe).isExecutable() && !QDir::cleanPath(dir).endsWith("/System32", Qt::CaseInsensitive))
                return exe;
        }
        // Git for Windows puts only git.exe on the PATH (Git\cmd); bash is in Git\bin
        const QString git = QStandardPaths::findExecutable("git");
        if (!git.isEmpty()) {
            const QString exe = QFileInfo(git).dir().filePath("../bin/bash.exe");
            if (QFileInfo::exists(exe)) return QDir::cleanPath(exe);
        }
        return "bash";
#else
        return "/bin/bash";
#endif
    }
    // a worker thread runs the tool; what it prints is posted to this thread, in order, ahead of its result
    void runBuiltin(const QString& text) {
        const QStringList words = shellWords(text);
        const QString name = words.value(0).mid(1).replace('_', '-');
        const QStringList args = words.mid(1);
        struct LogSink : toolio::Sink {
            FlowRunner* r;
            void write(bool, const char* d, size_t n) override {
                const QByteArray b(d, (qsizetype)n);
                FlowRunner* run = r;
                QMetaObject::invokeMethod(run, [run, b] { run->appendLog(b); }, Qt::QueuedConnection);
            }
        };
        m_toolThread = QThread::create([this, name, args] {
            LogSink sink;
            sink.r = this;
            toolio::sink = &sink;
            const int code = runBuiltinTool(name, args);
            toolio::sink = nullptr;
            QMetaObject::invokeMethod(this, [this, code] {
                m_toolThread->wait();
                delete m_toolThread;
                m_toolThread = nullptr;
                pieceDone(code);
            }, Qt::QueuedConnection);
        });
        m_toolThread->start();
    }
    void finishStep(int code) {
        m_logFile.close();
        const double secs = (QDateTime::currentMSecsSinceEpoch() - m_t0) / 1000.0;
        QFile st(m_p.work + "/" + m_cur.id + ".status");
        if (st.open(QIODevice::WriteOnly)) st.write(QString("%1 %2\n").arg(code).arg(secs, 0, 'f', 0).toUtf8());
        st.close();
        if (onStepDone) onStepDone(m_cur, code, secs);
        if (code) {
            m_queue.clear();
            if (onDone) onDone(false);
            return;
        }
        next();
    }

    const Project& m_p;  // the owner's: its options change between runs
    QList<Step> m_queue;
    Step m_cur;
    QProcess* m_proc = nullptr;
    QThread* m_toolThread = nullptr;
    QList<Piece> m_pieces;
    QString m_cwd;  // where a step's `cd` has gone (runDirect)
    QFile m_logFile;
    qint64 m_t0 = 0;
};
