#include <AutoRemesher/AutoRemesher>
#include <AutoRemesher/MeshMetrics>
#include <AutoRemesher/MeshSymmetry>
#include <AutoRemesher/UvCharts>
#include <AutoRemesher/Vector2>
#include <AutoRemesher/Vector3>
#include <core/base/logging.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#ifndef AR_VERSION
#define AR_VERSION "1.2.0"
#endif

// TBB 2017 (the vendored copy) has tbb::task_scheduler_init; oneAPI TBB removed it
// in favour of global_control.  Pick whichever header the toolchain provides.
#if defined(__has_include)
#if __has_include(<tbb/task_scheduler_init.h>)
#include <tbb/task_scheduler_init.h>
#define AR_TBB_LEGACY_INIT 1
#elif __has_include(<oneapi/tbb/global_control.h>)
#include <oneapi/tbb/global_control.h>
#elif __has_include(<tbb/global_control.h>)
#include <tbb/global_control.h>
#endif
#else
#include <tbb/task_scheduler_init.h>
#define AR_TBB_LEGACY_INIT 1
#endif

#include "cli_internal.h"

namespace cli {

// ---------------------------------------------------------------- JSON output

std::string jsonEscape(const std::string& text)
{
    std::string out;
    out.reserve(text.size() + 8);
    for (const char c : text) {
        switch (c) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) {
                char buffer[8];
                snprintf(buffer, sizeof(buffer), "\\u%04x", static_cast<unsigned char>(c));
                out += buffer;
            } else {
                out += c;
            }
        }
    }
    return out;
}

void emitLine(const std::string& line)
{
    fputs(line.c_str(), stdout);
    fputc('\n', stdout);
    fflush(stdout);
}

// Paths are shown with forward slashes: readable on every platform and free of
// backslash escapes inside the JSON events.
std::string displayPath(const std::string& path)
{
    std::string out = path;
    std::replace(out.begin(), out.end(), '\\', '/');
    return out;
}

// -------------------------------------------------------------------- options

// Defined with the report helpers below; declared here because --version needs it
// from inside parseArgs, which runs before any of the reporting code.
std::string versionLine(const char* argv0);


// A preset is a name for one point in the four-knob space, because "organic"
// and "hard-surface" are what a user actually thinks in.  The organic point is
// the historical default, so a plain run without --preset keeps producing the
// same quads byte for byte.

const Preset kPresets[] = {
    { "organic", 60.0, 0.0, 0.5, 0.0, 1.0 },
    // Hard surface: keep creases (a lower sharp threshold marks more edges
    // sharp), smooth normals only across shallow blends, and let the density
    // follow curvature less, because flat panels should stay evenly dense.
    { "hard-surface", 40.0, 30.0, 0.2, 0.0, 1.0 },
};

const Preset* findPreset(const std::string& name)
{
    for (const Preset& preset : kPresets) {
        if (name == preset.name)
            return &preset;
    }
    return nullptr;
}

void applyPreset(Options* options)
{
    const Preset* preset = findPreset(options->preset);
    if (nullptr == preset)
        return;
    if (!options->sharpEdgeSet)
        options->sharpEdgeDegrees = preset->sharpEdgeDegrees;
    if (!options->smoothNormalSet)
        options->smoothNormalDegrees = preset->smoothNormalDegrees;
    if (!options->adaptivitySet)
        options->adaptivity = preset->adaptivity;
    if (!options->anisotropySet)
        options->anisotropy = preset->anisotropy;
    if (!options->edgeScalingSet)
        options->edgeScaling = preset->edgeScaling;
}

