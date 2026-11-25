/*
 * AutoRemesher headless CLI.
 *
 * The remeshing core (src/AutoRemesher) has no Qt dependency.  This executable is
 * the only entry point: it loads an OBJ, runs one remesh, writes a quad OBJ, and
 * optionally speaks the JSON-lines protocol documented in docs/cli-protocol.md so
 * the Go GUI can drive it without any Qt code in the process.
 */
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

namespace {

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

struct Options {
    std::string input;
    std::string output;
    std::string preset = "organic";
    size_t targetQuads = 20000;
    double adaptivity = 0.5;
    double anisotropy = 0.0;
    double sharpEdgeDegrees = 60.0;
    double smoothNormalDegrees = 0.0;
    double edgeScaling = 1.0;
    // A preset fills in the knobs the command line did not name, so an explicit
    // --sharp-edge always wins no matter where it sits relative to --preset.
    bool adaptivitySet = false;
    bool anisotropySet = false;
    bool sharpEdgeSet = false;
    bool smoothNormalSet = false;
    bool edgeScalingSet = false;
    // Solving the cover scale from the budget is the default: a slider that says
    // 20k and lands at 14.7k reads as a bug.  --legacy-target-quads restores the
    // historical average-edge-length path, which is what old scripts pinned.
    bool exactTargetQuads = true;
    bool relativeTolerance = true;
    double keepIslandFraction = 0.0;
    bool weldPatches = false;
    bool gradedHoles = true;
    bool projectedCaps = false;
    bool localRemesh = false;
    int threads = 0;
    bool writeUvs = true;
    bool writeNormals = true;
    bool measureDeviation = false;
    std::string uvMode = "corner";
    int symmetryAxis = 0; // 0 off, 1 x, 2 y, 3 z
    // What the symmetry flag should do.  "mirror" is the historical behaviour
    // (cut, weld, mirror); "check" only measures and "snap" only moves near-plane
    // vertices, because a single-view reconstruction is not symmetric and
    // cutting it is destructive.
    std::string symmetryMode = "mirror";
    bool symmetryKeepPositive = true;
    double symmetryPlane = 0.0;
    bool symmetryPlaneSet = false;
    double symmetryTolerance = 0.002;
    // Input inspection only: analyse, decide, exit.  No output file, no remesh.
    bool checkOnly = false;
    // A JSON file that overrides every knob the command line did not name.
    std::string presetFile;
    // Only affects the reported units (edge lengths, snap distances); the
    // geometry and every threshold stay in model units.
    std::string unitHint;
    // Every flag the command line actually named, so a preset file can fill in
    // the rest without silently overriding an explicit choice.
    std::set<std::string> explicitFlags;
    // Chart-aware UV packing; --no-uv-pack restores the historical strip layout.
    bool uvPacking = true;
    // 0 = pack by chart (historical), 1 = pack every face on its own (bakeable,
    // a seam on every edge); see AutoRemesher::setUvPackItemFaces.
    size_t uvPackItemFaces = 0;
    // 0 = the budget loop's own policy; 1 = one cover solve per island.
    int coverAttempts = 0;
    // 0 = full 3F curl correction, 1 = 2F (faster, worse worst-case deviation).
    int curlMode = 0;
    // Degenerate cleanup: zero length edges, degenerate and duplicate faces.
    bool cleanDegenerate = true;
    // Seal every hole when the input itself had no boundary: the loops are
    // extraction artifacts then, and at a low quad budget they used to be handed
    // back as hundreds of boundary edges and several shells.
    bool sealClosedInputHoles = true;
    // The consumer contract asks for quad_aspect_max <= --max-aspect with 20 as
    // the default, so 20 is the default here; --max-aspect 0 keeps every sliver.
    double maxAspect = 20.0;
    // A JSON file the result event is also written to, so a batch runner does not
    // have to scrape JSON-lines off stdout to keep one report per mesh.
    std::string reportPath;
    // Gap between packed UV items; negative is relative to the average item size.
    double uvMargin = -1.0;
    bool uvMarginSet = false;
    // How many repacks the UV overlap repair may spend; 0/1 turns it off.  The
    // consumer's accept line asks for chart overlap <= 1% by default, and the
    // repair needs more than the historical 3 passes to get there on a 20k mesh;
    // the seam budget inside the packer is what stops it from paying with seams.
    int uvPackRepairs = 12;
    // R18: cut the charts that overlap themselves into conflict-free pieces.  On by
    // default because it is the only pass that reaches the consumer's 1% bar; the
    // switch exists so a caller that has its own downstream repair (and wants the
    // cover's charts kept whole) can turn it off and get the historical layout.
    bool uvSplitSelfOverlap = true;
    // The overlap percentage the repair loop aims at and reports against.
    double uvOverlapTarget = 1.0;
    // Dihedral a reference edge needs to count as a feature in the flow block.
    double featureDegrees = 35.0;
    // Locate the handles as well as count them.  Off by default: the counts ride
    // along in topology for free, the boxes cost a tree-cotree pass, and a box is
    // a viewport hint rather than a number a gate compares.
    bool reportHandles = false;
    // Twist relaxation passes on the finished quads (0 = off, the historical
    // output).  Each pass slides vertices inside their own quads' tangent planes,
    // so the shape is kept and only the twist is taken out; a strength of 0.25
    // moves a corner a quarter of the way towards its quad's centroid at most.
    int twistRelax = 0;
    double twistRelaxStrength = 0.25;
    // The flow block walks the input triangles to find its creases and curvature
    // directions.  On by default (the consumer's gate reads it); a geometry-only
    // run can turn it off and get the ring block on its own.
    bool measureFlow = true;
    // obj (historical) | glb | both.  glb exists so a consumer that only needs the
    // quads, the vt and the vn does not have to re-import the OBJ.
    std::string outputFormat = "obj";
    int logLevel = 1; // 0 = silent, 1 = normal, 2 = debug (core Log::Level order)
    bool json = false;
    bool progress = false;
    bool verbose = false;
    bool quiet = false;
};

// A preset is a name for one point in the four-knob space, because "organic"
// and "hard-surface" are what a user actually thinks in.  The organic point is
// the historical default, so a plain run without --preset keeps producing the
// same quads byte for byte.
struct Preset {
    const char* name;
    double sharpEdgeDegrees;
    double smoothNormalDegrees;
    double adaptivity;
    double anisotropy;
    double edgeScaling;
};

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

bool loadObj(const std::string& path,
    std::vector<AutoRemesher::Vector3>* vertices,
    std::vector<std::vector<size_t>>* triangles,
    std::string* error)
{
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        *error = "failed to open " + displayPath(path);
        return false;
    }
    std::string line;
    size_t lineNumber = 0;
    size_t skippedFaces = 0;
    while (std::getline(stream, line)) {
        ++lineNumber;
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.size() < 2)
            continue;
        if (line[0] == 'v' && (line[1] == ' ' || line[1] == '\t')) {
            const char* cursor = line.c_str() + 2;
            char* end = nullptr;
            double coordinates[3] = { 0.0, 0.0, 0.0 };
            bool ok = true;
            for (int axis = 0; axis < 3; ++axis) {
                coordinates[axis] = strtod(cursor, &end);
                if (end == cursor) {
                    ok = false;
                    break;
                }
                cursor = end;
            }
            if (ok)
                vertices->push_back(AutoRemesher::Vector3(coordinates[0], coordinates[1], coordinates[2]));
        } else if (line[0] == 'f' && (line[1] == ' ' || line[1] == '\t')) {
            const size_t vertexCount = vertices->size();
            std::vector<size_t> face;
            const char* cursor = line.c_str() + 2;
            while (*cursor) {
                while (*cursor == ' ' || *cursor == '\t')
                    ++cursor;
                if (!*cursor)
                    break;
                char* end = nullptr;
                const long index = strtol(cursor, &end, 10);
                if (end == cursor)
                    break;
                cursor = end;
                // Skip the texture / normal suffixes and the rest of the token.
                while (*cursor && *cursor != ' ' && *cursor != '\t')
                    ++cursor;
                if (0 == index)
                    continue;
                size_t resolved = 0;
                if (index > 0) {
                    resolved = static_cast<size_t>(index - 1);
                } else {
                    const size_t back = static_cast<size_t>(-index);
                    if (back > vertexCount)
                        continue;
                    resolved = vertexCount - back;
                }
                if (resolved >= vertexCount)
                    continue;
                face.push_back(resolved);
            }
            if (face.size() >= 3) {
                for (size_t i = 2; i < face.size(); ++i)
                    triangles->push_back({ face[0], face[i - 1], face[i] });
            } else {
                ++skippedFaces;
            }
        }
    }
    if (vertices->empty() || triangles->empty()) {
        std::ostringstream message;
        message << "no triangle geometry in " << displayPath(path);
        if (skippedFaces)
            message << " (" << skippedFaces << " degenerate faces skipped)";
        *error = message.str();
        return false;
    }
    return true;
}

// The written OBJ read back as polygons.  loadObj triangulates because the
// remesher wants triangles, and triangulating here would erase exactly what the
// comparison is about: a quad written twice is two identical quads, but four
// identical triangles, and the edge counts differ.
bool loadObjPolygons(const std::string& path,
    std::vector<AutoRemesher::Vector3>* vertices,
    std::vector<std::vector<size_t>>* faces,
    std::vector<std::vector<AutoRemesher::Vector2>>* faceUvs,
    std::string* error)
{
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        *error = "failed to reopen " + displayPath(path);
        return false;
    }
    std::vector<AutoRemesher::Vector2> textureCoordinates;
    std::string line;
    while (std::getline(stream, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.size() < 2)
            continue;
        if (line[0] == 'v' && line[1] == 't') {
            const char* cursor = line.c_str() + 3;
            char* end = nullptr;
            const double u = strtod(cursor, &end);
            double v = 0.0;
            if (end != cursor) {
                cursor = end;
                v = strtod(cursor, &end);
            }
            textureCoordinates.push_back(AutoRemesher::Vector2(u, v));
            continue;
        }
        if (line[0] == 'v' && (line[1] == ' ' || line[1] == '\t')) {
            const char* cursor = line.c_str() + 2;
            char* end = nullptr;
            double coordinates[3] = { 0.0, 0.0, 0.0 };
            bool ok = true;
            for (int axis = 0; axis < 3; ++axis) {
                coordinates[axis] = strtod(cursor, &end);
                if (end == cursor) {
                    ok = false;
                    break;
                }
                cursor = end;
            }
            if (ok)
                vertices->push_back(AutoRemesher::Vector3(coordinates[0], coordinates[1], coordinates[2]));
        } else if (line[0] == 'f' && (line[1] == ' ' || line[1] == '\t')) {
            const size_t vertexCount = vertices->size();
            std::vector<size_t> face;
            std::vector<size_t> faceUvIndices;
            const char* cursor = line.c_str() + 2;
            while (*cursor) {
                while (*cursor == ' ' || *cursor == '\t')
                    ++cursor;
                if (!*cursor)
                    break;
                char* end = nullptr;
                const long index = strtol(cursor, &end, 10);
                if (end == cursor)
                    break;
                cursor = end;
                long uvIndex = 0;
                if (*cursor == '/') {
                    ++cursor;
                    if (*cursor != '/') {
                        uvIndex = strtol(cursor, &end, 10);
                        if (end != cursor)
                            cursor = end;
                    }
                    // Skip the normal index: this reader only needs v and vt.
                    while (*cursor && *cursor != ' ' && *cursor != '\t')
                        ++cursor;
                }
                if (0 == index)
                    continue;
                size_t resolved = 0;
                if (index > 0) {
                    resolved = static_cast<size_t>(index - 1);
                } else {
                    const size_t back = static_cast<size_t>(-index);
                    if (back > vertexCount)
                        continue;
                    resolved = vertexCount - back;
                }
                if (resolved >= vertexCount)
                    continue;
                face.push_back(resolved);
                if (uvIndex > 0)
                    faceUvIndices.push_back(static_cast<size_t>(uvIndex - 1));
                else
                    faceUvIndices.push_back((size_t)-1);
            }
            if (face.size() >= 3) {
                // The UVs are read from the file, not reconstructed from the core:
                // four modes write four different channels, and "what did I write"
                // is exactly the question this measurement answers.
                std::vector<AutoRemesher::Vector2> cornerUvs;
                if (nullptr != faceUvs) {
                    cornerUvs.resize(face.size());
                    for (size_t corner = 0; corner < face.size(); ++corner) {
                        const size_t uvIndex = faceUvIndices[corner];
                        if ((size_t)-1 != uvIndex && uvIndex < textureCoordinates.size())
                            cornerUvs[corner] = textureCoordinates[uvIndex];
                    }
                }
                faces->push_back(std::move(face));
                if (nullptr != faceUvs)
                    faceUvs->push_back(std::move(cornerUvs));
            }
        }
    }
    return true;
}

struct GeometryExtent {
    double area = 0.0;
    double volume = 0.0;
    AutoRemesher::Vector3 minimum;
    AutoRemesher::Vector3 maximum;
    double diagonal = 0.0;
    size_t degenerateEdges = 0;
};

// Area, signed volume and extent of a triangle soup.  The volume is the signed
// divergence sum, so it is only meaningful for a closed shell; a caller can tell
// by the boundary edge count in the same report.
GeometryExtent measureGeometry(const std::vector<AutoRemesher::Vector3>& vertices,
    const std::vector<std::vector<size_t>>& triangles)
{
    GeometryExtent extent;
    if (vertices.empty())
        return extent;
    extent.minimum = vertices[0];
    extent.maximum = vertices[0];
    for (const auto& vertex : vertices) {
        for (int i = 0; i < 3; ++i) {
            extent.minimum[i] = std::min(extent.minimum[i], vertex[i]);
            extent.maximum[i] = std::max(extent.maximum[i], vertex[i]);
        }
    }
    extent.diagonal = (extent.maximum - extent.minimum).length();
    const double minimumEdge = std::max(1e-12, 1e-6 * (extent.diagonal > 0.0 ? extent.diagonal : 1.0));
    std::set<std::pair<size_t, size_t>> degenerate;
    for (const auto& triangle : triangles) {
        if (triangle.size() < 3)
            continue;
        const AutoRemesher::Vector3& a = vertices[triangle[0]];
        const AutoRemesher::Vector3& b = vertices[triangle[1]];
        const AutoRemesher::Vector3& c = vertices[triangle[2]];
        extent.area += 0.5 * AutoRemesher::Vector3::crossProduct(b - a, c - a).length();
        extent.volume += AutoRemesher::Vector3::dotProduct(a, AutoRemesher::Vector3::crossProduct(b, c)) / 6.0;
        for (size_t i = 0; i < 3; ++i) {
            const size_t first = triangle[i];
            const size_t second = triangle[(i + 1) % 3];
            if ((vertices[first] - vertices[second]).length() > minimumEdge)
                continue;
            degenerate.insert(first < second ? std::make_pair(first, second)
                                             : std::make_pair(second, first));
        }
    }
    extent.degenerateEdges = degenerate.size();
    return extent;
}

// The bounding box diagonal is the only scale cue a bare mesh carries, so the
// unit is a guess about the file, not a measurement of it.  The bucket
// boundaries are chosen so a 26 cm shoe, a 2.6 m character and a 260 mm machine
// part all land in the expected bucket.
struct UnitGuess {
    const char* name = "unknown";
    double scaleToMm = 1.0;
};

UnitGuess guessUnit(double diagonal)
{
    UnitGuess guess;
    if (!(diagonal > 0.0))
        return guess;
    if (diagonal < 1.0) {
        guess.name = "m";
        guess.scaleToMm = 1000.0;
    } else if (diagonal < 100.0) {
        guess.name = "cm";
        guess.scaleToMm = 10.0;
    } else {
        guess.name = "mm";
        guess.scaleToMm = 1.0;
    }
    return guess;
}

// --unit-hint wins over the guess: it is the caller saying "I know".
UnitGuess resolveUnit(const std::string& hint, double diagonal)
{
    UnitGuess guess = guessUnit(diagonal);
    if (hint == "mm") {
        guess.name = "mm";
        guess.scaleToMm = 1.0;
    } else if (hint == "cm") {
        guess.name = "cm";
        guess.scaleToMm = 10.0;
    } else if (hint == "m") {
        guess.name = "m";
        guess.scaleToMm = 1000.0;
    }
    return guess;
}

