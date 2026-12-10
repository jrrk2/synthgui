// synthcli: the flow from the command line, with no graphics library (QtCore only)
//
// The same project files, steps, options and built-in tools as synthgui (project.h, flow.h, tools/), for machines with no
// display and no GUI libraries installed.
//
//   synthcli --project p.json                         list the project's steps
//   synthcli --project p.json --run synth,pnr         run steps (or all), printing their output; exits 1 if one fails
//   synthcli --project p.json --print-command synth   print a step's command
//   synthcli --project p.json --set-option key=value  change an option in the project file
//   synthcli --tool NAME args                         run a built-in tool

#include <QCommandLineParser>
#include <QTimer>

#include "flow.h"

int main(int argc, char** argv) {
    int rc = 0;
    if (toolMain("synthcli", argc, argv, rc)) return rc;
    QCoreApplication app(argc, argv);
    // the same settings as synthgui
    QCoreApplication::setOrganizationDomain("kimmitt.uk");
    QCoreApplication::setApplicationName("synthgui");
    QCommandLineParser cl;
    cl.setApplicationDescription("The open FPGA flow from the command line. With only --project, lists the project's steps.\n"
                                 "--tool NAME args (first on the command line) runs a built-in tool.");
    cl.addHelpOption();
    cl.addOption({"project", "project file (JSON)", "file"});
    cl.addOption({"run", "run these steps (comma-separated ids, or all)", "steps"});
    cl.addOption({"work", "use this work directory instead of the project's own", "dir"});
    cl.addOption({"print-command", "print a step's command, the options applied, and exit", "step"});
    cl.addOption({"set-option", "turn an option on with this value, or off with an empty one, and save it in the "
                                "project (repeatable; keys as in the project's \"options\")", "key=value"});
    cl.addOption({"quiet", "do not print the steps' output (it is always in <work>/<step>.log)"});
    cl.process(app);
    auto fail = [](const QString& m) { fprintf(stderr, "synthcli: %s\n", qPrintable(m)); return 2; };
    if (!cl.positionalArguments().isEmpty()) return fail("unexpected argument " + cl.positionalArguments().first());
    if (!cl.isSet("project")) return fail("--project p.json is needed (--help lists the options)");
    if (cl.isSet("work")) Project::workOverride = QDir(cl.value("work")).absoluteFilePath(".");

    Project p;
    QString err;
    if (!p.load(cl.value("project"), err)) return fail(err);
    if (cl.isSet("set-option")) {
        if (!setOptions(p, cl.values("set-option"), err)) return fail(err);
        if (!cl.isSet("print-command") && !cl.isSet("run")) return 0;
    }
    if (cl.isSet("print-command")) return printCommand(p, cl.value("print-command"));
    if (!cl.isSet("run")) {
        for (const Step& s : p.steps)
            printf("%-16s %s%s\n", qPrintable(s.id), qPrintable(s.label), s.nonvolatile ? " (writes non-volatile memory)" : "");
        return 0;
    }

    const QStringList ids = cl.value("run").split(',', Qt::SkipEmptyParts);
    if (ids.isEmpty()) return fail("--run names no step");
    for (const QString& id : ids) {
        bool known = id == "all";
        for (const Step& s : p.steps) known |= s.id == id;
        if (!known) return fail("no step " + id);
    }
    if (!QDir().mkpath(p.work)) return fail("cannot create " + p.work);
    const bool quiet = cl.isSet("quiet");
    FlowRunner run(p);
    run.onStart = [quiet](const Step& s, const QString& cmd) {
        printf("==== %s\n", qPrintable(s.label));
        if (!quiet) printf("$ %s\n", qPrintable(cmd));
        fflush(stdout);
    };
    if (!quiet)
        run.onOutput = [](const QByteArray& b) {
            fwrite(b.constData(), 1, (size_t)b.size(), stdout);
            fflush(stdout);
        };
    run.onStepDone = [&p](const Step& s, int code, double secs) {
        printf("==== %s: %s (%.0f s)\n", qPrintable(s.label), code ? "FAILED" : "ok", secs);
        fflush(stdout);
        if (code) fprintf(stderr, "synthcli: %s failed (exit %d), see %s\n", qPrintable(s.id), code, qPrintable(p.logPath(s.id)));
    };
    run.onDone = [](bool ok) { QCoreApplication::exit(ok ? 0 : 1); };
    QTimer::singleShot(0, &run, [&] { run.run(FlowRunner::namedSteps(p, ids, "synthcli")); });
    return app.exec();
}
