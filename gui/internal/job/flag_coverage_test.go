package job

import (
	"encoding/json"
	"fmt"
	"os"
	"sort"
	"strings"
	"testing"
)

// ignoredCliFlags is the bidirectional half of the CLI flag contract: every
// non-deprecated flag in docs/cli-contract.json that the GUI knobs table does
// not expose, paired with the reason. TestCliFlagsAreExposedOrExplained fails
// when a new non-deprecated CLI flag is added without either exposing it in
// knobs or recording why it stays CLI-only, and also fails when a listed flag
// is later exposed or removed.
var ignoredCliFlags = map[string]string{
	// Output / format switches managed by CLI or pending #60 GUI panel integration
	"--no-uv":                "GUI always exports UVs for preview/bake readiness; omitting UVs is CLI-only",
	"--keep-open-boundaries": "open-boundary conservation (#236) is a CLI experiment pending sign-off; the GUI keeps the default seal policy",
	"--no-normals":           "GUI always exports normals for the WebGL viewer",
	"--normal-mode":          "output shading normal mode (hard-edge split normals / face weighting) is CLI-only; the GUI previews the default smooth normals (pending #60)",
	"--output-format":        "GUI serves and previews OBJ only; GLB/both export is CLI-only (pending #60)",
	"--gltf-quantize":        "GLB KHR_mesh_quantization export is CLI-only (pending #60)",
	"--gltf-compress":        "GLB EXT_meshopt_compression export is CLI-only (pending #60)",
	"--lod-bake":             "LOD-level texture re-bake is CLI-only (pending #60)",

	// Symmetry controls (axis, mode, plane, tolerance are exposed; keep/min-match remain CLI-only)
	"--symmetry-keep":      "symmetry keep-side override is CLI-only",
	"--symmetry-min-match": "multi-mesh symmetry node threshold is CLI-only",

	// Extended UV / PBR bake controls
	"--no-uv-pack":               "GUI keeps chart-aware UV packing enabled; disabling is CLI-only",
	"--auto-groups":              "automatic export face grouping is expert CLI-only",
	"--uv-pack-items":            "chart vs per-face UV packing mode is expert CLI-only",
	"--uv-margin":                "raw relative UV margin is superseded by --uv-padding-px in GUI",
	"--uv-pack-repairs":          "UV overlap repair pass cap is expert CLI-only",
	"--uv-overlap-target":        "UV overlap target percentage is expert CLI-only",
	"--no-uv-split-self-overlap": "disabling self-overlap chart splitting is expert CLI-only",
	"--uv-mode":                  "UV channel mode (corner/vertex/hybrid) is CLI-only",
	"--bake-geom-ao":             "geometric BVH ambient occlusion bake is advanced CLI-only",
	"--bake-curvature":           "geometric mean curvature bake is advanced CLI-only",
	"--bake-thickness":           "geometric inward thickness bake is advanced CLI-only",
	"--bake-bent-normal":         "geometric tangent-space bent normal bake is advanced CLI-only",
	"--bake-ao-samples":          "geometric ray sample count is advanced CLI-only",
	"--bake-ao-distance":         "geometric ray max distance is advanced CLI-only",

	// Geometry / solver / upsampling / semantic controls
	"--absolute-tolerance":        "fixed 1e-5 weld tolerance is legacy compatibility CLI-only",
	"--no-seal-closed-holes":      "disabling closed-input hole sealing is expert CLI-only",
	"--no-clean-degenerate":       "disabling degenerate face cleanup is expert CLI-only",
	"--cover-attempts":            "cover budget attempt cap is expert CLI-only",
	"--assume-yield":              "solver yield calibration override is expert CLI-only",
	"--curl-mode":                 "2F vs 3F curl solver trade-off is expert CLI-only",
	"--feature-deg":               "flow metric dihedral threshold is CLI/gate-only",
	"--max-aspect":                "aspect ratio clamp threshold is expert CLI-only",
	"--twist-relax":               "post-extract twist relaxation passes are pending #60",
	"--twist-relax-strength":      "post-extract twist relaxation strength is pending #60",
	"--auto-select":               "multi-candidate auto-selection is pending #60",
	"--auto-candidates":           "candidate count for --auto-select is pending #60",
	"--candidate-budget-gate":     "candidate budget penalty gate is expert CLI-only",
	"--density-from-vertex-color": "vertex-color density weighting is CLI-only (pending #60)",
	"--density-map":               "external density map sidecar file is CLI-only",
	"--material-boundaries":       "material boundary preservation toggle is pending #60",
	"--intent":                    "semantic usage intent is pending #60",
	"--intent-map":                "per-material/node intent override is CLI-only (pending #60)",
	"--skin-map":                  "external .skin sidecar input is CLI-only",
	"--export-skin":               "external .skin sidecar output is CLI-only",
	"--max-bone-influences":       "Top-8 skin (JOINTS_1/WEIGHTS_1) is a rigged-glTF export knob; the GUI previews OBJ and does not bind a rig",
	"--transfer-texcoord1":        "second UV channel migration only fires on a GLB input, which the GUI does not export (pending #60)",
	"--no-transfer-texcoord1":     "turning the TEXCOORD_1 migration off only matters for a GLB input, which the GUI does not export (pending #60)",
	"--no-upsample-smooth":        "explicit upsampling off switch is CLI-only",
	"--remove-debris-ratio":       "floating debris area-ratio cleanup is advanced CLI-only (pending #60)",
	"--min-island-faces":          "floating island min-face cleanup is advanced CLI-only (pending #60)",
	"--auto-fix-winding":          "per-island winding unification and outward flip is advanced CLI-only (pending #60)",
	"--fill-small-holes":          "small boundary-loop ear-clipping hole fill is advanced CLI-only (pending #60)",
	"--stitch-cracks-tolerance":   "boundary micro-crack stitching of dirty triangle input is an asset-pipeline repair knob (pending #60)",
	"--repair-non-manifold":       "non-manifold edge repair deletes faces, so it stays a deliberate CLI repair step (pending #60)",
	"--simplify-genus":            "genus reduction edits the topology on purpose, so it stays a deliberate CLI preprocessing step (pending #60)",
	"--genus-voxel-scale":         "genus pass voxel edge only matters together with --simplify-genus (pending #60)",
	"--genus-seal-radius":         "genus pass closing radius only matters together with --simplify-genus (pending #60)",
	"--weld-input-tolerance":      "glTF import-side position weld is an asset-pipeline repair knob, and the GUI exports OBJ only (pending #60)",
	"--pivot":                     "output pivot alignment (keep/center/bottom-center) is advanced CLI-only (pending #60)",
	"--up-axis":                   "output up-axis rotation (keep/y/z) is advanced CLI-only (pending #60)",
	"--normalize-scale":           "uniform output bbox scale normalization is advanced CLI-only (pending #60)",

	// #106: the two optional deliverables next to the visual mesh
	"--export-collision":       "engine collision body export (UCX_ sidecar) is a game/robotics pipeline step, not a remesh preview (pending #60)",
	"--collision-target-faces": "face budget for --export-collision simplified accompanies that export and is CLI-only",
	"--subd-limit-fit":         "inverse Catmull-Clark cage fitting changes the exported geometry; the GUI previews the extracted cage (pending #60)",
	"--no-subd-limit-fit":      "explicit off form of --subd-limit-fit; CLI-only for the same reason",

	// CLI-only inspection, batch, logging, and help flags
	"--check-only":      "GUI uploads inspect topology via /api/upload and runs full remesh via /api/run",
	"--preset-file":     "JSON preset file loading is CLI batch-only",
	"--unit-hint":       "unit hint for CLI report formatting is CLI-only",
	"--progress":        "GUI always passes --json for structured progress",
	"--report":          "GUI reads the stdout result event instead of a sidecar report file",
	"--report-handles":  "handle bounding-box reporting is CLI/gate-only",
	"--no-flow-metrics": "disabling flow metrics is CLI/benchmark-only",
	"--help":            "CLI help text is not invoked by the GUI",
	"--help-all":        "CLI full help text is not invoked by the GUI",
	"--version":         "GUI probes --version separately in discover.go, not per-job Args()",
}