// Area weighted vertex normals: a quad contributes one Newell normal to each of
// its corners, so a vertex on a flat panel is not dragged around by a sliver.
std::vector<AutoRemesher::Vector3> computeVertexNormals(
    const std::vector<AutoRemesher::Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces)
{
    std::vector<AutoRemesher::Vector3> normals(vertices.size());
    for (const auto& face : faces) {
        if (face.size() < 3)
            continue;
        AutoRemesher::Vector3 normal;
        for (size_t i = 0; i < face.size(); ++i) {
            const size_t next = (i + 1) % face.size();
            if (face[i] >= vertices.size() || face[next] >= vertices.size())
                continue;
            const AutoRemesher::Vector3& current = vertices[face[i]];
            const AutoRemesher::Vector3& following = vertices[face[next]];
            normal = normal + AutoRemesher::Vector3((current.y() - following.y()) * (current.z() + following.z()), (current.z() - following.z()) * (current.x() + following.x()), (current.x() - following.x()) * (current.y() + following.y()));
        }
        for (const size_t corner : face) {
            if (corner < normals.size())
                normals[corner] = normals[corner] + normal;
        }
    }
    for (auto& normal : normals) {
        const double length = normal.length();
        if (length > 0.0)
            normal = normal * (1.0 / length);
    }
    return normals;
}

// Renaming onto an existing file is part of the contract: a pipeline that reruns
// into the same path has to get the new mesh, not "failed to move".  std::rename
// replaces the target on POSIX but fails on Windows the moment it exists, which
// made the second run of any fixed-name SOP fail with exit 3.  Trying the rename
// first and removing the destination as a fallback keeps the POSIX path atomic
// and gives Windows the replace it needs, using only <cstdio> - the layering gate
// forbids platform headers here (tools/check_boundaries.py, rule R3).
bool replaceFile(const std::string& from, const std::string& to)
{
    if (0 == std::rename(from.c_str(), to.c_str()))
        return true;
    if (0 != std::remove(to.c_str()))
        return false;
    return 0 == std::rename(from.c_str(), to.c_str());
}

bool writeObj(const std::string& path,
    const std::vector<AutoRemesher::Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces,
    const std::vector<AutoRemesher::Vector2>& vertexUvs,
    const std::vector<std::vector<AutoRemesher::Vector2>>& faceUvs,
    const std::vector<AutoRemesher::Vector3>& normals,
    const std::string& mode,
    std::string* uvMode,
    size_t* writtenUvs,
    std::string* error)
{
    // Write beside the target and rename once: a cancelled or crashed run must not
    // leave a half-written OBJ that a caller can mistake for a result.  Same
    // directory, so the rename is atomic on every filesystem that matters.
    const std::string temporaryPath = path + ".tmp";
    FILE* file = fopen(temporaryPath.c_str(), "wb");
    if (nullptr == file) {
        *error = "failed to write " + displayPath(path);
        return false;
    }
    const bool wantVertex = mode != "corner";
    const bool wantCorner = mode == "corner" || mode == "hybrid";
    const bool hasVertexUvs = wantVertex && vertexUvs.size() == vertices.size() && !vertices.empty();
    const bool hasFaceUvs = wantCorner && faceUvs.size() == faces.size() && !faces.empty();
    const bool hasNormals = normals.size() == vertices.size() && !vertices.empty();

    // Per face: keep the shared vertex UVs unless this face cannot be described by
    // them.  A face whose corners come from different charts of the cover would
    // stretch across the seam, so it alone takes per-corner UVs.
    const auto faceArea = [](const std::vector<AutoRemesher::Vector2>& source, const std::vector<size_t>& face) {
        double area = 0.0;
        for (size_t i = 0; i < face.size(); ++i) {
            const size_t j = (i + 1) % face.size();
            area += source[face[i]].x() * source[face[j]].y()
                - source[face[j]].x() * source[face[i]].y();
        }
        return std::fabs(0.5 * area);
    };
    std::vector<char> cornerFace(faces.size(), 0);
    if (hasVertexUvs && hasFaceUvs) {
        // Compare the two channels face by face: they describe the same chart, so
        // their areas should agree.  When they do not, the vertex UVs are mixing
        // charts and only the per-corner ones keep that face honest.
        for (size_t f = 0; f < faces.size(); ++f) {
            const auto& face = faces[f];
            if (face.size() < 3 || faceUvs[f].size() != face.size())
                continue;
            std::vector<size_t> local(face.size());
            for (size_t i = 0; i < local.size(); ++i)
                local[i] = i;
            const double vertexArea = faceArea(vertexUvs, face);
            const double cornerArea = faceArea(faceUvs[f], local);
            cornerFace[f] = 1;
            if (vertexArea > 0.0 && cornerArea > 0.0) {
                const double ratio = vertexArea / cornerArea;
                if (ratio > 0.5 && ratio < 2.0)
                    cornerFace[f] = 0;
            }
        }
    }

    // Corner UVs are appended after the vertex ones; remember where each face starts.
    std::vector<size_t> cornerBase(faces.size(), 0);
    bool anyCorner = false;
    size_t cornerCursor = hasVertexUvs ? vertices.size() : 0;
    for (size_t f = 0; f < faces.size(); ++f) {
        const auto& face = faces[f];
        if (face.size() < 3)
            continue;
        const bool wantCorner = hasFaceUvs && faceUvs[f].size() == face.size()
            && (!hasVertexUvs || cornerFace[f]);
        if (!wantCorner)
            continue;
        cornerBase[f] = cornerCursor;
        cornerCursor += face.size();
        anyCorner = true;
    }

    fprintf(file, "# AutoRemesher %s\n", AR_VERSION);
    for (const auto& vertex : vertices)
        fprintf(file, "v %.17g %.17g %.17g\n", vertex.x(), vertex.y(), vertex.z());
    if (hasVertexUvs) {
        for (const auto& uv : vertexUvs)
            fprintf(file, "vt %.17g %.17g\n", uv.x(), uv.y());
    }
    if (anyCorner) {
        for (size_t f = 0; f < faces.size(); ++f) {
            const auto& face = faces[f];
            if (face.size() < 3)
                continue;
            const bool wantCorner = hasFaceUvs && faceUvs[f].size() == face.size()
                && (!hasVertexUvs || cornerFace[f]);
            if (!wantCorner)
                continue;
            for (const auto& uv : faceUvs[f])
                fprintf(file, "vt %.17g %.17g\n", uv.x(), uv.y());
        }
    }
    if (hasNormals) {
        for (const auto& normal : normals)
            fprintf(file, "vn %.17g %.17g %.17g\n", normal.x(), normal.y(), normal.z());
    }

    size_t vertexModeFaces = 0;
    size_t cornerModeFaces = 0;
    for (size_t f = 0; f < faces.size(); ++f) {
        const auto& face = faces[f];
        if (face.size() < 3)
            continue;
        const bool wantCorner = hasFaceUvs && faceUvs[f].size() == face.size()
            && (!hasVertexUvs || cornerFace[f]);
        if (wantCorner)
            ++cornerModeFaces;
        else if (hasVertexUvs)
            ++vertexModeFaces;
        fputc('f', file);
        for (size_t corner = 0; corner < face.size(); ++corner) {
            const size_t vertexIndex = face[corner] + 1;
            if (wantCorner) {
                const size_t uvIndex = cornerBase[f] + corner + 1;
                if (hasNormals)
                    fprintf(file, " %zu/%zu/%zu", vertexIndex, uvIndex, vertexIndex);
                else
                    fprintf(file, " %zu/%zu", vertexIndex, uvIndex);
            } else if (hasVertexUvs) {
                if (hasNormals)
                    fprintf(file, " %zu/%zu/%zu", vertexIndex, vertexIndex, vertexIndex);
                else
                    fprintf(file, " %zu/%zu", vertexIndex, vertexIndex);
            } else if (hasNormals) {
                fprintf(file, " %zu//%zu", vertexIndex, vertexIndex);
            } else {
                fprintf(file, " %zu", vertexIndex);
            }
        }
        fputc('\n', file);
    }

    if (nullptr != uvMode) {
        if (cornerModeFaces > 0 && vertexModeFaces > 0)
            *uvMode = "hybrid";
        else if (cornerModeFaces > 0)
            *uvMode = "corner";
        else if (vertexModeFaces > 0)
            *uvMode = "vertex";
        else
            *uvMode = "none";
    }
    if (nullptr != writtenUvs)
        *writtenUvs = cornerCursor;
    const bool closed = 0 == fclose(file);
    if (!closed) {
        std::remove(temporaryPath.c_str());
        *error = "failed to flush " + displayPath(path);
        return false;
    }
    // The rename is what makes the result appear: until this line the caller's
    // path does not exist, so a cancel in the middle leaves nothing to pick up.
    if (!replaceFile(temporaryPath, path)) {
        std::remove(temporaryPath.c_str());
        *error = "failed to move the written mesh onto " + displayPath(path);
        return false;
    }
    return true;
}

std::string defaultOutputPath(const std::string& input)
{
    const size_t slash = input.find_last_of("/\\");
    const size_t dot = input.find_last_of('.');
    const bool hasExtension = dot != std::string::npos && (slash == std::string::npos || dot > slash);
    if (!hasExtension)
        return input + "_remeshed.obj";
    return input.substr(0, dot) + "_remeshed.obj";
}

// -------------------------------------------------------------------- progress

// A cancelled run must not leave a file behind that looks like a result, and it
// must say so on the protocol instead of dying silently.  The flag is set from the
// signal handler (only a store, which is all a handler may do) and acted on at the
// next progress callback, i.e. inside the core, where the expensive work actually
// happens.
std::atomic<bool> g_interrupted(false);

extern "C" void handleInterrupt(int)
{
    g_interrupted.store(true);
}

struct ProgressSink {
    std::mutex mutex;
    bool json = false;
    bool human = false;
    // Where the writer is parked while the mesh is being written, so an abort can
    // remove it: the temporary is not an OBJ a caller should ever pick up.
    std::string temporaryOutput;
    double lastValue = -1.0;
    std::string lastStatus;
    std::chrono::steady_clock::time_point lastEmit;
    bool emittedAny = false;
};

void reportProgress(void* tag, float progress, const char* status)
{
    ProgressSink* sink = static_cast<ProgressSink*>(tag);
    if (nullptr == sink)
        return;
    if (g_interrupted.load()) {
        // Exit code 130 is the shell's convention for "died on SIGINT", so a batch
        // driver sees a cancel without having to parse stderr.
        if (sink->json)
            emitLine("{\"type\":\"abort\",\"phase\":\"" + jsonEscape(nullptr != status ? status : "") + "\"}");
        if (!sink->temporaryOutput.empty())
            std::remove(sink->temporaryOutput.c_str());
        std::_Exit(130);
    }
    std::lock_guard<std::mutex> lock(sink->mutex);
    double value = static_cast<double>(progress);
    if (!(value >= 0.0))
        value = 0.0;
    if (value > 1.0)
        value = 1.0;
    // Never go backwards: the per-island weights can make the aggregate jitter.
    if (value < sink->lastValue)
        value = sink->lastValue;
    const std::string statusText = (nullptr != status) ? status : sink->lastStatus;
    const auto now = std::chrono::steady_clock::now();
    const bool statusChanged = statusText != sink->lastStatus;
    const bool bigStep = value - sink->lastValue >= 0.005;
    const bool due = !sink->emittedAny
        || now - sink->lastEmit >= std::chrono::milliseconds(40)
        || value >= 1.0;
    if (!(due && (statusChanged || bigStep || value >= 1.0 || !sink->emittedAny)))
        return;
    sink->lastValue = value;
    sink->lastStatus = statusText;
    sink->lastEmit = now;
    sink->emittedAny = true;
    if (sink->json) {
        char buffer[512];
        snprintf(buffer, sizeof(buffer),
            "{\"type\":\"progress\",\"value\":%.4f,\"status\":\"%s\"}",
            value, jsonEscape(statusText).c_str());
        emitLine(buffer);
    }
    if (sink->human) {
        fprintf(stderr, "\r[%5.1f%%] %-40s", value * 100.0, statusText.c_str());
        fflush(stderr);
    }
}

std::string phaseReportJson(const std::vector<std::string>& lines)
{
    std::string out = "{\"type\":\"report\",\"lines\":[";
    for (size_t i = 0; i < lines.size(); ++i) {
        if (i)
            out += ',';
        out += '"';
        out += jsonEscape(lines[i]);
        out += '"';
    }
    out += "]}";
    return out;
}

std::string errorEvent(const std::string& message)
{
    return "{\"type\":\"error\",\"message\":\"" + jsonEscape(message) + "\"}";
}

void stderrLogSink(int level, const char* message)
{
    (void)level;
    if (nullptr == message)
        return;
    fputs(message, stderr);
    fflush(stderr);
}

std::string topologyJson(const AutoRemesher::TopologyStats& stats)
{
    std::ostringstream out;
    out << "{\"vertices\":" << stats.vertices
        << ",\"faces\":" << stats.faces
        << ",\"quads\":" << stats.quads
        << ",\"nonQuads\":" << stats.nonQuads
        << ",\"triangles\":" << stats.triangles
        << ",\"boundaryEdges\":" << stats.boundaryEdges
        << ",\"boundaryLoops\":" << stats.boundaryLoops
        << ",\"nonManifoldEdges\":" << stats.nonManifoldEdges
        << ",\"components\":" << stats.components
        << ",\"degenerateFaces\":" << stats.degenerateFaces
        << "}";
    return out.str();
}

std::string deviationJson(const AutoRemesher::DeviationStats& stats)
{
    std::ostringstream out;
    out.setf(std::ios::fixed);
    out << "{\"samples\":" << stats.samples
        << ",\"unresolved\":" << stats.unresolved
        << ",\"mean\":" << std::setprecision(6) << stats.mean
        << ",\"p50\":" << stats.p50
        << ",\"p95\":" << stats.p95
        << ",\"max\":" << stats.max
        << "}";
    return out.str();
}

std::string phasesJson(const std::vector<AutoRemesher::PhaseTiming>& timings)
{
    std::ostringstream out;
    out << '[';
    for (size_t i = 0; i < timings.size(); ++i) {
        if (i)
            out << ',';
        out << "{\"name\":\"" << jsonEscape(timings[i].name) << "\",\"ms\":"
            << std::fixed << std::setprecision(3) << timings[i].milliseconds
            << ",\"accumulated\":" << (timings[i].accumulated ? "true" : "false") << "}";
    }
    out << ']';
    return out.str();
}

// Warnings are the part that used to be missing entirely: the pipeline knew it
// was handed a shell with thousands of boundary edges, and said nothing.
// The suggestion is part of the event, not a second event: a warning a caller can
// only read cannot be acted on, and one that arrives as two lines can be missed
// when a batch runner keeps only the last one.
void emitWarning(const Options& options, const char* code, const std::string& message, long long value,
    const std::string& suggestion = std::string())
{
    if (options.json) {
        std::ostringstream line;
        line << "{\"type\":\"warning\",\"code\":\"" << jsonEscape(code) << "\",\"value\":"
             << value << ",\"message\":\"" << jsonEscape(message) << "\"";
        if (!suggestion.empty())
            line << ",\"suggestion\":\"" << jsonEscape(suggestion) << "\"";
        line << "}";
        emitLine(line.str());
    }
    if (!options.quiet) {
        if (suggestion.empty())
            fprintf(stderr, "warning: %s\n", message.c_str());
        else
            fprintf(stderr, "warning: %s | suggestion: %s\n", message.c_str(), suggestion.c_str());
    }
}

// --report: the same result event, written to a file as one object.  The event
// stays on stdout when --json is also given; a batch runner that keeps one report
// per mesh should not have to scrape JSON-lines to get it.
bool writeReportFile(const Options& options, const std::string& payload)
{
    if (options.reportPath.empty())
        return true;
    const std::string temporaryPath = options.reportPath + ".tmp";
    FILE* file = fopen(temporaryPath.c_str(), "wb");
    if (nullptr == file) {
        fprintf(stderr, "error: cannot write --report file %s\n",
            displayPath(options.reportPath).c_str());
        return false;
    }
    fwrite(payload.data(), 1, payload.size(), file);
    fputc('\n', file);
    const bool ok = (0 == ferror(file));
    fclose(file);
    if (!ok)
        return false;
    return replaceFile(temporaryPath, options.reportPath);
}

void reportInputHealth(const Options& options, const AutoRemesher::TopologyStats& stats)
{
    if (stats.boundaryEdges > 0) {
        std::ostringstream message;
        message << "input has " << stats.boundaryEdges << " boundary edge(s) in "
                << stats.boundaryLoops << " loop(s); remeshing does not stitch input boundaries, "
                << "so the output keeps a boundary there";
        emitWarning(options, "input_open_boundary", message.str(), (long long)stats.boundaryEdges);
    }
    if (stats.nonManifoldEdges > 0) {
        std::ostringstream message;
        message << "input has " << stats.nonManifoldEdges
                << " non-manifold edge(s) (more than two faces); faces around them may be dropped";
        emitWarning(options, "input_non_manifold", message.str(), (long long)stats.nonManifoldEdges);
    }
    if (stats.components > 1) {
        std::ostringstream message;
        message << "input has " << stats.components
                << " disconnected component(s); each is remeshed as its own island and dropped "
                << "unless --keep-island-fraction or --keep-all-islands is given";
        emitWarning(options, "input_multiple_components", message.str(), (long long)stats.components);
    }
    if (stats.degenerateFaces > 0) {
        std::ostringstream message;
        message << "input has " << stats.degenerateFaces
                << " degenerate face(s) (repeated vertex index or zero area)";
        emitWarning(options, "input_degenerate_faces", message.str(), (long long)stats.degenerateFaces);
    }
}

