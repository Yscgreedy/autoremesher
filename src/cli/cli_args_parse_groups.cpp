/*
 * AutoRemesher headless CLI - the argument parser split by parameter category.
 *
 * Each function below owns one spelling category, so "where is --uv-margin
 * handled" has one answer; parseArgs() in cli_args.cpp is the dispatcher plus the
 * two fallbacks that are not flags at all (one bare input path, unknown switches).
 *
 * A group reads its argument through ArgCursor, which also carries the shared
 * readers (value(), number(), seenInput, argv0(), hasValueNext()).  Error text,
 * exit codes and the order errors are reported in are part of the contract:
 * tools/eqcheck.py and the contract cases pin them down.
 *
 * The categories are disjoint by construction, so the order the dispatcher walks
 * them in cannot change an answer.
 */
#include "cli_args_parse_groups.h"

#include "cli_internal.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace cli {

// The two answers that end the run before anything is configured.
ArgResult parseHelpOrVersionArg(ArgCursor* cursor, Options* options, int* exitCode)
{
    (void)options;
    const std::string& arg = cursor->arg;
    if (arg == "-h" || arg == "--help") {
        fputs(usageText(), stdout);
        *exitCode = 0;
        return ArgResult::Stop;
    } else if (arg == "--help-all") {
        // The same table, unfiltered: the advanced knobs, the legacy
        // algorithms and the deprecated spellings with their replacement.
        fputs(usageAllText(), stdout);
        *exitCode = 0;
        return ArgResult::Stop;
    } else if (arg == "-v" || arg == "--version") {
        // Version, commit, build timestamp and the size of this very file: a
        // report that cites only "1.2.0" points at whichever build the reader
        // happens to have, and two of them were not the same binary.
        printf("AutoRemesher %s\n", versionLine(cursor->argv0()).c_str());
        *exitCode = 0;
        return ArgResult::Stop;
    } else {
        return ArgResult::NotMatched;
    }
    return ArgResult::Consumed;
}

// Paths: what is read, what is written, and the sidecars written beside it.
ArgResult parseIoArg(ArgCursor* cursor, Options* options, int* exitCode)
{
    const std::string& arg = cursor->arg;
    if (arg == "-i" || arg == "--input") {
        options->input = cursor->value();
        cursor->seenInput = !options->input.empty();
    } else if (arg == "-o" || arg == "--output") {
        options->output = cursor->value();
    } else if (arg == "--density-from-vertex-color") {
        options->densityFromVertexColor = true;
    } else if (arg == "--density-map") {
        options->densityMapPath = cursor->value();
    } else if (arg == "--material-boundaries") {
        options->materialBoundaries = true;
    } else if (arg == "--preset-file") {
        options->presetFile = cursor->value();
    } else if (arg == "--unit-hint") {
        const std::string unit = cursor->value();
        if (unit == "mm" || unit == "cm" || unit == "m") {
            options->unitHint = unit;
        } else {
            fprintf(stderr, "unknown unit '%s' (mm|cm|m)\n", unit.c_str());
            *exitCode = 1;
            return ArgResult::Stop;
        }
    } else if (arg == "--report") {
        options->reportPath = cursor->value();
        if (options->reportPath.empty()) {
            fprintf(stderr, "--report needs a path\n");
            *exitCode = 1;
            return ArgResult::Stop;
        }
    } else if (arg == "--report-handles") {
        options->reportHandles = true;
    } else {
        return ArgResult::NotMatched;
    }
    return ArgResult::Consumed;
}

