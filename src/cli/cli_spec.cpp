/*
 * The CLI flag table - one row per option parseArgs() accepts (P0-3).
 *
 * This file is data, plus the lookups a caller needs to read it: no logic worth
 * the name, no core includes, no dependency on cli_internal.h.  Its first reader is
 * tools/gen_cli_spec.py, which parses the rows as text and generates
 * docs/cli-help.txt, docs/cli-help-all.txt and the flags array of
 * docs/cli-contract.json.  Its second reader is the compiler, now that this
 * source is part of a target: the static_asserts below the table pin the row
 * count, flagTable() gives a test or a gate something to link against, and
 * findFlag() is what src/cli/cli_args.cpp asks which spellings are deprecated.
 * parseArgs() stays the truth for spelling and gen_cli_spec.py --check compares
 * the table to it, so the include does not make the two circular.
 *
 * Where a row comes from:
 *   long/short   src/cli/cli_args.cpp parseArgs() (the only truth for spelling)
 *   kind         the value shape parseArgs stores
 *   range        the guard parseArgs applies, verbatim; nullptr = no guard
 *   defaultValue the state the flag asserts when it is absent (bools), or the
 *                knob's default from cli_internal.h Options (valued flags);
 *                nullptr = no default (required argument, or a report knob)
 *   help         the kUsage text (src/cli/cli_args.cpp), first line written
 *                straight after the flag column, continuation lines already
 *                indented by 30 spaces; nullptr would mean "no help text", and
 *                the six rows that have none say TODO instead of inventing one
 *   contractGroup geometry/uv/output/hole/symmetry/report/io/misc
 *   pushedToCore true when main.cpp configureRemesher() (main.cpp:176-230)
 *                hands this flag's Options field to an AutoRemesher setter
 *
 * Row order is help order, and "// @@section:" comments are the section
 * headers of --help; tools/gen_cli_spec.py reads both.  The one-letter argument
 * placeholder a flag shows after its name ("PATH", "N", "F", "DEG", ...) is
 * renderer data in that tool (PLACEHOLDERS), because it is layout rather than data:
 * the check fails when a valued flag has no entry there, so a row cannot be added
 * without saying what its value looks like.
 *
 * Row order is also help order within a section, and the last two fields of a row
 * decide visibility (cli_spec.h: Tier and replacement): a row without them is Core,
 * i.e. printed by --help; ", Tier::Advanced" keeps it for --help-all; and
 * ", Tier::Deprecated, \"<replacement>\"" additionally makes a run that uses it warn
 * with that replacement.  Keeping the tier on the row is what lets --help,
 * --help-all, the contract and the rule "a new flag is visible by default" be read
 * off one list instead of two that have to be kept in step.
 *
 * Do not add a flag here that parseArgs does not accept, and do not reword an
 * existing help line: docs/cli-help.txt is a committed snapshot of what the
 * binary prints (tools/smoke_contract.py --check-help).
 */

#include "cli_spec.h"

#include <cstring>
#include <iterator>

