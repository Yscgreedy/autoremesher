package job

import (
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"reflect"
	"sort"
	"strings"
	"testing"
	"time"
)

// ignoredResultKeys is the other half of the Result contract: every top-level key of
// a recorded CLI "result" line that job.Result does not mirror, next to the reason it
// does not need to. TestResultKeysAreMirroredOrExplained fails on a key that is in
// neither place - that is the moment the CLI grew a block and the GUI went quiet
// about it - and on a declaration that has gone stale, so this map cannot rot into
// the place new keys are pasted to silence the test.
//
// Every entry names what the block answers and why the result screen does not read
// it. "Not rendered" is a decision; "forgotten" is the bug this file exists to catch.
var ignoredResultKeys = map[string]string{
	"type":             "the event kind itself; the parser keys on it and Result is its payload",
	"requestedQuads":   "the same number as budget.requested; the chip reads the budget block so it can name the tolerance basis",
	"quadsError":       "the same fraction as budget.error / budget.deliveryError, which the chip already renders with its basis",
	"exactTargetQuads": "how the run was asked, not how it came out; it is on the start event and in effective_params",
	"preset":           "an input knob echoed back; effective_params carries the whole table and the panel is the input side",
	"islands":          "a bare island count; the ones that matter (refused, fallback, parameterize failed) are counted in diagnostics",
	"coresBusy":        "parallel-phase utilisation, a performance number with no place in a result summary",
	"topology":         "repeats the input event's block four times (input/internal/output/exported); Event.Topology already carries the pre-run half",
	"quality":          "quad-quality distribution for the consumer gate; the result area shows counts and the budget, not a quality table",
	"aspect_clamp":     "cleanup trace: how many faces the aspect clamp collapsed or rejected",
	"unit_guess":       "OBJ carries no unit, so this is a guess nothing on this screen renders",
	"unit_scale_to_mm": "the scale that goes with unit_guess; no renderer here converts units",
	"holes":            "hole caps; budget.actualScope already says whether they are inside the delivered count",
	"patches":          "shell welding trace; nothing on this screen depends on it",
	"uvs":              "whether UVs were written; the GUI serves the OBJ, it does not bake",
	"uvMode":           "which UV channel was written; same reason as uvs",
	"uvCorners":        "a count of that channel; same reason as uvs",
	"uvStats":          "the whole layout measurement block (overlap, seams, texel density): a bake-side report, not a remesh summary",
	"morph":            "consumer-gate geometry metrics; the result area is a summary, not a quality table",
	"flow":             "edge-flow metrics measured against the input; same reason as morph",
	"budgetSolve":      "the solve trace: Result.Budget takes predicted, errorPct and tolerancePct from it, and the per-attempt table stays out of the summary",
	"runConfig":        "environment reads and the post-process fingerprint: attribution for reproducing a report, not a number the result screen renders",
	"normals":          "whether the export wrote normals; the file itself is the evidence",
	"glb":              "the side-output GLB path; the GUI only serves and downloads the OBJ",
	"suggestions":      "the same strings ride on the warning events, which the log already shows once, in order",
	"build":            "binary identity; /api/info already puts the CLI version on the top-bar chip",
	"effective_params": "every knob as applied; that is the input side of the screen, not the result",
	"phases":           "per-phase timings; the report event's lines already print them as text",
	"asset":            "input/output file and coordinate metadata echoed for batch reports",
	"bake":             "PBR texture bake metadata is reported in the log and sidecar files, not as a viewport chip",
	"skin":             "skinning transfer stats for rigged glTF pipelines, not rendered in the OBJ viewport summary",
	"uvByMaterial":     "per-material UV layout breakdown; the GUI does not render per-material UV tables",
	"subdLimitFit":     "inverse Catmull-Clark cage fitting trace (before/after subdivision deviation); the result screen shows the extracted cage, and the fit is off by default",
	"collision":        "collision proxy statistics for game/robotics exports; the GUI serves the visual OBJ only",
	"collisionFile":    "the UCX_ collision sidecar path; the GUI does not download it",
	"creaseFile":       "the .crease sidecar path written by --subd-limit-fit; the GUI does not download it",
}

