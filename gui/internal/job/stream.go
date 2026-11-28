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
// (src/cli/cli_report.cpp:74) and "log", which is synthetic: stderr lines and
// lines the parser cannot attribute become {"type":"log"} events here.
type Event struct {
	Type        string     `json:"type"`
	Value       float64    `json:"value,omitempty"`
	Status      string     `json:"status,omitempty"`
	Level       string     `json:"level,omitempty"`
	Message     string     `json:"message,omitempty"`
	Lines       []string   `json:"lines,omitempty"`
	Output      string     `json:"output,omitempty"`
	Seconds     float64    `json:"seconds,omitempty"`
	Vertices    int        `json:"vertices,omitempty"`
	Quads       int        `json:"quads,omitempty"`
	NonQuads    int        `json:"nonQuads,omitempty"`
	Triangles   int        `json:"triangles,omitempty"`
	Version     string     `json:"version,omitempty"`
	Input       string     `json:"input,omitempty"`
	TargetQuads int        `json:"targetQuads,omitempty"`
	Deviation   *Deviation `json:"deviation,omitempty"`
	// Topology is the "input" event's block: what the mesh looked like before
	// any work was spent on it (src/cli/main.cpp:299).
	Topology *Topology `json:"topology,omitempty"`
	// Code is the machine-readable half of a "warning" event: the UI keys its
	// wording off this, never off the prose in Message.
	Code string `json:"code,omitempty"`
	// Suggestion is the switch that fixes the warning, when the CLI has one
	// (src/cli/cli_report.cpp:190-203).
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
	// Every type the contract names passes through unchanged. "input" and
	// "warning" used to fall into the default arm below, so the browser received
	// them as {"type":"log","level":"raw"} with the JSON re-encoded as text: the
	// input topology and the warning code - the part a UI can key on - were
	// unreachable. "abort" is the SIGINT line (cli_report.cpp:74); it is not
	// terminal here because the CLI exits with 130 right after it and the manager
	// classifies that exit code, so the event is only a diagnostic.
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
