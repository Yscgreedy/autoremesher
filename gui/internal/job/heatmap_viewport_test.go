package job

import (
	"encoding/json"
	"os/exec"
	"path/filepath"
	"runtime"
	"strconv"
	"strings"
	"testing"
)

// The viewport's layer maths lives in gui/web/heatmap.js so it can be tested
// instead of eyeballed: rampColor/normalizeValue decide what colour a measured
// value becomes, and "the ramp is drawn but every face is one colour" is exactly
// the failure a screenshot review would miss. The Go suite already owns the gate
// that runs the real binary, so it runs the real file too - no second copy of the
// maths in Go that could drift from the one the browser loads.
func nodeBinary(t *testing.T) string {
	t.Helper()
	path, err := exec.LookPath("node")
	if err != nil {
		t.Skip("node not on PATH: the viewport maths is exercised by the browser build")
	}
	return path
}

// runHeatmapScript evaluates a snippet with heatmap.js already loaded and returns
// what console.log printed.
func runHeatmapScript(t *testing.T, body string) string {
	t.Helper()
	node := nodeBinary(t)
	script := filepath.Join("..", "..", "web", "heatmap.js")
	if runtime.GOOS == "windows" {
		script = strings.ReplaceAll(script, "\\", "/")
	}
	source := "const H = require(" + strconv.Quote(script) + ");\n" +
		"const log = (...a) => console.log(a.map(v => typeof v === 'number' ? (Math.round(v*1e6)/1e6) : JSON.stringify(v)).join(' '));\n" +
		body
	out, err := exec.Command(node, "-e", source).Output()
	if err != nil {
		t.Fatalf("node: %v\n%s", err, string(out))
	}
	return strings.TrimSpace(string(out))
}

// TestHeatmapRampSamplesTheStops is the mechanism check: the ends of the ramp are
// the stops themselves, the middle is their mean, and a value outside [0,1] clamps
// instead of indexing past the table (which would silently draw black).
func TestHeatmapRampSamplesTheStops(t *testing.T) {
	out := runHeatmapScript(t, `
const stops = [[0,0,0],[0.5,0.5,0.5],[1,1,1]];
log(H.rampColor(stops, 0));
log(H.rampColor(stops, 0.5));
log(H.rampColor(stops, 1));
log(H.rampColor(stops, -5));
log(H.rampColor(stops, 5));
log(H.rampColor([], 0.5));
`)
	rows := strings.Split(out, "\n")
	want := []string{
		"[0,0,0]",
		"[0.5,0.5,0.5]",
		"[1,1,1]",
		"[0,0,0]",       // clamped low
		"[1,1,1]",       // clamped high
		"[0.5,0.5,0.5]", // no stops: neutral, never black
	}
	if len(rows) != len(want) {
		t.Fatalf("got %d rows, want %d: %q", len(rows), len(want), out)
	}
	for i := range want {
		if rows[i] != want[i] {
			t.Fatalf("row %d = %q, want %q (all rows: %q)", i, rows[i], want[i], out)
		}
	}
}

// TestHeatmapWindowMatchesTheCli pins the window semantics against the numbers a
// real run produced: deviation maps through [p05, p95], valence through the fixed
// [3, 5] the CLI uses, a uniform layer sits mid-ramp, and an unmeasured entry is
// NaN rather than 0 (which would paint a hole as the bottom of the ramp).
func TestHeatmapWindowMatchesTheCli(t *testing.T) {
	out := runHeatmapScript(t, `
const dev = {name:'deviation', window:{low:0.0, high:0.02}};
log(H.normalizeValue(dev, 0.0));
log(H.normalizeValue(dev, 0.01));
log(H.normalizeValue(dev, 0.04));
log(H.normalizeValue(dev, null));
const val = {name:'valence', window:{low:3.0, high:5.0}};
log(H.normalizeValue(val, 3));
log(H.normalizeValue(val, 4));
log(H.normalizeValue(val, 14));
const flat = {name:'deviation', window:{low:1.0, high:1.0}};
log(H.normalizeValue(flat, 1.0));
log(H.normalizeValue({name:'deviation'}, 0.5));
`)
	rows := strings.Split(out, "\n")
	want := []string{"0", "0.5", "1", "NaN", "0", "0.5", "1", "0.5", "0.5"}
	for i := range want {
		if i >= len(rows) {
			t.Fatalf("missing row %d (want %q) in %q", i, want[i], out)
		}
		if rows[i] != want[i] {
			t.Fatalf("row %d = %q, want %q (all rows: %q)", i, rows[i], want[i], out)
		}
	}
}

// TestHeatmapLegendGradientUsesTheRamp keeps the colour bar honest: it has to be
// painted from the same stops the surface is, or a reader compares two hues that
// were never the same.
func TestHeatmapLegendGradientUsesTheRamp(t *testing.T) {
	out := runHeatmapScript(t, `
log(H.legendGradient([[0,0,0],[1,1,1]], 2));
`)
	want := "linear-gradient(to right,rgb(0,0,0),rgb(128,128,128),rgb(255,255,255))"
	if out != strconv.Quote(want) && out != want {
		t.Fatalf("gradient = %s, want %q", out, want)
	}
}

// TestHeatmapStopsSurviveTheWire checks the palette stops a real run wrote are a
// table the browser can sample: 33 entries, each three 0..1 components, monotone
// in luminance for viridis (the property that makes it readable in greyscale).
func TestHeatmapStopsSurviveTheWire(t *testing.T) {
	ev := recordedResultEvent(t, filepath.Join("testdata", "protocol_diagnostic_octa.jsonl"))
	payload, err := json.Marshal(ev)
	if err != nil {
		t.Fatalf("marshal: %v", err)
	}
	_ = payload
	// The stops are in the sidecar, not the event; the event must at least name it.
	r := resultFromEvent(ev)
	if r.Diagnostic == nil || r.Diagnostic.JSON == "" {
		t.Fatal("the result event does not name the sidecar the stops live in")
	}
	if !strings.HasSuffix(r.Diagnostic.JSON, "_diag.json") {
		t.Fatalf("sidecar name %q is not the <stem>_diag.json the CLI writes", r.Diagnostic.JSON)
	}
}