// The quad budget and the density knobs a preset fills in.
ArgResult parseGeometryArg(ArgCursor* cursor, Options* options, int* exitCode)
{
    const std::string& arg = cursor->arg;
    if (arg == "-q" || arg == "--target-quads") {
        const double parsed = cursor->number(exitCode);
        if (*exitCode)
            return ArgResult::Stop;
        // The budget used to be raised to 1 in silence, which turned "I asked for
        // 0" into "I got one quad" with nothing in the report saying so.  Refuse
        // it instead, as --assume-yield does.
        if (!(parsed >= 1.0)) {
            fprintf(stderr,
                "--target-quads %g is out of range: the budget must be at least 1 quad\n",
                parsed);
            *exitCode = 1;
            return ArgResult::Stop;
        }
        options->targetQuads = static_cast<size_t>(parsed);
    } else if (arg == "--adaptivity") {
        options->adaptivity = cursor->number(exitCode);
    } else if (arg == "--anisotropy") {
        options->anisotropy = cursor->number(exitCode);
    } else if (arg == "--auto-groups") {
        const std::string mode = cursor->value();
        if (mode != "off" && mode != "crease" && mode != "uv-chart") {
            fprintf(stderr, "--auto-groups requires off, crease or uv-chart\n");
            *exitCode = 1;
            return ArgResult::Stop;
        }
        options->autoCreaseGroups = mode == "crease";
        options->autoUvChartGroups = mode == "uv-chart";
    } else if (arg == "--sharp-edge") {
        options->sharpEdgeDegrees = cursor->number(exitCode);
    } else if (arg == "--smooth-normal") {
        options->smoothNormalDegrees = cursor->number(exitCode);
    } else if (arg == "--edge-scaling") {
        options->edgeScaling = cursor->number(exitCode);
    } else if (arg == "--preset" || arg == "--model-type") {
        std::string type = cursor->value();
        if (type.empty())
            type = "organic";
        if (type == "hardsurface" || type == "hard")
            type = "hard-surface";
        if (nullptr == findPreset(type)) {
            fprintf(stderr, "unknown preset '%s' (known:", type.c_str());
            for (const Preset& preset : presetSpan())
                fprintf(stderr, " %s", preset.name);
            fprintf(stderr, ")\n");
            *exitCode = 1;
            return ArgResult::Stop;
        }
        options->preset = type;
        options->featurePolicy = findPreset(type)->featurePolicy;
    } else if (arg == "--exact-target-quads") {
        options->exactTargetQuads = true;
    } else if (arg == "--legacy-target-quads") {
        options->exactTargetQuads = false;
    } else if (arg == "--absolute-tolerance") {
        options->relativeTolerance = false;
    } else if (arg == "--relative-tolerance") {
        options->relativeTolerance = true;
    } else if (arg == "--keep-island-fraction") {
        options->keepIslandFraction = cursor->number(exitCode);
    } else if (arg == "--keep-all-islands") {
        options->keepIslandFraction = 1e-9;
    } else if (arg == "--threads") {
        options->threads = static_cast<int>(cursor->number(exitCode));
    } else if (arg == "--auto-select") {
        options->autoSelect = true;
    } else if (arg == "--auto-candidates") {
        const int n = static_cast<int>(cursor->number(exitCode));
        if (*exitCode)
            return ArgResult::Stop;
        // The count has a real interval (2..6) and a request outside it used to be
        // clamped without a word; refuse it, as --assume-yield does.
        if (n < 2 || n > 6) {
            fprintf(stderr,
                "--auto-candidates %d is out of range: the candidate count must be "
                "within 2..6\n",
                n);
            *exitCode = 1;
            return ArgResult::Stop;
        }
        options->autoCandidates = n;
    } else if (arg == "--check-only") {
        options->checkOnly = true;
    } else if (arg == "--max-aspect") {
        options->maxAspect = cursor->number(exitCode);
    } else if (arg == "--min-remesh-faces") {
        const long long faces = static_cast<long long>(cursor->number(exitCode));
        if (faces < 0) {
            fprintf(stderr, "--min-remesh-faces must be >= 0\n");
            *exitCode = 1;
            return ArgResult::Stop;
        }
        options->minRemeshFaces = static_cast<size_t>(faces);
    } else if (arg == "--upsample-smooth") {
        options->upsampleSmooth = true;
    } else if (arg == "--no-upsample-smooth") {
        options->upsampleSmooth = false;
    } else if (arg == "--upsample-levels") {
        // A level count is a power of four in triangles, so 1..4 covers
        // everything the ceiling below would allow anyway; refusing here beats
        // a silent clamp that leaves the caller thinking it asked for 6.
        const long long levels = static_cast<long long>(cursor->number(exitCode));
        if (levels < 1 || levels > 4) {
            fprintf(stderr, "--upsample-levels must be 1..4\n");
            *exitCode = 1;
            return ArgResult::Stop;
        }
        options->upsampleLevels = static_cast<int>(levels);
    } else if (arg == "--upsample-mode") {
        const std::string mode = cursor->value();
        if (mode == "loop" || mode == "phong") {
            options->upsampleMode = mode;
        } else {
            fprintf(stderr, "unknown upsample mode '%s' (loop|phong)\n", mode.c_str());
            *exitCode = 1;
            return ArgResult::Stop;
        }
    } else if (arg == "--feature-deg") {
        const double degrees = cursor->number(exitCode);
        // The crease mask clamps to [1, 179] because a dihedral cannot
        // distinguish anything narrower; accepting a wider range here only
        // produced a report that echoed a threshold the geometry never used.
        if (!(degrees >= 1.0) || degrees > 179.0) {
            fprintf(stderr,
                "--feature-deg %g is out of range: the feature angle must be within "
                "1..179 (the crease mask clamps to the same interval)\n",
                degrees);
            *exitCode = 1;
            return ArgResult::Stop;
        }
        options->featureDegrees = degrees;
    } else {
        return ArgResult::NotMatched;
    }
    return ArgResult::Consumed;
}

