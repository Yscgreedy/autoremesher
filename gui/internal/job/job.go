package job

import (
	"errors"
	"os/exec"
	"sync"
	"time"
)

// State is the lifecycle of one remesh job.
type State string

const (
	StateRunning   State = "running"
	StateDone      State = "done"
	StateFailed    State = "failed"
	StateCancelled State = "cancelled"
)

var (
	ErrBusy         = errors.New("another remesh job is already running")
	ErrUnknownJob   = errors.New("unknown job")
	ErrUnknownInput = errors.New("unknown inputId: upload the model again")
	ErrNoCLI        = errors.New("autoremesher CLI executable not found")
)

const (
	// MaxLogTail is how many events are kept for late/reconnecting browsers.
	MaxLogTail = 2000
	subBuffer  = 512
	scanBuffer = 1 << 20
)

// DefaultJobTimeout is the wall clock budget of one CLI run. The documented
// example result is 12.31 s for 20,000 quads (the JSON-lines example in
// docs/cli-protocol.md), and the targetQuads knob caps a run at 2,000,000
// quads (params.go, knobs table) - 100x that work. Four hours is more than ten
// times a linear extrapolation of the example, so it never touches a healthy
// run; it exists to free the single job slot when the CLI wedges (a deadlock,
// or a process a kill cannot reach), not to police slow machines.
// --job-timeout and Manager.SetTimeout override it.
const DefaultJobTimeout = 4 * time.Hour

// DefaultMaxJobs is how many finished jobs the manager keeps in memory. Every
// retained job also retains up to MaxLogTail events, so an unbounded map is an
// unbounded leak in a long-lived session. --max-jobs overrides it.
const DefaultMaxJobs = 32

// Result mirrors the CLI "result" event.
//
// It is a deliberate subset of the result line (37 keys on a plain run, more when
// optional blocks are on): most of the rest is the input's own numbers repeated
// (topology), the solver's trace (budgetSolve, phases) or metrics nothing on this
// screen renders (quality, morph, flow, uvStats). The blocks at the bottom are the
// ones the GUI shows, and report_coverage_test.go turns red when the CLI grows a
// top-level key that is neither mirrored here nor declared ignored with a reason.
type Result struct {
	Output    string  `json:"output"`
	Seconds   float64 `json:"seconds"`
	Vertices  int     `json:"vertices"`
	Quads     int     `json:"quads"`
	NonQuads  int     `json:"nonQuads"`
	Triangles int     `json:"triangles"`
	// PeakMemoryMb is how much memory the run needed at its worst moment, in MiB.
	// It is omitted rather than shown as 0: a platform that reports no counter
	// sends 0, and "0 MB" would read as a measurement.
	PeakMemoryMb float64 `json:"peakMemoryMb,omitempty"`
	// Deviation is present when the run asked for it (--deviation).
	Deviation *Deviation `json:"deviation,omitempty"`
	// Budget is the budget attribution: what the run asked for, what the solve
	// predicted, what came out, and which side the tolerance judged.
	Budget *Budget `json:"budget,omitempty"`
	// Diagnostics counts the recoveries the run absorbed; zero is the healthy run.
	Diagnostics *Diagnostics `json:"diagnostics,omitempty"`
	// Symmetry is the mirror plane the run used, and whether it was the caller's or
	// an estimate measured on the mesh.
	Symmetry *Symmetry `json:"symmetry,omitempty"`
	// Upsample reports pre-isotropic subdivision stats when --upsample-smooth ran.
	Upsample *Upsample `json:"upsample,omitempty"`
	// Diagnostic is the heatmap layer summary of a --export-diagnostic run: which
	// layers were measured, the window each is coloured through, and the sidecar
	// the viewport fetches when a layer is switched on.
	Diagnostic *Diagnostic `json:"diagnostic,omitempty"`
}

// resultFromEvent projects a parsed result event onto the Result the browser sees.
// It is the only place that mapping happens, so report_coverage_test.go can call it
// with a recorded line and compare the blocks against the same line's JSON.
func resultFromEvent(ev Event) *Result {
	return &Result{
		Output:       ev.Output,
		Seconds:      ev.Seconds,
		Vertices:     ev.Vertices,
		Quads:        ev.Quads,
		NonQuads:     ev.NonQuads,
		Triangles:    ev.Triangles,
		PeakMemoryMb: ev.PeakMemoryMb,
		Deviation:    ev.Deviation,
		Budget:       budgetFromEvent(ev),
		Diagnostics:  ev.Diagnostics,
		Symmetry:     ev.Symmetry,
		Upsample:     ev.Upsample,
		Diagnostic:   ev.Diagnostic,
	}
}