// TestResultKeysAreMirroredOrExplained is the guard. The key set comes from the
// recorded runs in testdata/, never from a hand-written list, so a CLI release that
// adds a block fails here instead of shipping a GUI that quietly omits it.
func TestResultKeysAreMirroredOrExplained(t *testing.T) {
	recorded := recordedResultKeys(t)
	mirrored := mirroredResultKeys(t)
	for _, problem := range resultKeyProblems(recorded, mirrored) {
		t.Error(problem)
	}
}

// TestResultKeyProblemsReportsANewBlock is the mechanism check, independent of the
// fixtures: the checker must name a key that is mirrored by neither side, in words a
// reader can act on without reading this file. It also proves the pass above is not
// vacuous - a checker that always returns nil would leave the suite green.
//
// The other half of the checker (a declaration that no recording backs) fires here
// too, by design: the synthetic recording carries two keys while ignoredResultKeys
// declares the 27 the real fixtures have. So the assertion is about the problem the
// injected key produces, not about the length of the list.
func TestResultKeyProblemsReportsANewBlock(t *testing.T) {
	recorded := map[string]map[string]bool{
		"output":   {"synthetic.jsonl": true},
		"newBlock": {"synthetic.jsonl": true},
	}
	mirrored := map[string]bool{"output": true}
	var named []string
	for _, problem := range resultKeyProblems(recorded, mirrored) {
		if strings.Contains(problem, "newBlock") {
			named = append(named, problem)
		}
	}
	if len(named) != 1 {
		t.Fatalf("want exactly one problem about the undeclared key, got %d: %v", len(named), named)
	}
	if !strings.Contains(named[0], "neither mirrored") {
		t.Fatalf("problem does not name the cause: %q", named[0])
	}
}

// TestRecordedResultBlocksAreDecoded pins the three blocks against a real 1.3.0
// capture instead of a hand-written line. testdata/protocol_symmetry_box.jsonl is a
// 200-quad request on a closed box with --symmetry x and no --symmetry-plane, so:
//   - budget carries both errors and names its basis ("delivery"),
//   - predicted/errorPct/tolerancePct exist only in budgetSolve and have to be
//     hoisted, or every one of them would read zero,
//   - symmetry is the estimated-plane case (plane_explicit false, plane_estimate
//     2.1409...), which is the only case the renderer shows a plane for.
//
// The symmetry numbers are also why Symmetry.UnmarshalJSON accepts snake_case: the
// CLI writes these three that way, so a camelCase-only tag would fail here instead
// of leaving the plane silently blank in the browser.
func TestRecordedResultBlocksAreDecoded(t *testing.T) {
	ev := recordedResultEvent(t, filepath.Join("testdata", "protocol_symmetry_box.jsonl"))
	r := resultFromEvent(ev)

	wantBudget := &Budget{
		Requested:            200,
		Predicted:            209, // budgetSolve.predicted; the budget block does not repeat it
		Actual:               240,
		ErrorPct:             28, // the solve's error on the delivered face count (256)
		QexYield:             1.0478,
		PostGain:             1.1689,
		PredictionError:      0.045,
		DeliveryError:        0.2,
		WithinToleranceBasis: "delivery",
		TolerancePct:         5,
	}
	if r.Budget == nil || *r.Budget != *wantBudget {
		t.Fatalf("budget = %+v, want %+v", r.Budget, wantBudget)
	}
	wantDiagnostics := &Diagnostics{QexCoverageMin: 1}
	if r.Diagnostics == nil || *r.Diagnostics != *wantDiagnostics {
		t.Fatalf("diagnostics = %+v, want %+v (chartsInferred and islandsParameterizeFailed are only set on the abnormal paths, so this capture records them as 0)",
			r.Diagnostics, wantDiagnostics)
	}
	wantSymmetry := &Symmetry{PlaneEstimate: 2.140895635}
	if r.Symmetry == nil || *r.Symmetry != *wantSymmetry {
		t.Fatalf("symmetry = %+v, want %+v (plane_explicit false, match_pct 0 on this capture)", r.Symmetry, wantSymmetry)
	}
	if r.Symmetry.PlaneEstimate == 0 || r.Symmetry.PlaneExplicit {
		t.Fatalf("this capture no longer exercises the estimated-plane case: %+v", *r.Symmetry)
	}
}