// Welding, hole filling, and the island / debris cleanup done before solving.
ArgResult parseHoleAndCleanupArg(ArgCursor* cursor, Options* options, int* exitCode)
{
    const std::string& arg = cursor->arg;
    if (arg == "--weld-patches") {
        options->weldPatches = true;
    } else if (arg == "--graded-holes") {
        options->gradedHoles = true;
    } else if (arg == "--legacy-holes") {
        options->gradedHoles = false;
    } else if (arg == "--projected-caps") {
        options->projectedCaps = true;
    } else if (arg == "--keep-open-boundaries") {
        options->keepOpenBoundaries = true;
    } else if (arg == "--no-seal-closed-holes") {
        options->sealClosedInputHoles = false;
    } else if (arg == "--seal-closed-holes") {
        options->sealClosedInputHoles = true;
    } else if (arg == "--no-clean-degenerate") {
        options->cleanDegenerate = false;
    } else if (arg == "--clean-degenerate") {
        options->cleanDegenerate = true;
    } else if (arg == "--remove-debris-ratio") {
        const double ratio = cursor->number(exitCode);
        if (*exitCode)
            return ArgResult::Stop;
        if (ratio < 0.0 || ratio > 1.0) {
            fprintf(stderr, "invalid --remove-debris-ratio (expected 0..1)\n");
            *exitCode = 1;
            return ArgResult::Stop;
        }
        options->removeDebrisRatio = ratio;
    } else if (arg == "--min-island-faces") {
        const double raw = cursor->number(exitCode);
        if (*exitCode)
            return ArgResult::Stop;
        if (raw < 0.0 || raw > 100000000.0) {
            fprintf(stderr, "invalid --min-island-faces (expected 0..100000000)\n");
            *exitCode = 1;
            return ArgResult::Stop;
        }
        options->minIslandFaces = static_cast<size_t>(raw);
    } else if (arg == "--auto-fix-winding") {
        options->autoFixWinding = true;
    } else if (arg == "--fill-small-holes") {
        const double raw = cursor->number(exitCode);
        if (*exitCode)
            return ArgResult::Stop;
        if (raw < 0.0 || raw > 10000.0) {
            fprintf(stderr, "invalid --fill-small-holes (expected 0..10000)\n");
            *exitCode = 1;
            return ArgResult::Stop;
        }
        options->fillSmallHoles = static_cast<size_t>(raw);
    } else if (arg == "--stitch-cracks-tolerance") {
        // The same fraction-of-diagonal spelling --weld-input-tolerance uses, and
        // refused above 0.5 for the same reason: a tolerance that coarse welds the
        // model into a point, and a caller who typed it deserves to hear that the
        // mesh it gets back is not the mesh it handed over.
        const double raw = cursor->number(exitCode);
        if (*exitCode)
            return ArgResult::Stop;
        if (raw < 0.0 || raw > 0.5) {
            fprintf(stderr,
                "--stitch-cracks-tolerance %g is out of range: the fraction of the bounding-box "
                "diagonal must be within 0..0.5 (0 = off, the default)\n",
                raw);
            *exitCode = 1;
            return ArgResult::Stop;
        }
        options->stitchCracksTolerance = raw;
    } else if (arg == "--repair-non-manifold") {
        options->repairNonManifold = true;
    } else if (arg == "--simplify-genus") {
        options->simplifyGenus = true;
    } else if (arg == "--genus-voxel-scale") {
        const double raw = cursor->number(exitCode);
        if (*exitCode)
            return ArgResult::Stop;
        if (raw < 0.25 || raw > 4.0) {
            fprintf(stderr,
                "--genus-voxel-scale %g is out of range: the voxel edge as a multiple of the "
                "median triangle edge must be within 0.25..4 (default 1)\n",
                raw);
            *exitCode = 1;
            return ArgResult::Stop;
        }
        options->genusVoxelScale = raw;
    } else if (arg == "--genus-seal-radius") {
        const double raw = cursor->number(exitCode);
        if (*exitCode)
            return ArgResult::Stop;
        if (raw < 1.0 || raw > 8.0 || raw != std::floor(raw)) {
            fprintf(stderr,
                "--genus-seal-radius %g is out of range: the morphological closing radius in "
                "voxels must be a whole number within 1..8 (default 2)\n",
                raw);
            *exitCode = 1;
            return ArgResult::Stop;
        }
        options->genusSealRadius = static_cast<size_t>(raw);
    } else if (arg == "--weld-input-tolerance") {
        // A fraction of the bbox diagonal.  Refused rather than clamped above 0.5:
        // a number that coarse welds the model into a point, and a caller that
        // typed it deserves to hear that the mesh it gets back is not the mesh it
        // handed over.
        const double raw = cursor->number(exitCode);
        if (*exitCode)
            return ArgResult::Stop;
        if (raw < 0.0 || raw > 0.5) {
            fprintf(stderr,
                "--weld-input-tolerance %g is out of range: the fraction of the bounding-box "
                "diagonal must be within 0..0.5 (0 = off, the default)\n",
                raw);
            *exitCode = 1;
            return ArgResult::Stop;
        }
        options->weldInputTolerance = raw;
    } else {
        return ArgResult::NotMatched;
    }
    return ArgResult::Consumed;
}

