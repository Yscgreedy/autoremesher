package job

import (
	"os/exec"
	"path/filepath"
	"runtime"
	"strconv"
	"strings"
	"testing"
)

// The parameter form's clamping rules live in gui/web/params.js (#165). They are
// the part of the page that fails silently: a log slider whose rounding drifts, or
// a text row whose empty default is coerced to "0", produces a request the CLI
// rejects - which the user sees as "the Run button does nothing".
//
// Like stats_test.go, this runs the real file the browser loads.
func runParamsScript(t *testing.T, body string) string {
	t.Helper()
	node, err := exec.LookPath("node")
	if err != nil {
		t.Skip("node not on PATH: the form rules are exercised by the browser build")
	}
	script := filepath.Join("..", "..", "web", "params.js")
	if runtime.GOOS == "windows" {
		script = strings.ReplaceAll(script, "\\", "/")
	}
	source := "const P = require(" + strconv.Quote(script) + ");\n" +
		"const log = (...a) => console.log(a.map(v => typeof v === 'string' ? JSON.stringify(v) : JSON.stringify(v)).join(' '));\n" +
		body
	out, err := exec.Command(node, "-e", source).Output()
	if err != nil {
		t.Fatalf("node: %v\n%s", err, string(out))
	}
	return strings.TrimSpace(string(out))
}

// TestParamsEmptyTextDefaultStaysEmpty is the regression that made Run fail on
// every request: --lods has no default, and "|| '0'" turned its empty value into
// the string "0", which validation rejected.
func TestParamsEmptyTextDefaultStaysEmpty(t *testing.T) {
	out := runParamsScript(t, `
log(P.initialValue({ type: 'text', def: '' }));
log(P.initialValue({ type: 'text', def: null }));
`)
	rows := strings.Split(out, "\n")
	if rows[0] != `""` {
		t.Fatalf("empty data-default = %s, want the empty string", rows[0])
	}
	if rows[1] != `"0"` {
		t.Fatalf("missing data-default = %s, want the '0' fallback", rows[1])
	}
}

// TestParamsNumberClampFallsBackToDefault: a cleared field means "I typed
// nothing", so it returns the row's default - not 0, which would silently move a
// slider to its floor.
func TestParamsNumberClampFallsBackToDefault(t *testing.T) {
	out := runParamsScript(t, `
const spec = { type: 'int', min: '10', max: '100', def: '50' };
log(P.clampNumber('', spec, true));
log(P.clampNumber('abc', spec, true));
log(P.clampNumber('1', spec, true));
log(P.clampNumber('999', spec, true));
log(P.clampNumber('42.6', spec, true));
`)
	want := []string{"50", "50", "10", "100", "43"}
	rows := strings.Split(out, "\n")
	if len(rows) != len(want) {
		t.Fatalf("got %d rows, want %d: %q", len(rows), len(want), out)
	}
	for i := range want {
		if rows[i] != want[i] {
			t.Fatalf("row %d = %s, want %s (all: %q)", i, rows[i], want[i], out)
		}
	}
}

// TestParamsLogSliderEndsAreExact: the ends of a log row must land on min and max,
// not near them - a target of 100 quads that reads 99 is a different request.
func TestParamsLogSliderEndsAreExact(t *testing.T) {
	out := runParamsScript(t, `
const spec = { type: 'log', min: '100', max: '2000000', def: '20000' };
log(P.toSlider(100, spec), P.fromSlider(0, spec));
log(P.toSlider(2000000, spec), P.fromSlider(1000, spec));
log(P.fromSlider(P.toSlider(20000, spec), spec));
`)
	rows := strings.Split(out, "\n")
	if rows[0] != "0 100" {
		t.Fatalf("lower end = %q, want '0 100'", rows[0])
	}
	if rows[1] != "1000 2000000" {
		t.Fatalf("upper end = %q, want '1000 2000000'", rows[1])
	}
	// The round trip is lossy by design (1001 slider positions over a 2e4 range);
	// what matters is that it lands within the slider's own resolution.
	back, err := strconv.Atoi(rows[2])
	if err != nil {
		t.Fatalf("round trip %q is not a number: %v", rows[2], err)
	}
	if back < 19000 || back > 21000 {
		t.Fatalf("20000 round-tripped to %d, outside the slider's resolution", back)
	}
}

// TestParamsFloatBlurSnapsToFourDecimals: a float row must not post
// 0.30000000000000004 to the CLI.
func TestParamsFloatBlurSnapsToFourDecimals(t *testing.T) {
	out := runParamsScript(t, `
log(P.snapOnBlur(0.30000000000000004, { type: 'float', min: '0', max: '1', step: '0.01', def: '0' }));
log(P.snapOnBlur('', { type: 'float', min: '0', max: '1', step: '0.01', def: '0.25' }));
log(P.snapOnBlur('9', { type: 'float', min: '0', max: '1', step: '0.01', def: '0' }));
`)
	want := []string{"0.3", "0.25", "1"}
	rows := strings.Split(out, "\n")
	if len(rows) != len(want) {
		t.Fatalf("got %d rows, want %d: %q", len(rows), len(want), out)
	}
	for i := range want {
		if rows[i] != want[i] {
			t.Fatalf("row %d = %s, want %s (all: %q)", i, rows[i], want[i], out)
		}
	}
}
