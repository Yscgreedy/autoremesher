package job

import (
	"os/exec"
	"path/filepath"
	"runtime"
	"strconv"
	"strings"
	"testing"
)

// The result overlay's pills live in gui/web/stats.js (#165) so they can be
// tested instead of eyeballed. Each chip is a pure function of the CLI's result
// event, and the failure this guards against is silent: a chip that reads a
// block the CLI did not send, or that prints "0" for a measurement nobody made,
// looks exactly like a healthy run.
//
// Like heatmap_viewport_test.go, this runs the real file the browser loads - a
// second copy of the chip logic in Go could drift from it.
func runStatsScript(t *testing.T, body string) string {
	t.Helper()
	path, err := exec.LookPath("node")
	if err != nil {
		t.Skip("node not on PATH: the overlay pills are exercised by the browser build")
	}
	script := filepath.Join("..", "..", "web", "stats.js")
	if runtime.GOOS == "windows" {
		script = strings.ReplaceAll(script, "\\", "/")
	}
	// A chip is built through document.createElement and reads its value back
	// through querySelector('b'), so the fake has to hand the same sink back both
	// times - a fresh object per call would read as an empty pill.
	source := "const S = require(" + strconv.Quote(script) + ");\n" +
		"const log = (...a) => console.log(a.map(v => typeof v === 'string' ? v : JSON.stringify(v)).join(' '));\n" +
		"const fakeDoc = { createElement: () => {\n" +
		"  const sink = { textContent: '' };\n" +
		"  return { querySelector: () => sink, appendChild: () => {} };\n" +
		"} };\n" +
		body
	out, err := exec.Command(path, "-e", source).Output()
	if err != nil {
		t.Fatalf("node: %v\n%s", err, string(out))
	}
	return strings.TrimSpace(string(out))
}

// TestStatsBuildHeadlineCounts: the six counts a run always has are spelled with
// the same labels the overlay has always used, so a reader's eye is not retrained.
func TestStatsBuildHeadlineCounts(t *testing.T) {
	out := runStatsScript(t, `
const r = { vertices: 733, quads: 731, nonQuads: 0, seconds: 0.369, triangles: 1462, output: '/tmp/a.obj' };
log(S.build(fakeDoc, r).map(p => p[0] + '=' + p[1]));
`)
	want := `["vertices=733","quads=731","non-quads=0","seconds=0.37","triangles=1,462","output=/tmp/a.obj"]`
	if out != want {
		t.Fatalf("headline pills = %s, want %s", out, want)
	}
}

// TestStatsBuildSkipsAbsentBlocks: a run that measured no deviation, has no
// resident-set counter, and emitted no diagnostics says so by omitting the pill -
// never by printing 0.
func TestStatsBuildSkipsAbsentBlocks(t *testing.T) {
	out := runStatsScript(t, `
const r = { vertices: 1, quads: 1, nonQuads: 0, seconds: 1, triangles: 0, output: 'a.obj', peakMemoryMb: 0 };
log(S.build(fakeDoc, r).map(p => p[0]));
`)
	want := `["vertices","quads","non-quads","seconds","triangles","output"]`
	if out != want {
		t.Fatalf("pills for a bare result = %s, want %s", out, want)
	}
}

// TestStatsBudgetChipNamesItsBasis: the budget pill reports the side the CLI
// judged the run on. Reading the wrong side turned a 0.3% delivery miss into a
// 22% prediction miss (or the reverse) on the same run.
func TestStatsBudgetChipNamesItsBasis(t *testing.T) {
	out := runStatsScript(t, `
const delivery = { requested: 600, actual: 731, predicted: 705,
  deliveryError: 0.2183, predictionError: 0.03, withinToleranceBasis: 'delivery', tolerancePct: 5 };
const prediction = { requested: 600, actual: 731, predicted: 705,
  deliveryError: 0.2183, predictionError: 0.03, withinToleranceBasis: 'prediction', tolerancePct: 5 };
log(S.budgetChip(fakeDoc, { quads: 731, budget: delivery }).querySelector('b').textContent);
log(S.budgetChip(fakeDoc, { quads: 731, budget: prediction }).querySelector('b').textContent);
`)
	rows := strings.Split(out, "\n")
	if len(rows) != 2 {
		t.Fatalf("got %d rows, want 2: %q", len(rows), out)
	}
	if !strings.Contains(rows[0], "delivered") {
		t.Fatalf("delivery-basis pill = %q, want a 'delivered' label", rows[0])
	}
	if !strings.Contains(rows[1], "predicted") {
		t.Fatalf("prediction-basis pill = %q, want a 'predicted' label", rows[1])
	}
}

// TestStatsDiagnosticsChipStaysSilentWhenHealthy: the diagnostics block exists on
// every run, but a healthy one carries no counters - so the pill must not appear.
func TestStatsDiagnosticsChipStaysSilentWhenHealthy(t *testing.T) {
	out := runStatsScript(t, `
const healthy = { diagnostics: { qexFallbackIslands: 0, chartsInferred: 0, islandsRefused: 0,
  islandsParameterizeFailed: 0, qexCoverageMin: 1.0 } };
const degraded = { diagnostics: { qexFallbackIslands: 2, chartsInferred: 0, islandsRefused: 0,
  islandsParameterizeFailed: 0, qexCoverageMin: 0.1 } };
log(String(S.diagnosticsChip(fakeDoc, healthy)));
log(S.diagnosticsChip(fakeDoc, degraded).querySelector('b').textContent);
`)
	rows := strings.Split(out, "\n")
	if rows[0] != "null" {
		t.Fatalf("healthy run produced a diagnostics pill: %s", rows[0])
	}
	if !strings.Contains(rows[1], "fallback island") || !strings.Contains(rows[1], "coverage min") {
		t.Fatalf("degraded pill = %q, want both the fallback count and the coverage floor", rows[1])
	}
}