func contractNonDeprecatedFlags(t *testing.T) map[string]string {
	t.Helper()
	raw, err := os.ReadFile("../../../docs/cli-contract.json")
	if err != nil {
		t.Fatalf("read the CLI contract: %v", err)
	}
	var document struct {
		Flags []struct {
			Flag string `json:"flag"`
			Tier string `json:"tier"`
		} `json:"flags"`
	}
	if err := json.Unmarshal(raw, &document); err != nil {
		t.Fatalf("parse the CLI contract: %v", err)
	}
	out := make(map[string]string, len(document.Flags))
	for _, entry := range document.Flags {
		if entry.Tier == "deprecated" {
			continue
		}
		parts := strings.Split(entry.Flag, ", ")
		name := strings.Fields(parts[len(parts)-1])[0]
		out[name] = entry.Tier
	}
	return out
}

func guiCoveredFlags() map[string]bool {
	covered := map[string]bool{
		"--input":     true,
		"--output":    true,
		"--json":      true,
		"--log-level": true,
	}
	for _, k := range knobs {
		if k.flag != "" {
			covered[k.flag] = true
		}
		if k.offFlag != "" {
			covered[k.offFlag] = true
		}
	}
	return covered
}

func flagCoverageProblems(contract map[string]string, covered map[string]bool) []string {
	var problems []string
	var names []string
	for name := range contract {
		names = append(names, name)
	}
	sort.Strings(names)
	for _, name := range names {
		if covered[name] {
			continue
		}
		if _, ok := ignoredCliFlags[name]; ok {
			continue
		}
		problems = append(problems, fmt.Sprintf(
			"%s (tier=%s): neither exposed in knobs nor listed in ignoredCliFlags",
			name, contract[name]))
	}
	var ignored []string
	for name := range ignoredCliFlags {
		ignored = append(ignored, name)
	}
	sort.Strings(ignored)
	for _, name := range ignored {
		if covered[name] {
			problems = append(problems, fmt.Sprintf(
				"%s is listed in ignoredCliFlags, but knobs/Args now covers it", name))
			continue
		}
		if _, ok := contract[name]; !ok {
			problems = append(problems, fmt.Sprintf(
				"%s is listed in ignoredCliFlags, but is not a non-deprecated flag in docs/cli-contract.json", name))
		}
	}
	return problems
}

func TestCliFlagsAreExposedOrExplained(t *testing.T) {
	contract := contractNonDeprecatedFlags(t)
	covered := guiCoveredFlags()
	for _, problem := range flagCoverageProblems(contract, covered) {
		t.Error(problem)
	}
}

func TestFlagCoverageProblemsCatchesNewFlag(t *testing.T) {
	contract := map[string]string{
		"--target-quads":       "core",
		"--new-synthetic-flag": "core",
	}
	covered := map[string]bool{"--target-quads": true}
	var named []string
	for _, problem := range flagCoverageProblems(contract, covered) {
		if strings.Contains(problem, "--new-synthetic-flag") {
			named = append(named, problem)
		}
	}
	if len(named) != 1 {
		t.Fatalf("want exactly one problem for undeclared flag, got %d: %v", len(named), named)
	}
}
