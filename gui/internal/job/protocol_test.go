package job

import (
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

// protocolTypes is the stdout vocabulary docs/cli-protocol.md defines, spelled
// out instead of derived from the parser on purpose: the assertion is "the
// parser knows every type the contract names", so adding a type to the contract
// without a parser branch - or without a recorded line in testdata/ - turns a
// test below red. "log", "end" and "abort" are deliberately absent: no healthy
// run produces them (see TestParserKeepsAbortAndRawFallback).
var protocolTypes = []string{"start", "input", "warning", "progress", "report", "result", "error"}

// TestParserKeepsEveryProtocolType is the mechanism check, independent of the
// recorded fixtures: one hand-written line per type, parsed by a fresh Parser,
// must come back with the same type. Before the fix "input" and "warning" hit
// the default arm of Parser.Line and became {type:log, level:raw} with the JSON
// re-encoded as text, so this test fails on the old code by construction.
func TestParserKeepsEveryProtocolType(t *testing.T) {
	samples := map[string]string{
		"start":    `{"type":"start","version":"1.2.0","input":"in.obj","output":"out.obj","targetQuads":400,"vertices":25,"triangles":32}`,
		"input":    `{"type":"input","topology":{"vertices":25,"faces":32,"quads":0,"nonQuads":32,"triangles":32,"boundaryEdges":16,"boundaryLoops":1,"nonManifoldEdges":0,"components":1,"degenerateFaces":0}}`,
		"warning":  `{"type":"warning","code":"input_open_boundary","value":16,"message":"input has 16 boundary edge(s)","suggestion":"close the mesh"}`,
		"progress": `{"type":"progress","value":0.5,"status":"Quad extraction"}`,
		"report":   `{"type":"report","lines":["Analyze input topology: 0.1 ms"]}`,
		"result":   `{"type":"result","output":"out.obj","seconds":1.5,"vertices":10,"quads":8,"nonQuads":0,"triangles":4}`,
		"error":    `{"type":"error","message":"failed to open in.obj"}`,
	}
	for _, want := range protocolTypes {
		if samples[want] == "" {
			t.Fatalf("protocol type %q has no sample line in this test: add one", want)
		}
	}
	for _, want := range protocolTypes {
		p := NewParser()
		evs := p.Line(samples[want], time.Unix(0, 0))
		if len(evs) != 1 {
			t.Fatalf("%s: parsed to %d events (%+v), want exactly 1", want, len(evs), evs)
		}
		if evs[0].Type != want || evs[0].Level == "raw" {
			t.Fatalf("%s was downgraded to type=%q level=%q: the UI can no longer key on the event",
				want, evs[0].Type, evs[0].Level)
		}
	}
}

// TestParserKeepsAbortAndRawFallback pins the two types outside the healthy-run
// vocabulary: "abort" is the SIGINT line (exitIfInterrupted in cli_report.cpp) and must
// arrive as itself, while a line the parser cannot attribute must still fall
// back to a raw log - that fallback is the only reason an unknown future type
// stays readable.
func TestParserKeepsAbortAndRawFallback(t *testing.T) {
	p := NewParser()
	evs := p.Line(`{"type":"abort","phase":"Quad extraction"}`, time.Unix(0, 0))
	if len(evs) != 1 || evs[0].Type != "abort" || evs[0].Phase != "Quad extraction" {
		t.Fatalf("abort event not preserved: %+v", evs)
	}
	evs = p.Line(`{"type":"from_the_future","payload":1}`, time.Unix(0, 0))
	if len(evs) != 1 || evs[0].Type != "log" || evs[0].Level != "raw" {
		t.Fatalf("unknown type must still become a raw log: %+v", evs)
	}
}

// TestRecordedCLIOutputHasNoDowngrade feeds every line of every recorded run
// through the parser. The fixtures are verbatim stdout of build/cli/dist/
// autoremesher.exe (see testdata/README.md), so a parser that only knows the
// types someone typed into a unit test cannot pass.
func TestRecordedCLIOutputHasNoDowngrade(t *testing.T) {
	files, err := filepath.Glob(filepath.Join("testdata", "*.jsonl"))
	if err != nil {
		t.Fatalf("glob testdata: %v", err)
	}
	if len(files) == 0 {
		t.Fatal("no recorded CLI output in testdata/: the fixtures are what keeps this honest")
	}
	covered := map[string]int{}
	for _, file := range files {
		data, err := os.ReadFile(file)
		if err != nil {
			t.Fatalf("read %s: %v", file, err)
		}
		lines := strings.Split(strings.ReplaceAll(string(data), "\r\n", "\n"), "\n")
		for i, line := range lines {
			line = strings.TrimSpace(line)
			if line == "" {
				continue
			}
			var raw struct {
				Type string `json:"type"`
			}
			if err := json.Unmarshal([]byte(line), &raw); err != nil {
				t.Fatalf("%s:%d is not JSON: %v (%q)", file, i+1, err, line)
			}
			if raw.Type == "" {
				t.Fatalf("%s:%d has no type", file, i+1)
			}
			// A fresh parser per line: the progress throttler may drop lines in
			// a real run, but it must never be the reason a type looks absent.
			evs := NewParser().Line(line, time.Unix(0, int64(i)))
			if len(evs) != 1 {
				t.Fatalf("%s:%d (%s) parsed to %d events (%+v), want 1", file, i+1, raw.Type, len(evs), evs)
			}
			if evs[0].Type != raw.Type || evs[0].Level == "raw" {
				t.Fatalf("%s:%d: type %q became type=%q level=%q - the browser sees raw JSON text instead of the event",
					file, i+1, raw.Type, evs[0].Type, evs[0].Level)
			}
			covered[raw.Type]++
		}
	}
	for _, want := range protocolTypes {
		if covered[want] == 0 {
			t.Errorf("no recorded line of type %q in testdata/: the fixtures must exercise the whole contract", want)
		}
	}
}

// TestRecordedInputAndWarningFields pins the structured payloads the UI renders:
// the input event's topology block and the warning's code/value/suggestion. A
// parser that keeps the type but drops the fields is as useless as the old
// raw-log fallback.
func TestRecordedInputAndWarningFields(t *testing.T) {
	data, err := os.ReadFile(filepath.Join("testdata", "protocol_open_grid.jsonl"))
	if err != nil {
		t.Fatalf("read fixture: %v", err)
	}
	var topology *Topology
	warnings := map[string]Event{}
	for i, line := range strings.Split(string(data), "\n") {
		line = strings.TrimSpace(line)
		if line == "" {
			continue
		}
		for _, ev := range NewParser().Line(line, time.Unix(0, int64(i))) {
			switch ev.Type {
			case "input":
				topology = ev.Topology
			case "warning":
				if ev.Code == "" {
					t.Fatalf("warning without a code: %+v", ev)
				}
				warnings[ev.Code] = ev
			}
		}
	}
	if topology == nil {
		t.Fatal("the recorded run has no input event: nothing to refuse the run on")
	}
	// Exact numbers: the fixture is frozen CLI output for a 4x4 quad grid, so a
	// parser that renames or drops a topology field cannot agree with them.
	want := Topology{Vertices: 25, Faces: 32, NonQuads: 32, Triangles: 32,
		BoundaryEdges: 16, BoundaryLoops: 1, Components: 1}
	if *topology != want {
		t.Fatalf("input topology = %+v, want %+v", *topology, want)
	}
	for _, code := range []string{"input_open_boundary", "target_quads_off", "budget_overshoot"} {
		ev, ok := warnings[code]
		if !ok {
			t.Fatalf("recorded warning %q missing (got %v)", code, keysOf(warnings))
		}
		if ev.Value <= 0 || ev.Message == "" {
			t.Fatalf("warning %q lost its value/message: %+v", code, ev)
		}
	}
	if warnings["budget_overshoot"].Suggestion == "" {
		t.Fatalf("warning %q lost its suggestion: %+v", "budget_overshoot", warnings["budget_overshoot"])
	}
}

func keysOf(m map[string]Event) []string {
	out := make([]string, 0, len(m))
	for k := range m {
		out = append(out, k)
	}
	return out
}

// openQuadOBJ is one quad and no closed shell, so the stub has a boundary to
// report - the shape that makes its input/warning vocabulary observable.
const openQuadOBJ = `v -0.5 -0.5 0
v 0.5 -0.5 0
v 0.5 0.5 0
v -0.5 0.5 0
f 1 2 3 4
`

// TestFakeCLISpeaksTheProtocol keeps the stub behind the tests honest: it must
// emit the same vocabulary as the real CLI, which it did not (it invented
// {"type":"log"} lines and never sent input/warning, so the two branches added
// to Parser were unreachable from a manager test).
func TestFakeCLISpeaksTheProtocol(t *testing.T) {
	m, ws := newTestManager(t, nil)
	in, err := ws.Save("open.obj", strings.NewReader(openQuadOBJ))
	if err != nil {
		t.Fatalf("save: %v", err)
	}
	j, err := m.Start(baseParams(in.ID))
	if err != nil {
		t.Fatalf("start: %v", err)
	}
	events := collect(t, j, 60*time.Second)

	allowed := map[string]bool{"log": true, "end": true}
	for _, ty := range protocolTypes {
		allowed[ty] = true
	}
	saw := map[string]int{}
	for _, ev := range events {
		if !allowed[ev.Type] {
			t.Fatalf("the stub emitted %q, which no CLI run produces: fix the stub, not the parser", ev.Type)
		}
		if ev.Type == "log" && ev.Level == "raw" {
			t.Fatalf("a stub line did not parse: %q", ev.Message)
		}
		saw[ev.Type]++
	}
	for _, want := range protocolTypes {
		if want == "error" {
			continue // only the failure path emits it
		}
		if saw[want] == 0 {
			t.Fatalf("the stub never emitted %q (saw %v); it must exercise the same vocabulary as the CLI", want, saw)
		}
	}
}