// budgetFromEvent copies the budget block and fills the three numbers the CLI
// reports beside it rather than inside it: predicted, errorPct and tolerancePct are
// in "budgetSolve" (budgetSolveJson in src/cli/cli_report.cpp), so mirroring "budget" alone
// would show a prediction of 0 next to every request. A value the budget block
// carries itself wins; a run that reports neither leaves the zero, which the
// renderer reads as "not reported" and does not print.
func budgetFromEvent(ev Event) *Budget {
	if ev.Budget == nil {
		return nil
	}
	b := *ev.Budget
	if solve := ev.BudgetSolve; solve != nil {
		if b.Predicted == 0 {
			b.Predicted = solve.Predicted
		}
		if b.ErrorPct == 0 {
			b.ErrorPct = solve.ErrorPct
		}
		if b.TolerancePct == 0 {
			b.TolerancePct = solve.TolerancePct
		}
	}
	return &b
}

// Snapshot is a point in time view of a job.
type Snapshot struct {
	ID       string   `json:"id"`
	State    State    `json:"state"`
	Progress float64  `json:"progress"`
	Status   string   `json:"status"`
	Error    string   `json:"error,omitempty"`
	Result   *Result  `json:"result,omitempty"`
	Started  string   `json:"started"`
	Elapsed  float64  `json:"elapsedSeconds"`
	Command  []string `json:"command"`
	Input    string   `json:"input"`
	Output   string   `json:"output"`
}

// Job is a single CLI invocation.
type Job struct {
	mu         sync.Mutex
	id         string
	params     Params
	inputPath  string
	outputPath string
	command    []string
	cmd        *exec.Cmd
	spawned    bool // cmd.Start() returned; cmd.Process is safe to read from here
	state      State
	progress   float64
	status     string
	errMsg     string
	result     *Result
	started    time.Time
	finished   time.Time
	history    []Event
	subs       map[chan Event]struct{}
	cancelling bool // set once Cancel was accepted; the job is being killed
	done       chan struct{}
	clock      func() time.Time
}

func newJob(id string, p Params, inputPath, outputPath string, command []string, clock func() time.Time) *Job {
	return &Job{
		id:         id,
		params:     p,
		inputPath:  inputPath,
		outputPath: outputPath,
		command:    command,
		state:      StateRunning,
		status:     "starting",
		started:    clock(),
		subs:       map[chan Event]struct{}{},
		done:       make(chan struct{}),
		clock:      clock,
	}
}

// ID returns the job identifier.
func (j *Job) ID() string { return j.id }

// OutputPath returns where the CLI writes the remeshed OBJ.
func (j *Job) OutputPath() string { return j.outputPath }

// Done is closed when the job reaches a terminal state.
func (j *Job) Done() <-chan struct{} { return j.done }

// Snapshot reports the current state.
func (j *Job) Snapshot() Snapshot {
	j.mu.Lock()
	defer j.mu.Unlock()
	end := j.finished
	if j.state == StateRunning {
		end = j.clock()
	}
	s := Snapshot{
		ID:       j.id,
		State:    j.state,
		Progress: j.progress,
		Status:   j.status,
		Error:    j.errMsg,
		Result:   j.result,
		Started:  j.started.Format(time.RFC3339Nano),
		Command:  append([]string(nil), j.command...),
		Input:    j.inputPath,
		Output:   j.outputPath,
	}
	if !end.IsZero() {
		s.Elapsed = end.Sub(j.started).Seconds()
	}
	return s
}

// Subscribe replays the retained event tail and then streams live events.
// The returned stop function must always be called.
//
// Ownership: the Job is the only party that closes the returned channel - from
// stop() and from finish(), both while holding j.mu - and publish() sends under
// the same lock. That mutual exclusion is what makes a browser tab that closes
// while a progress event is being published safe: a send can never overlap the
// close performed by stop() or finish(), so "send on closed channel" is
// structurally impossible rather than merely unlikely.
func (j *Job) Subscribe() (<-chan Event, func()) {
	j.mu.Lock()
	defer j.mu.Unlock()
	replay := append([]Event(nil), j.history...)
	ch := make(chan Event, len(replay)+subBuffer)
	for _, ev := range replay {
		ch <- ev
	}
	if j.state != StateRunning {
		close(ch)
		return ch, func() {}
	}
	j.subs[ch] = struct{}{}
	stop := func() {
		j.mu.Lock()
		defer j.mu.Unlock()
		// The membership check keeps the close idempotent: finish() may already
		// have closed every subscriber while clearing the map.
		if _, ok := j.subs[ch]; ok {
			delete(j.subs, ch)
			close(ch)
		}
	}
	return ch, stop
}

