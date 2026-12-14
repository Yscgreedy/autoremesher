// Command fakecli is a stand-in for the headless autoremesher that speaks the
// JSON-lines contract in docs/cli-protocol.md. It is used by the Go tests and by
// the manual end-to-end smoke test.
package main

import (
	"encoding/json"
	"fmt"
	"math"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"time"
)

var boolFlags = map[string]bool{
	"json": true, "verbose": true, "progress": true, "version": true, "help": true,
	"exact-target-quads": true, "keep-all-islands": true, "weld-patches": true,
	"graded-holes": true, "legacy-holes": true, "projected-caps": true,
	"local-remesh": true, "relative-tolerance": true, "absolute-tolerance": true,
	"strict": true,
}

type options struct {
	values  map[string]string
	flags   map[string]bool
	unknown []string
}

func parse(args []string) options {
	o := options{values: map[string]string{}, flags: map[string]bool{}}
	for i := 0; i < len(args); i++ {
		a := args[i]
		if !strings.HasPrefix(a, "-") {
			o.unknown = append(o.unknown, a)
			continue
		}
		name := strings.TrimLeft(a, "-")
		if eq := strings.IndexByte(name, '='); eq >= 0 {
			o.values[name[:eq]] = name[eq+1:]
			continue
		}
		if boolFlags[name] {
			o.flags[name] = true
			continue
		}
		if i+1 < len(args) && !strings.HasPrefix(args[i+1], "-") {
			i++
			o.values[name] = args[i]
			continue
		}
		o.flags[name] = true
	}
	return o
}

func (o options) value(names ...string) string {
	for _, n := range names {
		if v, ok := o.values[n]; ok {
			return v
		}
	}
	return ""
}

func emit(v any) {
	b, err := json.Marshal(v)
	if err != nil {
		return
	}
	os.Stdout.Write(append(b, 10))
}

func env(name string) string { return strings.TrimSpace(os.Getenv(name)) }

func delay() time.Duration {
	if ms := env("FAKE_DELAY_MS"); ms != "" {
		if n, err := strconv.Atoi(ms); err == nil && n >= 0 {
			return time.Duration(n) * time.Millisecond
		}
	}
	return 12 * time.Millisecond
}