// The solve itself: cover attempts, twist relaxation, curl handling, assumed yield.
ArgResult parseSolverArg(ArgCursor* cursor, Options* options, int* exitCode)
{
    const std::string& arg = cursor->arg;
    if (arg == "--local-remesh") {
        options->localRemesh = true;
    } else if (arg == "--subd-limit-fit") {
        options->subdLimitFit = true;
    } else if (arg == "--no-subd-limit-fit") {
        options->subdLimitFit = false;
    } else if (arg == "--twist-relax") {
        options->twistRelax = static_cast<int>(cursor->number(exitCode));
    } else if (arg == "--twist-relax-strength") {
        options->twistRelaxStrength = cursor->number(exitCode);
    } else if (arg == "--no-flow-metrics") {
        options->measureFlow = false;
    } else if (arg == "--cover-attempts") {
        options->coverAttempts = static_cast<int>(cursor->number(exitCode));
    } else if (arg == "--assume-yield") {
        // The same interval the core's BudgetCalibration clamp enforces, kept
        // here as a refusal rather than a silent clamp: a caller that asked for
        // 1.5 deserves to know the number it typed did not take effect.
        const double yield = cursor->number(exitCode);
        if (!(yield >= 0.5) || yield > 1.2) {
            fprintf(stderr,
                "--assume-yield %g is out of range: the extraction yield must be "
                "within 0.5..1.2 (the budget solve clamps to the same interval)\n",
                yield);
            *exitCode = 1;
            return ArgResult::Stop;
        }
        options->assumeYield = yield;
    } else if (arg == "--candidate-budget-gate") {
        options->candidateBudgetGate = true;
    } else if (arg == "--curl-mode") {
        const std::string mode = cursor->value();
        if (mode == "full")
            options->curlMode = 0;
        else if (mode == "angle-v" || mode == "2f" || mode == "2F")
            options->curlMode = 1;
        else {
            fprintf(stderr, "unknown curl mode '%s' (full|angle-v)\n", mode.c_str());
            *exitCode = 1;
            return ArgResult::Stop;
        }
    } else if (arg == "--deviation") {
        options->measureDeviation = true;
    } else {
        return ArgResult::NotMatched;
    }
    return ArgResult::Consumed;
}