const char* symmetryAxisName(int axis)
{
    switch (axis) {
    case 1:
        return "x";
    case 2:
        return "y";
    case 3:
        return "z";
    default:
        return "none";
    }
}

// Quality of the output quads.  These are the numbers a retopology reviewer looks
// at, and every one of them used to require a second tool: poles away from the
// border, how far a quad is from a square, and whether an edge has collapsed to
// nothing.  The units are the input's units; unit_scale_to_mm is elsewhere in the
// same report so a caller can print millimetres without guessing.
std::string qualityJson(const AutoRemesher::QualityStats& quality)
{
    std::ostringstream out;
    out.setf(std::ios::fixed);
    out << "{\"poles_pct\":" << std::setprecision(2) << quality.polesPct
        << ",\"pole_count\":" << quality.poleCount
        << ",\"interior_vertices\":" << quality.interiorVertices
        << ",\"valence_max\":" << quality.valenceMax
        << ",\"valence_hist\":{\"3\":" << quality.valence3
        << ",\"4\":" << quality.valence4
        << ",\"5\":" << quality.valence5
        << ",\"gt5\":" << quality.valenceGt5 << "}"
        << ",\"edge_len\":{\"min\":" << std::setprecision(9) << quality.edgeLength.min
        << ",\"p50\":" << quality.edgeLength.p50
        << ",\"p95\":" << quality.edgeLength.p95
        << ",\"max\":" << quality.edgeLength.max << "}"
        << ",\"quad_aspect\":{\"p50\":" << std::setprecision(4) << quality.quadAspect.p50
        << ",\"p95\":" << quality.quadAspect.p95
        << ",\"max\":" << quality.quadAspect.max << "}"
        << ",\"quad_aspect_area\":{\"max\":" << quality.quadAspectAreaMax << "}"
        << ",\"zero_length_edges\":" << quality.zeroLengthEdges
        << ",\"degenerate_faces\":" << quality.degenerateFaces
        << "}";
    return out.str();
}

// ---------------------------------------------------------------- identity
// The build this report came from, in the one line a bug report can quote.  A
// version string is not an identity: two binaries both said 1.2.0 and differed
// by a commit and a kilobyte, and a report that cites only the version points at
// the wrong one.
#define AR_BUILD_DATE __DATE__
#define AR_BUILD_TIME __TIME__

std::string executableBytes(const char* argv0)
{
    std::ostringstream out;
    out << "0";
    if (nullptr == argv0)
        return out.str();
    std::ifstream stream(argv0, std::ios::binary | std::ios::ate);
    if (!stream)
        return out.str();
    const std::streamoff size = stream.tellg();
    if (size <= 0)
        return out.str();
    out.str(std::string());
    out << (long long)size;
    return out.str();
}

std::string versionLine(const char* argv0)
{
    std::ostringstream out;
    out << AR_VERSION << "+" << AR_GIT_DESCRIBE << " " << AR_BUILD_DATE << " " << AR_BUILD_TIME
        << " " << executableBytes(argv0) << " B";
    return out.str();
}

// ---------------------------------------------------------------- handles
// Per shell: the handle count topology already states, plus the boxes of the
// tree-cotree generators, so a consumer can point at a tunnel instead of
// wondering which one the count refers to.
std::string handlesJson(const std::vector<AutoRemesher::Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces)
{
    std::ostringstream out;
    out.setf(std::ios::fixed);
    const std::vector<AutoRemesher::HandleComponent> handles
        = AutoRemesher::collectHandles(vertices, faces);
    out << "[";
    for (size_t index = 0; index < handles.size(); ++index) {
        const AutoRemesher::HandleComponent& component = handles[index];
        if (index > 0)
            out << ",";
        out << "{\"firstFace\":" << component.firstFace
            << ",\"generatorCount\":" << component.generatorCount
            << ",\"truncated\":" << (component.truncated ? "true" : "false")
            << ",\"bbox\":[" << std::setprecision(9) << component.bboxMin.x() << ","
            << component.bboxMin.y() << "," << component.bboxMin.z() << ","
            << component.bboxMax.x() << "," << component.bboxMax.y() << ","
            << component.bboxMax.z() << "],\"generators\":[";
        for (size_t generator = 0; generator < component.generators.size(); ++generator) {
            const AutoRemesher::HandleGenerator& entry = component.generators[generator];
            if (generator > 0)
                out << ",";
            out << "{\"loopEdges\":" << entry.loopEdges
                << ",\"min\":[" << entry.min.x() << "," << entry.min.y() << "," << entry.min.z() << "]"
                << ",\"max\":[" << entry.max.x() << "," << entry.max.y() << "," << entry.max.z()
                << "]}";
        }
        out << "]}";
    }
    out << "]";
    return out.str();
}

// The layout the run really packed with, named the way --uv-pack-items names it.
// "none" when the packer never ran: --no-uv-pack, or a per-vertex channel, which
// cannot be packed chart by chart and keeps the historical strip layout.
const char* uvPackItemsName(const Options& options)
{
    if (!options.uvPacking || options.uvMode == "vertex")
        return "none";
    return options.uvPackItemFaces > 0 ? "face" : "chart";
}

// Whether the UV layout can be baked into a texture without two faces fighting
// for the same texels: area <= 1 (the layout fits the cover) and overlap < 1%.
bool uvLayoutBakeable(const AutoRemesher::UvStats& stats)
{
    return stats.area > 1e-12 && stats.area <= 1.0 + 1e-6 && stats.overlapPct < 1.0;
}

// A number, or the JSON null when the measurement did not happen.  Written as a
// string so a field can sit inside one stream insertion without resetting the
// stream's precision, and so "not measured" cannot print as a plausible 0.
std::string optionalJsonNumber(bool have, double value, int precision)
{
    if (!have)
        return "null";
    std::ostringstream out;
    out.setf(std::ios::fixed);
    out.precision(precision);
    out << value;
    return out.str();
}

std::string uvStatsJson(const AutoRemesher::UvStats& stats, const std::string& mode,
    const std::string& packItems, size_t chartCount, const AutoRemesher::UvPackResult& pack,
    size_t faceCount)
{
    std::ostringstream out;
    out.setf(std::ios::fixed);
    const size_t charts = chartCount > 0 ? chartCount : stats.chartCount;
    // Which layout the numbers describe, first: every field after it is a
    // consequence of this one choice (a seam on every edge, or overlap inside the
    // charts).  Both spellings are emitted for one release - the consumer asked
    // for packItems/islands/seams/seamsPer1kFaces/overlapPct/coverageAnalytic, the
    // protocol shipped overlap_pct/area first, and a reader of either name gets the
    // same number instead of a missing key.
    out << "{\"mode\":\"" << mode << "\""
        << ",\"packItems\":\"" << packItems << "\""
        << ",\"pack_items\":\"" << packItems << "\""
        << ",\"islands\":" << stats.islands
        << ",\"uvIslands\":" << stats.islands
        << ",\"seams\":" << stats.seams
        << ",\"uvSeams\":" << stats.seams
        << ",\"seamsPer1kFaces\":" << std::setprecision(2) << stats.seamsPer1kFaces
        << ",\"seams_per_1k_faces\":" << std::setprecision(2) << stats.seamsPer1kFaces
        // R17-b: the seam split by reference region.  null, never 0, when no
        // reference was available: "no seam in the smooth region" and "the smooth
        // region was never measured" are different facts and a consumer that cannot
        // tell them apart reads the second as a pass.
        << ",\"haveSeamRegion\":" << (stats.haveSeamRegion ? "true" : "false")
        << ",\"seamsPer1kFeature\":" << optionalJsonNumber(stats.haveSeamRegion, stats.seamsPer1kFeature, 2)
        << ",\"seams_per_1k_feature\":" << optionalJsonNumber(stats.haveSeamRegion, stats.seamsPer1kFeature, 2)
        << ",\"seamsPer1kSmooth\":" << optionalJsonNumber(stats.haveSeamRegion, stats.seamsPer1kSmooth, 2)
        << ",\"seams_per_1k_smooth\":" << optionalJsonNumber(stats.haveSeamRegion, stats.seamsPer1kSmooth, 2)
        << ",\"seamFeatureRatioChartOnly\":" << optionalJsonNumber(stats.haveSeamRegion, stats.seamFeatureRatioChartOnly, 3)
        << ",\"seam_feature_ratio_chart_only\":" << optionalJsonNumber(stats.haveSeamRegion, stats.seamFeatureRatioChartOnly, 3)
        << ",\"seamFeatureFaces\":" << (stats.haveSeamRegion ? std::to_string(stats.featureFaces) : std::string("null"))
        << ",\"seamSmoothFaces\":" << (stats.haveSeamRegion ? std::to_string(stats.smoothFaces) : std::string("null"))
        << ",\"seamFeatureFacePct\":" << optionalJsonNumber(stats.haveSeamRegion, stats.featureFacePct, 2)
        << ",\"seamsFeature\":" << (stats.haveSeamRegion ? std::to_string(stats.seamsFeature) : std::string("null"))
        << ",\"seamsSmooth\":" << (stats.haveSeamRegion ? std::to_string(stats.seamsSmooth) : std::string("null"))
        << ",\"seamsMixed\":" << (stats.haveSeamRegion ? std::to_string(stats.seamsMixed) : std::string("null"))
        << ",\"coverageAnalytic\":" << std::setprecision(6) << stats.area
        << ",\"coverage_analytic\":" << std::setprecision(6) << stats.area
        // texelPerQuad and requiredRes16Texel are the same two numbers the
        // consumer derives from a baked mask, only from the analytic area: an
        // upper bound on texel density, resolution independent in the required-res
        // form, so two budgets compare without re-baking.
        << ",\"texelPerQuad\":" << std::setprecision(2) << stats.texelPerQuad
        << ",\"texel_per_quad\":" << std::setprecision(2) << stats.texelPerQuad
        << ",\"texelRes\":" << (int)AutoRemesher::UvTexelBudgetResolution
        // Rounded, not ceiled: the consumer's own script reports 1258.13 for the
        // same layout, and a value that rounds to 1258 with one tool and 1259 with
        // the other turns a cross-check into a bug report.
        << ",\"requiredRes16Texel\":" << (long long)std::llround(stats.requiredRes16Texel)
        << ",\"required_res_16_texel\":" << (long long)std::llround(stats.requiredRes16Texel)
        << ",\"area\":" << std::setprecision(6) << stats.area
        << ",\"overlapPct\":" << std::setprecision(3) << stats.overlapPct
        << ",\"overlap_pct\":" << std::setprecision(3) << stats.overlapPct
        << ",\"chart_count\":" << charts
        << ",\"itemsPer1kFaces\":" << std::setprecision(2) << stats.itemsPer1kFaces
        << ",\"items_per_1k_faces\":" << stats.itemsPer1kFaces
        // The shape of the distortion, not just its worst triangle: a bake reads
        // these, and so does "does this need a re-unwrap".
        << ",\"areaDistP99\":" << std::setprecision(4) << stats.areaDistP99
        << ",\"area_dist_p99\":" << stats.areaDistP99
        // The pre-R17 form of the same measurement, kept so a reader with a history
        // on the old number can still line it up: area-weighted normalisation, and
        // the p99 over per-face *worst* corners.  Neither is the field a gate reads.
        << ",\"areaDistP99AreaWeighted\":" << stats.areaDistP99AreaWeighted
        << ",\"angleDistP99Deg\":" << stats.angleDistP99Deg
        << ",\"angle_dist_p99_deg\":" << stats.angleDistP99Deg
        << ",\"angleDistP99WorstCornerDeg\":" << stats.angleDistP99WorstCornerDeg
        << ",\"texelCv\":" << stats.texelCv
        << ",\"texel_cv\":" << stats.texelCv
        << ",\"texelCvArea\":" << stats.texelCvArea
        // R22: the texture size to actually pick for 16 texels per face.  The exact
        // requirement (requiredRes16Texel) is not a texture size; this is.
        << ",\"suggestedTexelRes16\":" << (long long)AutoRemesher::suggestedTexelRes16(stats.requiredRes16Texel)
        << ",\"suggested_texel_res_16\":" << (long long)AutoRemesher::suggestedTexelRes16(stats.requiredRes16Texel)
        << ",\"max_stretch\":" << std::setprecision(4) << stats.maxStretch
        << ",\"median_stretch\":" << stats.medianStretch
        << ",\"stray_triangles\":" << stats.strayTriangles
        << ",\"bakeable\":" << (uvLayoutBakeable(stats) ? "true" : "false")
        << ",\"packed\":" << (pack.ok ? "true" : "false")
        << ",\"packed_charts\":" << pack.packedCharts
        << ",\"pack_fill\":" << std::setprecision(4) << pack.fillRatio
        // What the packer had to do to get this layout: one pass means the charts
        // as the cover cut them were already clean, more means the repair loop had
        // to split faces into their own charts and repack.
        << ",\"pack_attempts\":" << pack.attempts
        << ",\"pack_split_charts\":" << pack.splitCharts
        << ",\"pack_overlap_pct\":" << std::setprecision(3) << pack.overlapPct
        << ",\"pack_welded_vertices\":" << pack.weldedVertices
        // The repair pass, in the caller's own terms: how many repacks it spent,
        // what the layout looked like before and after, how many faces it had to
        // cut out of their chart, and where the overlap that is left actually is.
        // "overlap 7.5%" alone cannot be acted on; "11.1% -> 0.9%, 9 repacks, 1,204
        // charts split, and the residue is 16 charts named by id" can.
        << ",\"repairsSpent\":" << pack.repairsSpent
        << ",\"repairs_spent\":" << pack.repairsSpent
        << ",\"overlapBefore\":" << std::setprecision(3) << pack.overlapBefore
        << ",\"overlap_before\":" << pack.overlapBefore
        << ",\"overlapAfter\":" << pack.overlapAfter
        << ",\"overlap_after\":" << pack.overlapAfter
        << ",\"splitCharts\":" << pack.splitCharts
        // R18: the self-overlap pass, in the caller's terms.  splitCharts is how
        // many charts had to be cut, splitFacesPct how much of the mesh moved into a
        // new piece, and the intra/cross pair says whether what is left is a chart
        // fighting itself (no packing can fix it) or two charts (packing can).
        << ",\"selfOverlapSplitPieces\":" << pack.selfOverlapSplitPieces
        << ",\"splitFaces\":" << pack.selfOverlapSplitFaces
        << ",\"splitFacesPct\":" << std::setprecision(3)
        << (faceCount > 0 ? 100.0 * (double)pack.selfOverlapSplitFaces / (double)faceCount : 0.0)
        << ",\"split_faces_pct\":" << std::setprecision(3)
        << (faceCount > 0 ? 100.0 * (double)pack.selfOverlapSplitFaces / (double)faceCount : 0.0)
        // The attribution R19 asks for, measured on the file this report describes:
        // same 512^2 grid, same island rule an outside tool reproduces from the OBJ.
        // packOverlap* is the packer's own copy of the same split, kept apart on
        // purpose - the two agree to the texel on a packed layout, and when they do
        // not, the file one is the number to trust.
        << ",\"overlapIntraIslandPct\":" << std::setprecision(3) << stats.overlapIntraIslandPct
        << ",\"overlap_intra_island_pct\":" << stats.overlapIntraIslandPct
        << ",\"overlapCrossIslandPct\":" << std::setprecision(3) << stats.overlapCrossIslandPct
        << ",\"overlap_cross_island_pct\":" << stats.overlapCrossIslandPct
        << ",\"overlapCells\":" << stats.overlapCells
        << ",\"overlapIntraIslandCells\":" << stats.overlapIntraIslandCells
        << ",\"overlapCrossIslandCells\":" << stats.overlapCrossIslandCells
        << ",\"overlapIslands\":" << stats.overlapIslands
        << ",\"packOverlapIntraIslandPct\":" << std::setprecision(3) << pack.overlapIntraIslandPct
        << ",\"packOverlapCrossIslandPct\":" << pack.overlapCrossIslandPct
        << ",\"overlapTarget\":" << std::setprecision(3) << pack.overlapTarget
        << ",\"overlapTargetReached\":" << (pack.overlapTargetReached ? "true" : "false")
        << ",\"pack_seams\":" << pack.seams
        << ",\"pack_seams_per_1k_faces\":" << std::setprecision(2) << pack.seamsPer1kFaces
        << ",\"seamBudgetPer1kFaces\":" << std::setprecision(1) << AutoRemesher::UvSeamBudgetPer1kFaces
        << ",\"seam_budget_per_1k_faces\":" << AutoRemesher::UvSeamBudgetPer1kFaces
        // R21: whether the budget held, by how much it did not, and which bar gave
        // way.  The three together are what "cannot be satisfied" has to look like
        // in a batch runner's log: a bool alone says nothing about what to change.
        << ",\"seamBudgetExceeded\":" << (pack.seamBudgetExceeded ? "true" : "false")
        << ",\"seam_budget_exceeded\":" << (pack.seamBudgetExceeded ? "true" : "false")
        << ",\"seamBudgetOvershootPct\":" << std::setprecision(2) << pack.seamBudgetOvershootPct
        << ",\"seam_budget_overshoot_pct\":" << pack.seamBudgetOvershootPct
        // R21: the fold repair the budget forced it to skip.  A non-zero count here
        // is why a run can be inside the seam budget and still above the overlap
        // target - the folds are still there, and they are the intra-island share.
        << ",\"foldedFacesRepaired\":" << pack.foldedFacesRepaired
        << ",\"foldedFacesDeferred\":" << pack.foldedFacesDeferred
        << ",\"seamBudgetDecision\":\"" << pack.seamBudgetDecision << "\""
        << ",\"seam_budget_decision\":\"" << pack.seamBudgetDecision << "\""
        << ",\"firstAttemptSeamsPer1k\":" << std::setprecision(2) << pack.firstAttemptSeamsPer1k
        << ",\"seamBudgetTracePer1k\":[";
        {
            std::ostringstream trace;
            trace.setf(std::ios::fixed);
            trace.precision(2);
            for (size_t index = 0; index < pack.seamTracePer1k.size(); ++index) {
                if (index > 0)
                    trace << ",";
                trace << pack.seamTracePer1k[index];
            }
            out << trace.str() << "]";
        }
        out << ",\"overlapTargetTracePct\":[";
        {
            std::ostringstream trace;
            trace.setf(std::ios::fixed);
            trace.precision(3);
            for (size_t index = 0; index < pack.overlapTracePct.size(); ++index) {
                if (index > 0)
                    trace << ",";
                trace << pack.overlapTracePct[index];
            }
            out << trace.str() << "]";
        }
        out << ",\"budgetStopped\":" << (pack.budgetStopped ? "true" : "false")
        << ",\"overlapChartsTruncated\":" << (pack.overlapChartsTruncated ? "true" : "false")
        << ",\"overlapCharts\":[";
    // The residual, named twice: overlapCharts is what the first version of this
    // block called it, residualOverlapCharts is what the consumer asked for.  Same
    // array, same order, so a reader of either name gets the charts that still
    // fight over texels, worst first.
    {
        std::ostringstream chartsJson;
        chartsJson.setf(std::ios::fixed);
        for (size_t index = 0; index < pack.overlapCharts.size(); ++index) {
            const AutoRemesher::UvPackResult::OverlapChart& entry = pack.overlapCharts[index];
            if (index > 0)
                chartsJson << ",";
            chartsJson << "{\"id\":" << entry.chart
                       << ",\"faces\":" << entry.faces
                       << ",\"cells\":" << entry.cells
                       << ",\"sharePct\":" << std::setprecision(2) << entry.sharePct
                       << ",\"overlapPctOfChart\":" << std::setprecision(3)
                       << entry.overlapPctOfChart
                       << "}";
        }
        out << chartsJson.str() << "],\"residualOverlapCharts\":[" << chartsJson.str() << "]";
    }
    out << "}";
    return out.str();
}