const char* kUsage = "AutoRemesher " AR_VERSION " - automatic quad remeshing (headless)\n"
                     "\n"
                     "Usage:\n"
                     "  autoremesher --input MODEL.obj --output OUT.obj --target-quads 20000 [options]\n"
                     "\n"
                     "Input / output:\n"
                     "  -i, --input PATH            input OBJ (polygons are triangulated)\n"
                     "  -o, --output PATH           output OBJ of quads (default: <input>_remeshed.obj)\n"
                     "      --no-uv                 do not write vt lines\n"
                     "      --no-normals            do not write vn lines\n"
                     "      --uv-pack-items I       chart | face: how the layout is packed. The two layouts\n"
                     "                              trade seams against overlap; measured on a 20,113-face\n"
                     "                              remesh at 1024^2 - islands / seams per 1k faces /\n"
                     "                              texel per quad (analytic; a mask bake counts 1.5-1.6x\n"
                     "                              more) / square texture for 16 texel per quad /\n"
                     "                              overlap:\n"
                     "                                chart  2,807 islands / 509 seams / 10.6\n"
                     "                                       / 1,258^2 / 11.1%: keeps the cover's charts\n"
                     "                                       whole, so a texture crosses faces, at the\n"
                     "                                       price of texels fought over inside a chart\n"
                     "                                       (raise --uv-pack-repairs to cut that)\n"
                     "                                face   20,113 islands / 2,007 seams / 20.7\n"
                     "                                       / 900^2 / 0.4%: one box per face, no\n"
                     "                                       intra-chart overlap at all, at a seam on\n"
                     "                                       every edge - a painted texture shows a\n"
                     "                                       border on every face\n"
                     "                              --no-uv-pack restores the unstripped historical layout\n"
                     "      --uv-margin F           gap between packed UV items, as a fraction of the\n"
                     "                              average item size: -1 = 5% (default), -6 = 30%,\n"
                     "                              +0.5 = 50%.  A positive value used to be an absolute\n"
                     "                              gap, which between thousands of chart boxes either\n"
                     "                              overflowed the bin or collapsed the layout onto a\n"
                     "                              point (coverage 0, overlap 0 on an empty set).  The\n"
                     "                              accepted range is 0..0.5 or -40..0; anything else is\n"
                     "                              refused with a non-zero exit\n"
                     "      --uv-pack-repairs N     how many repacks the UV overlap repair may spend\n"
                     "                              (default 12, 1 disables it): a packed layout is measured\n"
                     "                              on the 512x512 cover grid, and the faces that painted\n"
                     "                              over another chart are split into their own charts\n"
                     "                              and packed again, so chart-count stays low and the\n"
                     "                              layout still reports overlap < 1%\n"
                     "      --uv-overlap-target F   the overlap percentage the repair loop works\n"
                     "                              towards (default 1); 0..50. The loop stops at the\n"
                     "                              value, or when the attempt or seam budget runs out,\n"
                     "                              and overlapTargetReached says which of the two\n"
                     "      --uv-split-self-overlap  cut a chart that claims its own texels into pieces\n"
                     "                              that do not, and pack every piece in its own box\n"
                     "                              (default on). This is what takes a chart layout from\n"
                     "                              ~10% overlap to under 1%: the residual is inside one\n"
                     "                              chart, so re-packing that chart's box cannot move it.\n"
                     "                              Only the corner UVs change - v, vn and the face order\n"
                     "                              are identical to a run with the pass off\n"
                     "      --no-uv-split-self-overlap  keep the historical face-by-face repair only,\n"
                     "                              which is byte-identical to the previous release\n"
                     "      --uv-mode M             corner | vertex | hybrid | seam (default corner):\n"
                     "                              corner lays one UV per face corner from the cover\n"
                     "                              chart, vertex shares the extractor's per-vertex\n"
                     "                              UVs, hybrid uses corners only for faces the vertex\n"
                     "                              UVs would stretch, seam cuts the mesh along the\n"
                     "                              chart boundaries so per-vertex UVs can describe\n"
                     "                              them exactly\n"
                     "      --symmetry AXIS         x | y | z (mirror), or check | snap | mirror-half:\n"
                     "                              plane where both sides agree, and count where\n"
                     "                              they do not. check only measures, snap only moves\n"
                     "                              near-plane vertices (no cut), mirror-half keeps one\n"
                     "                              side and mirrors it (default off)\n"
                     "      --symmetry-plane F      coordinate of the mirror plane along the axis\n"
                     "                              (default 0, the coordinate plane)\n"
                     "      --symmetry-tolerance F  seam tolerance as a fraction of the bbox\n"
                     "                              diagonal (default 0.002)\n"
                     "      --symmetry-mode M       check | snap | mirror-half: the same choice spelled out,\n"
                     "                              for scripts that pass the axis separately\n"
                     "      --symmetry-keep S       positive | negative: which side mirror-half keeps\n"
                     "\n"
                     "Remeshing:\n"
                     "  -q, --target-quads N        requested quad count (default 20000); the\n"
                     "                              cover scale is solved from this budget, so the\n"
                     "                              result lands within about +/-5%\n"
                     "      --adaptivity F          gradient adaptivity 0..1 (default 0.5)\n"
                     "      --anisotropy F          anisotropy 0..1 (default 0.0)\n"
                     "      --sharp-edge DEG        sharp edge threshold (default 60)\n"
                     "      --smooth-normal DEG     smooth normal threshold (default 0)\n"
                     "      --edge-scaling F        edge scale multiplier (default 1.0)\n"
                     "      --preset P              organic | hard-surface: fills every knob the\n"
                     "                              command line did not set (default organic). A shell\n"
                     "                              that splits off is worth a retry with --anisotropy 0.5\n"
                     "                              (measured 2 shells/3 boundary loops -> 1 shell/0,\n"
                     "                              crease 69.8% -> 76.0%, 13% faster)\n"
                     "      --model-type T          alias of --preset, kept for old scripts\n"
                     "      --exact-target-quads    solve the cover scale from the quad budget\n"
                     "                              (default; kept so old scripts still parse)\n"
                     "      --legacy-target-quads   take the scale from the average edge length\n"
                     "                              instead; the count then lands around 0.7N..1.05N\n"
                     "      --absolute-tolerance    legacy fixed 1e-5 weld (default: relative)\n"
                     "      --keep-island-fraction F  keep patches above this area share (default 0)\n"
                     "      --keep-all-islands      keep every extracted patch\n"
                     "      --weld-patches          weld coincident patch vertices\n"
                     "      --graded-holes          graded hole filling (default)\n"
                     "      --legacy-holes          fixed fan hole filling\n"
                     "      --projected-caps        seal large holes with projected caps\n"
                     "      --no-seal-closed-holes  keep the 8/65 edge hole thresholds even when\n"
                     "                              the input was closed (default: seal everything\n"
                     "                              there, because a closed input has no real hole)\n"
                     "      --local-remesh          energy guided topology pass\n"
                     "      --clean-degenerate      weld zero length edges and drop degenerate or\n"
                     "                              duplicate faces at the end of extraction (default)\n"
                     "      --no-clean-degenerate   keep whatever the topology passes produced\n"
                     "      --cover-attempts N      how many cover solves the budget loop may spend\n"
                     "                              (0 = its own policy, 1 = one solve per island)\n"
                     "      --curl-mode M           full | angle-v: angle-v pins one curl scale unknown\n"
                     "                              and solves 2F instead of 3F (about 3x faster on a\n"
                     "                              20k target, larger worst-case deviation)\n"
                     "      --max-aspect F          collapse sliver quads whose max/min edge ratio\n"
                     "                              exceeds F (default 20; 0 keeps every sliver).\n"
                     "                              Best effort, not a guarantee: applies to quads\n"
                     "                              only (triangles and n-gons are untouched), runs\n"
                     "                              once at the end of extraction, and a quad whose\n"
                     "                              short side cannot be collapsed without giving\n"
                     "                              an edge a third face is left alone - those are\n"
                     "                              counted in aspect_clamp.too_long_remaining\n"
                     "      --twist-relax N         run N twist relaxation passes on the finished\n"
                     "                              quads: a quad whose two diagonal triangles fold by\n"
                     "                              more than 15 degrees has its corners slid inside its\n"
                     "                              own tangent plane, which takes the twist out without\n"
                     "                              lifting the surface off the input (0 = off, default).\n"
                     "                              quad_twist_p95_deg is in the morph block of --json\n"
                     "      --twist-relax-strength F  per-pass step as a fraction of the quad size\n"
                     "                              (default 0.25; the motion is clamped to that, so the\n"
                     "                              drift stays bounded however many passes run)\n"
                     "      --threads N             pin the TBB worker count (0 = all cores)\n"
                     "      --auto-select           run multiple parameter candidates concurrently and\n"
                     "                              keep the highest-scoring watertight quad mesh\n"
                     "      --auto-candidates N     number of candidates for --auto-select (2..6, default 3)\n"
                     "      --density-from-vertex-color\n"
                     "                              read OBJ v x y z r g b colors as density multipliers\n"
                     "                              [0.25x, 4.0x] (cyan sparse, white default, red dense)\n"
                     "      --density-map PATH      per-vertex density multipliers [0.25, 4.0] text file\n"
                     "      --material-boundaries   lock cross field, quad loops and UV seams along\n"
                     "                              input OBJ usemtl material boundaries\n"
                     "      --intent M              default | static-detail | rigged-deform | cloth-sim:\n"
                     "                              downstream usage intent guiding field alignment,\n"
                     "                              anisotropy, and bend-zone density/pole placement\n"
                     "      --skin-map PATH         optional .skin sidecar or rigged .glb providing\n"
                     "                              skeleton bone axes and top-4 vertex skin weights\n"
                     "\n"
                     "Reporting:\n"
                     "      --json                  JSON-lines events on stdout (see docs/cli-protocol.md)\n"
                     "      --check-only            analyse the input and exit: area/volume/bbox/unit\n"
                     "                              guess/shell count, parameter advice and the symmetry\n"
                     "                              match_pct of all three axes (or of --symmetry AXIS),\n"
                     "                              so whether to turn symmetry on is decided here and\n"
                     "                              not after a full run; no output file, no remesh\n"
                     "      --preset-file PATH      JSON file of knob overrides, applied after the preset\n"
                     "      --unit-hint U           mm | cm | m: only changes the units the report prints\n"
                     "                              result carries topology, holes, patches, phases\n"
                     "      --progress              progress on stderr\n"
                     "      --verbose               per-phase report at the end\n"
                     "      --report PATH           also write the result event (phases, uvStats,\n"
                     "                              quality, budget, deviation) to PATH as one JSON\n"
                     "                              object, so a batch runner does not have to scrape\n"
                     "                              JSON-lines off stdout\n"
                     "      --report-handles        append handles[] to the result event: per shell\n"
                     "                              a box, the handle count, and the tree-cotree\n"
                     "                              generators of the tunnel basis with approximate\n"
                     "                              boxes (needs --json or --report; the counts are\n"
                     "                              in topology either way)\n"
                     "      --deviation             measure how far the output sits from the input\n"
                     "                              surface (mean/p95/max, exact point-triangle)\n"
                     "      --output-format F       obj | glb | both (default obj). glb is a binary\n"
                     "                              glTF 2.0 file: the quads are written as triangles\n"
                     "                              for every stock loader, and the quad faces, the vt\n"
                     "                              and the vn are kept losslessly in the mesh extras\n"
                     "                              (AR_quads), so a quad-aware reader rebuilds the\n"
                     "                              exact face list instead of re-importing the OBJ\n"
                     "      --no-flow-metrics       skip the flow block's reference pass (crease\n"
                     "                              coverage, false creases, edge flow); ring closure is\n"
                     "                              still measured because it needs no reference\n"
                     "      --log-level L           quiet | normal | debug (default normal);\n"
                     "                              debug adds the per-step and per-hole traces\n"
                     "      --quiet                 no human output except errors\n"
                     "  -h, --help                  this text\n"
                     "  -v, --version               version\n"
                     "\n"
                     "Exit codes: 0 success, 1 usage/input error, 2 remeshing failed, 3 output failed.\n";