// UV charts: the chart mode, packing, margins, and the overlap budget.
ArgResult parseUvArg(ArgCursor* cursor, Options* options, int* exitCode)
{
    const std::string& arg = cursor->arg;
    if (arg == "--uv-pack-items") {
        const std::string items = cursor->value();
        if (items == "chart" || items == "chart-per-island")
            options->uvPackItemFaces = 0;
        else if (items == "face" || items == "per-face")
            options->uvPackItemFaces = 1;
        else {
            fprintf(stderr, "unknown uv pack item '%s' (chart|face)\n", items.c_str());
            *exitCode = 1;
            return ArgResult::Stop;
        }
    } else if (arg == "--uv-pack-by-material") {
        options->uvPackByMaterial = true;
    } else if (arg == "--uv-relax") {
        const long long iterations = static_cast<long long>(cursor->number(exitCode));
        if (iterations < 0 || iterations > 64) {
            fprintf(stderr, "--uv-relax must be 0..64\n");
            *exitCode = 1;
            return ArgResult::Stop;
        }
        options->uvRelax = static_cast<int>(iterations);
    } else if (arg == "--uv-padding-px") {
        options->uvPaddingPx = cursor->number(exitCode);
        if (options->uvPaddingPx < 0.0) {
            fprintf(stderr, "--uv-padding-px must be >= 0\n");
            *exitCode = 1;
            return ArgResult::Stop;
        }
    } else if (arg == "--uv-margin") {
        const double margin = cursor->number(exitCode);
        // A margin is a gap in the same units as the layout, which is then
        // scaled into [0,1]^2.  Shrinking the usable square by 2*margin has to
        // leave a square behind: at 0.5 the fit is still a layout (4x less
        // area), at 6 the usable box is negative, every chart is scaled to
        // nothing and "coverage 0, overlap 0" is measured on an empty set -
        // which reads as a clean layout and is the exact opposite.  Refuse it
        // instead of writing a collapsed file.
        const double limit = 0.5;
        if (margin > limit || margin < -40.0) {
            fprintf(stderr,
                "--uv-margin %g is out of range: an absolute margin must be within 0..%g, "
                "a negative one within -40..0 (it is a multiple of 5%% of the average "
                "item size: -1 = 5%%, -2 = 10%%, -40 = 200%%)\n",
                margin, limit);
            *exitCode = 1;
            return ArgResult::Stop;
        }
        options->uvMargin = margin;
    } else if (arg == "--uv-pack-repairs") {
        options->uvPackRepairs = static_cast<int>(cursor->number(exitCode));
    } else if (arg == "--uv-overlap-target") {
        const double target = cursor->number(exitCode);
        if (!(target >= 0.0) || target > 50.0) {
            fprintf(stderr, "--uv-overlap-target %g is out of range (0..50 percent)\n", target);
            *exitCode = 1;
            return ArgResult::Stop;
        }
        options->uvOverlapTarget = target;
    } else if (arg == "--uv-split-self-overlap") {
        options->uvSplitSelfOverlap = true;
    } else if (arg == "--no-uv-split-self-overlap") {
        options->uvSplitSelfOverlap = false;
    } else if (arg == "--uv-mode") {
        const std::string mode = cursor->value();
        if (mode == "corner" || mode == "vertex" || mode == "hybrid" || mode == "seam") {
            options->uvMode = mode;
        } else {
            fprintf(stderr, "unknown uv mode '%s' (corner|vertex|hybrid)\n", mode.c_str());
            *exitCode = 1;
            return ArgResult::Stop;
        }
    } else if (arg == "--no-uv") {
        options->writeUvs = false;
    } else if (arg == "--no-uv-pack") {
        options->uvPacking = false;
    } else {
        return ArgResult::NotMatched;
    }
    return ArgResult::Consumed;
}

// Symmetry: the axis, the mode, the side to keep, and the tolerance.
ArgResult parseSymmetryArg(ArgCursor* cursor, Options* options, int* exitCode)
{
    const std::string& arg = cursor->arg;
    if (arg == "--symmetry") {
        const std::string axis = cursor->value();
        if (axis == "x" || axis == "X")
            options->symmetryAxis = 1;
        else if (axis == "y" || axis == "Y")
            options->symmetryAxis = 2;
        else if (axis == "z" || axis == "Z")
            options->symmetryAxis = 3;
        else if (axis.empty() || axis == "none" || axis == "off")
            options->symmetryAxis = 0;
        else if (axis == "check" || axis == "snap" || axis == "soft-snap" || axis == "pre-mirror") {
            // A mode without an axis still needs one to measure the mirror
            // plane, and x is what a single-view asset is almost always
            // built along.
            options->symmetryMode = axis;
            if (0 == options->symmetryAxis)
                options->symmetryAxis = 1;
        } else if (axis == "mirror" || axis == "mirror-half") {
            options->symmetryMode = "mirror";
            if (0 == options->symmetryAxis)
                options->symmetryAxis = 1;
        } else {
            fprintf(stderr, "unknown symmetry axis '%s' (x|y|z|check|snap|soft-snap|mirror|pre-mirror|none)\n", axis.c_str());
            *exitCode = 1;
            return ArgResult::Stop;
        }
    } else if (arg == "--symmetry-mode") {
        const std::string mode = cursor->value();
        if (mode == "check" || mode == "snap" || mode == "soft-snap"
            || mode == "mirror" || mode == "mirror-half" || mode == "pre-mirror") {
            options->symmetryMode = mode == "mirror-half" ? "mirror" : mode;
            // A mode without an axis still needs one; x is what a single-view
            // asset is built along, and silently doing nothing is worse.
            if (0 == options->symmetryAxis)
                options->symmetryAxis = 1;
        } else {
            fprintf(stderr, "unknown symmetry mode '%s' (check|snap|soft-snap|mirror|pre-mirror)\n", mode.c_str());
            *exitCode = 1;
            return ArgResult::Stop;
        }
    } else if (arg == "--symmetry-min-match") {
        const double pct = cursor->number(exitCode);
        options->symmetryMinMatch = std::clamp(pct, 0.0, 100.0);
    } else if (arg == "--symmetry-keep") {
        const std::string side = cursor->value();
        if (side == "positive" || side == "+" || side == "plus") {
            options->symmetryKeepPositive = true;
        } else if (side == "negative" || side == "-" || side == "minus") {
            options->symmetryKeepPositive = false;
        } else {
            fprintf(stderr, "unknown symmetry side '%s' (positive|negative)\n", side.c_str());
            *exitCode = 1;
            return ArgResult::Stop;
        }
    } else if (arg == "--symmetry-plane") {
        options->symmetryPlane = cursor->number(exitCode);
    } else if (arg == "--symmetry-tolerance") {
        options->symmetryTolerance = cursor->number(exitCode);
    } else {
        return ArgResult::NotMatched;
    }
    return ArgResult::Consumed;
}