// The morph block, in the consumer's own field names.  Every key is a number
// their quad_metrics.py already computes; the run must be able to answer that
// gate without a second application, so the names are theirs and not ours.
// Each value carries both spellings the earlier rounds established (camelCase
// for their new readers, snake_case for the older protocol), the same value.
std::string morphJson(const AutoRemesher::MorphStats& morph)
{
    std::ostringstream out;
    out.setf(std::ios::fixed);
    out << "{\"quadRatioPct\":" << std::setprecision(3) << morph.quadRatioPct
        << ",\"quad_ratio_pct\":" << morph.quadRatioPct
        << ",\"irregularVertexPct\":" << morph.irregularVertexPct
        << ",\"irregular_vertex_pct\":" << morph.irregularVertexPct
        << ",\"valenceMax\":" << morph.valenceMax
        << ",\"valence_max\":" << morph.valenceMax
        << ",\"valenceEntropyBits\":" << std::setprecision(4) << morph.valenceEntropyBits
        << ",\"valence_entropy_bits\":" << morph.valenceEntropyBits
        << ",\"polePer1kFaces\":" << std::setprecision(3) << morph.polePer1kFaces
        << ",\"pole_per_1k_faces\":" << morph.polePer1kFaces
        << ",\"poleCount\":" << morph.poleCount
        << ",\"interiorVertices\":" << morph.interiorVertices
        << ",\"edgeLenCv\":" << std::setprecision(4) << morph.edgeLenCv
        << ",\"edge_len_cv\":" << morph.edgeLenCv
        << ",\"edgeLenP90P10\":" << morph.edgeLenP90P10
        << ",\"edge_len_p90_p10\":" << morph.edgeLenP90P10
        << ",\"edgeLenMean\":" << std::setprecision(9) << morph.edgeLengthMean
        << ",\"edges\":" << morph.edges
        << ",\"quadAspectP95\":" << std::setprecision(4) << morph.quadAspectP95
        << ",\"quad_aspect_p95\":" << morph.quadAspectP95
        << ",\"quadAspectBadPct\":" << morph.quadAspectBadPct
        << ",\"quad_aspect_bad_pct\":" << morph.quadAspectBadPct
        << ",\"quadAreaCv\":" << morph.quadAreaCv
        << ",\"quad_area_cv\":" << morph.quadAreaCv
        << ",\"quadNonplanarPct\":" << morph.quadNonplanarPct
        << ",\"quad_nonplanar_pct\":" << morph.quadNonplanarPct
        << ",\"quadTwistP95Deg\":" << morph.quadTwistP95Deg
        << ",\"quad_twist_p95_deg\":" << morph.quadTwistP95Deg
        << ",\"quadTwistBadPct\":" << morph.quadTwistBadPct
        << ",\"quad_twist_bad_pct\":" << morph.quadTwistBadPct
        << ",\"quadBowtieCount\":" << morph.quadBowtieCount
        << ",\"quad_bowtie_count\":" << morph.quadBowtieCount
        << ",\"foldedEdgePct\":" << morph.foldedEdgePct
        << ",\"folded_edge_pct\":" << morph.foldedEdgePct
        << ",\"faces\":" << morph.faces
        << ",\"quads\":" << morph.quadFaces;
    if (morph.havePoleOnFeature) {
        out << ",\"poleOnFeaturePct\":" << std::setprecision(3) << morph.poleOnFeaturePct
            << ",\"pole_on_feature_pct\":" << morph.poleOnFeaturePct;
    } else {
        out << ",\"poleOnFeaturePct\":null,\"pole_on_feature_pct\":null";
    }
    if (morph.haveBudget) {
        out << ",\"budgetErrPct\":" << std::setprecision(3) << morph.budgetErrPct
            << ",\"budget_err_pct\":" << morph.budgetErrPct;
    } else {
        out << ",\"budgetErrPct\":null,\"budget_err_pct\":null";
    }
    out << "}";
    return out.str();
}

// The flow block: rings need no reference, crease coverage and edge flow need the
// input surface.  A field that could not be measured is null rather than 0 - a
// zero would read as "measured, and it is zero", which is the opposite of "this
// run had nothing to measure against".
std::string flowJson(const AutoRemesher::FlowStats& flow)
{
    std::ostringstream out;
    out.setf(std::ios::fixed);
    out << "{\"ringClosedFacePct\":" << std::setprecision(3) << flow.ringClosedFacePct
        << ",\"ring_closed_face_pct\":" << flow.ringClosedFacePct
        << ",\"ringComponents\":" << flow.ringComponents
        << ",\"ring_components\":" << flow.ringComponents
        << ",\"closedRings\":" << flow.closedRings
        << ",\"openSteps\":" << flow.openSteps
        << ",\"quadFaces\":" << flow.quadFaces
        << ",\"facesInClosedRings\":" << flow.facesInClosedRings
        << ",\"ringLenP50\":" << flow.ringLengthMedian
        << ",\"ringLenMax\":" << flow.ringLengthMax;
    if (flow.haveCrease) {
        // creaseCoveragePct is the source-to-output direction from 2026-11-17 on:
        // the consumer's gate compares it against quad_metrics and the two now
        // answer the same question.  The other direction keeps its own name so a
        // reader of a stored report can tell which one changed under them.
        out << ",\"creaseCoveragePct\":" << std::setprecision(3) << flow.creaseCoveragePct
            << ",\"crease_coverage_pct\":" << flow.creaseCoveragePct
            << ",\"creaseCoverageSourceToOutputPct\":" << flow.creaseCoverageSourceToOutputPct
            << ",\"crease_coverage_source_to_output_pct\":" << flow.creaseCoverageSourceToOutputPct
            << ",\"creaseCoverageOutputToSourcePct\":" << flow.creaseCoverageOutputToSourcePct
            << ",\"crease_coverage_output_to_source_pct\":" << flow.creaseCoverageOutputToSourcePct
            << ",\"creaseCoverageDefinition\":\"sourceToOutput\""
            << ",\"creaseFeatureDegrees\":" << std::setprecision(1) << flow.creaseFeatureDegrees
            << ",\"creaseToleranceUnits\":\"0.5xMeanOutputEdge\""
            << ",\"poleOnFeaturePct\":" << std::setprecision(3) << flow.poleOnFeaturePct
            << ",\"pole_on_feature_pct\":" << flow.poleOnFeaturePct
            << ",\"falseCreaseCount\":" << flow.falseCreaseCount
            << ",\"false_crease_count\":" << flow.falseCreaseCount
            << ",\"outputCreaseEdges\":" << flow.outputCreaseEdges
            << ",\"referenceCreaseEdges\":" << flow.referenceCreaseEdges;
    } else {
        out << ",\"creaseCoveragePct\":null,\"crease_coverage_pct\":null"
            << ",\"creaseCoverageSourceToOutputPct\":null"
            << ",\"creaseCoverageOutputToSourcePct\":null"
            << ",\"poleOnFeaturePct\":null,\"pole_on_feature_pct\":null"
            << ",\"falseCreaseCount\":null,\"false_crease_count\":null";
    }
    if (flow.haveEdgeFlow) {
        out << ",\"edgeFlowAlignP50Deg\":" << std::setprecision(3) << flow.edgeFlowAlignP50Deg
            << ",\"edge_flow_align_p50_deg\":" << flow.edgeFlowAlignP50Deg
            << ",\"edgeFlowWithin15Pct\":" << flow.edgeFlowWithin15Pct
            << ",\"edge_flow_within15_pct\":" << flow.edgeFlowWithin15Pct
            << ",\"edgeFlowEvaluatedEdges\":" << flow.edgeFlowEvaluatedEdges;
    } else {
        out << ",\"edgeFlowAlignP50Deg\":null,\"edge_flow_align_p50_deg\":null"
            << ",\"edgeFlowWithin15Pct\":null,\"edge_flow_within15_pct\":null";
    }
    out << "}";
    return out.str();
}

bool topologiesAgree(const AutoRemesher::TopologyStats& first,
    const AutoRemesher::TopologyStats& second)
{
    return first.vertices == second.vertices
        && first.faces == second.faces
        && first.quads == second.quads
        && first.nonQuads == second.nonQuads
        && first.boundaryEdges == second.boundaryEdges
        && first.boundaryLoops == second.boundaryLoops
        && first.nonManifoldEdges == second.nonManifoldEdges
        && first.components == second.components
        && first.degenerateFaces == second.degenerateFaces;
}

// Whether the UV layout can be baked into a texture without two faces fighting
// for the same texels.  area > 1 means the layout overlaps itself even before
// the per-triangle test runs, so both have to hold.
// The scale the budget was solved with, next to the count it produced.  Without
// both, "why did 20k come out as 17k" has no answer in the report.
std::string budgetJson(const Options& options, size_t quads, double error,
    const AutoRemesher::TopologyStats& outputStats)
{
    std::ostringstream out;
    out.setf(std::ios::fixed);
    // The budget is a face budget: a target of 20000 means 20000 faces, of which
    // some come out as triangles and pentagons because the cleanup passes could not
    // pair them.  Reporting only the quad count left a 12% "shortfall" unexplained
    // when the face count was within 1% - so both are reported, and the suggestion
    // says which of the two missed.
    const double faceError = (options.targetQuads > 0)
        ? ((double)outputStats.faces - (double)options.targetQuads) / (double)options.targetQuads
        : 0.0;
    out << "{\"requested\":" << options.targetQuads
        << ",\"actual\":" << quads
        << ",\"error\":" << std::setprecision(4) << error
        << ",\"withinTolerance\":" << (std::fabs(error) <= 0.05 ? "true" : "false")
        << ",\"faces\":" << outputStats.faces
        << ",\"face_error\":" << std::setprecision(4) << faceError
        << ",\"faces_within_tolerance\":" << (std::fabs(faceError) <= 0.05 ? "true" : "false")
        << ",\"mode\":\"" << (options.exactTargetQuads ? "solved" : "average-edge-length") << "\""
        << ",\"non_quads\":" << outputStats.nonQuads
        // A caller that reads withinTolerance:false has to decide what to do about
        // it, and the answer depends on which count missed: a face shortfall is what
        // the cover could not spend, while a quad shortfall with the faces on target
        // is the non-quads the cleanup passes left and no budget will fix.
        << ",\"suggestion\":\""
        << (std::fabs(error) <= 0.05
                   ? ""
                   : (std::fabs(faceError) <= 0.05
                             ? "the face count is within tolerance; the gap is the non-quad faces the cleanup passes left, not the budget"
                             : (error < 0.0
                                       ? "raise --target-quads; the cover could not spend the budget on this mesh at this density"
                                       : "lower --target-quads; the cover overshot the budget by more than the tolerance")))
        << "\""
        << "}";
    return out.str();
}

// Every knob as the run actually used it: after --preset, after --preset-file,
// after the command line.  Keys keep the CLI spellings so a caller can diff this
// block against the command line it sent instead of reading the source.
std::string effectiveParamsJson(const Options& options)
{
    std::ostringstream out;
    out.setf(std::ios::fixed);
    out << "{\"targetQuads\":" << options.targetQuads
        << ",\"adaptivity\":" << std::setprecision(4) << options.adaptivity
        << ",\"anisotropy\":" << options.anisotropy
        << ",\"sharpEdgeDegrees\":" << options.sharpEdgeDegrees
        << ",\"smoothNormalDegrees\":" << options.smoothNormalDegrees
        << ",\"edgeScaling\":" << options.edgeScaling
        << ",\"preset\":\"" << jsonEscape(options.preset) << "\""
        << ",\"exactTargetQuads\":" << (options.exactTargetQuads ? "true" : "false")
        << ",\"relativeTolerance\":" << (options.relativeTolerance ? "true" : "false")
        << ",\"keepIslandFraction\":" << options.keepIslandFraction
        << ",\"weldPatches\":" << (options.weldPatches ? "true" : "false")
        << ",\"gradedHoles\":" << (options.gradedHoles ? "true" : "false")
        << ",\"projectedCaps\":" << (options.projectedCaps ? "true" : "false")
        << ",\"localRemesh\":" << (options.localRemesh ? "true" : "false")
        << ",\"cleanDegenerate\":" << (options.cleanDegenerate ? "true" : "false")
        << ",\"sealClosedInputHoles\":" << (options.sealClosedInputHoles ? "true" : "false")
        << ",\"maxAspect\":" << options.maxAspect
        << ",\"threads\":" << options.threads
        << ",\"uvMode\":\"" << jsonEscape(options.uvMode) << "\""
        << ",\"uvPackItems\":\"" << (options.uvPackItemFaces > 0 ? "face" : (options.uvPacking ? "chart" : "none")) << "\""
        << ",\"writeUvs\":" << (options.writeUvs ? "true" : "false")
        << ",\"writeNormals\":" << (options.writeNormals ? "true" : "false")
        << ",\"symmetryMode\":\"" << jsonEscape(options.symmetryMode) << "\""
        << ",\"symmetryKeepPositive\":" << (options.symmetryKeepPositive ? "true" : "false")
        << ",\"symmetryAxis\":\"" << symmetryAxisName(options.symmetryAxis) << "\""
        << ",\"symmetryPlane\":" << std::setprecision(6) << options.symmetryPlane
        << ",\"symmetryTolerance\":" << options.symmetryTolerance
        << ",\"unitHint\":\"" << jsonEscape(options.unitHint.empty() ? "guess" : options.unitHint) << "\""
        << ",\"uvMargin\":" << std::setprecision(6) << (options.uvMarginSet ? options.uvMargin : -1.0)
        << ",\"uvPackRepairs\":" << options.uvPackRepairs
        << ",\"twistRelax\":" << options.twistRelax
        << ",\"twistRelaxStrength\":" << std::setprecision(3) << options.twistRelaxStrength
        << ",\"flowMetrics\":" << (options.measureFlow ? "true" : "false")
        << ",\"outputFormat\":\"" << jsonEscape(options.outputFormat) << "\""
        << "}";
    return out.str();
}