// ------------------------------------------------------------- preset file
// A deliberately small JSON reader: the file is a flat object of knobs, and being
// strict about what it understands is the point.  Silently ignoring an unknown key
// is the worst outcome available - the caller believes its knob took effect and
// every decision it makes afterwards is wrong.
bool applyPresetFile(const std::string& path, Options* options, int* exitCode)
{
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        fprintf(stderr, "error: failed to open preset file %s\n", displayPath(path).c_str());
        *exitCode = 1;
        return false;
    }
    std::ostringstream buffer;
    buffer << stream.rdbuf();
    const std::string text = buffer.str();

    const auto namedAny = [options](std::initializer_list<const char*> flags) {
        for (const char* flag : flags) {
            if (options->explicitFlags.end() != options->explicitFlags.find(flag))
                return true;
        }
        return false;
    };

    size_t cursor = 0;
    size_t applied = 0;
    bool sawObject = false;
    while (cursor < text.size()) {
        const char c = text[cursor];
        if (c == '{') {
            sawObject = true;
            ++cursor;
            continue;
        }
        if (c == '}' || c == ',' || c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            ++cursor;
            continue;
        }
        if (c != '"') {
            fprintf(stderr, "error: preset file %s is not a flat JSON object at offset %zu\n",
                displayPath(path).c_str(), cursor);
            *exitCode = 1;
            return false;
        }
        size_t keyEnd = text.find('"', cursor + 1);
        if (std::string::npos == keyEnd) {
            *exitCode = 1;
            return false;
        }
        const std::string key = text.substr(cursor + 1, keyEnd - cursor - 1);
        cursor = keyEnd + 1;
        while (cursor < text.size() && text[cursor] != ':')
            ++cursor;
        if (cursor >= text.size()) {
            *exitCode = 1;
            return false;
        }
        ++cursor;
        while (cursor < text.size() && (text[cursor] == ' ' || text[cursor] == '\t'))
            ++cursor;
        bool quoted = false;
        std::string value;
        if (cursor < text.size() && text[cursor] == '"') {
            quoted = true;
            const size_t valueEnd = text.find('"', cursor + 1);
            if (std::string::npos == valueEnd) {
                *exitCode = 1;
                return false;
            }
            value = text.substr(cursor + 1, valueEnd - cursor - 1);
            cursor = valueEnd + 1;
        } else {
            while (cursor < text.size() && text[cursor] != ',' && text[cursor] != '}'
                && text[cursor] != ' ' && text[cursor] != '\n' && text[cursor] != '\r') {
                value.push_back(text[cursor]);
                ++cursor;
            }
        }

        char* end = nullptr;
        const double number = quoted ? 0.0 : strtod(value.c_str(), &end);
        const bool numeric = !quoted && end != value.c_str() && *end == '\0';
        const bool flag = !quoted && (value == "true" || value == "false");
        bool handled = true;

        if (key == "targetQuads" && numeric) {
            if (!namedAny({ "--target-quads", "-q" }))
                options->targetQuads = static_cast<size_t>(std::max(1.0, number));
        } else if (key == "adaptivity" && numeric) {
            if (!namedAny({ "--adaptivity" }))
                options->adaptivity = number;
        } else if (key == "anisotropy" && numeric) {
            if (!namedAny({ "--anisotropy" }))
                options->anisotropy = number;
        } else if (key == "sharpEdgeDegrees" && numeric) {
            if (!namedAny({ "--sharp-edge" }))
                options->sharpEdgeDegrees = number;
        } else if (key == "smoothNormalDegrees" && numeric) {
            if (!namedAny({ "--smooth-normal" }))
                options->smoothNormalDegrees = number;
        } else if (key == "edgeScaling" && numeric) {
            if (!namedAny({ "--edge-scaling" }))
                options->edgeScaling = number;
        } else if (key == "keepIslandFraction" && numeric) {
            if (!namedAny({ "--keep-island-fraction", "--keep-all-islands" }))
                options->keepIslandFraction = number;
        } else if (key == "maxAspect" && numeric) {
            if (!namedAny({ "--max-aspect" }))
                options->maxAspect = number;
        } else if (key == "threads" && numeric) {
            if (!namedAny({ "--threads" }))
                options->threads = static_cast<int>(number);
        } else if (key == "symmetryPlane" && numeric) {
            if (!namedAny({ "--symmetry-plane" })) {
                options->symmetryPlane = number;
                options->symmetryPlaneSet = true;
            }
        } else if (key == "symmetryTolerance" && numeric) {
            if (!namedAny({ "--symmetry-tolerance" }))
                options->symmetryTolerance = number;
        } else if (key == "preset" && quoted) {
            if (!namedAny({ "--preset", "--model-type" })) {
                std::string type = value;
                if (type == "hardsurface" || type == "hard")
                    type = "hard-surface";
                if (nullptr != findPreset(type))
                    options->preset = type;
                else
                    handled = false;
            }
        } else if (key == "uvMode" && quoted) {
            if (!namedAny({ "--uv-mode" }) && (value == "corner" || value == "vertex" || value == "hybrid" || value == "seam"))
                options->uvMode = value;
            else if (namedAny({ "--uv-mode" }))
                handled = true;
            else
                handled = false;
        } else if (key == "unitHint" && quoted) {
            if (!namedAny({ "--unit-hint" }) && (value == "mm" || value == "cm" || value == "m"))
                options->unitHint = value;
            else if (!namedAny({ "--unit-hint" }))
                handled = false;
        } else if (key == "symmetryMode" && quoted) {
            if (!namedAny({ "--symmetry-mode", "--symmetry" })
                && (value == "check" || value == "snap" || value == "mirror" || value == "mirror-half"))
                options->symmetryMode = value == "mirror-half" ? "mirror" : value;
            else if (!namedAny({ "--symmetry-mode", "--symmetry" }))
                handled = false;
        } else if (key == "symmetryAxis" && quoted) {
            if (!namedAny({ "--symmetry" })) {
                if (value == "x")
                    options->symmetryAxis = 1;
                else if (value == "y")
                    options->symmetryAxis = 2;
                else if (value == "z")
                    options->symmetryAxis = 3;
                else if (value == "none")
                    options->symmetryAxis = 0;
                else
                    handled = false;
            }
        } else if (key == "exactTargetQuads" && flag) {
            if (!namedAny({ "--exact-target-quads", "--legacy-target-quads" }))
                options->exactTargetQuads = (value == "true");
        } else if (key == "relativeTolerance" && flag) {
            if (!namedAny({ "--relative-tolerance", "--absolute-tolerance" }))
                options->relativeTolerance = (value == "true");
        } else if (key == "weldPatches" && flag) {
            if (!namedAny({ "--weld-patches" }))
                options->weldPatches = (value == "true");
        } else if (key == "gradedHoles" && flag) {
            if (!namedAny({ "--graded-holes", "--legacy-holes" }))
                options->gradedHoles = (value == "true");
        } else if (key == "projectedCaps" && flag) {
            if (!namedAny({ "--projected-caps" }))
                options->projectedCaps = (value == "true");
        } else if (key == "localRemesh" && flag) {
            if (!namedAny({ "--local-remesh" }))
                options->localRemesh = (value == "true");
        } else if (key == "cleanDegenerate" && flag) {
            if (!namedAny({ "--clean-degenerate", "--no-clean-degenerate" }))
                options->cleanDegenerate = (value == "true");
        } else if (key == "sealClosedInputHoles" && flag) {
            if (!namedAny({ "--seal-closed-holes", "--no-seal-closed-holes" }))
                options->sealClosedInputHoles = (value == "true");
        } else if (key == "writeUvs" && flag) {
            if (!namedAny({ "--no-uv" }))
                options->writeUvs = (value == "true");
        } else if (key == "writeNormals" && flag) {
            if (!namedAny({ "--no-normals" }))
                options->writeNormals = (value == "true");
        } else if (key == "symmetryKeepPositive" && flag) {
            if (!namedAny({ "--symmetry-keep" }))
                options->symmetryKeepPositive = (value == "true");
        } else {
            handled = false;
        }

        if (!handled) {
            // A warning, not a silent skip and not a hard failure: a typo in a
            // shared preset file should be loud without stopping a batch run.
            fprintf(stderr, "warning: preset file %s: ignored unknown or malformed key '%s'\n",
                displayPath(path).c_str(), key.c_str());
        } else {
            ++applied;
        }
    }
    if (!sawObject) {
        fprintf(stderr, "error: preset file %s is not a JSON object\n", displayPath(path).c_str());
        *exitCode = 1;
        return false;
    }
    if (!options->quiet)
        fprintf(stderr, "preset file: %s (%zu knob(s) applied, command line wins)\n",
            displayPath(path).c_str(), applied);
    return true;
}

