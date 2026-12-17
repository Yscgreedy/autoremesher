/*
 * AutoRemesher headless CLI - options, presets, and argument parsing declarations.
 */
#ifndef AUTO_REMESHER_CLI_OPTIONS_H
#define AUTO_REMESHER_CLI_OPTIONS_H

#include <AutoRemesher/AutoRemesher>
#include <AutoRemesher/DiagnosticHeatmap>
#include <AutoRemesher/FeaturePolicy>

#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace cli {

struct IntentRule {
    enum class Scope { Any,
        Material,
        Node };
    Scope scope = Scope::Any;
    std::string pattern;
    AutoRemesher::UsageIntent intent = AutoRemesher::UsageIntent::Default;
};

struct Options {
    std::string input;
    std::string output;
    std::string preset = "organic";
    // #230: chosen by the preset, never by the numeric --sharp-edge value.
    // --sharp-edge only changes which edges are detected as features.
    AutoRemesher::FeaturePolicy featurePolicy = AutoRemesher::FeaturePolicy::Organic;
    size_t targetQuads = 20000;
    // A preset fills in the knobs the command line did not name, so an explicit
    // --sharp-edge always wins no matter where it sits relative to --preset.
    std::optional<double> adaptivity;
    std::optional<double> anisotropy;
    std::optional<double> sharpEdgeDegrees;
    bool autoCreaseGroups = false;
    bool autoUvChartGroups = false;
    std::optional<double> smoothNormalDegrees;
    std::optional<double> edgeScaling;
    // Solving the cover scale from the budget is the default: a slider that says
    // 20k and lands at 14.7k reads as a bug.  --legacy-target-quads restores the
    // historical average-edge-length path, which is what old scripts pinned.
    bool exactTargetQuads = true;
    bool relativeTolerance = true;
    double keepIslandFraction = 0.0;
    bool weldPatches = false;
    // Whether the command line (or a preset file) actually named it: an absent
    // flag must leave the pipeline's own default in force instead of restating it.
    std::optional<bool> gradedHoles;
    bool projectedCaps = false;
    bool localRemesh = false;
    int threads = 0;
    bool writeUvs = true;
    bool writeNormals = true;
    // Output shading normal policy (#100): "smooth" (historical area-weighted
    // Newell average), "hard-edge" (split at --feature-deg creases and tag OBJ
    // smoothing groups), or "face-weighted" (explicit face-area weighting).
    std::string normalMode = "smooth";
    bool measureDeviation = false;
    std::string uvMode = "corner";
    int symmetryAxis = 0; // 0 off, 1 x, 2 y, 3 z
    // What the symmetry flag should do.  "mirror" is the historical behaviour
    // (cut, weld, mirror); "check" only measures and "snap" only moves near-plane
    // vertices, because a single-view reconstruction is not symmetric and
    // cutting it is destructive.
    std::string symmetryMode = "mirror";
    bool symmetryKeepPositive = true;
    std::optional<double> symmetryPlane;
    double symmetryTolerance = 0.002;
    double symmetryMinMatch = 0.0;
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
    int coverAttempts = AutoRemesher::kDefaultCoverAttempts;
    // The extraction yield the quad budget is solved against.  1.0 is the
    // measured default; the core clamps whatever it is given to [0.5, 1.2].
    // Only forwarded when the flag was given: an absent flag must keep the
    // "default" provenance in the report (and the historical geometry) untouched.
    std::optional<double> assumeYield;
    // --auto-select only: give a candidate that misses the requested count by more
    // than 5% a hard penalty, so the budget is not traded away for ring closure.
    // Off by default: it can pick a different winner than the historical scores.
    bool candidateBudgetGate = false;
    // 0 = full 3F curl correction, 1 = 2F (faster, worse worst-case deviation).
    int curlMode = 0;
    // Degenerate cleanup: zero length edges, degenerate and duplicate faces.
    bool cleanDegenerate = true;
    // #190: weld coincident glTF vertices before the pipeline sees them.  The
    // value is a FRACTION of the input bounding-box diagonal, because a fixed
    // distance means a different mesh on a model authored in millimetres; 0 keeps
    // the importer's split vertices exactly as the file wrote them.
    double weldInputTolerance = 0.0;
    // Seal every hole when the input itself had no boundary: the loops are
    // extraction artifacts then, and at a low quad budget they used to be handed
    // back as hundreds of boundary edges and several shells.
    std::optional<bool> sealClosedInputHoles;
    bool keepOpenBoundaries = false;
    // The consumer contract asks for quad_aspect_max <= --max-aspect with 20 as
    // the default, so 20 is the default here; --max-aspect 0 keeps every sliver.
    double maxAspect = 20.0;
    // A JSON file the result event is also written to, so a batch runner does not
    // have to scrape JSON-lines off stdout to keep one report per mesh.
    std::string reportPath;
    // Gap between packed UV items; negative is relative to the average item size.
    std::optional<double> uvMargin;
    // Pixel-level padding for a bake at bakeResolution; 0 keeps --uv-margin.
    int uvRelax = 0;
    double uvPaddingPx = 0.0;
    size_t bakeResolution = 2048;
    bool uvPackByMaterial = false;
    // Re-bake the input material's base color from the high-poly source onto the
    // remeshed UVs, and embed it in the output GLB.
    bool bakeTextures = false;
    bool bakeNormal = false;
    // Multi-mesh: pass a small mesh node through instead of remeshing it.
    size_t minRemeshFaces = 0;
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
    // #106: a collision body next to the visual low-poly.  "none" is the historical
    // behaviour and the only value that keeps the written files byte-identical;
    // "hull" and "simplified" write <stem>_collision.obj with one UCX_<mesh>_<island>
    // body per island.  collisionTargetFaces = 0 sizes a simplified body from the
    // island itself.
    std::string collisionMode = "none";
    size_t collisionTargetFaces = 0;
    // #106: inverse Catmull-Clark on the control cage, so one subdivision level in a
    // DCC lands on the high-poly instead of shrinking away from it.  Off by default:
    // it moves the output vertices.
    bool subdLimitFit = false;
    // #99: glTF export quantization (KHR_mesh_quantization) and meshopt compression (EXT_meshopt_compression).
    bool gltfQuantize = false;
    std::string gltfCompress = "none";
    bool autoSelect = false;
    int autoCandidates = 3;
    bool densityFromVertexColor = false;
    std::string densityMapPath;
    bool materialBoundaries = false;
    std::string intent = "default";
    std::vector<IntentRule> intentMap;
    std::string intentMapSpec;
    std::string skinMapPath;
    // Transfer the input skin onto the remeshed mesh.  On by default; the
    // negative flag exists because a run that only wants geometry should not pay
    // for the nearest-face grid.
    bool transferSkinning = true;
    // A .skin sidecar for the *output* mesh (output only; not a --skin-map input).
    std::string exportSkinPath;
    // #105: influences a vertex may keep, 4 or 8.  8 writes the surplus as
    // JOINTS_1/WEIGHTS_1; 4 is what every historical run produced, so an absent
    // flag keeps the output byte-identical.  The CLI rejects anything else
    // instead of letting the core round it to the nearer set.
    int maxBoneInfluences = 4;
    // #105: migrate the input's TEXCOORD_1 (the Lightmap/Detail channel) onto the
    // remeshed mesh.  On by default because it only fires when the input carries
    // the channel - an input without one exports exactly what it exported before.
    bool transferTexcoord1 = true;
    int logLevel = 1; // 0 = silent, 1 = normal, 2 = debug (core Log::Level order)
    bool json = false;
    bool progress = false;
    bool verbose = false;
    bool quiet = false;
    // Crease-aware upsampling of a low-poly input before the isotropic pass.  Off
    // by default: the historical run never subdivided, so an absent flag has to
    // keep producing the same quads byte for byte.  The level count is the cap on
    // how far a run may go when the input is below --target-quads.
    bool upsampleSmooth = false;
    int upsampleLevels = AutoRemesher::kDefaultUpsampleLevels;
    std::string upsampleMode = "loop";
    // #34: pack occlusion/roughness/metallic into one ORM texture and bind both
    // glTF slots to it, plus the two channels the glTF material model has no slot
    // for (written as sidecar PNGs next to the output).
    bool bakeOrm = false;
    bool bakeHeight = false;
    bool bakeColorId = false;
    // #97: geometric derived maps from high-poly BVH & surface curvature.
    bool bakeGeomAo = false;
    bool bakeCurvature = false;
    bool bakeThickness = false;
    bool bakeBentNormal = false;
    int bakeAoSamples = 32;
    double bakeAoDistance = 0.0;