void reportTargetHealth(const Options& options, size_t requested, size_t actual,
    const AutoRemesher::HoleStats& holes,
    std::vector<std::string>* suggestions = nullptr)
{
    if (holes.ignored > 0) {
        std::ostringstream message;
        message << holes.ignored
                << " hole(s) were left open: a boundary loop longer than 65 edges is only sealed "
                << "with --projected-caps, or automatically when the input was closed "
                << "(--no-seal-closed-holes turns that off)";
        emitWarning(options, "holes_left_open", message.str(), (long long)holes.ignored);
    }
    if (requested > 0) {
        const double error = ((double)actual - (double)requested) / (double)requested;
        if (std::fabs(error) > 0.10) {
            std::ostringstream message;
            message.setf(std::ios::fixed);
            message.precision(1);
            message << "actual quads " << actual << " vs requested " << requested
                    << " (" << (error * 100.0) << "%)";
            if (options.exactTargetQuads)
                message << "; the exact path missed its +/-5% window on this input";
            else
                message << "; --exact-target-quads solves the cover scale from the budget "
                        << "and lands within about +/-5%";
            emitWarning(options, "target_quads_off", message.str(), (long long)actual);
        }
    }
}

// A small budget cannot land its count: below about 12000 the cover has too few
// faces to solve a scale against, and the result overshoots.  The consumer asked
// for this to be said out loud, with the number the run actually produced, so a
// 1500 that came back at 1666 is a known limit instead of a bug report.
void reportBudgetOvershoot(const Options& options, size_t requested, size_t faces,
    std::vector<std::string>* suggestions)
{
    if (0 == requested || requested >= 12000 || 0 == faces)
        return;
    const double overshoot = ((double)faces - (double)requested) / (double)requested;
    if (overshoot <= 0.08)
        return;
    std::ostringstream message;
    message.setf(std::ios::fixed);
    message.precision(1);
    message << "budget overshoot: " << faces << " face(s) for a " << requested
            << " budget (+" << (overshoot * 100.0) << "%). Below about 12000 the cover cannot "
            << "land the count; a 20000 target comes back at -2.3% and can be decimated afterwards";
    const std::string suggestion = "run --target-quads 20000 then decimate; small budgets overshoot by design";
    emitWarning(options, "budget_overshoot", message.str(), (long long)faces, suggestion);
    if (nullptr != suggestions)
        suggestions->push_back(suggestion);
}

// R1: the two layout warnings, each with the number that makes it actionable and
// the switch that fixes it.  The suggestion strings ride on the warning events and
// in result.suggestions, so a batch runner sees them once, in order.
void reportUvHealth(const Options& options, bool haveUvStats, const AutoRemesher::UvStats& stats,
    const char* packItems, std::vector<std::string>* suggestions,
    const AutoRemesher::UvPackResult& pack)
{
    if (!haveUvStats)
        return;
    if (0 == strcmp(packItems, "face") && stats.islands > 10000) {
        std::ostringstream message;
        message.setf(std::ios::fixed);
        message.precision(1);
        message << "seam on every edge: --uv-pack-items face gave each of the " << stats.islands
                << " islands its own box, so the layout has " << stats.seams << " seam edge(s) ("
                << stats.seamsPer1kFaces << " per 1000 faces). A texture painted across the "
                << "surface shows a border on every face; --uv-pack-items chart cuts only where the "
                << "cover changes chart";
        const std::string suggestion = "use --uv-pack-items chart when a texture has to cross "
                                       "faces; face packing is for per-face materials and single-face bakes";
        emitWarning(options, "seam_on_every_edge", message.str(), (long long)stats.seams, suggestion);
        if (nullptr != suggestions)
            suggestions->push_back(suggestion);
    }
    // R21: the seam budget is a hard constraint, so breaking it is a warning even
    // when the overlap target was met - "overlapTargetReached: true" used to be the
    // only thing said about a layout with 842 seams per 1000 faces.  The message
    // names which side gave way, because the two need different responses: a chart
    // cut that is over budget needs a coarser cover, a repair that spent the budget
    // needs --uv-pack-repairs lowered.
    if (pack.seamBudgetExceeded) {
        std::ostringstream message;
        message.setf(std::ios::fixed);
        message.precision(1);
        message << "seam budget exceeded: " << pack.seams << " seam edge(s), "
                << pack.seamsPer1kFaces << " per 1000 faces against a budget of "
                << AutoRemesher::UvSeamBudgetPer1kFaces << " (+"
                << pack.seamBudgetOvershootPct << "%); overlap "
                << pack.overlapAfter << "% vs target " << pack.overlapTarget << "% ("
                << (pack.overlapTargetReached ? "target reached" : "target missed") << ")";
        if (pack.seamBudgetDecision == "chart_cut_over_budget") {
            message << "; the chart cut alone already costs " << pack.firstAttemptSeamsPer1k
                    << " per 1000 faces before any repair, so the cuts, not the packing, are the "
                       "cause - the seam budget gives way and the overlap target is reported as it is";
            const std::string suggestion = "raise the quad budget or lower --adaptivity so the cover "
                                           "cuts fewer charts, or accept the cost and pass a coarser "
                                           "--target-quads: the budget counts chart seams, and a chart "
                                           "cut cannot be repaired back under it";
            emitWarning(options, "seam_budget_exceeded", message.str(),
                (long long)pack.seamsPer1kFaces, suggestion);
            if (nullptr != suggestions)
                suggestions->push_back(suggestion);
        } else {
            message << "; the seam budget is the one that gave way";
            const std::string suggestion = "lower --uv-pack-repairs so the repair stops cutting "
                                           "before the seam budget, or use --uv-pack-items chart with a "
                                           "larger --target-quads so the charts are bigger and fewer";
            emitWarning(options, "seam_budget_exceeded", message.str(),
                (long long)pack.seamsPer1kFaces, suggestion);
            if (nullptr != suggestions)
                suggestions->push_back(suggestion);
        }
    }
    if (0 == strcmp(packItems, "chart") && stats.overlapPct > 1.0) {
        std::ostringstream message;
        message.setf(std::ios::fixed);
        message.precision(1);
        message << "chart overlap high: " << stats.overlapPct
                << "% of the covered UV cells are claimed by more than one face ("
                << stats.chartCount << " chart(s), " << stats.islands << " island(s)), so those "
                << "texels smear in a bake";
        const std::string suggestion = "raise --uv-pack-repairs (each extra pass splits the faces "
                                       "that overlapped and repacks) or use --uv-pack-items face";
        emitWarning(options, "chart_overlap_high", message.str(), (long long)stats.overlapPct,
            suggestion);
        if (nullptr != suggestions)
            suggestions->push_back(suggestion);
    }
}

// R4: a shell that splits off is the failure a modelling workflow notices first,
// and the retry that fixes it is one flag away.  The message names the measured
// numbers rather than the rule, because "2 shells" alone does not say whether a
// weld would have helped.
void reportShellHealth(const Options& options, size_t inputComponents, size_t outputShells,
    std::vector<std::string>* suggestions)
{
    if (outputShells <= 1)
        return;
    std::ostringstream message;
    message << "output has " << outputShells << " shell(s) (extraction gave " << inputComponents
            << " island(s)): the surface is not connected, so a bake, a smoothing pass and a "
            << "deform all split with it";
    const std::string suggestion = "retry --anisotropy 0.5: measured 2 shells / 3 boundary loops -> "
                                   "1 shell / 0 boundaries, crease coverage 69.8% -> 76.0%, 13% faster";
    emitWarning(options, "shell_split", message.str(), (long long)outputShells, suggestion);
    if (nullptr != suggestions)
        suggestions->push_back(suggestion);
}

// R9: the ring metric is the one number that is not linear in the defect count.
// A ring closes only when every face on it is a quad shared on both sides, so a
// single leftover triangle anywhere on a loop that wraps the whole shell opens it:
// measured 2.8% closed at 568 non-quads on 29,204 quads, and 2.5% at 16 non-quads
// on 31,572 - fewer defects, longer rings, same reading.  Saying that here is the
// difference between "the tool cannot close rings" and "this is what closes them".
void reportRingHealth(const Options& options, const AutoRemesher::FlowStats& flow,
    size_t nonQuads, std::vector<std::string>* suggestions)
{
    if (0 == flow.quadFaces || flow.ringClosedFacePct >= 60.0)
        return;
    std::ostringstream message;
    message.setf(std::ios::fixed);
    message.precision(1);
    message << "ring closure low: " << flow.ringClosedFacePct << "% of the " << flow.quadFaces
            << " quad(s) sit in a closed edge ring (" << flow.ringComponents << " ring(s), "
            << flow.openSteps << " open step(s))";
    if (nonQuads > 0) {
        message << "; " << nonQuads
                << " face(s) are not quads, and every edge they share with a quad is where a ring "
                   "stops, so the count has to reach 0 before the percentage can reach the target";
    }
    const std::string suggestion
        = "rings close only on an all-quad, watertight shell: pair the leftover triangles and "
          "pentagons (--local-remesh runs the patch requadrangulation) before reading this number";
    emitWarning(options, "ring_closure_low", message.str(), (long long)flow.ringClosedFacePct,
        suggestion);
    if (nullptr != suggestions)
        suggestions->push_back(suggestion);
}

// What --check-only recommends, and why.  The point of the advice block is that
// a batch runner does not have to pay for a full remesh to find out that the
// file it was handed needs --projected-caps: every field here is derived from the
// input alone, and the reason string is what a human reads when the advice
// disagrees with their own judgement.
struct Advisory {
    std::string preset = "organic";
    bool weldPatches = false;
    bool projectedCaps = false;
    bool expectHoles = false;
    double sharpEdgeShare = 0.0; // share of edges whose dihedral exceeds 40 deg
    size_t longestBoundaryLoop = 0;
    std::string reason;
};

Advisory buildAdvisory(const std::vector<AutoRemesher::Vector3>& vertices,
    const std::vector<std::vector<size_t>>& triangles,
    const AutoRemesher::TopologyStats& stats)
{
    Advisory advice;
    advice.weldPatches = stats.components > 1;
    advice.expectHoles = stats.boundaryLoops > 0;

    // One pass over the triangle edges: dihedral angle for the crease share, and
    // the boundary edge graph for the longest open loop.
    std::map<std::pair<size_t, size_t>, std::vector<size_t>> edgeTriangles;
    std::vector<AutoRemesher::Vector3> faceNormals(triangles.size());
    for (size_t index = 0; index < triangles.size(); ++index) {
        const auto& triangle = triangles[index];
        if (triangle.size() < 3)
            continue;
        const AutoRemesher::Vector3& a = vertices[triangle[0]];
        const AutoRemesher::Vector3& b = vertices[triangle[1]];
        const AutoRemesher::Vector3& c = vertices[triangle[2]];
        AutoRemesher::Vector3 normal = AutoRemesher::Vector3::crossProduct(b - a, c - a);
        const double length = normal.length();
        faceNormals[index] = length > 0.0 ? normal * (1.0 / length) : AutoRemesher::Vector3();
        for (size_t i = 0; i < 3; ++i) {
            const size_t first = triangle[i];
            const size_t second = triangle[(i + 1) % 3];
            const auto edge = first < second ? std::make_pair(first, second)
                                             : std::make_pair(second, first);
            edgeTriangles[edge].push_back(index);
        }
    }
    size_t measuredEdges = 0;
    size_t sharpEdges = 0;
    std::map<size_t, std::vector<size_t>> boundaryNeighbors;
    for (const auto& it : edgeTriangles) {
        if (it.second.size() > 2)
            continue;
        ++measuredEdges;
        if (2 == it.second.size()) {
            const double cosine = AutoRemesher::Vector3::dotProduct(
                faceNormals[it.second[0]], faceNormals[it.second[1]]);
            const double degrees = std::acos(std::max(-1.0, std::min(1.0, cosine))) * 180.0 / 3.14159265358979323846;
            if (degrees > 40.0)
                ++sharpEdges;
        } else {
            boundaryNeighbors[it.first.first].push_back(it.first.second);
            boundaryNeighbors[it.first.second].push_back(it.first.first);
        }
    }
    advice.sharpEdgeShare = measuredEdges > 0 ? (double)sharpEdges / (double)measuredEdges : 0.0;
    // A crease-heavy model wants the hard-surface point: the preset marks more
    // edges sharp and lets density follow curvature less, which is what keeps flat
    // panels evenly dense.
    advice.preset = advice.sharpEdgeShare > 0.05 ? "hard-surface" : "organic";

    // Longest boundary walk, by degree-2 chaining: the graded hole filler gives up
    // above 65 edges unless projected caps are allowed, so that number is the
    // advice threshold, not a guess.
    std::set<size_t> visited;
    for (const auto& it : boundaryNeighbors) {
        if (visited.end() != visited.find(it.first))
            continue;
        size_t length = 0;
        size_t current = it.first;
        while (visited.end() == visited.find(current)) {
            visited.insert(current);
            ++length;
            size_t next = current;
            bool advanced = false;
            for (const size_t candidate : boundaryNeighbors[current]) {
                if (visited.end() == visited.find(candidate)) {
                    next = candidate;
                    advanced = true;
                    break;
                }
            }
            if (!advanced)
                break;
            current = next;
        }
        advice.longestBoundaryLoop = std::max(advice.longestBoundaryLoop, length);
    }
    advice.projectedCaps = advice.longestBoundaryLoop > 65;

    std::ostringstream reason;
    reason.setf(std::ios::fixed);
    reason.precision(1);
    if (advice.expectHoles)
        reason << stats.boundaryLoops << " open boundary loop(s), longest " << advice.longestBoundaryLoop
               << " edge(s); the output keeps a boundary unless the hole is small enough to fill";
    else
        reason << "closed shell, no boundary to fill";
    if (advice.weldPatches)
        reason << "; " << stats.components
               << " component(s) means each is remeshed as its own island, so --weld-patches keeps them joined";
    if (advice.projectedCaps)
        reason << "; a loop above 65 edges is only sealed with --projected-caps";
    reason << "; " << sharpEdges << " of " << measuredEdges << " edges are creases, preset "
           << advice.preset;
    advice.reason = reason.str();
    return advice;
}

} // namespace

// ---- GLB ------------------------------------------------------------------
//
// glTF 2.0 has no quad primitive: mode 4 is TRIANGLES and that is the whole list.
// So a "quad glb" cannot mean "a glb a stock importer shows as quads" - no such
// file exists.  What it can mean, and what this writer produces, is:
//
// - the surface as a standard TRIANGLES primitive, so every loader (Blender
//   included) shows the same geometry the OBJ holds;
// - the exact polygon list in the mesh extras: AR_quads carries one accessor of
//   per-face corner counts and one of concatenated corner indices, over the same
//   vertex array the primitives use.  A quad-aware reader rebuilds the faces
//   losslessly - same face list, same corner order, no triangulation - and a
//   consumer pipeline can do that in a dozen lines instead of re-importing the
//   OBJ.  See docs/cli-protocol.md for the snippet.
//
// Vertices are expanded per face corner, which is what makes the vt channel exact:
// the OBJ carries one vt per corner and glTF has one UV per vertex, so the corner
// list is the only faithful encoding of it.
struct GlbAccessor {
    size_t bufferView = 0;
    std::string type;
    size_t count = 0;
    int componentType = 5126; // FLOAT
    bool hasMinMax = false;
    double minimum[3] = { 0.0, 0.0, 0.0 };
    double maximum[3] = { 0.0, 0.0, 0.0 };
};

std::string glbJsonNumber(double value)
{
    std::ostringstream out;
    out.precision(9);
    out << value;
    return out.str();
}

