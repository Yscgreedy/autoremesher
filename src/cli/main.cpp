/*
 * AutoRemesher headless CLI.
 *
 * The remeshing core (src/core) has no Qt dependency.  This executable is the only
 * entry point: it loads an OBJ, runs one remesh, writes a quad OBJ, and optionally
 * speaks the JSON-lines protocol documented in docs/cli-protocol.md so the Go GUI
 * can drive it without any Qt code in the process.
 *
 * The run itself lives in cli_run_stages.cpp, one function per stage, because a
 * single 953-line main() could not be read: every local stayed live from the first
 * line to the last.  RunContext (cli_run_stages.h) names the working set, and the
 * call order below IS the protocol - the emitLine() sequence and the exit codes
 * are what a caller observes.
 */

#include "cli_run_stages.h"

#include <cstdio>

#if defined(AR_USE_MIMALLOC) && (defined(_WIN32) || defined(__APPLE__))
#include <mimalloc-new-delete.h>
#endif

using namespace cli;

int main(int argc, char** argv)
{
    RunContext ctx;
    ctx.argv0 = nullptr != argv ? argv[0] : "";

    // The stages run in this order because each one's stdout writes, warnings and
    // exit code are part of the contract: parsing, then the import, then the
    // banner, then the policy the imported scene decides, then the run itself.
    if (const auto exitCode = parseAndPrepareStage(ctx, argc, argv))
        return *exitCode;
    if (const auto exitCode = loadInputStage(ctx))
        return *exitCode;

    announceStage(ctx);
    prepareRunPolicyStage(ctx);

    // A multi-node .glb into a .glb output is its own run: it owns the budget
    // split and the exit code, and nothing below applies.
    if (const auto exitCode = runMultiMeshStage(ctx))
        return *exitCode;

    startRemeshStage(ctx);
    if (const auto exitCode = runCheckOnlyStage(ctx))
        return *exitCode;
    if (const auto exitCode = executeRemeshStage(ctx))
        return *exitCode;

    // From here the output exists in memory and the rest is measurement, writing,
    // and reporting, in that order.
    collectResultStage(ctx);
    measureDiagnosticsStage(ctx);
    resolveOutputPathsStage(ctx);

    if (const auto exitCode = bakeStage(ctx))
        return *exitCode;
    // Normalization runs after the bake and before the collision body, because the
    // body has to live in the space the written mesh lives in.
    normalizeAndCollideStage(ctx);

    if (const auto exitCode = writeObjStage(ctx))
        return *exitCode;
    writeDiagnosticStage(ctx);
    if (const auto exitCode = writeGlbStage(ctx))
        return *exitCode;
    if (const auto exitCode = writeSidecarsStage(ctx))
        return *exitCode;

    // The report describes the files, not the arrays: read back what was written.
    measureExportedStage(ctx);
    measureUvStage(ctx);
    reportHealthStage(ctx);
    reportBudgetStage(ctx);
    reportAdviceStage(ctx);
    emitResultStage(ctx);
    return 0;
}