func (j *Job) publish(ev Event) {
	if ev.Type == "log" || ev.Type == "progress" || ev.Type == "report" {
		ev.At = j.clock().Format("15:04:05.000")
	}
	j.mu.Lock()
	defer j.mu.Unlock()
	// finish() writes the terminal state exactly once; an event that turns up
	// afterwards (a result line from a CLI that was killed, a late stderr line)
	// must not resurrect the snapshot or reach a subscriber after the end frame.
	if j.state != StateRunning {
		return
	}
	j.history = append(j.history, ev)
	if len(j.history) > MaxLogTail {
		trimmed := make([]Event, MaxLogTail)
		copy(trimmed, j.history[len(j.history)-MaxLogTail:])
		j.history = trimmed
	}
	switch ev.Type {
	case "progress":
		if ev.Value > j.progress {
			j.progress = ev.Value
		}
		if ev.Status != "" {
			j.status = ev.Status
		}
	case "start":
		if ev.Status != "" {
			j.status = ev.Status
		}
	case "result":
		j.progress = 1
		j.status = "done"
		j.result = resultFromEvent(ev)
	case "error":
		j.errMsg = ev.Message
		j.status = "failed"
	}
	// Delivery happens while j.mu is held, so it is serialised with the only
	// two places that close a subscriber channel (stop and finish). The send is
	// non-blocking, so a slow or detached browser loses intermediate events
	// instead of stalling the job. The done arm documents the invariant that
	// nothing is delivered once the job is terminal; in practice finish() has
	// already emptied j.subs by then.
	for ch := range j.subs {
		select {
		case ch <- ev:
		case <-j.done:
		default:
		}
	}
}

// finish moves the job to its terminal state. It is the only writer of state:
// the first call wins and every later call is a no-op, so the state a handler
// observes can never move again, and done plus the subscriber channels are
// closed exactly once, under the same lock publish() holds while sending.
func (j *Job) finish(state State, errMsg string) {
	j.mu.Lock()
	defer j.mu.Unlock()
	if j.state != StateRunning {
		return
	}
	j.state = state
	j.finished = j.clock()
	if errMsg != "" && j.errMsg == "" {
		j.errMsg = errMsg
	}
	if state == StateFailed && j.errMsg == "" {
		j.errMsg = errMsg
	}
	if state == StateCancelled {
		j.errMsg = "cancelled"
		j.status = "cancelled"
	}
	if state == StateFailed && j.status == "running" {
		j.status = "failed"
	}
	close(j.done)
	for ch := range j.subs {
		close(ch)
	}
	j.subs = map[chan Event]struct{}{}
}

func (j *Job) isRunning() bool {
	j.mu.Lock()
	defer j.mu.Unlock()
	return j.state == StateRunning
}

// Cancel kills the process tree and reports whether the cancellation was
// accepted. accepted is false when there is no process to kill: the job is
// already terminal, or Manager.Start accepted the job but its goroutine has not
// spawned the CLI yet. The HTTP layer turns false into 409, so a browser click
// is never silently swallowed as a success for a job it did not touch.
func (j *Job) Cancel() (accepted bool, err error) {
	j.mu.Lock()
	if j.state != StateRunning {
		j.mu.Unlock()
		return false, nil
	}
	if j.cancelling {
		// A second click (or Esc twice) is the same cancellation.
		j.mu.Unlock()
		return true, nil
	}
	cmd := j.cmd
	if cmd == nil || !j.spawned {
		// Nothing has been spawned yet: the caller retries instead of being
		// told a cancel happened that did not. Reading cmd.Process here would
		// race cmd.Start() writing it, which is exactly what -race reported on
		// the naive check; j.spawned is the synchronised answer.
		j.mu.Unlock()
		return false, nil
	}
	j.cancelling = true
	j.status = "cancelling"
	j.mu.Unlock()

	if err := killTree(cmd); err != nil {
		// The CLI may have exited between the state check and the kill; the
		// runner then owns the terminal state and this is not a failure.
		if !j.isRunning() {
			return true, nil
		}
		return true, err
	}
	return true, nil
}

func (j *Job) cancelled() bool {
	j.mu.Lock()
	defer j.mu.Unlock()
	return j.cancelling
}

func (j *Job) setCmd(cmd *exec.Cmd) {
	j.mu.Lock()
	j.cmd = cmd
	j.mu.Unlock()
}

// markStarted publishes the fact that cmd.Start() returned successfully. Cancel
// must not read cmd.Process before this: the command object is shared with the
// starting goroutine, which is still writing that field.
func (j *Job) markStarted() {
	j.mu.Lock()
	j.spawned = true
	j.mu.Unlock()
}

// release drops the retained event history of a job that left the manager. It
// is the memory half of eviction: the Job object can still be read by a handler
// that holds it, but it no longer pins up to MaxLogTail events.
func (j *Job) release() {
	j.mu.Lock()
	j.history = nil
	j.subs = map[chan Event]struct{}{}
	j.mu.Unlock()
}