    bool hasGeometricBakeChannels() const
    {
        return bakeGeomAo || bakeCurvature || bakeThickness || bakeBentNormal;
    }

    // #107: diagnostic heatmap sidecars.  "none" is the default and means the
    // whole export path is skipped, which is what keeps a default run's written
    // output byte-identical; the palette only decides which ramp the sidecar uses
    // and never changes a measured value.
    std::string exportDiagnostic = "none";
    std::string diagnosticPalette = "viridis";

    bool wantsDiagnostic() const { return exportDiagnostic != "none" && !exportDiagnostic.empty(); }
    AutoRemesher::DiagnosticPalette paletteEnum() const
    {
        // The parser only accepts "viridis" and "turbo", so a value that is not
        // turbo is viridis - the same fallback parseDiagnosticPalette() applies,
        // stated once here instead of at every use.
        return diagnosticPalette == "turbo" ? AutoRemesher::DiagnosticPalette::Turbo
                                            : AutoRemesher::DiagnosticPalette::Viridis;
    }

    // #103: optional lightweight input repair & output normalization (all off by default).
    double removeDebrisRatio = 0.0;
    size_t minIslandFaces = 0;
    bool autoFixWinding = false;
    size_t fillSmallHoles = 0;
    // #190 Stage 1 item 2: weld boundary vertices closer than this fraction of the
    // bbox diagonal (0 = off) and resolve edges shared by more than two faces.
    double stitchCracksTolerance = 0.0;
    bool repairNonManifold = false;
    // #190 Stage 1 item 3: plug narrow passages (genus reduction).  Opt-in, like
    // every other preprocess repair here.
    bool simplifyGenus = false;
    double genusVoxelScale = 1.0;
    size_t genusSealRadius = 2;
    std::string pivot = "keep";
    std::string upAxis = "keep";
    double normalizeScale = 0.0;

