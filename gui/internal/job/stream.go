package job

import (
	"encoding/json"
	"strings"
	"sync"
	"time"
)

// Event is one normalised line of the CLI JSON-lines protocol plus the small
// number of synthetic events the GUI adds (stderr log lines, "end").
//
// The protocol vocabulary is start / input / warning / progress / report /
// result / error (docs/cli-protocol.md), plus "abort" from the SIGINT path
// (exitIfInterrupted in src/cli/cli_report.cpp) and "log", which is synthetic:
// stderr lines and lines the parser cannot attribute become {"type":"log"}
// events here.
type Event struct {
	Type      string   `json:"type"`
	Value     float64  `json:"value,omitempty"`
	Status    string   `json:"status,omitempty"`
	Level     string   `json:"level,omitempty"`
	Message   string   `json:"message,omitempty"`
	Lines     []string `json:"lines,omitempty"`
	Output    string   `json:"output,omitempty"`
	Seconds   float64  `json:"seconds,omitempty"`
	Vertices  int      `json:"vertices,omitempty"`
	Quads     int      `json:"quads,omitempty"`
	NonQuads  int      `json:"nonQuads,omitempty"`
	Triangles int      `json:"triangles,omitempty"`
	// PeakMemoryMb is the run's resident-set high-water mark in MiB; the CLI
	// writes 0 where the platform reports no such counter, so 0 means unknown.
	PeakMemoryMb float64    `json:"peakMemoryMb,omitempty"`
	Version      string     `json:"version,omitempty"`
	Input        string     `json:"input,omitempty"`
	TargetQuads  int        `json:"targetQuads,omitempty"`
	Deviation    *Deviation `json:"deviation,omitempty"`
	// The three blocks that let a consumer attribute the budget, count the
	// recoveries and tell an estimated symmetry plane from a named one. They are
	// typed here because the parser is the only place a raw line becomes an event;
	// manager.go projects them onto Result.
	Budget      *Budget      `json:"budget,omitempty"`
	Diagnostics *Diagnostics `json:"diagnostics,omitempty"`
	Symmetry    *Symmetry    `json:"symmetry,omitempty"`
	Upsample    *Upsample    `json:"upsample,omitempty"`
	// BudgetSolve is read for the three numbers the budget block does not repeat.
	BudgetSolve *BudgetSolve `json:"budgetSolve,omitempty"`
	// Diagnostic is the "result".diagnostic block: the heatmap layers an
	// --export-diagnostic run wrote, typed here because the parser is the only
	// place a raw line becomes an event.
	Diagnostic *Diagnostic `json:"diagnostic,omitempty"`
	// Topology is the "input" event's block: what the mesh looked like before
	// any work was spent on it (topologyJson in src/cli/cli_report.cpp, emitted by
	// src/cli/cli_run_stages.cpp).
	Topology *Topology `json:"topology,omitempty"`
	// Code is the machine-readable half of a "warning" event: the UI keys its
	// wording off this, never off the prose in Message.
	Code string `json:"code,omitempty"`
	// Suggestion is the switch that fixes the warning, when the CLI has one
	// (emitWarning in src/cli/cli_report.cpp).
	Suggestion string `json:"suggestion,omitempty"`
	// Phase is the pipeline step an "abort" event died in.
	Phase string `json:"phase,omitempty"`
	At    string `json:"at,omitempty"`
}