bool writeGlb(const std::string& path,
    const std::vector<AutoRemesher::Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces,
    const std::vector<AutoRemesher::Vector2>& vertexUvs,
    const std::vector<std::vector<AutoRemesher::Vector2>>& faceUvs,
    const std::vector<AutoRemesher::Vector3>& normals,
    const std::string& mode,
    std::string* uvMode,
    size_t* writtenUvs,
    std::string* error)
{
    const bool wantVertex = mode != "corner";
    const bool wantCorner = mode == "corner" || mode == "hybrid";
    const bool hasVertexUvs = wantVertex && vertexUvs.size() == vertices.size() && !vertices.empty();
    const bool hasFaceUvs = wantCorner && faceUvs.size() == faces.size() && !faces.empty();
    const bool hasNormals = normals.size() == vertices.size() && !vertices.empty();

    std::vector<AutoRemesher::Vector3> positions;
    std::vector<AutoRemesher::Vector3> expandedNormals;
    std::vector<AutoRemesher::Vector2> uvs;
    std::vector<uint32_t> cornerIndices;
    std::vector<uint32_t> faceSizes;
    std::vector<uint32_t> triangleIndices;
    size_t cornerModeFaces = 0;
    size_t vertexModeFaces = 0;
    size_t quadFaces = 0;
    bool anyUv = false;

    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
        const std::vector<size_t>& face = faces[faceIndex];
        if (face.size() < 3)
            continue;
        const bool faceHasCornerUvs = hasFaceUvs && faceUvs[faceIndex].size() == face.size();
        if (faceHasCornerUvs)
            ++cornerModeFaces;
        else if (hasVertexUvs)
            ++vertexModeFaces;
        if (4 == face.size())
            ++quadFaces;

        const uint32_t base = (uint32_t)positions.size();
        for (size_t corner = 0; corner < face.size(); ++corner) {
            const size_t vertex = face[corner];
            if (vertex >= vertices.size()) {
                *error = "face corner out of range while writing glb";
                return false;
            }
            positions.push_back(vertices[vertex]);
            if (hasNormals)
                expandedNormals.push_back(normals[vertex]);
            AutoRemesher::Vector2 uv;
            if (faceHasCornerUvs) {
                uv = faceUvs[faceIndex][corner];
                anyUv = true;
            } else if (hasVertexUvs) {
                uv = vertexUvs[vertex];
                anyUv = true;
            }
            uvs.push_back(uv);
            cornerIndices.push_back(base + (uint32_t)corner);
        }
        faceSizes.push_back((uint32_t)face.size());
        // Fan triangulation (0, k, k + 1), the same split the OBJ importers and
        // our own quad metrics use, so the triangle view and the quad view
        // describe the same surface.
        for (size_t corner = 1; corner + 1 < face.size(); ++corner) {
            triangleIndices.push_back(base);
            triangleIndices.push_back(base + (uint32_t)corner);
            triangleIndices.push_back(base + (uint32_t)corner + 1);
        }
    }
    if (positions.empty()) {
        *error = "nothing to write to glb";
        return false;
    }

    std::vector<uint8_t> binary;
    std::vector<GlbAccessor> accessors;
    struct BufferViewPlan {
        size_t byteOffset = 0;
        size_t byteLength = 0;
        bool indices = false;
    };
    std::vector<BufferViewPlan> views;
    const auto padTo4 = [&binary]() {
        while (binary.size() % 4 != 0)
            binary.push_back(0);
    };
    const auto appendBytes = [&binary](const void* data, size_t bytes) {
        const uint8_t* start = (const uint8_t*)data;
        binary.insert(binary.end(), start, start + bytes);
    };
    const auto addVec3View = [&](const std::vector<AutoRemesher::Vector3>& source) {
        padTo4();
        BufferViewPlan view;
        view.byteOffset = binary.size();
        AutoRemesher::Vector3 minimum = source[0];
        AutoRemesher::Vector3 maximum = source[0];
        for (const AutoRemesher::Vector3& value : source) {
            const float packed[3] = { (float)value.x(), (float)value.y(), (float)value.z() };
            appendBytes(packed, sizeof(packed));
            for (int axis = 0; axis < 3; ++axis) {
                minimum[axis] = std::min(minimum[axis], value[axis]);
                maximum[axis] = std::max(maximum[axis], value[axis]);
            }
        }
        view.byteLength = binary.size() - view.byteOffset;
        views.push_back(view);
        GlbAccessor accessor;
        accessor.bufferView = views.size() - 1;
        accessor.type = "VEC3";
        accessor.count = source.size();
        accessor.hasMinMax = true;
        for (int axis = 0; axis < 3; ++axis) {
            accessor.minimum[axis] = minimum[axis];
            accessor.maximum[axis] = maximum[axis];
        }
        accessors.push_back(accessor);
    };
    const auto addUintView = [&](const std::vector<uint32_t>& source, const char* type,
                                 bool isIndices) {
        padTo4();
        BufferViewPlan view;
        view.byteOffset = binary.size();
        view.indices = isIndices;
        appendBytes(source.data(), source.size() * sizeof(uint32_t));
        view.byteLength = binary.size() - view.byteOffset;
        views.push_back(view);
        GlbAccessor accessor;
        accessor.bufferView = views.size() - 1;
        accessor.type = type;
        accessor.count = source.size();
        accessor.componentType = 5125; // UNSIGNED_INT
        accessors.push_back(accessor);
    };

    addVec3View(positions);
    const size_t positionIndex = 0;
    size_t nextAccessor = 1;
    size_t normalIndex = 0;
    if (hasNormals && expandedNormals.size() == positions.size()) {
        addVec3View(expandedNormals);
        normalIndex = nextAccessor++;
    }
    size_t uvIndex = 0;
    if (anyUv) {
        padTo4();
        BufferViewPlan view;
        view.byteOffset = binary.size();
        for (const AutoRemesher::Vector2& uv : uvs) {
            const float packed[2] = { (float)uv.x(), (float)uv.y() };
            appendBytes(packed, sizeof(packed));
        }
        view.byteLength = binary.size() - view.byteOffset;
        views.push_back(view);
        GlbAccessor accessor;
        accessor.bufferView = views.size() - 1;
        accessor.type = "VEC2";
        accessor.count = uvs.size();
        accessors.push_back(accessor);
        uvIndex = nextAccessor++;
    }
    addUintView(triangleIndices, "SCALAR", true);
    const size_t triangleIndex = nextAccessor++;
    addUintView(faceSizes, "SCALAR", false);
    const size_t faceSizeIndex = nextAccessor++;
    addUintView(cornerIndices, "SCALAR", false);
    const size_t faceCornerIndex = nextAccessor++;
    padTo4();

    std::ostringstream json;
    json.setf(std::ios::fixed);
    json << "{\"asset\":{\"version\":\"2.0\",\"generator\":\"AutoRemesher " << AR_VERSION << "+"
         << AR_GIT_DESCRIBE << "\"}"
         << ",\"scene\":0,\"scenes\":[{\"nodes\":[0]}]"
         << ",\"nodes\":[{\"mesh\":0,\"name\":\"autoremesher\"}]"
         << ",\"meshes\":[{\"name\":\"autoremesher\",\"primitives\":[{\"attributes\":{"
         << "\"POSITION\":" << positionIndex;
    if (normalIndex)
        json << ",\"NORMAL\":" << normalIndex;
    if (uvIndex)
        json << ",\"TEXCOORD_0\":" << uvIndex;
    json << "},\"indices\":" << triangleIndex << ",\"mode\":4}],\"extras\":{\"AR_quads\":{"
         << "\"note\":\"glTF primitives are triangles only; this block is the exact polygon list, "
         << "over the same corner-expanded vertices as POSITION\""
         << ",\"faces\":" << faceSizes.size()
         << ",\"quads\":" << quadFaces
         << ",\"faceSizesAccessor\":" << faceSizeIndex
         << ",\"faceCornersAccessor\":" << faceCornerIndex
         << ",\"triangles\":" << triangleIndices.size() / 3
         << "}}}]"
         << ",\"accessors\":[";
    for (size_t index = 0; index < accessors.size(); ++index) {
        const GlbAccessor& accessor = accessors[index];
        if (index > 0)
            json << ",";
        json << "{\"bufferView\":" << accessor.bufferView
             << ",\"componentType\":" << accessor.componentType
             << ",\"count\":" << accessor.count
             << ",\"type\":\"" << accessor.type << "\"";
        if (accessor.hasMinMax) {
            json << ",\"min\":[" << glbJsonNumber(accessor.minimum[0]) << ","
                 << glbJsonNumber(accessor.minimum[1]) << "," << glbJsonNumber(accessor.minimum[2])
                 << "],\"max\":[" << glbJsonNumber(accessor.maximum[0]) << ","
                 << glbJsonNumber(accessor.maximum[1]) << "," << glbJsonNumber(accessor.maximum[2])
                 << "]";
        }
        json << "}";
    }
    json << "],\"bufferViews\":[";
    for (size_t index = 0; index < views.size(); ++index) {
        if (index > 0)
            json << ",";
        json << "{\"buffer\":0,\"byteOffset\":" << views[index].byteOffset
             << ",\"byteLength\":" << views[index].byteLength
             << ",\"target\":" << (views[index].indices ? 34963 : 34962) << "}";
    }
    json << "],\"buffers\":[{\"byteLength\":" << binary.size() << "}]}";

    std::string jsonText = json.str();
    // JSON chunks are space padded to a four-byte boundary, the binary chunk is
    // zero padded: both are part of the container format, not cosmetic.
    while (jsonText.size() % 4 != 0)
        jsonText.push_back(' ');
    const size_t totalLength = 12 + 8 + jsonText.size() + 8 + binary.size();

    const std::string temporaryPath = path + ".tmp";
    FILE* file = fopen(temporaryPath.c_str(), "wb");
    if (nullptr == file) {
        *error = "failed to write " + displayPath(path);
        return false;
    }
    const auto putUint32 = [&file](uint32_t value) {
        uint8_t bytes[4] = { (uint8_t)(value & 0xff), (uint8_t)((value >> 8) & 0xff),
            (uint8_t)((value >> 16) & 0xff), (uint8_t)((value >> 24) & 0xff) };
        fwrite(bytes, 1, 4, file);
    };
    fwrite("glTF", 1, 4, file);
    putUint32(2);
    putUint32((uint32_t)totalLength);
    putUint32((uint32_t)jsonText.size());
    putUint32(0x4e4f534a); // "JSON"
    fwrite(jsonText.data(), 1, jsonText.size(), file);
    putUint32((uint32_t)binary.size());
    putUint32(0x004e4942); // "BIN\0"
    if (!binary.empty())
        fwrite(binary.data(), 1, binary.size(), file);
    const bool writeOk = (0 == ferror(file));
    fclose(file);
    if (!writeOk) {
        *error = "failed to write " + displayPath(path);
        remove(temporaryPath.c_str());
        return false;
    }
    if (!replaceFile(temporaryPath, path)) {
        *error = "failed to replace " + displayPath(path);
        return false;
    }

    if (nullptr != uvMode) {
        if (cornerModeFaces > 0 && vertexModeFaces > 0)
            *uvMode = "hybrid";
        else if (cornerModeFaces > 0)
            *uvMode = "corner";
        else if (vertexModeFaces > 0)
            *uvMode = "vertex";
        else
            *uvMode = "none";
    }
    if (nullptr != writtenUvs)
        *writtenUvs = anyUv ? positions.size() : 0;
    return true;
}