bool parseArgs(int argc, char** argv, Options* options, int* exitCode)
{
    bool seenInput = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        const auto value = [&]() -> std::string {
            if (i + 1 < argc)
                return argv[++i];
            return std::string();
        };
        const auto number = [&]() -> double {
            const std::string text = value();
            if (text.empty()) {
                fprintf(stderr, "missing value for %s\n", arg.c_str());
                *exitCode = 1;
                return 0.0;
            }
            char* end = nullptr;
            const double parsed = strtod(text.c_str(), &end);
            if (end == text.c_str()) {
                fprintf(stderr, "invalid number '%s' for %s\n", text.c_str(), arg.c_str());
                *exitCode = 1;
                return 0.0;
            }
            return parsed;
        };

        if (arg == "-h" || arg == "--help") {
            fputs(kUsage, stdout);
            *exitCode = 0;
            return false;
        }
        if (arg == "-v" || arg == "--version") {
            // Version, commit, build timestamp and the size of this very file: a
            // report that cites only "1.2.0" points at whichever build the reader
            // happens to have, and two of them were not the same binary.
            printf("AutoRemesher %s\n", versionLine(argc > 0 ? argv[0] : nullptr).c_str());
            *exitCode = 0;
            return false;
        }
        if (arg == "-i" || arg == "--input") {
            options->input = value();
            seenInput = !options->input.empty();
        } else if (arg == "-o" || arg == "--output") {
            options->output = value();
        } else if (arg == "-q" || arg == "--target-quads") {
            const double parsed = number();
            if (*exitCode)
                return false;
            options->targetQuads = static_cast<size_t>(std::max(1.0, parsed));
        } else if (arg == "--adaptivity") {
            options->adaptivity = number();
            options->adaptivitySet = true;
        } else if (arg == "--anisotropy") {
            options->anisotropy = number();
            options->anisotropySet = true;
        } else if (arg == "--sharp-edge") {
            options->sharpEdgeDegrees = number();
            options->sharpEdgeSet = true;
        } else if (arg == "--smooth-normal") {
            options->smoothNormalDegrees = number();
            options->smoothNormalSet = true;
        } else if (arg == "--edge-scaling") {
            options->edgeScaling = number();
            options->edgeScalingSet = true;
        } else if (arg == "--preset" || arg == "--model-type") {
            std::string type = value();
            if (type.empty())
                type = "organic";
            if (type == "hardsurface" || type == "hard")
                type = "hard-surface";
            if (nullptr == findPreset(type)) {
                fprintf(stderr, "unknown preset '%s' (known:", type.c_str());
                for (const Preset& preset : kPresets)
                    fprintf(stderr, " %s", preset.name);
                fprintf(stderr, ")\n");
                *exitCode = 1;
                return false;
            }
            options->preset = type;
        } else if (arg == "--exact-target-quads") {
            options->exactTargetQuads = true;
        } else if (arg == "--legacy-target-quads") {
            options->exactTargetQuads = false;
        } else if (arg == "--absolute-tolerance") {
            options->relativeTolerance = false;
        } else if (arg == "--relative-tolerance") {
            options->relativeTolerance = true;
        } else if (arg == "--keep-island-fraction") {
            options->keepIslandFraction = number();
        } else if (arg == "--keep-all-islands") {
            options->keepIslandFraction = 1e-9;
        } else if (arg == "--weld-patches") {
            options->weldPatches = true;
        } else if (arg == "--graded-holes") {
            options->gradedHoles = true;
        } else if (arg == "--legacy-holes") {
            options->gradedHoles = false;
        } else if (arg == "--projected-caps") {
            options->projectedCaps = true;
        } else if (arg == "--uv-pack-items") {
            const std::string items = value();
            if (items == "chart" || items == "chart-per-island")
                options->uvPackItemFaces = 0;
            else if (items == "face" || items == "per-face")
                options->uvPackItemFaces = 1;
            else {
                fprintf(stderr, "unknown uv pack item '%s' (chart|face)\n", items.c_str());
                *exitCode = 1;
                return false;
            }
        } else if (arg == "--no-seal-closed-holes") {
            options->sealClosedInputHoles = false;
        } else if (arg == "--seal-closed-holes") {
            options->sealClosedInputHoles = true;
        } else if (arg == "--local-remesh") {
            options->localRemesh = true;
        } else if (arg == "--threads") {
            options->threads = static_cast<int>(number());
        } else if (arg == "--auto-select") {
            options->autoSelect = true;
        } else if (arg == "--auto-candidates") {
            const int n = static_cast<int>(number());
            options->autoCandidates = std::max(2, std::min(6, n));
        } else if (arg == "--density-from-vertex-color") {
            options->densityFromVertexColor = true;
        } else if (arg == "--density-map") {
            options->densityMapPath = value();
        } else if (arg == "--material-boundaries") {
            options->materialBoundaries = true;
        } else if (arg == "--symmetry") {
            const std::string axis = value();
            if (axis == "x" || axis == "X")
                options->symmetryAxis = 1;
            else if (axis == "y" || axis == "Y")
                options->symmetryAxis = 2;
            else if (axis == "z" || axis == "Z")
                options->symmetryAxis = 3;
            else if (axis.empty() || axis == "none" || axis == "off")
                options->symmetryAxis = 0;
            else if (axis == "check" || axis == "snap") {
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
                fprintf(stderr, "unknown symmetry axis '%s' (x|y|z|check|snap|mirror-half|none)\n", axis.c_str());
                *exitCode = 1;
                return false;
            }
        } else if (arg == "--symmetry-mode") {
            const std::string mode = value();
            if (mode == "check" || mode == "snap" || mode == "mirror" || mode == "mirror-half") {
                options->symmetryMode = mode == "mirror-half" ? "mirror" : mode;
                // A mode without an axis still needs one; x is what a single-view
                // asset is built along, and silently doing nothing is worse.
                if (0 == options->symmetryAxis)
                    options->symmetryAxis = 1;
            } else {
                fprintf(stderr, "unknown symmetry mode '%s' (check|snap|mirror-half)\n", mode.c_str());
                *exitCode = 1;
                return false;
            }
        } else if (arg == "--symmetry-keep") {
            const std::string side = value();
            if (side == "positive" || side == "+" || side == "plus") {
                options->symmetryKeepPositive = true;
            } else if (side == "negative" || side == "-" || side == "minus") {
                options->symmetryKeepPositive = false;
            } else {
                fprintf(stderr, "unknown symmetry side '%s' (positive|negative)\n", side.c_str());
                *exitCode = 1;
                return false;
            }
        } else if (arg == "--symmetry-plane") {
            options->symmetryPlane = number();
            options->symmetryPlaneSet = true;
        } else if (arg == "--check-only") {
            options->checkOnly = true;
        } else if (arg == "--preset-file") {
            options->presetFile = value();
        } else if (arg == "--unit-hint") {
            const std::string unit = value();
            if (unit == "mm" || unit == "cm" || unit == "m") {
                options->unitHint = unit;
            } else {
                fprintf(stderr, "unknown unit '%s' (mm|cm|m)\n", unit.c_str());
                *exitCode = 1;
                return false;
            }
        } else if (arg == "--no-clean-degenerate") {
            options->cleanDegenerate = false;
        } else if (arg == "--clean-degenerate") {
            options->cleanDegenerate = true;
        } else if (arg == "--max-aspect") {
            options->maxAspect = number();
        } else if (arg == "--twist-relax") {
            options->twistRelax = static_cast<int>(number());
        } else if (arg == "--twist-relax-strength") {
            options->twistRelaxStrength = number();
        } else if (arg == "--no-flow-metrics") {
            options->measureFlow = false;
        } else if (arg == "--flow-metrics") {
            options->measureFlow = true;
        } else if (arg == "--output-format") {
            const std::string format = value();
            if (format == "obj" || format == "glb" || format == "both") {
                options->outputFormat = format;
            } else {
                fprintf(stderr, "unknown output format '%s' (obj|glb|both)\n", format.c_str());
                *exitCode = 1;
                return false;
            }
        } else if (arg == "--uv-margin") {
            const double margin = number();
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
                return false;
            }
            options->uvMargin = margin;
            options->uvMarginSet = true;
        } else if (arg == "--uv-pack-repairs") {
            options->uvPackRepairs = static_cast<int>(number());
        } else if (arg == "--uv-overlap-target") {
            const double target = number();
            if (!(target >= 0.0) || target > 50.0) {
                fprintf(stderr, "--uv-overlap-target %g is out of range (0..50 percent)\n", target);
                *exitCode = 1;
                return false;
            }
            options->uvOverlapTarget = target;
        } else if (arg == "--feature-deg") {
            const double degrees = number();
            if (!(degrees > 0.0) || degrees >= 180.0) {
                fprintf(stderr, "--feature-deg %g is out of range (0..180 degrees)\n", degrees);
                *exitCode = 1;
                return false;
            }
            options->featureDegrees = degrees;
        } else if (arg == "--uv-split-self-overlap") {
            options->uvSplitSelfOverlap = true;
        } else if (arg == "--no-uv-split-self-overlap") {
            options->uvSplitSelfOverlap = false;
        } else if (arg == "--intent") {
            const std::string intent = value();
            if (intent == "default" || intent == "static-detail" || intent == "rigged-deform" || intent == "cloth-sim") {
                options->intent = intent;
            } else {
                fprintf(stderr, "unknown intent '%s' (default|static-detail|rigged-deform|cloth-sim)\n", intent.c_str());
                *exitCode = 1;
                return false;
            }
        } else if (arg == "--skin-map") {
            options->skinMapPath = value();
            if (options->skinMapPath.empty()) {
                fprintf(stderr, "--skin-map needs a path\n");
                *exitCode = 1;
                return false;
            }
        } else if (arg == "--report") {
            options->reportPath = value();
            if (options->reportPath.empty()) {
                fprintf(stderr, "--report needs a path\n");
                *exitCode = 1;
                return false;
            }
        } else if (arg == "--report-handles") {
            options->reportHandles = true;
        } else if (arg == "--cover-attempts") {
            options->coverAttempts = static_cast<int>(number());
        } else if (arg == "--curl-mode") {
            const std::string mode = value();
            if (mode == "full")
                options->curlMode = 0;
            else if (mode == "angle-v" || mode == "2f" || mode == "2F")
                options->curlMode = 1;
            else {
                fprintf(stderr, "unknown curl mode '%s' (full|angle-v)\n", mode.c_str());
                *exitCode = 1;
                return false;
            }
        } else if (arg == "--symmetry-tolerance") {
            options->symmetryTolerance = number();
        } else if (arg == "--deviation") {
            options->measureDeviation = true;
        } else if (arg == "--uv-mode") {
            const std::string mode = value();
            if (mode == "corner" || mode == "vertex" || mode == "hybrid" || mode == "seam") {
                options->uvMode = mode;
            } else {
                fprintf(stderr, "unknown uv mode '%s' (corner|vertex|hybrid)\n", mode.c_str());
                *exitCode = 1;
                return false;
            }
        } else if (arg == "--no-uv") {
            options->writeUvs = false;
        } else if (arg == "--uv-pack") {
            options->uvPacking = true;
        } else if (arg == "--no-uv-pack") {
            options->uvPacking = false;
        } else if (arg == "--no-normals") {
            options->writeNormals = false;
        } else if (arg == "--json") {
            options->json = true;
        } else if (arg == "--progress") {
            options->progress = true;
        } else if (arg == "--verbose") {
            options->verbose = true;
        } else if (arg == "--quiet") {
            options->quiet = true;
            options->logLevel = 0;
        } else if (arg == "--log-level") {
            const std::string level = value();
            if (level == "quiet" || level == "silent") {
                options->quiet = true;
                options->logLevel = 0;
            } else if (level == "normal" || level.empty()) {
                options->quiet = false;
                options->logLevel = 1;
            } else if (level == "debug" || level == "verbose") {
                options->quiet = false;
                options->logLevel = 2;
            } else {
                fprintf(stderr, "unknown log level '%s' (quiet|normal|debug)\n", level.c_str());
                *exitCode = 1;
                return false;
            }
        } else if (!arg.empty() && arg[0] == '-') {
            fprintf(stderr, "unknown option '%s'\n", arg.c_str());
            *exitCode = 1;
            return false;
        } else if (!seenInput) {
            // Allow the bare "autoremesher model.obj" spelling.
            options->input = arg;
            seenInput = true;
        } else {
            fprintf(stderr, "unexpected argument '%s'\n", arg.c_str());
            *exitCode = 1;
            return false;
        }
        if (*exitCode)
            return false;
        if (!arg.empty() && '-' == arg[0])
            options->explicitFlags.insert(arg);
    }
    if (options->input.empty()) {
        fputs(kUsage, stderr);
        *exitCode = 1;
        return false;
    }
    // Presets are resolved last so an explicit knob always beats the preset,
    // whatever order the flags appeared in.
    applyPreset(options);
    // The file fills in what neither the command line nor the preset named.  A
    // file is how a pipeline pins "its" knobs once instead of repeating twelve
    // flags per call, so it must never quietly beat a flag the caller did pass.
    if (!options->presetFile.empty() && !applyPresetFile(options->presetFile, options, exitCode))
        return false;
    return true;
}

// ---------------------------------------------------------------- OBJ support

} // namespace cli