namespace cli {

const FlagSpec kFlags[] = {
    // @@section: Input / output
    // cli_args.cpp:592 (parse) · kUsage:154 · io · cli only
    { "--input", "-i", Kind::Path, nullptr, nullptr,
        "input OBJ (polygons are triangulated)",
        "io", false },
    // cli_args.cpp:595 (parse) · kUsage:155 · io · cli only
    { "--output", "-o", Kind::Path, nullptr, "<input>_remeshed.obj",
        "output OBJ of quads (default: <input>_remeshed.obj)",
        "io", false },
    // cli_args.cpp:865 (parse) · kUsage:156 · output · pushed to core
    { "--no-uv", nullptr, Kind::Bool, nullptr, "false",
        "do not write vt lines",
        "output", true },
    // cli_args.cpp:871 (parse) · kUsage:157 · output · cli only
    { "--no-normals", nullptr, Kind::Bool, nullptr, "false",
        "do not write vn lines",
        "output", false },
    // cli_args.cpp:869 (parse) · kUsage: none (flag is accepted but never documented) · uv · pushed to core
    { "--no-uv-pack", nullptr, Kind::Bool, nullptr, "false",
        "keep the historical unstripped layout, whose\n"
        "                              charts may overlap inside themselves",
        "uv", true, Tier::Advanced },
    // cli_args.cpp:652 (parse) · kUsage:158 · uv · pushed to core
    { "--uv-pack-items", nullptr, Kind::Enum, "chart|face", "chart",
        "chart | face: how the layout is packed. The two layouts\n"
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
        "                              --no-uv-pack restores the unstripped historical layout",
        "uv", true, Tier::Advanced },
    // cli_args.cpp:771 (parse) · kUsage:175 · uv · pushed to core
    // cli_args.cpp:808 (parse) · kUsage: none · uv · pushed to core
    { "--uv-relax", nullptr, Kind::Int, "0..64", "0",
        "extra guarded ARAP iterations per UV island\n"
        "                              (0 keeps the historical 4); a pass that would flip\n"
        "                              a triangle is rejected, so a larger value trades time\n"
        "                              for lower angle distortion, not correctness",
        "uv", true },
    // cli_args.cpp:808 (parse) · kUsage: none · uv · cli only
    { "--bake-textures", nullptr, Kind::Bool, nullptr, "false",
        "re-bake the input material base colors from the\n"
        "                              high-poly source onto the remeshed UVs and embed\n"
        "                              them in the output GLB (needs a textured .glb input\n"
        "                              and a .glb output)",
        "uv", false },
    // cli_args.cpp:812 (parse) · kUsage: none · geometry · cli only
    { "--min-remesh-faces", nullptr, Kind::Int, "0..100000000", "0",
        "multi-mesh only: a mesh node with fewer input\n"
        "                              triangles than N passes through untouched"
        " (default 0 = remesh every node)",
        "geometry", false },
    // cli_args.cpp:810 (parse) · kUsage: none · uv · cli only
    { "--bake-normal", nullptr, Kind::Bool, nullptr, "false",
        "also bake a tangent-space normal map and bind it as\n"
        "                              material.normalTexture (glTF +Y convention; needs\n"
        "                              the high-poly NORMAL attribute)",
        "uv", false },
    { "--uv-pack-by-material", nullptr, Kind::Bool, nullptr, "false",
        "pack each material slot into its own [0,1]^2\n"
        "                              atlas (needs material slots; the GLB writer emits\n"
        "                              one primitive per slot, so they may overlap)\n",
        "uv", true },
    { "--uv-padding-px", nullptr, Kind::Double, "0..64", "0",
        "pixel border to keep around every UV island for a\n"
        "                              bake at --bake-res; the packer solves the shelf gap\n"
        "                              so islands stay 2 * N pixels apart after scaling\n"
        "                              (0 keeps the historical --uv-margin semantics)",
        "uv", true },
    // cli_args.cpp:815 (parse) · kUsage: none · uv · pushed to core
    { "--bake-res", nullptr, Kind::Enum, "512|1024|1536|2048|4096", "2048",
        "target texture resolution used to turn --uv-padding-px\n"
        "                              into UV units (default 2048)",
        "uv", true },
    // cli_args.cpp:634 (parse) · kUsage: none · uv · cli only
    { "--bake-orm", nullptr, Kind::Bool, nullptr, "false",
        "pack occlusion, roughness and metallic into one ORM\n"
        "                              texture (R = occlusion, G = roughness, B = metallic) and\n"
        "                              bind occlusionTexture and metallicRoughnessTexture to\n"
        "                              that one image, as glTF expects",
        "uv", false, Tier::Advanced },
    // cli_args.cpp:636 (parse) · kUsage: none · uv · cli only
    { "--bake-height", nullptr, Kind::Bool, nullptr, "false",
        "also bake a Height/Displacement map: the high-poly\n"
        "                              distance along the shading normal, remapped to 0..255 over\n"
        "                              this bake's own observed minimum and maximum, so 128 is the\n"
        "                              midpoint of that range -- not the surface; a sidecar PNG",
        "uv", false, Tier::Advanced },
    // cli_args.cpp:638 (parse) · kUsage: none · uv · cli only
    { "--bake-id", nullptr, Kind::Bool, nullptr, "false",
        "also bake a Color ID map: one deterministic colour per\n"
        "                              material slot, falling back to the top-1 joint when the source\n"
        "                              has no materials and is skinned, as a sidecar PNG",
        "uv", false, Tier::Advanced },
    { "--bake-geom-ao", nullptr, Kind::Bool, nullptr, "false",
        "bake geometric ambient occlusion from the high-poly\n"
        "                              BVH (works on untextured meshes; binds occlusionTexture or\n"
        "                              ORM R when --bake-orm is active, plus a sidecar PNG)",
        "uv", false, Tier::Advanced },
    { "--bake-curvature", nullptr, Kind::Bool, nullptr, "false",
        "bake signed mean curvature from the high-poly surface\n"
        "                              (128 = flat, >128 convex, <128 concave) as a sidecar PNG",
        "uv", false, Tier::Advanced },
    { "--bake-thickness", nullptr, Kind::Bool, nullptr, "false",
        "bake local thickness by ray-casting inward against the\n"
        "                              high-poly BVH (sidecar PNG and KHR_materials_volume)",
        "uv", false, Tier::Advanced },
    { "--bake-bent-normal", nullptr, Kind::Bool, nullptr, "false",
        "bake tangent-space bent normal from the unoccluded\n"
        "                              hemisphere directions of geometric AO as a sidecar PNG",
        "uv", false, Tier::Advanced },
    { "--bake-ao-samples", nullptr, Kind::Int, "4..256", "32",
        "hemisphere ray count per texel for geometric AO,\n"
        "                              bent normal and thickness (default 32; 4..256)",
        "uv", false, Tier::Advanced },
    { "--bake-ao-distance", nullptr, Kind::Double, "0..1000", "0",
        "max ray distance in model units for geometric AO and\n"
        "                              thickness (0 = auto fraction of high-poly bbox diagonal)",
        "uv", false, Tier::Advanced },
    { "--uv-margin", nullptr, Kind::Double, "0..0.5 or -40..0", "-1",
        "gap between packed UV items, as a fraction of the\n"
        "                              average item size: -1 = 5% (default), -6 = 30%,\n"
        "                              +0.5 = 50%.  A positive value used to be an absolute\n"
        "                              gap, which between thousands of chart boxes either\n"
        "                              overflowed the bin or collapsed the layout onto a\n"
        "                              point (coverage 0, overlap 0 on an empty set).  The\n"
        "                              accepted range is 0..0.5 or -40..0; anything else is\n"
        "                              refused with a non-zero exit",
        "uv", true, Tier::Advanced },
    // cli_args.cpp:792 (parse) · kUsage:183 · uv · pushed to core
    { "--uv-pack-repairs", nullptr, Kind::Int, nullptr, "12",
        "how many repacks the UV overlap repair may spend\n"
        "                              (default 12; 0 and 1 both leave the first layout as\n"
        "                              it is, so neither asks for a repair pass): a packed\n"
        "                              layout is measured\n"
        "                              on the 512x512 cover grid, and the faces that painted\n"
        "                              over another chart are split into their own charts\n"
        "                              and packed again, so chart-count stays low and the\n"
        "                              layout still reports overlap < 1%",
        "uv", true, Tier::Advanced },
    // cli_args.cpp:794 (parse) · kUsage:189 · uv · pushed to core
    { "--uv-overlap-target", nullptr, Kind::Double, "0..50", "1",
        "the overlap percentage the repair loop works\n"
        "                              towards (default 1); 0..50. The loop stops at the\n"
        "                              value, or when the attempt or seam budget runs out,\n"
        "                              and overlapTargetReached says which of the two",
        "uv", true, Tier::Advanced },
    // cli_args.cpp:810 (parse) · kUsage:193 · uv · pushed to core
    { "--uv-split-self-overlap", nullptr, Kind::Bool, nullptr, "true",
        "cut a chart that claims its own texels into pieces\n"
        "                              that do not, and pack every piece in its own box\n"
        "                              (default on). This is what takes a chart layout from\n"
        "                              ~10% overlap to under 1%: the residual is inside one\n"
        "                              chart, so re-packing that chart's box cannot move it.\n"
        "                              Only the corner UVs change - v, vn and the face order\n"
        "                              are identical to a run with the pass off",
        "uv", true, Tier::Deprecated, "omit it (default), or --no-uv-split-self-overlap to turn it off" },
    // cli_args.cpp:812 (parse) · kUsage:200 · uv · pushed to core
    { "--no-uv-split-self-overlap", nullptr, Kind::Bool, nullptr, "false",
        "keep the historical face-by-face repair only,\n"
        "                              which is byte-identical to the previous release",
        "uv", true, Tier::Advanced },
    // cli_args.cpp:856 (parse) · kUsage:202 · uv · pushed to core
    { "--uv-mode", nullptr, Kind::Enum, "corner|vertex|hybrid", "corner",
        "corner | vertex | hybrid (default corner):\n"
        "                              corner lays one UV per face corner from the cover\n"
        "                              chart, vertex shares the extractor's per-vertex\n"
        "                              UVs, hybrid uses corners only for faces the vertex\n"
        "                              UVs would stretch; seam is accepted as a\n"
        "                              deprecated synonym of corner and warns",
        "uv", true, Tier::Advanced },
    // cli_args.cpp:682 (parse) · kUsage:209 · symmetry · pushed to core
    { "--symmetry", nullptr, Kind::Enum, "x|y|z|none|check|snap|soft-snap|mirror|pre-mirror", "off",
        "x | y | z (mirror), or check | snap | soft-snap | mirror | pre-mirror:\n"
        "                              plane where both sides agree, and count where\n"
        "                              they do not. check only measures, snap only moves\n"
        "                              near-plane vertices, soft-snap aligns matched\n"
        "                              pairs, mirror cuts and mirrors, pre-mirror clips\n"
        "                              the input half first (default off)",
        "symmetry", true },
    // cli_args.cpp:732 (parse) · kUsage:214 · symmetry · pushed to core
    { "--symmetry-plane", nullptr, Kind::Double, nullptr, "0",
        "coordinate of the mirror plane along the axis\n"
        "                              (default 0, the coordinate plane)",
        "symmetry", true },
    // cli_args.cpp:852 (parse) · kUsage:216 · symmetry · pushed to core
    { "--symmetry-tolerance", nullptr, Kind::Double, nullptr, "0.002",
        "seam tolerance as a fraction of the bbox\n"
        "                              diagonal (default 0.002)",
        "symmetry", true },
    // cli_args.cpp:708 (parse) · kUsage:218 · symmetry · pushed to core
    { "--symmetry-mode", nullptr, Kind::Enum, "check|snap|soft-snap|mirror|pre-mirror", "mirror",
        "check | snap | soft-snap | mirror | pre-mirror:\n"
        "                              the same choice spelled out, for scripts that\n"
        "                              pass the axis separately (mirror-half is\n"
        "                              accepted as a synonym)",
        "symmetry", true, Tier::Advanced },
    // cli_args.cpp:721 (parse) · kUsage:220 · symmetry · pushed to core
    { "--symmetry-keep", nullptr, Kind::Enum, "positive|negative", "positive",
        "positive | negative: which side mirror-half keeps",
        "symmetry", true, Tier::Advanced },
    { "--symmetry-min-match", nullptr, Kind::Double, "0..100", "0",
        "multi-mesh: skip mirroring nodes whose symmetry\n"
        "                              match_pct is below PCT (default 0, no filter)",
        "symmetry", false, Tier::Advanced },
    // @@section: Remeshing
    // cli_args.cpp:597 (parse) · kUsage:223 · geometry · pushed to core
    { "--target-quads", "-q", Kind::Int, ">=1 (refused below 1)", "20000",
        "requested quad count (default 20000); the\n"
        "                              cover scale is solved from this budget, so the\n"
        "                              result lands within about +/-5%",
        "geometry", true },
    // cli_args.cpp:602 (parse) · kUsage:226 · geometry · pushed to core
    { "--adaptivity", nullptr, Kind::Double, nullptr, "0.5",
        "gradient adaptivity 0..1 (default 0.5)",
        "geometry", true },
    // cli_args.cpp:605 (parse) · kUsage:227 · geometry · pushed to core
    { "--anisotropy", nullptr, Kind::Double, nullptr, "0",
        "anisotropy 0..1 (default 0.0)",
        "geometry", true },
    // cli_args.cpp:608 (parse) · kUsage:228 · geometry · pushed to core
    { "--sharp-edge", nullptr, Kind::Double, nullptr, "60",
        "sharp edge threshold (default 60)",
        "geometry", true },
    // cli_args.cpp:611 (parse) · kUsage:229 · geometry · pushed to core
    { "--smooth-normal", nullptr, Kind::Double, nullptr, "0",
        "smooth normal threshold (default 0)",
        "geometry", true },
    // cli_args.cpp:802 (parse) · kUsage: none (flag is accepted but never documented) · geometry · pushed to core
    { "--feature-deg", nullptr, Kind::Double, "1..179 (refused outside)", "35",
        "dihedral (deg) a reference edge needs to count\n"
        "                              as a feature in the flow block (default 35)",
        "geometry", true, Tier::Advanced },
    // cli_args.cpp:614 (parse) · kUsage:230 · geometry · pushed to core
    { "--edge-scaling", nullptr, Kind::Double, nullptr, "1",
        "edge scale multiplier (default 1.0)",
        "geometry", true },
    // cli_args.cpp:617 (parse) · kUsage:231 · geometry · cli only
    { "--preset", nullptr, Kind::Enum, "organic|hard-surface", "organic",
        "organic | hard-surface: fills every knob the\n"
        "                              command line did not set (default organic). A shell\n"
        "                              that splits off is worth a retry with --anisotropy 0.5\n"
        "                              (measured 2 shells/3 boundary loops -> 1 shell/0,\n"
        "                              crease 69.8% -> 76.0%, 13% faster)",
        "geometry", false },
    // cli_args.cpp:617 (parse) · kUsage:236 · geometry · cli only
    { "--model-type", nullptr, Kind::Enum, "organic|hard-surface", "organic",
        "synonym of --preset; the GUI sends this spelling",
        "geometry", false, Tier::Deprecated, "--preset" },
    // cli_args.cpp:632 (parse) · kUsage:237 · geometry · pushed to core
    { "--exact-target-quads", nullptr, Kind::Bool, nullptr, "true",
        "solve the cover scale from the quad budget\n"
        "                              (default; kept so old scripts still parse)",
        "geometry", true, Tier::Deprecated, "omit it (default on), or --legacy-target-quads to turn it off" },
    // cli_args.cpp:634 (parse) · kUsage:239 · geometry · pushed to core
    { "--legacy-target-quads", nullptr, Kind::Bool, nullptr, "false",
        "take the scale from the average edge length\n"
        "                              instead; the count then lands around 0.7N..1.05N",
        "geometry", true, Tier::Advanced },
    // cli_args.cpp:636 (parse) · kUsage:241 · geometry · pushed to core
    { "--absolute-tolerance", nullptr, Kind::Bool, nullptr, "false",
        "legacy fixed 1e-5 weld (default: relative)",
        "geometry", true, Tier::Advanced },
    // cli_args.cpp:638 (parse) · kUsage: none (flag is accepted but never documented) · geometry · pushed to core
    { "--relative-tolerance", nullptr, Kind::Bool, nullptr, "true",
        "weld tolerance follows the island voxel size\n"
        "                              (default; --absolute-tolerance pins 1e-5)",
        "geometry", true, Tier::Deprecated, "omit it (default), or --absolute-tolerance for the other weld mode" },
    // cli_args.cpp:640 (parse) · kUsage:242 · geometry · pushed to core
    { "--keep-island-fraction", nullptr, Kind::Double, nullptr, "0",
        "keep patches above this area share (default 0)",
        "geometry", true },
    // cli_args.cpp:642 (parse) · kUsage:243 · geometry · pushed to core
    { "--keep-all-islands", nullptr, Kind::Bool, nullptr, "false",
        "keep every extracted patch",
        "geometry", true, Tier::Deprecated, "--keep-island-fraction 0" },
    // cli_args.cpp:644 (parse) · kUsage:244 · geometry · pushed to core
    { "--weld-patches", nullptr, Kind::Bool, nullptr, "false",
        "weld coincident patch vertices",
        "geometry", true },
    // cli_args.cpp:646 (parse) · kUsage:245 · hole · pushed to core
    { "--graded-holes", nullptr, Kind::Bool, nullptr, "true",
        "graded hole filling (default)",
        "hole", true, Tier::Deprecated, "omit it (default), or --legacy-holes for the legacy pass" },
    // cli_args.cpp:648 (parse) · kUsage:246 · hole · pushed to core
    { "--legacy-holes", nullptr, Kind::Bool, nullptr, "false",
        "fixed fan hole filling",
        "hole", true, Tier::Advanced },
    // cli_args.cpp:650 (parse) · kUsage:247 · hole · pushed to core
    { "--projected-caps", nullptr, Kind::Bool, nullptr, "false",
        "seal large holes with projected caps",
        "hole", true },
    // cli_args.cpp:663 (parse) · kUsage:248 · hole · pushed to core
    { "--no-seal-closed-holes", nullptr, Kind::Bool, nullptr, "false",
        "keep the 8/65 edge hole thresholds even when\n"
        "                              the input was closed (default: seal everything\n"
        "                              there, because a closed input has no real hole)",
        "hole", true, Tier::Advanced },
    // cli_args.cpp:665 (parse) · kUsage: none (flag is accepted but never documented) · hole · pushed to core
    { "--seal-closed-holes", nullptr, Kind::Bool, nullptr, "true",
        "seal every hole when the input had no\n"
        "                              boundary (default; --no-seal-closed-holes keeps\n"
        "                              the 8/65 edge thresholds)",
        "hole", true, Tier::Deprecated, "omit it (default), or --no-seal-closed-holes to turn it off" },
    // cli_args.cpp:667 (parse) · kUsage:251 · geometry · pushed to core
    { "--local-remesh", nullptr, Kind::Bool, nullptr, "false",
        "energy guided topology pass",
        "geometry", true },
    // cli_args.cpp:750 (parse) · kUsage:252 · geometry · pushed to core
    { "--clean-degenerate", nullptr, Kind::Bool, nullptr, "true",
        "weld zero length edges and drop degenerate or\n"
        "                              duplicate faces at the end of extraction (default)",
        "geometry", true, Tier::Deprecated, "omit it (default), or --no-clean-degenerate to turn it off" },
    // cli_args.cpp:748 (parse) · kUsage:254 · geometry · pushed to core
    { "--no-clean-degenerate", nullptr, Kind::Bool, nullptr, "false",
        "keep whatever the topology passes produced",
        "geometry", true, Tier::Advanced },
    // cli_args.cpp:839 (parse) · kUsage:255 · geometry · pushed to core
    { "--cover-attempts", nullptr, Kind::Int, nullptr, "0",
        "how many cover solves the budget loop may spend\n"
        "                              (0 = its own policy, 1 = one solve per island; the\n"
        "                              loop caps it at 4, because a solve costs about\n"
        "                              1.8 s and more samples buy a better estimate of\n"
        "                              the area, not a closer count)",
        "geometry", true, Tier::Advanced },
    // cli_args.cpp:841 (parse) · kUsage:257 · geometry · pushed to core
    { "--assume-yield", nullptr, Kind::Double, "0.5..1.2 (refused)", "1.0",
        "assumed extraction yield the budget is solved\n"
        "                              against (0.5..1.2; default 1.0). The cover\n"
        "                              divides the target by it, so a lower value asks\n"
        "                              for more area and a higher one asks for less; the\n"
        "                              run reports the measured qex_yield next to it",
        "geometry", true, Tier::Advanced },
    // cli_args.cpp:841 (parse) · kUsage:257 · geometry · pushed to core
    { "--curl-mode", nullptr, Kind::Enum, "full|angle-v", "full",
        "full | angle-v: angle-v pins one curl scale unknown\n"
        "                              and solves 2F instead of 3F (about 3x faster on a\n"
        "                              20k target, larger worst-case deviation)",
        "geometry", true, Tier::Advanced },
    // cli_args.cpp:752 (parse) · kUsage:260 · geometry · pushed to core
    { "--max-aspect", nullptr, Kind::Double, nullptr, "20",
        "collapse sliver quads whose max/min edge ratio\n"
        "                              exceeds F (default 20; 0 keeps every sliver).\n"
        "                              Best effort, not a guarantee: applies to quads\n"
        "                              only (triangles and n-gons are untouched), runs\n"
        "                              once at the end of extraction, and a quad whose\n"
        "                              short side cannot be collapsed without giving\n"
        "                              an edge a third face is left alone - those are\n"
        "                              counted in aspect_clamp.too_long_remaining",
        "geometry", true, Tier::Advanced },
    // cli_args.cpp:754 (parse) · kUsage:268 · geometry · pushed to core
    { "--twist-relax", nullptr, Kind::Int, nullptr, "0",
        "run N twist relaxation passes on the finished\n"
        "                              quads: a quad whose two diagonal triangles fold by\n"
        "                              more than 15 degrees has its corners slid inside its\n"
        "                              own tangent plane, which takes the twist out without\n"
        "                              lifting the surface off the input (0 = off, default).\n"
        "                              quad_twist_p95_deg is in the morph block of --json",
        "geometry", true, Tier::Advanced },
    // cli_args.cpp:756 (parse) · kUsage:274 · geometry · pushed to core
    { "--twist-relax-strength", nullptr, Kind::Double, nullptr, "0.25",
        "per-pass step as a fraction of the quad size\n"
        "                              (default 0.25; the motion is clamped to that, so the\n"
        "                              drift stays bounded however many passes run)",
        "geometry", true, Tier::Advanced },
    // cli_args.cpp:945 (parse) · kUsage: none · geometry · pushed to core
    { "--subd-limit-fit", nullptr, Kind::Bool, nullptr, "false",
        "fit the control cage to its own Catmull-Clark limit\n"
        "                              surface: every unpinned vertex is moved so its limit\n"
        "                              position lands on the input high-poly, which is what\n"
        "                              stops one Subdivision Surface level in a DCC from\n"
        "                              shrinking inside the model it was remeshed from.\n"
        "                              Creases (dihedral >= --feature-deg) and open borders\n"
        "                              are pinned, and <output>.crease lists them for the\n"
        "                              DCC to import. Off by default: it moves the output\n"
        "                              vertices. The subdLimitFit block of --json carries\n"
        "                              the one-level deviation before and after",
        "geometry", true, Tier::Advanced },
    // cli_args.cpp:947 (parse) · kUsage: none · geometry · pushed to core
    { "--no-subd-limit-fit", nullptr, Kind::Bool, nullptr, "false",
        "keep the control cage as extracted (the explicit\n"
        "                              off form, for a preset that turned it on)",
        "geometry", true, Tier::Advanced },
    // cli_args.cpp:669 (parse) · kUsage:277 · geometry · cli only
    { "--threads", nullptr, Kind::Int, nullptr, "0",
        "pin the TBB and PARDISO worker count\n"
        "                              (0 = all cores; a PARDISO build defaults to 8)",
        "geometry", false },
    // cli_args.cpp:671 (parse) · kUsage:278 · geometry · cli only
    { "--auto-select", nullptr, Kind::Bool, nullptr, "false",
        "run multiple parameter candidates concurrently and\n"
        "                              keep the highest-scoring watertight quad mesh",
        "geometry", false, Tier::Advanced },
    // cli_args.cpp:673 (parse) · kUsage:280 · geometry · cli only
    { "--auto-candidates", nullptr, Kind::Int, "2..6 (refused outside)", "3",
        "number of candidates for --auto-select (2..6, default 3)",
        "geometry", false, Tier::Advanced },
    // cli_args.cpp:673 (parse) · kUsage:280 · geometry · cli only
    { "--candidate-budget-gate", nullptr, Kind::Bool, nullptr, "false",
        "penalise --auto-select candidates that miss the\n"
        "                              requested count by more than 5%, so the budget is not\n"
        "                              traded for ring closure (off by default: it can pick a\n"
        "                              different winner than the historical scores)",
        "geometry", false, Tier::Advanced },
    // cli_args.cpp:676 (parse) · kUsage:281 · geometry · pushed to core
    { "--density-from-vertex-color", nullptr, Kind::Bool, nullptr, "false",
        "\n"
        "                              read OBJ v x y z r g b colors as density multipliers\n"
        "                              [0.25x, 4.0x] (cyan sparse, white default, red dense)",
        "geometry", true, Tier::Advanced },
    // cli_args.cpp:678 (parse) · kUsage:284 · io · pushed to core
    { "--density-map", nullptr, Kind::Path, nullptr, nullptr,
        "per-vertex density multipliers [0.25, 4.0] text file",
        "io", true, Tier::Advanced },
    // cli_args.cpp:680 (parse) · kUsage:285 · geometry · pushed to core
    { "--material-boundaries", nullptr, Kind::Bool, nullptr, "false",
        "lock cross field, quad loops and UV seams along\n"
        "                              input OBJ usemtl material boundaries",
        "geometry", true, Tier::Advanced },
    // cli_args.cpp:814 (parse) · kUsage:287 · geometry · pushed to core
    { "--intent", nullptr, Kind::Enum, "default|static-detail|rigged-deform|cloth-sim", "default",
        "default | static-detail | rigged-deform | cloth-sim:\n"
        "                              downstream usage intent guiding field alignment,\n"
        "                              anisotropy, and bend-zone density/pole placement",
        "geometry", true, Tier::Advanced },
    { "--intent-map", nullptr, Kind::String, "KEY=INTENT[,...]", nullptr,
        "per-material or per-node intent overrides, e.g.\n"
        "                              skin=rigged-deform,cloth=cloth-sim (prefixes\n"
        "                              mat: and node: narrow the scope; repeatable)",
        "geometry", true, Tier::Advanced },
    // cli_args.cpp:823 (parse) · kUsage:290 · io · pushed to core
    { "--skin-map", nullptr, Kind::Path, "non-empty path", nullptr,
        "optional .skin sidecar or rigged .glb providing\n"
        "                              skeleton bone axes and top-4 vertex skin weights",
        "io", true, Tier::Advanced },
    // cli_args.cpp:695 (parse) · kUsage: none · io · pushed to core
    { "--transfer-skin", nullptr, Kind::Bool, nullptr, "true",
        "transfer the input skin onto the remeshed mesh when\n"
        "                              the output can carry it (default on; the negative\n"
        "                              flag exists for a geometry-only run)",
        "io", true, Tier::Deprecated, "omit it (default on), or --no-transfer-skin to turn it off" },
    { "--no-transfer-skin", nullptr, Kind::Bool, nullptr, "false",
        "skip the weight transfer even when the input is\n"
        "                              rigged and the output can carry JOINTS_0/WEIGHTS_0",
        "io", true, Tier::Advanced },
    // cli_args.cpp:697 (parse) · kUsage: none · io · cli only
    { "--export-skin", nullptr, Kind::Path, "non-empty path", nullptr,
        "also write the transferred weights to PATH as a\n"
        "                              .skin sidecar (output only; not a --skin-map input)",
        "io", false, Tier::Advanced },
    // cli_args.cpp:930 (parse) · kUsage: none · io · pushed to core
    { "--max-bone-influences", nullptr, Kind::Int, "4 or 8", "4",
        "influences a vertex may keep: 4 writes\n"
        "                              JOINTS_0/WEIGHTS_0 only, 8 keeps the five to eight\n"
        "                              heaviest and writes the surplus as JOINTS_1/WEIGHTS_1\n"
        "                              (face bindings, fingers, layered skirts)",
        "io", true, Tier::Core },
    // cli_args.cpp:944 (parse) · kUsage: none · uv · cli only
    { "--transfer-texcoord1", nullptr, Kind::Bool, nullptr, "true",
        "migrate the input TEXCOORD_1 (Lightmap/Detail)\n"
        "                              onto the remeshed mesh (default on; it only fires when\n"
        "                              the input carries the channel)",
        "uv", false, Tier::Core },
    { "--no-transfer-texcoord1", nullptr, Kind::Bool, nullptr, "false",
        "leave the second UV channel behind and export\n"
        "                              only the unpacked TEXCOORD_0",
        "uv", false, Tier::Core },
    // cli_args.cpp:916 (parse) · kUsage: none · io · cli only
    { "--export-collision", nullptr, Kind::Enum, "none|hull|simplified", "none",
        "also write <output>_collision.obj: one engine\n"
        "                              collision body per island, named UCX_<mesh>_<island>.\n"
        "                              hull = the convex hull of each island: closed, and\n"
        "                              containing by construction (40-200 triangles for a\n"
        "                              20k-quad character). simplified = the island itself\n"
        "                              simplified to --collision-target-faces and expanded\n"
        "                              outwards until it contains the island again, which\n"
        "                              keeps a concavity a hull would fill in. The\n"
        "                              collision block of --json reports faces, watertight\n"
        "                              islands and how many vertices are still outside.\n"
        "                              Off by default: the delivered OBJ/GLB is unaffected",
        "io", false, Tier::Advanced },
    // cli_args.cpp:927 (parse) · kUsage: none · io · cli only
    { "--collision-target-faces", nullptr, Kind::Int, "4..100000 (refused outside)", "0",
        "face budget for --export-collision simplified\n"
        "                              (0 = derived from the island: faces/100, clamped to\n"
        "                              12..96). hull mode ignores it: a hull has the face\n"
        "                              count its corners imply",
        "io", false, Tier::Advanced },
    // cli_args.cpp:644 (parse) · kUsage: generated · geometry · pushed to core
    { "--upsample-smooth", nullptr, Kind::Bool, nullptr, "false",
        "refine a low-poly input with crease-aware Loop\n"
        "                              subdivision before the isotropic pass, so the quads\n"
        "                              follow the surface the triangles approximate instead\n"
        "                              of the facets they are written with (off by default;\n"
        "                              only islands below --target-quads are refined)",
        "geometry", true, Tier::Advanced },
    { "--no-upsample-smooth", nullptr, Kind::Bool, nullptr, "false",
        "keep the historical faceted path even when the\n"
        "                              input is low-poly (the explicit off form)",
        "geometry", true, Tier::Advanced },
    { "--upsample-levels", nullptr, Kind::Int, "1..4 (refused outside)", "2",
        "how many Loop rounds --upsample-smooth may apply\n"
        "                              (1..4, default 2 = 16x the triangles); a round the\n"
        "                              island's own share of the target does not need is\n"
        "                              not applied, and no island may pass 4x that share",
        "geometry", true, Tier::Advanced },
    { "--upsample-mode", nullptr, Kind::Enum, "loop|phong", "loop",
        "loop | phong (default loop): subdivision scheme\n"
        "                              used by --upsample-smooth; phong projects along\n"
        "                              input normals (vn / NORMAL, or crease-aware\n"
        "                              smooth normals when absent) to preserve volume",
        "geometry", true, Tier::Advanced },
    // @@section: Reporting
    // cli_args.cpp:873 (parse) · kUsage:294 · report · pushed to core
    { "--json", nullptr, Kind::Bool, nullptr, "false",
        "JSON-lines events on stdout (see docs/cli-protocol.md)",
        "report", true },
    // cli_args.cpp:735 (parse) · kUsage:295 · report · cli only
    { "--check-only", nullptr, Kind::Bool, nullptr, "false",
        "analyse the input and exit: area/volume/bbox/unit\n"
        "                              guess/shell count, parameter advice and the symmetry\n"
        "                              match_pct of all three axes (or of --symmetry AXIS),\n"
        "                              so whether to turn symmetry on is decided here and\n"
        "                              not after a full run; no output file, no remesh",
        "report", false, Tier::Advanced },
    // cli_args.cpp:737 (parse) · kUsage:300 · io · cli only
    { "--preset-file", nullptr, Kind::Path, nullptr, nullptr,
        "JSON file of knob overrides, applied after the preset",
        "io", false, Tier::Advanced },
    // cli_args.cpp:739 (parse) · kUsage:301 · report · cli only
    { "--unit-hint", nullptr, Kind::Enum, "mm|cm|m", nullptr,
        "mm | cm | m: only changes the units the report prints\n"
        "                              result carries topology, holes, patches, phases",
        "report", false, Tier::Advanced },
    // cli_args.cpp:875 (parse) · kUsage:303 · report · pushed to core
    { "--progress", nullptr, Kind::Bool, nullptr, "false",
        "progress on stderr",
        "report", true, Tier::Advanced },
    // cli_args.cpp:877 (parse) · kUsage:304 · report · pushed to core
    { "--verbose", nullptr, Kind::Bool, nullptr, "false",
        "per-phase report at the end",
        "report", true, Tier::Deprecated, "--log-level debug" },
    // cli_args.cpp:830 (parse) · kUsage:305 · report · cli only
    { "--report", nullptr, Kind::Path, "non-empty path", nullptr,
        "also write the result event (phases, uvStats,\n"
        "                              quality, budget, deviation) to PATH as one JSON\n"
        "                              object, so a batch runner does not have to scrape\n"
        "                              JSON-lines off stdout",
        "report", false, Tier::Advanced },
    // cli_args.cpp:837 (parse) · kUsage:309 · report · cli only
    { "--report-handles", nullptr, Kind::Bool, nullptr, "false",
        "append handles[] to the result event: per shell\n"
        "                              a box, the handle count, and the tree-cotree\n"
        "                              generators of the tunnel basis with approximate\n"
        "                              boxes (needs --json or --report; the counts are\n"
        "                              in topology either way)",
        "report", false, Tier::Advanced },
    // cli_args.cpp:928 (parse) · kUsage: generated · report · cli only
    { "--export-diagnostic", nullptr, Kind::Enum, "none|deviation|uv-stretch|valence|all", "none",
        "also write a per-vertex quality heatmap next to\n"
        "                              the result: deviation (distance to the input surface),\n"
        "                              uv-stretch (UV length over 3D length per face) or valence\n"
        "                              (edge count per interior vertex), or all three; the\n"
        "                              sidecars are <stem>_diag_<layer>.glb with the colours in\n"
        "                              COLOR_0 and <stem>_diag.json with the raw values, and the\n"
        "                              delivered output is untouched",
        "report", false, Tier::Advanced },
    // cli_args.cpp:941 (parse) · kUsage: generated · report · cli only
    { "--diagnostic-palette", nullptr, Kind::Enum, "viridis|turbo", "viridis",
        "colour ramp for --export-diagnostic: viridis\n"
        "                              (perceptually uniform, the default) or turbo (a\n"
        "                              high-contrast rainbow); the measured values, the\n"
        "                              p05..p95 window and every quoted percentile are the\n"
        "                              same either way",
        "report", false, Tier::Advanced },
    // cli_args.cpp:854 (parse) · kUsage:314 · report · pushed to core
    { "--deviation", nullptr, Kind::Bool, nullptr, "false",
        "measure how far the output sits from the input\n"
        "                              surface (mean/p95/max, exact point-triangle)",
        "report", true },
    // cli_args.cpp:762 (parse) · kUsage:316 · output · cli only
    { "--output-format", nullptr, Kind::Enum, "obj|glb|both", "obj",
        "obj | glb | both (default obj). glb is a binary\n"
        "                              glTF 2.0 file: the quads are written as triangles\n"
        "                              for every stock loader, and the quad faces, the vt\n"
        "                              and the vn are kept losslessly in the mesh extras\n"
        "                              (AR_quads), so a quad-aware reader rebuilds the\n"
        "                              exact face list instead of re-importing the OBJ",
        "output", false },
    // cli_args.cpp --gltf-quantize (parse) · output · cli only
    { "--gltf-quantize", nullptr, Kind::Bool, nullptr, "false",
        "quantize exported GLB mesh attributes using\n"
        "                              KHR_mesh_quantization (16-bit unorm POSITION/UV/WEIGHTS,\n"
        "                              8-bit snorm NORMAL/TANGENT, 8-bit unorm COLOR_0, 16-bit\n"
        "                              indices when <65535 vertices; default off)",
        "output", false, Tier::Advanced },
    // cli_args.cpp --gltf-compress (parse) · output · cli only
    { "--gltf-compress", nullptr, Kind::Enum, "none|meshopt", "none",
        "none | meshopt (default none): compress exported GLB\n"
        "                              mesh vertex and index bufferViews with\n"
        "                              EXT_meshopt_compression",
        "output", false, Tier::Advanced },
    // cli_args.cpp:758 (parse) · kUsage:322 · report · pushed to core
    { "--no-flow-metrics", nullptr, Kind::Bool, nullptr, "false",
        "skip the flow block's reference pass (crease\n"
        "                              coverage, false creases, edge flow); ring closure is\n"
        "                              still measured because it needs no reference",
        "report", true, Tier::Advanced },
    // cli_args.cpp:882 (parse) · kUsage:325 · report · cli only
    { "--log-level", nullptr, Kind::Enum, "quiet|normal|debug", "normal",
        "quiet | normal | debug (default normal); numeric 0|1|2,\n"
        "                              silent and verbose are accepted for compatibility;\n"
        "                              debug adds the per-step and per-hole traces",
        "report", false },
    // cli_args.cpp:879 (parse) · kUsage:327 · report · pushed to core
    { "--quiet", nullptr, Kind::Bool, nullptr, "false",
        "no human output except errors",
        "report", true, Tier::Deprecated, "--log-level quiet" },
    // cli_args.cpp:579 (parse) · kUsage:328 · misc · cli only
    { "--help", "-h", Kind::Bool, nullptr, nullptr,
        "this text",
        "misc", false },
    // parseArgs (returns from the same place as --help) · misc · cli only.
    // Tier::Core by the default rule: the way to the full surface has to be
    // discoverable from the short one.
    { "--help-all", nullptr, Kind::Bool, nullptr, nullptr,
        "every switch this build parses, including the\n"
        "                              advanced, legacy and deprecated ones",
        "misc", false },
    // cli_args.cpp:584 (parse) · kUsage:329 · misc · cli only
    { "--version", "-v", Kind::Bool, nullptr, nullptr,
        "version",
        "misc", false },
    // @@section: Level of detail
    // cli_args.cpp --lods (parse) · kUsage: generated · output · cli only
    { "--lods", nullptr, Kind::String, "comma-separated, at most 16", nullptr,
        "also write a LOD chain beside --output: one\n"

        "                              <stem>_LOD<i>.glb per entry. A token with % is a\n"
        "                              share of --target-quads (100%,50%,25%), a bare\n"
        "                              number is an absolute quad budget (20000,8000).\n"
        "                              Every level remeshes the one imported input at its\n"
        "                              own budget, and the scene document is cloned per\n"
        "                              file, so nodes, skins, animations, materials and\n"
        "                              textures carry over. A level is not a decimation of\n"
        "                              level 0: merging quads tears a quad grid (folds or\n"
        "                              T-junctions), so a level costs one extraction, and\n"
        "                              --bake-textures stays a level-0 product because\n"
        "                              each level has its own UV layout. Level 0 is the\n"
        "                              same bytes as --output. Needs a .glb output",
        "output", false, Tier::Advanced },
    { "--lod-bake", nullptr, Kind::Enum, "off|per-level|shared", "off",
        "with --lods and --bake-textures, control LOD1+ baking:\n"
        "                              per-level (bare --lod-bake) re-bakes each LOD at halved\n"
        "                              resolution; shared projects LOD0 UVs to reuse LOD0 maps",
        "output", false, Tier::Advanced },
    // #103: optional lightweight input cleanup & output normalization
    { "--remove-debris-ratio", nullptr, Kind::Double, "0..1", "0",
        "drop floating islands whose area share is below F\n"
        "                              (never drops the largest island; default 0 = off)",
        "geometry", true, Tier::Advanced },
    { "--min-island-faces", nullptr, Kind::Int, "0..100000000", "0",
        "drop floating islands with fewer than N triangles\n"
        "                              (never drops the largest island; default 0 = off)",
        "geometry", true, Tier::Advanced },
    { "--auto-fix-winding", nullptr, Kind::Bool, nullptr, "false",
        "unify per-island triangle winding and flip inside-out\n"
        "                              islands outward before remeshing",
        "geometry", true, Tier::Advanced },
    { "--fill-small-holes", nullptr, Kind::Int, "0..10000", "0",
        "ear-clip close simple boundary loops with at most N\n"
        "                              edges before remeshing (default 0 = off)",
        "hole", true, Tier::Advanced },
    { "--stitch-cracks-tolerance", nullptr, Kind::Double, "0..0.5", "0",
        "weld input boundary vertices closer than this fraction\n"
        "                              of the bbox diagonal, closing exporter-split seams and\n"
        "                              micro-cracks before any other cleanup (default 0 = off)",
        "hole", true, Tier::Advanced },
    { "--repair-non-manifold", nullptr, Kind::Bool, nullptr, "false",
        "resolve edges shared by more than two faces by dropping\n"
        "                              duplicate triangles first, then the excess fin faces\n"
        "                              (default: leave them for the report to count)",
        "geometry", true, Tier::Advanced },
    { "--simplify-genus", nullptr, Kind::Bool, nullptr, "false",
        "plug the passages narrower than the mesh's own edge scale,\n"
        "                              which is where the genus of an AI-generated input comes\n"
        "                              from (default: leave the topology alone)",
        "geometry", true, Tier::Advanced },
    { "--genus-voxel-scale", nullptr, Kind::Double, "0.25..4", "1",
        "voxel edge the --simplify-genus pass locates\n"
        "                              passages with, as a multiple of the median triangle edge",
        "geometry", true, Tier::Advanced },
    { "--genus-seal-radius", nullptr, Kind::Int, "1..8", "2",
        "morphological closing radius, in voxels, of the\n"
        "                              --simplify-genus pass; a passage narrower than twice this\n"
        "                              many voxels is plugged",
        "geometry", true, Tier::Advanced },
    { "--weld-input-tolerance", nullptr, Kind::Double, "0..0.5", "0",
        "weld imported glTF vertices closer than this\n"
        "                              fraction of the bbox diagonal before remeshing\n"
        "                              (default 0 = keep the file's split vertices)",
        "hole", false, Tier::Advanced },
    { "--pivot", nullptr, Kind::Enum, "keep|center|bottom-center", "keep",
        "re-center output mesh pivot: keep | center | bottom-center\n"
        "                              (default keep)",
        "output", false, Tier::Advanced },
    { "--up-axis", nullptr, Kind::Enum, "keep|y|z", "keep",
        "convert output up-axis: keep | y | z (z rotates Y-up to\n"
        "                              Z-up; y rotates Z-up to Y-up; default keep)",
        "output", false, Tier::Advanced },
    { "--normalize-scale", nullptr, Kind::Double, "0..1000000", "0",
        "uniformly scale output so its largest bbox extent equals F\n"
        "                              (default 0 = off)",
        "output", false, Tier::Advanced },
};

const std::size_t kFlagCount = std::size(kFlags);

// The table is pinned to the compiler so it cannot go back to being a ghost
// source checked by text alone.  kExpectedFlagCount is deliberately a literal:
// the row count is not a permanent constant, it is the number something has to
// move when a row is added or removed.  Adding a flag means updating this number,
// tools/gen_cli_spec.py (PLACEHOLDERS and, for a valued flag, its placeholder)
// and parseArgs() in src/cli/cli_args.cpp in the same commit - the assert makes
// skipping any one of them a compile error instead of a silent drift.  The tier
// table below does not take part: an unlisted flag is Tier::Core.
constexpr std::size_t kExpectedFlagCount = 123;

static_assert(kFlagCount == std::size(kFlags),
    "kFlagCount must remain the element count of kFlags");

static_assert(kFlagCount == kExpectedFlagCount,
    "the flag table changed size: update kExpectedFlagCount in this file, "
    "tools/gen_cli_spec.py (placeholders) and parseArgs() in src/cli/cli_args.cpp; "
    "the assert exists so the table is compiled, not to freeze the count at 73");

// The tier is a field of the row, so nothing has to be kept in step here: findFlag is
// a linear scan over 82 rows, and parseArgs asks it only about spellings the caller
// actually passed (at most one per argument).
const FlagSpec* findFlag(const char* longName)
{
    if (nullptr == longName)
        return nullptr;
    for (std::size_t index = 0; index < kFlagCount; ++index) {
        if (0 == std::strcmp(kFlags[index].longName, longName))
            return &kFlags[index];
    }
    return nullptr;
}

Tier tierOf(const char* longName)
{
    const FlagSpec* row = findFlag(longName);
    return nullptr == row ? Tier::Core : row->tier;
}

const char* tierName(Tier tier)
{
    switch (tier) {
    case Tier::Core:
        return "core";
    case Tier::Advanced:
        return "advanced";
    case Tier::Deprecated:
        return "deprecated";
    }
    return "core";
}

const FlagSpec* flagTable()
{
    return kFlags;
}

} // namespace cli