// What the writer emits besides geometry: format, glTF packing, the collision proxy, framing.
ArgResult parseOutputArg(ArgCursor* cursor, Options* options, int* exitCode)
{
    const std::string& arg = cursor->arg;
    if (arg == "--export-collision") {
        const std::string mode = cursor->value();
        if (mode == "none" || mode == "hull" || mode == "simplified") {
            options->collisionMode = mode;
        } else {
            fprintf(stderr, "unknown collision mode '%s' (none|hull|simplified)\n", mode.c_str());
            *exitCode = 1;
            return ArgResult::Stop;
        }
    } else if (arg == "--collision-target-faces") {
        // A body with fewer than four triangles cannot close, and one with
        // thousands is not a collision proxy: refuse the number here instead of
        // letting the simplifier quietly produce neither.
        const int faces = static_cast<int>(cursor->number(exitCode));
        if (faces < 4 || faces > 100000) {
            fprintf(stderr, "--collision-target-faces %d is out of range (4..100000)\n", faces);
            *exitCode = 1;
            return ArgResult::Stop;
        }
        options->collisionTargetFaces = static_cast<size_t>(faces);
    } else if (arg == "--output-format") {
        const std::string format = cursor->value();
        if (format == "obj" || format == "glb" || format == "both") {
            options->outputFormat = format;
        } else {
            fprintf(stderr, "unknown output format '%s' (obj|glb|both)\n", format.c_str());
            *exitCode = 1;
            return ArgResult::Stop;
        }
    } else if (arg == "--gltf-quantize") {
        options->gltfQuantize = true;
    } else if (arg == "--gltf-compress") {
        const std::string mode = cursor->value();
        if (mode == "none" || mode == "meshopt") {
            options->gltfCompress = mode;
        } else {
            fprintf(stderr, "unknown gltf compress mode '%s' (none|meshopt)\n", mode.c_str());
            *exitCode = 1;
            return ArgResult::Stop;
        }
    } else if (arg == "--no-normals") {
        options->writeNormals = false;
    } else if (arg == "--normal-mode") {
        const std::string mode = cursor->value();
        if (mode == "smooth" || mode == "hard-edge" || mode == "face-weighted") {
            options->normalMode = mode;
        } else {
            fprintf(stderr, "unknown --normal-mode '%s' (smooth|hard-edge|face-weighted)\n", mode.c_str());
            *exitCode = 1;
            return ArgResult::Stop;
        }
    } else if (arg == "--pivot") {
        const std::string mode = cursor->value();
        if (mode == "keep" || mode == "center" || mode == "bottom-center") {
            options->pivot = mode;
        } else {
            fprintf(stderr, "unknown --pivot '%s' (keep|center|bottom-center)\n", mode.c_str());
            *exitCode = 1;
            return ArgResult::Stop;
        }
    } else if (arg == "--up-axis") {
        const std::string axis = cursor->value();
        if (axis == "keep" || axis == "y" || axis == "z") {
            options->upAxis = axis;
        } else {
            fprintf(stderr, "unknown --up-axis '%s' (keep|y|z)\n", axis.c_str());
            *exitCode = 1;
            return ArgResult::Stop;
        }
    } else if (arg == "--normalize-scale") {
        const double scale = cursor->number(exitCode);
        if (*exitCode)
            return ArgResult::Stop;
        if (scale < 0.0 || scale > 1000000.0) {
            fprintf(stderr, "invalid --normalize-scale (expected 0..1000000)\n");
            *exitCode = 1;
            return ArgResult::Stop;
        }
        options->normalizeScale = scale;
    } else {
        return ArgResult::NotMatched;
    }
    return ArgResult::Consumed;
}