// TestRecordedDiagnosticBlockIsDecoded pins the #107 block against a real 1.4.0
// capture. testdata/protocol_diagnostic_octa.jsonl is a 200-quad run on an octahedron
// with --export-diagnostic all, so all three layers are present and each one's
// window, measured count and sidecar path have to survive the projection.
func TestRecordedDiagnosticBlockIsDecoded(t *testing.T) {
	ev := recordedResultEvent(t, filepath.Join("testdata", "protocol_diagnostic_octa.jsonl"))
	r := resultFromEvent(ev)
	if r.Diagnostic == nil {
		t.Fatal("the recorded run exported heatmaps but Result carries no diagnostic block")
	}
	if r.Diagnostic.Palette != "viridis" {
		t.Fatalf("palette = %q, want viridis", r.Diagnostic.Palette)
	}
	if r.Diagnostic.JSON == "" {
		t.Fatal("the sidecar path is empty: the viewport would have nothing to fetch")
	}
	want := map[string]bool{"deviation": false, "uv-stretch": false, "valence": false}
	for _, layer := range r.Diagnostic.Layers {
		want[layer.Name] = true
		if layer.Measured <= 0 {
			t.Fatalf("%s measured %d vertices", layer.Name, layer.Measured)
		}
		if layer.GLB == "" {
			t.Fatalf("%s has no sidecar mesh path", layer.Name)
		}
		// The percentiles are what the legend labels its bar with, so p95 must sit
		// between p50 and max on a distribution that is not uniform.
		if layer.P95 < layer.P50 || layer.Max < layer.P95 {
			t.Fatalf("%s percentiles out of order: p50 %g, p95 %g, max %g",
				layer.Name, layer.P50, layer.P95, layer.Max)
		}
	}
	for name, seen := range want {
		if !seen {
			t.Fatalf("layer %q missing from the decoded block", name)
		}
	}
	// The SSE frame is what the browser reads, so the block has to survive one
	// marshal round trip under the names app.js uses.
	payload, err := json.Marshal(ev)
	if err != nil {
		t.Fatalf("marshal event: %v", err)
	}
	var wire struct {
		Diagnostic *struct {
			Palette string `json:"palette"`
			JSON    string `json:"json"`
			Layers  []struct {
				Name     string  `json:"name"`
				P95      float64 `json:"p95"`
				Measured int     `json:"measured"`
			} `json:"layers"`
		} `json:"diagnostic"`
	}
	if err := json.Unmarshal(payload, &wire); err != nil {
		t.Fatalf("the SSE payload no longer decodes into the names app.js reads: %v", err)
	}
	if wire.Diagnostic == nil || wire.Diagnostic.JSON == "" || len(wire.Diagnostic.Layers) != 3 {
		t.Fatalf("diagnostic block in the SSE frame = %+v", wire.Diagnostic)
	}
}

// TestNoDiagnosticBlockWithoutTheFlag is the other half: a run that did not ask for
// a heatmap must not grow the key, because report_coverage_test's recorded set is
// the union of every fixture and a default run is what most of them are.
func TestNoDiagnosticBlockWithoutTheFlag(t *testing.T) {
	ev := recordedResultEvent(t, filepath.Join("testdata", "protocol_symmetry_box.jsonl"))
	if r := resultFromEvent(ev); r.Diagnostic != nil {
		t.Fatalf("a run without --export-diagnostic reported a diagnostic block: %+v", r.Diagnostic)
	}
}