// Topology mirrors the CLI's input-topology block, the payload of the "input"
// event. Every field is named after its JSON spelling so a recorded line and a
// parsed event can be compared without a translation table.
type Topology struct {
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

// Deviation mirrors the CLI's deviation block: how far the output vertices sit
// from the input surface.
type Deviation struct {
	Samples    int     `json:"samples"`
	Unresolved int     `json:"unresolved"`
	Mean       float64 `json:"mean"`
	P50        float64 `json:"p50"`
	P95        float64 `json:"p95"`
	Max        float64 `json:"max"`
}

// Budget mirrors the CLI "result".budget block: what the target-quads promise was
// judged on, split into the predicted side and the delivered side because the two
// can disagree (docs/cli-protocol.md; budgetJson in src/cli/cli_report.cpp). A
// correct prediction plus a yield loss reads as a miss, and the delivered count
// alone cannot say which half moved.
//
// Three of its numbers are not in that block on the wire: predicted, errorPct and
// tolerancePct ride in the "budgetSolve" block beside it (budgetSolveJson in
// cli_report.cpp), so resultFromEvent in manager.go fills them from there. A run that reports
// neither leaves the zero value - "not reported", never a decode error.
type Budget struct {
	Requested int `json:"requested"`
	// Predicted is the face count the solve aimed at; Actual is the quad count the
	// run delivered. They are different populations on purpose, which is why the
	// two errors below are not interchangeable: ErrorPct is the solve's error on the
	// delivered *face* count (budgetSolve.errorPct, 28.0 on the box capture) and
	// DeliveryError the budget block's error on the delivered *quad* count (20.0 on
	// the same run).
	Predicted float64 `json:"predicted"`
	Actual    int     `json:"actual"`
	ErrorPct  float64 `json:"errorPct"`
	// QexYield is extracted/predicted, PostGain is delivered/extracted: the two
	// halves of the yield, so "the cover predicted too much" and "post-processing
	// changed the count" stay different readings (budgetJson in cli_report.cpp).
	QexYield float64 `json:"qexYield"`
	PostGain float64 `json:"postGain"`
	// PredictionError is (predicted - requested)/requested, the FR2 reading;
	// DeliveryError is (actual - requested)/requested. Both are fractions: 0.2 is
	// +20%.
	PredictionError float64 `json:"predictionError"`
	DeliveryError   float64 `json:"deliveryError"`
	// WithinToleranceBasis names the side the un-suffixed withinTolerance judges
	// ("delivery" today). The GUI labels its percentage with it, so a CLI that
	// starts judging the prediction does not leave a mislabelled number behind.
	WithinToleranceBasis string `json:"withinToleranceBasis"`
	// TolerancePct is the window both sides are judged against, in percent.
	TolerancePct float64 `json:"tolerancePct"`
}

// Diagnostics mirrors the CLI "result".diagnostics block: the recoveries a run
// absorbed. A non-zero counter means the deliverable lost something the caller
// asked for, which is why the GUI shows the block only when one is non-zero.
type Diagnostics struct {
	// ChartsInferred counts a run whose chart partition was dropped for the whole
	// model, so the packer inferred one flat chart (src/cli/cli_run_stages.cpp warns
	// chart_partition_dropped for it).
	ChartsInferred int `json:"chartsInferred"`
	// IslandsParameterizeFailed counts islands the parameterizer gave up on; they
	// produce no faces and are not refusals (counted in
	// src/core/pipeline/autoremesher_merge.cpp).
	IslandsParameterizeFailed int `json:"islandsParameterizeFailed"`
	// QexFallbackIslands counts islands the fast extraction path could not describe
	// and handed to the legacy one.
	QexFallbackIslands int `json:"qexFallbackIslands"`
	// QexCoverageMin is the lowest cover coverage accepted anywhere; 1.0 means every
	// cover cell became a polygon, and a low value next to zero fallbacks is a cover
	// that was mostly empty (diagnosticsJson in cli_report.cpp).
	QexCoverageMin float64 `json:"qexCoverageMin"`
	// IslandsRefused counts islands whose extraction was refused; their surface is
	// missing from the output. A build invariant, not an input problem.
	IslandsRefused int `json:"islandsRefused"`
}

// Symmetry mirrors the three fields of the CLI "result".symmetry block that say
// whether the mirror plane was the caller's or the run's estimate.
//
// budget and diagnostics carry both spellings; these three the CLI writes in
// snake_case only (match_pct, plane_estimate, plane_explicit, from the symmetry
// block in src/cli/cli_result_emit.cpp), which is why the type accepts either
// spelling on the wire and marshals the camelCase one the rest of this API uses.
// A camelCase-only tag would leave every field at zero against the CLI as it
// ships today.
type Symmetry struct {
	PlaneEstimate float64 `json:"planeEstimate"`
	PlaneExplicit bool    `json:"planeExplicit"`
	MatchPct      float64 `json:"matchPct"`
}

// UnmarshalJSON takes planeEstimate/plane_estimate, planeExplicit/plane_explicit and
// matchPct/match_pct. A missing key stays zero instead of failing the line, and a
// CLI-side rename to the camelCase spelling does not silently blank the plane.
func (s *Symmetry) UnmarshalJSON(data []byte) error {
	var wire struct {
		PlaneEstimate    float64 `json:"planeEstimate"`
		PlaneEstimateAlt float64 `json:"plane_estimate"`
		PlaneExplicit    bool    `json:"planeExplicit"`
		PlaneExplicitAlt bool    `json:"plane_explicit"`
		MatchPct         float64 `json:"matchPct"`
		MatchPctAlt      float64 `json:"match_pct"`
	}
	if err := json.Unmarshal(data, &wire); err != nil {
		return err
	}
	*s = Symmetry{
		PlaneEstimate: firstNonZero(wire.PlaneEstimate, wire.PlaneEstimateAlt),
		PlaneExplicit: wire.PlaneExplicit || wire.PlaneExplicitAlt,
		MatchPct:      firstNonZero(wire.MatchPct, wire.MatchPctAlt),
	}
	return nil
}

// firstNonZero prefers a value the camelCase spelling carried over the snake_case
// one; both spellings describe the same run, so they only differ when one is absent.
func firstNonZero(preferred, fallback float64) float64 {
	if preferred != 0 {
		return preferred
	}
	return fallback
}

// Upsample mirrors the CLI "result".upsample block: what pre-isotropic
// subdivision did on low-poly inputs.
type Upsample struct {
	Applied           bool   `json:"applied"`
	Mode              string `json:"mode,omitempty"`
	Levels            int    `json:"levels"`
	IslandsSubdivided int    `json:"islandsSubdivided"`
	IslandsCapped     int    `json:"islandsCapped"`
	TrianglesBefore   int    `json:"trianglesBefore"`
	TrianglesAfter    int    `json:"trianglesAfter"`
	CreaseEdges       int    `json:"creaseEdges"`
	LimitedByBudget   bool   `json:"limitedByBudget"`
}

// Diagnostic mirrors the CLI "result".diagnostic block (#107): the heatmap
// layers one --export-diagnostic run exported, plus where the per-vertex values
// live.
//
// The result block carries the summary (percentiles, counts, the sidecar paths);
// the per-vertex values are in the JSON sidecar it names, because a 20k-vertex
// array inside the result event would be several hundred kilobytes of numbers in
// a line every log reader parses. The GUI fetches the sidecar only when a layer
// is actually switched on.
type Diagnostic struct {
	Palette string `json:"palette"`
	// JSON is the sidecar with the values, the palette stops and the hotspots.
	// Empty when the sidecar could not be written; Layers still list what was
	// measured, so the legend can show numbers for a layer the browser cannot
	// colour.
	JSON   string            `json:"json,omitempty"`
	Layers []DiagnosticLayer `json:"layers"`
}

// DiagnosticLayer is one measured layer: what it measured and how it is coloured.
//
// P50/P95/Max are the same percentile convention the CLI uses everywhere (order
// statistics, no interpolation); the viewport prints them next to the colour bar
// so a reader can tell a stretched corner from a stretched mesh.
type DiagnosticLayer struct {
	Name  string `json:"name"`
	Units string `json:"units"`
	// Measured and Skipped split the vertex count: a layer that cannot reach every
	// vertex (a boundary vertex has no valence, a face without UVs no stretch)
	// reports both, and the legend says "measured 214 of 214" or "measured 180 of
	// 214" instead of implying the whole mesh was coloured.
	Measured int     `json:"measured"`
	Skipped  int     `json:"skipped"`
	P50      float64 `json:"p50"`
	P95      float64 `json:"p95"`
	Max      float64 `json:"max"`
	Uniform  bool    `json:"uniform,omitempty"`
	// GLB is the sidecar preview mesh with the colours baked into COLOR_0, or
	// empty when that file could not be written.
	GLB string `json:"glb,omitempty"`
}

// BudgetSolve carries the three numbers of the CLI "budgetSolve" block that the
// "budget" block does not repeat. The per-attempt table beside them is a solver
// trace, not a deliverable number, so it is not decoded at all.
type BudgetSolve struct {
	Predicted    float64 `json:"predicted"`
	ErrorPct     float64 `json:"errorPct"`
	TolerancePct float64 `json:"tolerancePct"`
}

// Terminal reports whether the event ends the stream.
func (e Event) Terminal() bool {
	return e.Type == "result" || e.Type == "error"
}

// Throttler rate limits progress events to at most 25 per second while keeping
// the most recent dropped value so nothing is lost at the end of the run.
type Throttler struct {
	interval time.Duration
	last     time.Time
	started  bool
	pending  *Event
	Received int
	Emitted  int
	Dropped  int
}

// ProgressPerSecond is the contract limit for progress forwarding.
const ProgressPerSecond = 25

// NewThrottler returns a throttler limited to ProgressPerSecond events.
func NewThrottler() *Throttler {
	return &Throttler{interval: time.Second / ProgressPerSecond}
}

// Progress offers a progress event; it returns the events to forward (zero or
// one). now is injected so tests are deterministic.
func (t *Throttler) Progress(now time.Time, ev Event) []Event {
	t.Received++
	if !t.started || now.Sub(t.last) >= t.interval {
		t.started = true
		t.last = now
		t.pending = nil
		t.Emitted++
		return []Event{ev}
	}
	if t.pending != nil {
		// The previously queued value is discarded; the new one takes its
		// place so the newest progress always survives the window.
		t.Dropped++
	}
	cp := ev
	t.pending = &cp
	return nil
}

// Flush emits the most recent throttled progress event, if any.
func (t *Throttler) Flush(now time.Time) []Event {
	if t.pending == nil {
		return nil
	}
	ev := *t.pending
	t.pending = nil
	t.last = now
	t.Emitted++
	return []Event{ev}
}

// Parser turns CLI stdout lines into events.
type Parser struct {
	mu           sync.Mutex
	th           *Throttler
	seenTerminal bool
	seenStart    bool
}

// NewParser returns a parser with a fresh progress throttler.
func NewParser() *Parser {
	return &Parser{th: NewThrottler()}
}

// Throttler exposes the progress throttler (statistics for tests).
func (p *Parser) Throttler() *Throttler { return p.th }

// TerminalSeen reports whether a result or error event was parsed.
func (p *Parser) TerminalSeen() bool {
	p.mu.Lock()
	defer p.mu.Unlock()
	return p.seenTerminal
}

// Line parses one stdout line and returns the events to forward.
func (p *Parser) Line(line string, now time.Time) []Event {
	p.mu.Lock()
	defer p.mu.Unlock()

	line = strings.TrimRight(line, "\r")
	if strings.TrimSpace(line) == "" {
		return nil
	}

	var ev Event
	if err := json.Unmarshal([]byte(line), &ev); err != nil || ev.Type == "" {
		return []Event{{Type: "log", Level: "raw", Message: line}}
	}
	if ev.Type == "start" {
		p.seenStart = true
	}
	switch ev.Type {
	case "progress":
		if ev.Value < 0 {
			ev.Value = 0
		}
		if ev.Value > 1 {
			ev.Value = 1
		}
		return p.th.Progress(now, ev)
	case "result", "error":
		p.seenTerminal = true
		out := p.th.Flush(now)
		return append(out, ev)
	// Every type the contract names passes through unchanged: letting "input" or
	// "warning" reach the default arm would hand the browser {"type":"log",
	// "level":"raw"} with the JSON re-encoded as text, and the input topology and
	// the warning code - the part a UI can key on - would be unreachable. "abort"
	// is the SIGINT line (exitIfInterrupted in cli_report.cpp); it is not terminal
	// here because the CLI exits with 130 right after it and the manager classifies
	// that exit code, so the event is only a diagnostic.
	case "log", "report", "start", "input", "warning", "abort":
		return []Event{ev}
	default:
		// Unknown event kinds are preserved as raw log lines so the UI can
		// still show diagnostics from a newer CLI.
		return []Event{{Type: "log", Level: "raw", Message: line}}
	}
}

// Flush emits any throttled progress event; call it when stdout closes.
func (p *Parser) Flush(now time.Time) []Event {
	p.mu.Lock()
	defer p.mu.Unlock()
	return p.th.Flush(now)
}