// The diagnostic heatmap layer and its palette.
ArgResult parseDiagnosticArg(ArgCursor* cursor, Options* options, int* exitCode)
{
    const std::string& arg = cursor->arg;
    if (arg == "--export-diagnostic") {
        // One spelling per layer, plus "all": the value is echoed into the
        // report and the sidecar names, so a reader can pass it straight back.
        const std::string layer = cursor->value();
        if (layer == "none" || layer == "deviation" || layer == "uv-stretch"
            || layer == "valence" || layer == "all") {
            options->exportDiagnostic = layer;
        } else {
            fprintf(stderr, "unknown diagnostic layer '%s' (none|deviation|uv-stretch|valence|all)\n",
                layer.c_str());
            *exitCode = 1;
            return ArgResult::Stop;
        }
    } else if (arg == "--diagnostic-palette") {
        const std::string palette = cursor->value();
        if (palette == "viridis" || palette == "turbo") {
            options->diagnosticPalette = palette;
        } else {
            fprintf(stderr, "unknown diagnostic palette '%s' (viridis|turbo)\n", palette.c_str());
            *exitCode = 1;
            return ArgResult::Stop;
        }
    } else {
        return ArgResult::NotMatched;
    }
    return ArgResult::Consumed;
}

// Texture baking: which maps, and at what cost.
ArgResult parseBakeArg(ArgCursor* cursor, Options* options, int* exitCode)
{
    const std::string& arg = cursor->arg;
    if (arg == "--bake-textures") {
        options->bakeTextures = true;
    } else if (arg == "--bake-normal") {
        options->bakeNormal = true;
    } else if (arg == "--bake-orm") {
        options->bakeOrm = true;
    } else if (arg == "--bake-height") {
        options->bakeHeight = true;
    } else if (arg == "--bake-id") {
        options->bakeColorId = true;
    } else if (arg == "--bake-geom-ao") {
        options->bakeGeomAo = true;
    } else if (arg == "--bake-curvature") {
        options->bakeCurvature = true;
    } else if (arg == "--bake-thickness") {
        options->bakeThickness = true;
    } else if (arg == "--bake-bent-normal") {
        options->bakeBentNormal = true;
    } else if (arg == "--bake-ao-samples") {
        const long long samples = static_cast<long long>(cursor->number(exitCode));
        if (samples < 4 || samples > 256) {
            fprintf(stderr, "--bake-ao-samples must be 4..256\n");
            *exitCode = 1;
            return ArgResult::Stop;
        }
        options->bakeAoSamples = static_cast<int>(samples);
    } else if (arg == "--bake-ao-distance") {
        const double dist = cursor->number(exitCode);
        if (!std::isfinite(dist) || dist < 0.0 || dist > 1000.0) {
            fprintf(stderr, "--bake-ao-distance must be 0..1000\n");
            *exitCode = 1;
            return ArgResult::Stop;
        }
        options->bakeAoDistance = dist;
    } else if (arg == "--bake-res") {
        const long long resolution = static_cast<long long>(cursor->number(exitCode));
        if (resolution != 512 && resolution != 1024 && resolution != 1536
            && resolution != 2048 && resolution != 4096) {
            fprintf(stderr, "--bake-res must be 512, 1024, 1536, 2048 or 4096\n");
            *exitCode = 1;
            return ArgResult::Stop;
        }
        options->bakeResolution = static_cast<size_t>(resolution);
    } else {
        return ArgResult::NotMatched;
    }
    return ArgResult::Consumed;
}

// The usage intent and its per-material rules.
ArgResult parseIntentArg(ArgCursor* cursor, Options* options, int* exitCode)
{
    const std::string& arg = cursor->arg;
    if (arg == "--intent") {
        const std::string intent = cursor->value();
        if (intent == "default" || intent == "static-detail" || intent == "rigged-deform" || intent == "cloth-sim") {
            options->intent = intent;
        } else {
            fprintf(stderr, "unknown intent '%s' (default|static-detail|rigged-deform|cloth-sim)\n", intent.c_str());
            *exitCode = 1;
            return ArgResult::Stop;
        }
    } else if (arg == "--intent-map") {
        const std::string spec = cursor->value();
        std::vector<IntentRule> parsed;
        std::string parseError;
        if (!parseIntentMapSpec(spec, &parsed, &parseError)) {
            fprintf(stderr, "--intent-map: %s\n", parseError.c_str());
            *exitCode = 1;
            return ArgResult::Stop;
        }
        options->intentMap.insert(options->intentMap.end(), parsed.begin(), parsed.end());
        if (!options->intentMapSpec.empty())
            options->intentMapSpec += ",";
        options->intentMapSpec += spec;
    } else {
        return ArgResult::NotMatched;
    }
    return ArgResult::Consumed;
}