func TestRecordedUpsampleBlockIsDecoded(t *testing.T) {
	ev := recordedResultEvent(t, filepath.Join("testdata", "protocol_upsample_octa.jsonl"))
	r := resultFromEvent(ev)
	if r.Upsample == nil || !r.Upsample.Applied {
		t.Fatalf("upsample = %+v, want applied=true", r.Upsample)
	}
	if r.Upsample.Levels <= 0 || r.Upsample.TrianglesBefore != 8 || r.Upsample.TrianglesAfter <= 8 {
		t.Fatalf("unexpected upsample stats: %+v", *r.Upsample)
	}
	payload, err := json.Marshal(ev)
	if err != nil {
		t.Fatalf("marshal event: %v", err)
	}
	if !strings.Contains(string(payload), `"trianglesBefore":8`) {
		t.Fatalf("SSE payload missing camelCase upsample fields: %s", string(payload))
	}
}

// TestResultEventReachesTheBrowserWithCamelCaseBlocks closes the other half of the
// wiring: the browser never reads Result. finishOk() gets the SSE frame, which is the
// Event marshalled back out (internal/server/sse.go), and app.js reads the leaf names
// below off it. The snake_case acceptance in Symmetry.UnmarshalJSON is an input-side
// convenience and must not leak into what the browser is told.
func TestResultEventReachesTheBrowserWithCamelCaseBlocks(t *testing.T) {
	ev := recordedResultEvent(t, filepath.Join("testdata", "protocol_symmetry_box.jsonl"))
	payload, err := json.Marshal(ev)
	if err != nil {
		t.Fatalf("marshal the recorded result event: %v", err)
	}
	var wire struct {
		Budget *struct {
			Requested int     `json:"requested"`
			QexYield  float64 `json:"qexYield"`
		} `json:"budget"`
		Diagnostics *struct {
			QexCoverageMin float64 `json:"qexCoverageMin"`
		} `json:"diagnostics"`
		Symmetry *struct {
			PlaneEstimate float64 `json:"planeEstimate"`
			PlaneExplicit bool    `json:"planeExplicit"`
		} `json:"symmetry"`
	}
	if err := json.Unmarshal(payload, &wire); err != nil {
		t.Fatalf("the SSE payload no longer decodes into the names app.js reads: %v", err)
	}
	if wire.Budget == nil || wire.Budget.Requested != 200 || wire.Budget.QexYield != 1.0478 {
		t.Fatalf("budget block in the SSE frame = %+v, want requested 200 / qexYield 1.0478", wire.Budget)
	}
	if wire.Diagnostics == nil || wire.Diagnostics.QexCoverageMin != 1 {
		t.Fatalf("diagnostics block in the SSE frame = %+v, want qexCoverageMin 1", wire.Diagnostics)
	}
	if wire.Symmetry == nil || wire.Symmetry.PlaneEstimate != 2.140895635 || wire.Symmetry.PlaneExplicit {
		t.Fatalf("symmetry block in the SSE frame = %+v, want planeEstimate 2.140895635 / planeExplicit false", wire.Symmetry)
	}
}

// recordedResultKeys collects the top-level keys of every recorded result line, with
// the files each one appeared in so a failure can say where to look.
func recordedResultKeys(t *testing.T) map[string]map[string]bool {
	t.Helper()
	files, err := filepath.Glob(filepath.Join("testdata", "*.jsonl"))
	if err != nil {
		t.Fatalf("glob testdata: %v", err)
	}
	if len(files) == 0 {
		t.Fatal("no recorded CLI output in testdata/: this test would compare nothing")
	}
	keys := map[string]map[string]bool{}
	results := 0
	for _, file := range files {
		data, err := os.ReadFile(file)
		if err != nil {
			t.Fatalf("read %s: %v", file, err)
		}
		for i, line := range strings.Split(strings.ReplaceAll(string(data), "\r\n", "\n"), "\n") {
			line = strings.TrimSpace(line)
			if line == "" {
				continue
			}
			var raw struct {
				Type string `json:"type"`
			}
			if err := json.Unmarshal([]byte(line), &raw); err != nil {
				t.Fatalf("%s:%d is not JSON: %v", file, i+1, err)
			}
			if raw.Type != "result" {
				continue
			}
			results++
			row := map[string]json.RawMessage{}
			if err := json.Unmarshal([]byte(line), &row); err != nil {
				t.Fatalf("%s:%d is not a JSON object: %v", file, i+1, err)
			}
			for key := range row {
				if keys[key] == nil {
					keys[key] = map[string]bool{}
				}
				keys[key][file] = true
			}
		}
	}
	if results == 0 {
		t.Fatal("no recorded result line in testdata/: the guard has nothing to read")
	}
	return keys
}