func main() {
	o := parse(os.Args[1:])
	if o.flags["version"] {
		fmt.Println("autoremesher 1.9.0-fake (fakecli)")
		return
	}
	if o.flags["help"] {
		fmt.Println("fakecli: staging stub for the AutoRemesher JSON-lines contract")
		return
	}
	if len(o.unknown) > 0 {
		fmt.Fprintln(os.Stderr, "fakecli: ignoring positional args:", strings.Join(o.unknown, " "))
	}
	jsonMode := o.flags["json"]
	input := o.value("input", "i")
	output := o.value("output", "o")
	target := 20000
	if q := o.value("target-quads", "q"); q != "" {
		if n, err := strconv.Atoi(q); err == nil && n > 0 {
			target = n
		}
	}
	if output == "" && input != "" {
		stem := strings.TrimSuffix(filepath.Base(input), filepath.Ext(input))
		output = filepath.Join(filepath.Dir(input), stem+"_remeshed.obj")
	}
	mode := env("FAKE_MODE")
	started := time.Now()

	if input == "" {
		emit(map[string]any{"type": "error", "message": "missing --input"})
		os.Exit(1)
	}
	stats, statErr := parseOBJ(input)
	if statErr != nil || stats.Vertices == 0 {
		emit(map[string]any{"type": "error", "message": "failed to load " + input})
		os.Exit(1)
	}
	inVerts, inTris := stats.Vertices, stats.Triangles

	if jsonMode {
		emit(map[string]any{
			"type": "start", "version": "1.9.0-fake", "input": input, "output": output,
			"targetQuads": target, "vertices": inVerts, "triangles": inTris,
		})
		// Same order as the real CLI: the input-health warnings, then the
		// topology the caller can refuse the run on (loadInputStage in
		// src/cli/cli_run_stages.cpp).
		if stats.BoundaryEdges > 0 {
			emit(map[string]any{"type": "warning", "code": "input_open_boundary", "value": stats.BoundaryEdges,
				"message": fmt.Sprintf("input has %d boundary edge(s) in %d loop(s); remeshing does not stitch input boundaries, so the output keeps a boundary there",
					stats.BoundaryEdges, stats.BoundaryLoops)})
		}
		if stats.NonManifoldEdges > 0 {
			emit(map[string]any{"type": "warning", "code": "input_non_manifold", "value": stats.NonManifoldEdges,
				"message": fmt.Sprintf("input has %d edge(s) used by more than two faces", stats.NonManifoldEdges)})
		}
		if stats.Components > 1 {
			emit(map[string]any{"type": "warning", "code": "input_multiple_components", "value": stats.Components,
				"message": fmt.Sprintf("input has %d connected component(s); every shell is remeshed on its own", stats.Components)})
		}
		emit(map[string]any{"type": "input", "topology": stats})
	} else {
		fmt.Fprintf(os.Stderr, "fakecli: %d verts / %d tris -> %s\n", inVerts, inTris, output)
	}

	if mode == "error" {
		emit(map[string]any{"type": "error", "message": "fake remeshing failure"})
		os.Exit(2)
	}
	if mode == "hang" {
		time.Sleep(60 * time.Second)
	}

	steps := []string{
		"Preprocess", "Decimation", "Frame field", "Parametrization",
		"Quad extraction", "Weld", "Hole filling", "Optimize", "Write",
	}
	for i, step := range steps {
		value := float64(i+1) / float64(len(steps)+1)
		if jsonMode {
			// No synthetic {"type":"log"} here: the real CLI never writes that
			// type to stdout (log lines are the GUI's own stderr channel), and
			// a stub that invents one hides exactly the vocabulary drift
			// protocol_test.go is there to catch.
			emit(map[string]any{"type": "progress", "value": math.Round(value*1000) / 1000, "status": step})
		}
		time.Sleep(delay())
	}

	if jsonMode && (o.flags["verbose"] || o.values["log-level"] == "debug") {
		emit(map[string]any{"type": "report", "lines": []string{
			"decimation 0.31s",
			"frame field 1.20s",
			fmt.Sprintf("target %d quads", target),
		}})
	}

	verts, quads, err := writeGrid(output, target)
	if err != nil {
		emit(map[string]any{"type": "error", "message": "output write failed: " + err.Error()})
		os.Exit(3)
	}
	seconds := math.Round(time.Since(started).Seconds()*100) / 100
	emit(map[string]any{
		"type": "result", "output": output, "seconds": seconds,
		"vertices": verts, "quads": quads, "nonQuads": 0, "triangles": inTris,
		"deviation": map[string]any{
			"samples": verts, "unresolved": 0,
			"mean": 0.001, "p50": 0.0008, "p95": 0.002, "max": 0.004,
		},
	})
}

// objStats is the input-topology block of the "input" event. The field names are
// the contract's own spelling (docs/cli-protocol.md), so the real CLI's line and
// this stub's line are read by the same code in the GUI - which is the point of
// the stub.
type objStats struct {
	Vertices         int `json:"vertices"`
	Faces            int `json:"faces"`
	Quads            int `json:"quads"`
	NonQuads         int `json:"nonQuads"`
	Triangles        int `json:"triangles"`
	BoundaryEdges    int `json:"boundaryEdges"`
	BoundaryLoops    int `json:"boundaryLoops"`
	NonManifoldEdges int `json:"nonManifoldEdges"`
	Components       int `json:"components"`
	DegenerateFaces  int `json:"degenerateFaces"`
}

// objEdge is one undirected mesh edge, stored with a < b.
type objEdge struct{ a, b int }