    bool hasPreprocessCleanup() const
    {
        return removeDebrisRatio > 0.0 || minIslandFaces > 0 || autoFixWinding || fillSmallHoles >= 3
            || stitchCracksTolerance > 0.0 || repairNonManifold || simplifyGenus;
    }
    bool hasOutputNormalization() const
    {
        return pivot != "keep" || upAxis != "keep" || normalizeScale > 0.0;
    }

    // --lods: one quad budget per level file.  A positive entry is a share of the
    // level-0 quad count (0 < r <= 1), a negative one is an absolute quad count
    // (-n), because one vector then carries both spellings the flag accepts.
    std::vector<double> lodRatios;
    bool lodBake = false;
    std::string lodBakeMode = "off";

    bool lodBakePerLevel() const { return lodBakeMode == "per-level" || (lodBake && lodBakeMode != "shared"); }
    bool lodBakeShared() const { return lodBakeMode == "shared"; }

    double resolvedAdaptivity() const { return adaptivity.value_or(0.5); }
    double resolvedAnisotropy() const { return anisotropy.value_or(0.0); }
    double resolvedSharpEdgeDegrees() const { return sharpEdgeDegrees.value_or(60.0); }
    double resolvedSmoothNormalDegrees() const { return smoothNormalDegrees.value_or(0.0); }
    double resolvedEdgeScaling() const { return edgeScaling.value_or(1.0); }
    bool resolvedGradedHoles() const { return gradedHoles.value_or(AutoRemesher::kDefaultGradedHoleFilling); }
    double resolvedSymmetryPlane() const { return symmetryPlane.value_or(0.0); }
    double resolvedAssumeYield() const
    {
        return assumeYield.value_or(AutoRemesher::BudgetCalibration::kDefaultEfficiency);
    }
    bool resolvedSealClosedInputHoles() const
    {
        return sealClosedInputHoles.value_or(AutoRemesher::kDefaultSealClosedInputHoles);
    }
    double resolvedUvMargin() const { return uvMargin.value_or(-1.0); }
};

struct Preset {
    const char* name;
    double sharpEdgeDegrees;
    double smoothNormalDegrees;
    double adaptivity;
    double anisotropy;
    double edgeScaling;
    // #230: the feature policy this preset selects; computed once with the preset.
    AutoRemesher::FeaturePolicy featurePolicy;
};

const Preset* findPreset(std::string_view name);
void applyPreset(Options* options);
bool applyPresetFile(const std::string& path, Options* options, int* exitCode);
bool parseArgs(int argc, char** argv, Options* options, int* exitCode);

} // namespace cli

#endif