// mirroredResultKeys reads the JSON names off Result itself, so this test cannot
// drift from the struct: a field added without a tag, or a tag typo, surfaces as a
// key the fixtures carry and Result does not.
func mirroredResultKeys(t *testing.T) map[string]bool {
	t.Helper()
	typ := reflect.TypeOf(Result{})
	keys := map[string]bool{}
	for i := 0; i < typ.NumField(); i++ {
		field := typ.Field(i)
		name := strings.Split(field.Tag.Get("json"), ",")[0]
		if name == "" || name == "-" {
			t.Fatalf("Result.%s has no json name: the browser and this test both read the tag", field.Name)
		}
		keys[name] = true
	}
	if len(keys) == 0 {
		t.Fatal("Result mirrors nothing: the guard would pass on an empty struct")
	}
	return keys
}

// resultKeyProblems states the ways the contract can break, in the order a reader
// needs them: a key the GUI does not mirror, a declaration that has gone stale, and
// a key Result claims that no recorded run produces. It takes its inputs by argument
// so the mechanism can be tested without a fixture.
func resultKeyProblems(recorded map[string]map[string]bool, mirrored map[string]bool) []string {
	var problems []string
	for _, key := range sortedKeys(recorded) {
		if mirrored[key] {
			if reason, ok := ignoredResultKeys[key]; ok {
				problems = append(problems, fmt.Sprintf(
					"result key %q is mirrored by Result and also declared ignored (%q): keep one", key, reason))
			}
			continue
		}
		reason, declared := ignoredResultKeys[key]
		if !declared {
			problems = append(problems, fmt.Sprintf(
				"result key %q is neither mirrored by job.Result nor declared in ignoredResultKeys —— CLI 长了一个新块 (%s): mirror it in Result or declare it ignored with a reason",
				key, strings.Join(sortedKeys(recorded[key]), ", ")))
			continue
		}
		if strings.TrimSpace(reason) == "" {
			problems = append(problems, fmt.Sprintf(
				"ignoredResultKeys[%q] has no reason: an entry without one silences a key instead of declaring it", key))
		}
	}
	for _, key := range sortedKeys(ignoredResultKeys) {
		if recorded[key] == nil {
			problems = append(problems, fmt.Sprintf(
				"ignoredResultKeys declares %q but no recorded result carries it: drop the entry or record a run that does", key))
		}
	}
	for _, key := range sortedKeys(mirrored) {
		if recorded[key] == nil {
			problems = append(problems, fmt.Sprintf(
				"Result mirrors %q but no recorded result carries it: the json tag is probably misspelled", key))
		}
	}
	return problems
}

// sortedKeys is the deterministic order the problem list is built in, so a failure
// reads the same twice.
func sortedKeys[T any](set map[string]T) []string {
	keys := make([]string, 0, len(set))
	for key := range set {
		keys = append(keys, key)
	}
	sort.Strings(keys)
	return keys
}

// recordedResultEvent parses the one result line of a fixture through the real
// parser, so a test of the projection cannot disagree with what a run produces.
func recordedResultEvent(t *testing.T, path string) Event {
	t.Helper()
	data, err := os.ReadFile(path)
	if err != nil {
		t.Fatalf("read %s: %v", path, err)
	}
	var found *Event
	for i, line := range strings.Split(strings.ReplaceAll(string(data), "\r\n", "\n"), "\n") {
		line = strings.TrimSpace(line)
		if line == "" {
			continue
		}
		for _, ev := range NewParser().Line(line, time.Unix(0, int64(i))) {
			if ev.Type != "result" {
				continue
			}
			copied := ev
			found = &copied
		}
	}
	if found == nil {
		t.Fatalf("%s carries no result event: this test needs a recorded run", path)
	}
	return *found
}