// parseOBJ counts what the "input" event reports. It is a stub: quads are faces
// with four corners, non-quads the rest, triangles the fan triangulation of
// every kept face, and boundaryLoops is the number of connected components of
// the boundary-edge graph (right for a manifold border, one off for a border
// that pinches itself at a single vertex).
func parseOBJ(path string) (objStats, error) {
	var st objStats
	b, err := os.ReadFile(path)
	if err != nil {
		return st, err
	}
	edgeUses := map[objEdge]int{}
	boundary := map[objEdge]bool{}
	parent := []int{}
	find := func(x int) int {
		for parent[x] != x {
			parent[x] = parent[parent[x]]
			x = parent[x]
		}
		return x
	}
	union := func(a, b int) {
		ra, rb := find(a), find(b)
		if ra != rb {
			parent[ra] = rb
		}
	}
	touch := func(v int) {
		for len(parent) <= v {
			parent = append(parent, len(parent))
		}
	}
	for _, line := range strings.Split(string(b), "\n") {
		fields := strings.Fields(line)
		if len(fields) == 0 {
			continue
		}
		switch fields[0] {
		case "v":
			st.Vertices++
		case "f":
			st.Faces++
			idx, ok := faceIndices(fields[1:], st.Vertices)
			if !ok {
				st.DegenerateFaces++
				continue
			}
			if len(idx) == 4 {
				st.Quads++
			} else {
				st.NonQuads++
			}
			st.Triangles += len(idx) - 2
			for _, v := range idx {
				touch(v)
			}
			for i, a := range idx {
				c := idx[(i+1)%len(idx)]
				union(a, c)
				k := objEdge{a: a, b: c}
				if a > c {
					k = objEdge{a: c, b: a}
				}
				edgeUses[k]++
			}
		}
	}
	for k, uses := range edgeUses {
		switch {
		case uses == 1:
			st.BoundaryEdges++
			boundary[k] = true
		case uses > 2:
			st.NonManifoldEdges++
		}
	}
	roots := map[int]bool{}
	for v := range parent {
		roots[find(v)] = true
	}
	st.Components = len(roots)
	st.BoundaryLoops = countComponents(boundary)
	return st, nil
}

// faceIndices resolves one "f" line to vertex indices (0-based) and reports
// whether the face is degenerate: fewer than three corners, a non-numeric
// corner, or the same vertex twice.
func faceIndices(fields []string, vertices int) ([]int, bool) {
	if len(fields) < 3 {
		return nil, false
	}
	idx := make([]int, 0, len(fields))
	seen := map[int]bool{}
	for _, f := range fields {
		if i := strings.IndexByte(f, '/'); i >= 0 {
			f = f[:i]
		}
		n, err := strconv.Atoi(f)
		if err != nil {
			return nil, false
		}
		if n < 0 {
			n = vertices + n + 1
		}
		if n < 1 || seen[n] {
			return nil, false
		}
		seen[n] = true
		idx = append(idx, n-1)
	}
	return idx, true
}

// countComponents counts the connected components of a vertex graph given as
// edges; every boundary loop is one component.
func countComponents(edges map[objEdge]bool) int {
	parent := map[int]int{}
	var find func(int) int
	find = func(x int) int {
		p, ok := parent[x]
		if !ok {
			parent[x] = x
			return x
		}
		if p != x {
			parent[x] = find(p)
		}
		return parent[x]
	}
	keys := make([]objEdge, 0, len(edges))
	for k := range edges {
		keys = append(keys, k)
	}
	for _, k := range keys {
		ra, rb := find(k.a), find(k.b)
		if ra != rb {
			parent[ra] = rb
		}
	}
	roots := map[int]bool{}
	for v := range parent {
		roots[find(v)] = true
	}
	return len(roots)
}

// writeGrid emits a quad grid of roughly the requested face count.
func writeGrid(path string, target int) (verts, quads int, err error) {
	n := int(math.Round(math.Sqrt(float64(target))))
	if n < 1 {
		n = 1
	}
	if n > 96 {
		n = 96
	}
	var b strings.Builder
	b.WriteString("# fakecli staging output\n")
	b.WriteString(fmt.Sprintf("# target quads %d\n", target))
	for y := 0; y <= n; y++ {
		for x := 0; x <= n; x++ {
			fx := float64(x) / float64(n)
			fy := float64(y) / float64(n)
			z := 0.16 * math.Sin(fx*math.Pi*2) * math.Cos(fy*math.Pi*2)
			b.WriteString(fmt.Sprintf("v %.6f %.6f %.6f\n", fx-0.5, fy-0.5, z))
		}
	}
	idx := func(x, y int) int { return y*(n+1) + x + 1 }
	for y := 0; y < n; y++ {
		for x := 0; x < n; x++ {
			b.WriteString(fmt.Sprintf("f %d %d %d %d\n", idx(x, y), idx(x+1, y), idx(x+1, y+1), idx(x, y+1)))
			quads++
		}
	}
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		return 0, 0, err
	}
	if err := os.WriteFile(path, []byte(b.String()), 0o644); err != nil {
		return 0, 0, err
	}
	return (n + 1) * (n + 1), quads, nil
}