int main(int argc, char** argv)
{
    Options options;
    int exitCode = 0;
    if (!parseArgs(argc, argv, &options, &exitCode))
        return exitCode;
    if (options.output.empty())
        options.output = defaultOutputPath(options.input);

    // The core library no longer writes to stderr on its own: this sink is what
    // turns its phase report and debug traces into lines the CLI owns, so
    // --quiet can be quiet and --verbose can print exactly once.
    // A cancel is acted on inside the core's progress callback, which is where the
    // work actually is; the handler itself only sets the flag.
    std::signal(SIGINT, handleInterrupt);
#ifdef SIGTERM
    std::signal(SIGTERM, handleInterrupt);
#endif

    // AUTO_REMESH_PROFILE turns on the library's internal timing lines, which is
    // the whole point of the switch, so it implies the debug sink level even when
    // --log-level was left at its default.
    const bool profileRequested = nullptr != std::getenv("AUTO_REMESH_PROFILE");
    AutoRemesher::Log::setSink(&stderrLogSink);
    AutoRemesher::Log::setLevel(options.quiet ? AutoRemesher::Log::Silent
                                              : ((options.logLevel >= 2 || profileRequested) ? AutoRemesher::Log::Debug
                                                                                             : AutoRemesher::Log::Normal));

    std::vector<AutoRemesher::Vector3> vertices;
    std::vector<std::vector<size_t>> triangles;
    std::string error;
    if (!loadObj(options.input, &vertices, &triangles, &error)) {
        if (options.json)
            emitLine(errorEvent(error));
        if (!options.quiet)
            fprintf(stderr, "error: %s\n", error.c_str());
        return 1;
    }

    if (!options.quiet) {
        fprintf(stderr, "AutoRemesher %s\n", AR_VERSION);
        fprintf(stderr, "  input: %s (%zu vertices, %zu triangles)\n",
            displayPath(options.input).c_str(), vertices.size(), triangles.size());
        fprintf(stderr, "  output: %s\n", displayPath(options.output).c_str());
        fprintf(stderr, "  target quads: %zu, preset: %s%s\n", options.targetQuads,
            options.preset.c_str(), options.exactTargetQuads ? ", exact target" : "");
    }
    if (options.json) {
        char buffer[1024];
        snprintf(buffer, sizeof(buffer),
            "{\"type\":\"start\",\"version\":\"%s\",\"input\":\"%s\",\"output\":\"%s\","
            "\"targetQuads\":%zu,\"vertices\":%zu,\"triangles\":%zu,\"preset\":\"%s\","
            "\"exactTargetQuads\":%s}",
            AR_VERSION, jsonEscape(displayPath(options.input)).c_str(),
            jsonEscape(displayPath(options.output)).c_str(), options.targetQuads,
            vertices.size(), triangles.size(), jsonEscape(options.preset).c_str(),
            options.exactTargetQuads ? "true" : "false");
        emitLine(buffer);
    }

    ProgressSink sink;
    sink.json = options.json;
    sink.human = options.progress && !options.json;
    // The writer's staging path, so an abort before the rename can clean it up.
    sink.temporaryOutput = options.output + ".tmp";

    AutoRemesher::AutoRemesher remesher(vertices, triangles);
    remesher.setTargetTriangleCount(options.targetQuads * 2);
    remesher.setScaling(options.edgeScaling);
    remesher.setGradientAdaptivity(options.adaptivity);
    remesher.setAnisotropy(options.anisotropy);
    remesher.setSharpEdgeDegrees(options.sharpEdgeDegrees);
    remesher.setSmoothNormalDegrees(options.smoothNormalDegrees);
    remesher.setExactTargetQuads(options.exactTargetQuads);
    remesher.setRelativePositionTolerance(options.relativeTolerance);
    remesher.setIslandAreaFraction(options.keepIslandFraction);
    remesher.setWeldPatches(options.weldPatches);
    remesher.setGradedHoleFilling(options.gradedHoles);
    remesher.setProjectedHoleCaps(options.projectedCaps);
    remesher.setSealClosedInputHoles(options.sealClosedInputHoles);
    remesher.setCleanDegenerate(options.cleanDegenerate);
    remesher.setLocalRemesh(options.localRemesh);
    remesher.setMaximumAspect(options.maxAspect);
    remesher.setCoverAttempts(options.coverAttempts);
    remesher.setCurlMode(options.curlMode);
    remesher.setExportUvs(options.writeUvs);
    // A per-vertex UV channel can only describe charts that do not share vertices,
    // so a vertex-mode layout would need the mesh cut at the chart seams - and cutting
    // the mesh is not a UV operation.  --uv-mode seam used to do exactly that and
    // handed back 558 shells and 6,222 boundary edges where --uv-mode corner had 3
    // and 12: packing must not change topology, and a consumer that asked for a
    // layout got a different mesh.  The cut is gone; seam is now the corner layout,
    // which the writer emits per face corner anyway (one vt per corner), so the
    // seams land in the vt channel where they belong.
    remesher.setUvSeamSplitting(false);
    // Packing rewrites the per-corner channel.  The per-vertex channel (--uv-mode
    // vertex) still keeps the historical strip layout for now: it cannot be packed
    // chart by chart without first grouping the faces by vertex connectivity.
    remesher.setUvPacking(options.uvPacking && options.uvMode != "vertex");
    remesher.setUvPackItemFaces(options.uvPackItemFaces);
    if (options.uvMarginSet) {
        // The core reads a negative margin as "5% of the average item size per
        // unit" and a positive one as an absolute gap in layout units.  An
        // absolute gap cannot serve a layout of thousands of items: 0.02 between
        // 3,777 of them already halves texel/quad, and 0.5 makes the used box so
        // wide that the final scale collapses every chart onto one point - which
        // then measures coverage 0, overlap 0 on an empty set, a file that reads
        // as clean and bakes to nothing.  Keep the documented 0..0.5 range, but
        // hand a positive margin over in the same relative unit the negative side
        // uses: 0.5 = half an average item, not half the bin.
        const double margin = options.uvMargin > 0.0 ? -20.0 * options.uvMargin : options.uvMargin;
        remesher.setUvPackMargin(margin);
    }
    remesher.setUvPackRepairAttempts(options.uvPackRepairs > 0 ? options.uvPackRepairs : 1);
    remesher.setUvSplitSelfOverlap(options.uvSplitSelfOverlap);
    remesher.setUvOverlapTarget(options.uvOverlapTarget);
    remesher.setMeasureDeviation(options.measureDeviation);
    remesher.setTwistRelaxIterations(options.twistRelax);
    remesher.setTwistRelaxStrength(options.twistRelaxStrength);
    remesher.setMeasureFlow(options.measureFlow);
    remesher.setFeatureDegrees(options.featureDegrees);
    if (options.uvMode == "seam") {
        // The cut is gone (see above), so say what the mode now means instead of
        // letting a caller believe it asked for a per-vertex channel.
        if (options.json) {
            std::ostringstream line;
            line << "{\"type\":\"warning\",\"code\":\"uv_mode_seam_is_corner\",\"value\":0"
                 << ",\"message\":\"seam no longer cuts the mesh: it writes the packed per-corner\""
                 << "\" layout of --uv-mode corner, so the topology, shells and boundary edges\""
                 << "\" are the same as corner\"}";
            emitLine(line.str());
        }
        if (!options.quiet)
            fprintf(stderr,
                "note: --uv-mode seam writes the packed per-corner layout (same topology as corner)\n");
    }
    remesher.setSymmetryAxis(options.symmetryAxis);
    // Only an explicitly named plane overrides the estimate: a check on a model
    // that is not centred on the origin would otherwise measure against a plane
    // the caller never chose.
    if (options.symmetryPlaneSet)
        remesher.setSymmetryPlane(options.symmetryPlane);
    remesher.setSymmetryTolerance(options.symmetryTolerance);
    remesher.setSymmetryMode(options.symmetryMode == "check" ? 1 : (options.symmetryMode == "snap" ? 2 : 0));
    remesher.setSymmetryKeepPositive(options.symmetryKeepPositive);
    // --verbose prints the report itself below, so the library must not print it
    // a second time; --quiet suppresses it entirely.
    remesher.setReportEnabled(!options.quiet && !options.verbose);
    if (options.json || options.progress) {
        remesher.setProgressHandler(reportProgress);
        remesher.setTag(&sink);
    }

    // Describe the input before spending minutes on it.  A shell with thousands
    // of boundary edges is going to keep a boundary; the run says so up front
    // instead of leaving it to be discovered in another tool afterwards.
    const auto analysisStart = std::chrono::steady_clock::now();
    remesher.analyzeInput();
    const double analysisSeconds = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - analysisStart)
                                       .count();
    reportInputHealth(options, remesher.inputStats());
    if (options.json) {
        std::ostringstream event;
        event << "{\"type\":\"input\",\"topology\":" << topologyJson(remesher.inputStats()) << "}";
        emitLine(event.str());
    }

    if (options.checkOnly) {
        // Analyse and stop.  Everything below costs seconds to minutes, and a batch
        // runner asks "is this file worth remeshing, and with which flags" twenty
        // times before it asks for one remesh.  Nothing is written: the point of
        // the mode is that it cannot leave a half-described artifact behind.
        const GeometryExtent extent = measureGeometry(vertices, triangles);
        const UnitGuess unit = resolveUnit(options.unitHint, extent.diagonal);
        const AutoRemesher::TopologyStats& inputStats = remesher.inputStats();
        const Advisory advice = buildAdvisory(vertices, triangles, inputStats);
        const bool volumeClosed = 0 == inputStats.boundaryEdges;
        // Symmetry, measured here rather than discovered after a full remesh.  A
        // mirror on a mesh with no mirror partner cuts real geometry, so the number
        // that decides it has to arrive before the run that would act on it - and
        // reading it off the finished mesh costs the 14 s this mode exists to avoid.
        // All three axes are measured unless the caller named one, because "which
        // axis is the symmetric one" is the other half of the question.
        const double symmetryTolerance = options.symmetryTolerance
            * (extent.diagonal > 0.0 ? extent.diagonal : 1.0);
        struct AxisSymmetry {
            int axis = 0;
            AutoRemesher::SymmetryCheck check;
        };
        std::vector<AxisSymmetry> axisSymmetries;
        {
            const int firstAxis = options.symmetryAxis > 0 ? options.symmetryAxis : 1;
            const int lastAxis = options.symmetryAxis > 0 ? options.symmetryAxis : 3;
            for (int axis = firstAxis; axis <= lastAxis; ++axis) {
                AxisSymmetry entry;
                entry.axis = axis;
                // An explicitly named plane is measured against that plane; otherwise
                // the median of the coordinates is the estimate, which is what the
                // full run would use for the same mesh.
                entry.check = AutoRemesher::evaluateSymmetry(vertices, triangles, axis,
                    options.symmetryPlane, !options.symmetryPlaneSet, symmetryTolerance);
                axisSymmetries.push_back(entry);
            }
        }
        const AxisSymmetry* bestSymmetry = nullptr;
        for (const auto& entry : axisSymmetries) {
            if (entry.check.consideredVertices > 0
                && (nullptr == bestSymmetry
                    || entry.check.matchPct > bestSymmetry->check.matchPct))
                bestSymmetry = &entry;
        }
        // What the measurement licenses: mirror-half only pays off on a mesh that is
        // nearly symmetric, snap is the repair for a seam that is close, and below
        // half the vertices matching, every mode is a way to lose geometry.
        const char* symmetryVerdict = "off";
        if (nullptr != bestSymmetry) {
            if (bestSymmetry->check.matchPct >= 80.0)
                symmetryVerdict = "mirror-half";
            else if (bestSymmetry->check.matchPct >= 50.0)
                symmetryVerdict = "snap";
        }
        if (options.json) {
            std::ostringstream payload;
            payload.setf(std::ios::fixed);
            payload << "{\"type\":\"result\",\"checkOnly\":true,\"output\":null"
                    << ",\"seconds\":" << std::setprecision(3) << analysisSeconds
                    << ",\"topology\":{\"input\":" << topologyJson(inputStats) << "}"
                    << ",\"vertices\":" << vertices.size()
                    << ",\"triangles\":" << triangles.size()
                    << ",\"area\":" << std::setprecision(9) << extent.area
                    << ",\"volume\":" << std::setprecision(9) << (volumeClosed ? extent.volume : 0.0)
                    << ",\"volume_closed\":" << (volumeClosed ? "true" : "false")
                    << ",\"bbox\":{\"min\":[" << extent.minimum.x() << "," << extent.minimum.y() << "," << extent.minimum.z() << "]"
                    << ",\"max\":[" << extent.maximum.x() << "," << extent.maximum.y() << "," << extent.maximum.z() << "]"
                    << ",\"diagonal\":" << extent.diagonal << "}"
                    << ",\"unit_guess\":\"" << unit.name << "\""
                    << ",\"unit_scale_to_mm\":" << unit.scaleToMm
                    << ",\"boundary_loops\":" << inputStats.boundaryLoops
                    << ",\"boundary_edges\":" << inputStats.boundaryEdges
                    << ",\"degenerate_edges\":" << extent.degenerateEdges
                    << ",\"shell_count\":" << inputStats.components
                    << ",\"advice\":{\"preset\":\"" << advice.preset << "\""
                    << ",\"weld_patches\":" << (advice.weldPatches ? "true" : "false")
                    << ",\"projected_caps\":" << (advice.projectedCaps ? "true" : "false")
                    << ",\"expect_holes\":" << (advice.expectHoles ? "true" : "false")
                    << ",\"sharp_edge_share\":" << std::setprecision(4) << advice.sharpEdgeShare
                    << ",\"longest_boundary_loop\":" << advice.longestBoundaryLoop
                    << ",\"reason\":\"" << jsonEscape(advice.reason) << "\"}"
                    << ",\"symmetry\":{\"tolerance\":" << std::setprecision(9) << symmetryTolerance
                    << ",\"auto_axis\":" << (options.symmetryAxis > 0 ? "false" : "true")
                    << ",\"verdict\":\"" << symmetryVerdict << "\""
                    << ",\"axes\":[";
            for (size_t i = 0; i < axisSymmetries.size(); ++i) {
                const AutoRemesher::SymmetryCheck& check = axisSymmetries[i].check;
                if (i > 0)
                    payload << ",";
                payload << "{\"axis\":\"" << symmetryAxisName(axisSymmetries[i].axis) << "\""
                        << ",\"plane\":" << std::setprecision(6) << check.plane
                        << ",\"match_pct\":" << std::setprecision(3) << check.matchPct
                        << ",\"matched\":" << check.matchedVertices
                        << ",\"considered\":" << check.consideredVertices
                        << ",\"max_deviation\":" << std::setprecision(9) << check.maxDeviation
                        << ",\"mean_deviation\":" << check.meanDeviation << "}";
            }
            payload << "]}"
                    << ",\"effective_params\":" << effectiveParamsJson(options)
                    << "}";
            emitLine(payload.str());
        } else if (!options.quiet) {
            printf("check: %s\n", displayPath(options.input).c_str());
            printf("  %.3f s, %zu vertices, %zu triangles, %.4g %s^2 area, %.4g %s^3 volume%s\n",
                analysisSeconds, vertices.size(), triangles.size(), extent.area, unit.name,
                volumeClosed ? extent.volume : 0.0, unit.name, volumeClosed ? "" : " (open shell)");
            printf("  bbox: %.6g x %.6g x %.6g %s (diagonal %.6g)\n",
                extent.maximum.x() - extent.minimum.x(), extent.maximum.y() - extent.minimum.y(),
                extent.maximum.z() - extent.minimum.z(), unit.name, extent.diagonal);
            printf("  topology: %zu shell(s), %zu boundary edge(s) in %zu loop(s), %zu degenerate edge(s)\n",
                inputStats.components, inputStats.boundaryEdges, inputStats.boundaryLoops,
                extent.degenerateEdges);
            printf("  advice: preset %s%s%s; %s\n", advice.preset.c_str(),
                advice.weldPatches ? ", weld-patches" : "", advice.projectedCaps ? ", projected-caps" : "",
                advice.reason.c_str());
            if (nullptr != bestSymmetry) {
                // The tolerance is printed as the fraction it is: it is the one
                // number a caller reuses across models, and a raw distance would
                // change meaning with the model's unit.
                printf("  symmetry: best axis %s, %.1f%% of the vertices have a mirror partner "
                       "within %.3g of the bbox diagonal -> %s\n",
                    symmetryAxisName(bestSymmetry->axis), bestSymmetry->check.matchPct,
                    options.symmetryTolerance,
                    strcmp(symmetryVerdict, "off") == 0 ? "leave it off"
                                                        : (strcmp(symmetryVerdict, "snap") == 0
                                                                  ? "snap the seam only"
                                                                  : "mirror-half is safe"));
            }
        }
        return 0;
    }

    // One scheduler for the whole run: this is how --threads is pinned.
#if defined(AR_TBB_LEGACY_INIT)
    std::unique_ptr<tbb::task_scheduler_init> scheduler;
    if (options.threads > 0)
        scheduler.reset(new tbb::task_scheduler_init(options.threads));
#else
    std::unique_ptr<tbb::global_control> parallelism;
    if (options.threads > 0) {
        parallelism.reset(new tbb::global_control(tbb::global_control::max_allowed_parallelism,
            static_cast<size_t>(options.threads)));
    }