// The LOD chain and the skinning transfer.
ArgResult parseLodAndSkinArg(ArgCursor* cursor, Options* options, int* exitCode)
{
    const std::string& arg = cursor->arg;
    if (arg == "--skin-map") {
        options->skinMapPath = cursor->value();
        if (options->skinMapPath.empty()) {
            fprintf(stderr, "--skin-map needs a path\n");
            *exitCode = 1;
            return ArgResult::Stop;
        }
    } else if (arg == "--transfer-skin") {
        options->transferSkinning = true;
    } else if (arg == "--no-transfer-skin") {
        options->transferSkinning = false;
    } else if (arg == "--export-skin") {
        options->exportSkinPath = cursor->value();
        if (options->exportSkinPath.empty()) {
            fprintf(stderr, "--export-skin needs a path\n");
            *exitCode = 1;
            return ArgResult::Stop;
        }
    } else if (arg == "--max-bone-influences") {
        // 4 and 8 are the only counts glTF can store without a third set.  Refused
        // rather than rounded: a caller who wrote 6 would get four and believe it
        // got six.
        const long long influences = static_cast<long long>(cursor->number(exitCode));
        if (influences != 4 && influences != 8) {
            fprintf(stderr, "--max-bone-influences must be 4 or 8\n");
            *exitCode = 1;
            return ArgResult::Stop;
        }
        options->maxBoneInfluences = static_cast<int>(influences);
    } else if (arg == "--transfer-texcoord1") {
        options->transferTexcoord1 = true;
    } else if (arg == "--no-transfer-texcoord1") {
        options->transferTexcoord1 = false;
    } else if (arg == "--lods") {
        const std::string list = cursor->value();
        if (!parseLodRatios(list, &options->lodRatios)) {
            fprintf(stderr,
                "--lods '%s' is not a budget list: pass comma-separated shares like "
                "100%%,50%%,25%% or absolute quad counts like 20000,8000\n",
                list.c_str());
            *exitCode = 1;
            return ArgResult::Stop;
        }
    } else if (arg == "--lod-bake") {
        if (cursor->hasValueNext()) {
            const std::string mode = cursor->value();
            if (mode == "off") {
                options->lodBake = false;
                options->lodBakeMode = "off";
            } else if (mode == "per-level") {
                options->lodBake = true;
                options->lodBakeMode = "per-level";
            } else if (mode == "shared") {
                options->lodBake = true;
                options->lodBakeMode = "shared";
            } else {
                fprintf(stderr, "unknown --lod-bake mode '%s' (off|per-level|shared)\n", mode.c_str());
                *exitCode = 1;
                return ArgResult::Stop;
            }
        } else {
            options->lodBake = true;
            options->lodBakeMode = "per-level";
        }
    } else {
        return ArgResult::NotMatched;
    }
    return ArgResult::Consumed;
}

// How the run reports itself: JSON events, progress, verbosity.
ArgResult parseLoggingArg(ArgCursor* cursor, Options* options, int* exitCode)
{
    const std::string& arg = cursor->arg;
    if (arg == "--json") {
        options->json = true;
    } else if (arg == "--progress") {
        options->progress = true;
    } else if (arg == "--verbose") {
        options->verbose = true;
    } else if (arg == "--quiet") {
        options->quiet = true;
        options->logLevel = 0;
    } else if (arg == "--log-level") {
        const std::string level = cursor->value();
        if (level == "quiet" || level == "silent" || level == "0") {
            options->quiet = true;
            options->logLevel = 0;
        } else if (level == "normal" || level.empty() || level == "1") {
            options->quiet = false;
            options->logLevel = 1;
        } else if (level == "debug" || level == "verbose" || level == "2") {
            options->quiet = false;
            options->logLevel = 2;
        } else {
            fprintf(stderr, "unknown log level '%s' (quiet|normal|debug, or 0|1|2)\n", level.c_str());
            *exitCode = 1;
            return ArgResult::Stop;
        }
    } else {
        return ArgResult::NotMatched;
    }
    return ArgResult::Consumed;
}

namespace {

    // The categories in the order parseArgs() offers them; see parseGroups() for why
    // the order cannot change an answer.
    const GroupFn kGroups[] = {
        parseHelpOrVersionArg,
        parseIoArg,
        parseGeometryArg,
        parseHoleAndCleanupArg,
        parseSolverArg,
        parseUvArg,
        parseSymmetryArg,
        parseOutputArg,
        parseDiagnosticArg,
        parseBakeArg,
        parseIntentArg,
        parseLodAndSkinArg,
        parseLoggingArg,
    };

} // namespace

std::span<const GroupFn> parseGroups() { return kGroups; }

} // namespace cli