#endif

    const auto start = std::chrono::steady_clock::now();
    const bool remeshed = remesher.remesh();
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

    if (options.progress && !options.json)
        fputc('\n', stderr);

    if (!remeshed) {
        const std::string message = remesher.lastError().empty() ? "remeshing failed" : remesher.lastError();
        if (options.json)
            emitLine(errorEvent(message));
        fprintf(stderr, "error: %s\n", message.c_str());
        return 2;
    }

    size_t quads = 0;
    size_t nonQuads = 0;
    for (const auto& face : remesher.remeshedQuads()) {
        if (4 == face.size())
            ++quads;
        else
            ++nonQuads;
    }

    const std::vector<AutoRemesher::Vector2>& vertexUvs = remesher.remeshedVertexUvs();
    const std::vector<std::vector<AutoRemesher::Vector2>>& faceUvs = remesher.remeshedFaceUvs();
    std::vector<AutoRemesher::Vector3> normals;
    if (options.writeNormals)
        normals = computeVertexNormals(remesher.remeshedVertices(), remesher.remeshedQuads());

    std::string uvMode = "none";
    size_t uvCorners = 0;
    // seam is the corner layout: the writer emits one vt per face corner, which is
    // exactly what a seam needs, without cutting the mesh.
    const std::string writerMode = (options.uvMode == "seam") ? "corner" : options.uvMode;
    if (!writeObj(options.output, remesher.remeshedVertices(), remesher.remeshedQuads(),
            vertexUvs, faceUvs, normals, writerMode, &uvMode, &uvCorners, &error)) {
        if (options.json)
            emitLine(errorEvent(error));
        fprintf(stderr, "error: %s\n", error.c_str());
        return 3;
    }
    // "seam" writes the same per-vertex channel as "vertex"; keep the requested
    // name in the report so a caller can tell how the UVs were produced.
    if (options.uvMode == "seam" && uvMode == "vertex")
        uvMode = "seam";

    // --output-format glb: the same mesh in a binary glTF next to the OBJ.  The OBJ
    // stays, because the "exported" topology block below is measured by reading the
    // written file back, and that reader is the OBJ one - a report that skipped it
    // would lose the check that the file and the memory agree.
    std::string glbPath;
    if (options.outputFormat == "glb" || options.outputFormat == "both") {
        glbPath = options.output;
        const size_t dot = glbPath.find_last_of('.');
        const size_t slash = glbPath.find_last_of("/\\");
        if (dot != std::string::npos && (slash == std::string::npos || dot > slash))
            glbPath = glbPath.substr(0, dot);
        glbPath += ".glb";
        std::string glbUvMode = "none";
        size_t glbUvCorners = 0;
        if (!writeGlb(glbPath, remesher.remeshedVertices(), remesher.remeshedQuads(),
                vertexUvs, faceUvs, normals, writerMode, &glbUvMode, &glbUvCorners, &error)) {
            if (options.json)
                emitLine(errorEvent(error));
            fprintf(stderr, "error: %s\n", error.c_str());
            return 3;
        }
    }

    // Re-read what was actually written.  The topology block above describes the
    // mesh in memory, and a caller comparing it against its own measurement of the
    // file is entitled to know the two agree: they did not, once - duplicate faces
    // in the file turned boundary edges into three-face edges, which is exactly
    // what an outside tool reports as non-manifold.
    std::vector<AutoRemesher::Vector3> writtenVertices;
    std::vector<std::vector<size_t>> writtenFaces;
    std::vector<std::vector<AutoRemesher::Vector2>> writtenFaceUvs;
    bool haveExported = false;
    AutoRemesher::TopologyStats exportedStats;
    {
        std::string readError;
        if (loadObjPolygons(options.output, &writtenVertices, &writtenFaces, &writtenFaceUvs, &readError)) {
            exportedStats = AutoRemesher::analyzeTopology(writtenVertices, writtenFaces);
            haveExported = true;
        } else {
            emitWarning(options, "output_reload_failed", readError, 0);
        }
    }
    // Every advice string the run produced, in the order the checks found them:
    // they ride on the warning events and in result.suggestions, so a batch runner
    // that keeps only the JSON still gets the "try this instead".
    std::vector<std::string> suggestions;

    AutoRemesher::QualityStats quality = remesher.qualityStats();
    AutoRemesher::UvStats uvStats;
    bool haveUvStats = false;
    if (options.writeUvs && uvMode != "none" && haveExported) {
        // Measured from the file, not from the core's arrays: the four UV modes
        // write four different channels, and "is what I wrote bakeable" is a
        // question about the file.  Reading the vt indices back resolves per-corner
        // and per-vertex channels the same way a baker resolves them.
        uvStats = AutoRemesher::collectUvStats(writtenVertices, writtenFaces, writtenFaceUvs,
            std::vector<int>());
        // Chart count of the layout that was actually written.  The packer grouped
        // the written corners chart by chart, so its count is the one a baker sees;
        // uvChartCount() is only filled by the seam-splitting path, and reporting it
        // first made chart_count 0 for every other mode - a zero sitting next to
        // packed_charts 2555 in the same block.
        const AutoRemesher::UvPackResult& pack = remesher.uvPackResult();
        if (pack.chartCount > 0)
            uvStats.chartCount = pack.chartCount;
        else if (pack.packedCharts > 0)
            uvStats.chartCount = pack.packedCharts;
        else
            uvStats.chartCount = remesher.uvChartCount();
        // R17-b: the seam split needs the *input* surface, which the UV measurement
        // does not have - it only sees the exported file.  Measured on the same
        // written arrays so the numbers describe the file, not the pipeline's copy,
        // and against the same reference the crease block uses.
        if (!vertices.empty() && !triangles.empty()) {
            const AutoRemesher::SeamRegionStats regions = AutoRemesher::collectSeamRegions(
                writtenVertices, writtenFaces, writtenFaceUvs, vertices, triangles, 30.0);
            if (regions.have) {
                uvStats.haveSeamRegion = true;
                uvStats.featureFaces = regions.featureFaces;
                uvStats.smoothFaces = regions.smoothFaces;
                uvStats.featureFacePct = regions.featureFacePct;
                uvStats.seamsFeature = regions.seamsFeature;
                uvStats.seamsSmooth = regions.seamsSmooth;
                uvStats.seamsMixed = regions.seamsMixed;
                uvStats.seamsPer1kFeature = regions.seamsPer1kFeature;
                uvStats.seamsPer1kSmooth = regions.seamsPer1kSmooth;
                uvStats.seamFeatureRatioChartOnly = regions.seamFeatureRatio;
            }
        }
        haveUvStats = true;
    }
    reportUvHealth(options, haveUvStats, uvStats, uvPackItemsName(options),
        &suggestions, remesher.uvPackResult());

    if (options.verbose) {
        if (options.json) {
            emitLine(phaseReportJson(remesher.phaseReport()));
        } else {
            for (const auto& line : remesher.phaseReport())
                fprintf(stderr, "%s\n", line.c_str());
        }
    }

    reportTargetHealth(options, options.targetQuads, quads, remesher.holeStats(), &suggestions);
    reportBudgetOvershoot(options, options.targetQuads, remesher.outputStats().faces, &suggestions);
    reportShellHealth(options, remesher.islandCount(), remesher.outputStats().components, &suggestions);
    reportRingHealth(options, remesher.flowStats(), remesher.outputStats().nonQuads, &suggestions);
    // A closed input that comes back with boundary edges is the one failure the
    // consumer cannot work around: measured at a 6k budget the residual is a
    // pinched boundary loop - a figure eight through one duplicated vertex - which
    // the loop walk skips and which no cap can close without adding a face onto an
    // edge that already has two.  Naming it is the difference between "the tool
    // left a hole" and "this is what is left and why".
    if (0 == remesher.inputStats().boundaryEdges && remesher.outputStats().boundaryEdges > 0) {
        std::ostringstream message;
        message << remesher.outputStats().boundaryEdges
                << " boundary edge(s) in " << remesher.outputStats().boundaryLoops
                << " loop(s) survived on a closed input: a loop that walks through one vertex "
                << "twice cannot be capped without giving an edge a third face, so it is "
                << "reported rather than sealed";
        emitWarning(options, "closed_input_left_open", message.str(),
            (long long)remesher.outputStats().boundaryEdges);
    }

    // Symmetry advice, never a veto: on a single-view reconstruction the honest
    // answer is usually "this mesh is not symmetric", and the caller decides
    // whether that matters.  A mirror that had to cut a large share of the model
    // is reported for the same reason - it is the case where the pass does damage.
    if (options.symmetryAxis > 0) {
        const AutoRemesher::SymmetryCheck& check = remesher.symmetryCheck();
        if (check.consideredVertices > 0 && check.matchPct < 80.0) {
            std::ostringstream message;
            message.setf(std::ios::fixed);
            message.precision(1);
            message << "only " << check.matchPct << "% of the vertices have a mirror partner within "
                    << options.symmetryTolerance * 100.0 << "% of the bbox diagonal; mirroring this "
                    << "mesh will cut real geometry";
            emitWarning(options, "symmetry_mismatch", message.str(),
                (long long)check.matchedVertices);
        }
        const size_t facesBeforeMirror = remesher.remeshedQuads().size();
        if (remesher.symmetryStats().clippedFaces > 0 && facesBeforeMirror > 0
            && remesher.symmetryStats().clippedFaces * 50 > facesBeforeMirror) {
            std::ostringstream message;
            message << remesher.symmetryStats().clippedFaces
                    << " face(s) were cut by the mirror plane (more than 2% of the mesh); "
                    << "--symmetry check measures instead, --symmetry snap moves the seam without cutting";
            emitWarning(options, "symmetry_clip_heavy", message.str(),
                (long long)remesher.symmetryStats().clippedFaces);
        }
    }

    const AutoRemesher::SymmetryStats& symmetry = remesher.symmetryStats();

    const double quadsError = (options.targetQuads > 0)
        ? ((double)quads - (double)options.targetQuads) / (double)options.targetQuads
        : 0.0;
    const AutoRemesher::TopologyStats& outputStats = remesher.outputStats();
    const AutoRemesher::HoleStats& holes = remesher.holeStats();
    const AutoRemesher::PatchStats& patches = remesher.patchStats();

    // The report prints edge lengths in model units; unit_guess says which unit the
    // file looks like it is in, and --unit-hint overrides the guess.  Only the
    // printed units move, never a threshold.
    const GeometryExtent outputExtent = measureGeometry(remesher.remeshedVertices(), remesher.remeshedQuads());
    const UnitGuess reportUnit = resolveUnit(options.unitHint, outputExtent.diagonal);

    // --report needs the payload whether or not --json was given: the file is the
    // same event, and asking for both is the normal case for a batch runner.
    const bool wantResultJson = options.json || !options.reportPath.empty();
    if (wantResultJson) {
        std::ostringstream payload;
        payload.setf(std::ios::fixed);
        payload << "{\"type\":\"result\",\"output\":\"" << jsonEscape(displayPath(options.output)) << "\""
                << ",\"seconds\":" << std::setprecision(3) << seconds
                << ",\"vertices\":" << remesher.remeshedVertices().size()
                << ",\"quads\":" << quads
                << ",\"nonQuads\":" << nonQuads
                << ",\"triangles\":" << triangles.size()
                << ",\"requestedQuads\":" << options.targetQuads
                << ",\"quadsError\":" << std::setprecision(4) << quadsError
                << ",\"exactTargetQuads\":" << (options.exactTargetQuads ? "true" : "false")
                << ",\"preset\":\"" << jsonEscape(options.preset) << "\""
                << ",\"islands\":" << remesher.islandCount()
                << ",\"coresBusy\":" << std::setprecision(2) << remesher.coresBusy()
                << ",\"topology\":{\"input\":" << topologyJson(remesher.inputStats())
                << ",\"internal\":" << topologyJson(outputStats)
                // v1 keeps "output" as an alias of "internal" for one release; the
                // pair below is what a caller should read from now on.
                << ",\"output\":" << topologyJson(outputStats)
                << ",\"exported\":" << (haveExported ? topologyJson(exportedStats) : "null")
                << ",\"same\":" << ((haveExported && topologiesAgree(outputStats, exportedStats)) ? "true" : "false")
                << "}"
                << ",\"quality\":" << qualityJson(quality)
                << ",\"aspect_clamp\":{\"threshold\":" << std::setprecision(3) << remesher.aspectStats().threshold
                << ",\"collapses\":" << remesher.aspectStats().collapses
                << ",\"faces\":" << remesher.aspectStats().faces
                << ",\"rejected\":" << remesher.aspectStats().rejected
                << ",\"too_long_remaining\":" << remesher.aspectStats().tooLongRemaining << "}"
                << ",\"budget\":" << budgetJson(options, quads, quadsError, outputStats)
                << ",\"unit_guess\":\"" << reportUnit.name << "\""
                << ",\"unit_scale_to_mm\":" << reportUnit.scaleToMm
                << ",\"holes\":{\"filled\":" << holes.filled
                << ",\"ignored\":" << holes.ignored
                << ",\"facesAdded\":" << holes.facesAdded
                << ",\"sealed_closed_input\":" << holes.sealedClosedInput << "}"
                << ",\"patches\":{\"kept\":" << patches.kept
                << ",\"dropped\":" << patches.dropped
                << ",\"welded_vertices\":" << patches.weldedVertices
                << ",\"remaining_shells\":" << patches.remainingShells
                << ",\"reason\":\"" << jsonEscape(patches.reason) << "\"}"
                << ",\"uvs\":" << (uvMode != "none" ? "true" : "false")
                << ",\"uvMode\":\"" << uvMode << "\""
                << ",\"uvCorners\":" << uvCorners
                << ",\"uvStats\":" << (haveUvStats ? uvStatsJson(uvStats, uvMode, uvPackItemsName(options), remesher.uvChartCount(), remesher.uvPackResult(), remesher.remeshedQuads().size()) : "null")
                // The two blocks of the consumer's gate that used to need a second
                // application to answer: morph (is this a quad mesh a modeller can
                // work on) and flow (does it follow the surface).  Both are measured
                // on the arrays just written, so they describe the file.
                << ",\"morph\":" << morphJson(remesher.morphStats())
                << ",\"flow\":" << flowJson(remesher.flowStats())
                << ",\"symmetry\":{\"axis\":\"" << symmetryAxisName(options.symmetryAxis) << "\""
                << ",\"mode\":\"" << jsonEscape(options.symmetryMode) << "\""
                << ",\"keep_positive\":" << (options.symmetryKeepPositive ? "true" : "false")
                << ",\"match_pct\":" << std::setprecision(3) << remesher.symmetryCheck().matchPct
                << ",\"max_deviation\":" << std::setprecision(9) << remesher.symmetryCheck().maxDeviation
                << ",\"mean_deviation\":" << remesher.symmetryCheck().meanDeviation
                << ",\"plane_estimate\":" << remesher.symmetryCheck().plane
                << ",\"matched_vertices\":" << remesher.symmetryCheck().matchedVertices
                << ",\"considered_vertices\":" << remesher.symmetryCheck().consideredVertices
                << ",\"snapped_verts\":" << remesher.symmetrySnapStats().snappedVertices
                << ",\"max_snap\":" << remesher.symmetrySnapStats().maxSnap
                << ",\"snap_tolerance\":" << remesher.symmetrySnapStats().minSnap
                << ",\"seamVertices\":" << symmetry.seamVertices
                << ",\"clippedFaces\":" << symmetry.clippedFaces
                << ",\"mirroredFaces\":" << symmetry.mirroredFaces
                << ",\"verticesBefore\":" << symmetry.verticesBefore
                << ",\"verticesAfter\":" << symmetry.verticesAfter
                << ",\"plane\":" << std::setprecision(6) << symmetry.plane
                << ",\"tolerance\":" << symmetry.tolerance << "}"
                << ",\"normals\":" << (normals.empty() ? "false" : "true")
                << ",\"glb\":\"" << jsonEscape(glbPath.empty() ? std::string() : displayPath(glbPath)) << "\""
                << ",\"deviation\":" << deviationJson(remesher.deviationStats())
                // What to try next, in the run's own words; the same strings ride on
                // the warning events, so a log reader sees them once, in order.
                << ",\"suggestions\":[";
        for (size_t index = 0; index < suggestions.size(); ++index) {
            if (index > 0)
                payload << ",";
            payload << "\"" << jsonEscape(suggestions[index]) << "\"";
        }
        payload << "]"
                // The identity of the binary that produced these numbers.  Same
                // version, different commit, different byte count: a report that
                // only says 1.2.0 cannot be reproduced.
                << ",\"build\":{\"version\":\"" << AR_VERSION << "\""
                << ",\"describe\":\"" << jsonEscape(AR_GIT_DESCRIBE) << "\""
                << ",\"built\":\"" << AR_BUILD_DATE << " " << AR_BUILD_TIME << "\""
                << ",\"executable_bytes\":" << executableBytes(argv[0]) << "}";
        // The handle boxes are a tree-cotree walk, so they are opt-in even though
        // the handle *counts* are already in topology.
        if (options.reportHandles)
            payload << ",\"handles\":" << handlesJson(remesher.remeshedVertices(), remesher.remeshedQuads());
        payload << ",\"effective_params\":" << effectiveParamsJson(options)
                << ",\"phases\":" << phasesJson(remesher.phaseTimings())
                << "}";
        if (options.json)
            emitLine(payload.str());
        writeReportFile(options, payload.str());
    } else if (!options.quiet) {
        printf("result: %s\n", displayPath(options.output).c_str());
        printf("  %.3f s, %zu vertices, %zu quads, %zu non-quads (requested %zu, %+.1f%%)\n",
            seconds, remesher.remeshedVertices().size(), quads, nonQuads,
            options.targetQuads, quadsError * 100.0);
        printf("  topology: %zu boundary edge(s) in %zu loop(s), %zu non-manifold edge(s), %zu component(s)\n",
            outputStats.boundaryEdges, outputStats.boundaryLoops,
            outputStats.nonManifoldEdges, outputStats.components);
        if (options.measureDeviation) {
            printf("  deviation: mean %.6g  p95 %.6g  max %.6g  (%zu samples)\n",
                remesher.deviationStats().mean, remesher.deviationStats().p95,
                remesher.deviationStats().max, remesher.deviationStats().samples);
        }
        {
            // The same two blocks in one line each: a batch run reads the console and
            // a gate reads the JSON, and both must be one measurement, not two.
            const AutoRemesher::MorphStats& morph = remesher.morphStats();
            printf("  morph: quads %.1f%%, irregular %.1f%%, valence max %zu, poles %.1f/1k, "
                   "edge CV %.2f (p90/p10 %.2f), aspect p95 %.2f (%.1f%% > 4), "
                   "twist p95 %.1f deg (%.1f%% > 15), folded %.2f%%\n",
                morph.quadRatioPct, morph.irregularVertexPct, morph.valenceMax,
                morph.polePer1kFaces, morph.edgeLenCv, morph.edgeLenP90P10, morph.quadAspectP95,
                morph.quadAspectBadPct, morph.quadTwistP95Deg, morph.quadTwistBadPct,
                morph.foldedEdgePct);
            const AutoRemesher::FlowStats& flow = remesher.flowStats();
            char creaseText[64];
            char flowText[96];
            if (flow.haveCrease)
                snprintf(creaseText, sizeof(creaseText), "%.1f%%", flow.creaseCoveragePct);
            else
                snprintf(creaseText, sizeof(creaseText), "n/a");
            if (flow.haveEdgeFlow)
                snprintf(flowText, sizeof(flowText), "p50 %.1f deg, %.1f%% within 15",
                    flow.edgeFlowAlignP50Deg, flow.edgeFlowWithin15Pct);
            else
                snprintf(flowText, sizeof(flowText), "n/a");
            printf("  flow: ring %.1f%% closed in %zu ring(s), crease %s, edge flow %s\n",
                flow.ringClosedFacePct, flow.ringComponents, creaseText, flowText);
        }
        printf("  uv: %s (%zu vt, %s), normals: %s\n",
            uvMode != "none" ? "yes" : "none", uvCorners, uvMode.c_str(),
            normals.empty() ? "no" : "yes");
        if (haveUvStats) {
            // The one line that says whether this layout is bakeable in practice:
            // how many pieces the bake sees, how many seams that costs per 1000
            // faces, and the texture the density needs.
            printf("  uv layout: %s, %zu island(s), %zu seam edge(s) (%.1f per 1k faces), "
                   "%.1f texel/quad @%d^2, %lld^2 for 16 texel/quad, overlap %.2f%% "
                   "(repairs %d, split %zu chart(s))\n",
                uvPackItemsName(options), uvStats.islands, uvStats.seams, uvStats.seamsPer1kFaces,
                uvStats.texelPerQuad, (int)AutoRemesher::UvTexelBudgetResolution,
                (long long)std::llround(uvStats.requiredRes16Texel), uvStats.overlapPct,
                remesher.uvPackResult().repairsSpent, remesher.uvPackResult().splitCharts);
        }
        if (options.symmetryAxis > 0) {
            printf("  symmetry: %s=%.6g, %zu seam vertices, %zu faces cut, %zu mirrored (%zu -> %zu verts)\n",
                symmetryAxisName(options.symmetryAxis), symmetry.plane, symmetry.seamVertices,
                symmetry.clippedFaces, symmetry.mirroredFaces,
                symmetry.verticesBefore, symmetry.verticesAfter);
        }
        if (remesher.aspectStats().threshold > 0.0 && remesher.aspectStats().tooLongRemaining > 0) {
            printf("  aspect: %zu quad(s) still over %g (topology refuses the collapse); "
                   "%zu collapsed, %zu rejected\n",
                remesher.aspectStats().tooLongRemaining, remesher.aspectStats().threshold,
                remesher.aspectStats().collapses, remesher.aspectStats().rejected);
        }
        if (holes.filled > 0 || holes.ignored > 0 || patches.dropped > 0) {
            printf("  holes: %zu filled, %zu left open (+%zu faces); patches: %zu kept, %zu dropped\n",
                holes.filled, holes.ignored, holes.facesAdded, patches.kept, patches.dropped);
        }
    }
    return 0;
}
