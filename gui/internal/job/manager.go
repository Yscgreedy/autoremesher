package job

import (
	"bufio"
	"context"
	"errors"
	"fmt"
	"log"
	"os"
	"os/exec"
	"strings"
	"sync"
	"time"
)

// Manager owns the CLI discovery, the temp workspace and at most one running job.
type Manager struct {
	mu      sync.Mutex
	cli     CLIInfo
	ws      *Workspace
	env     []string
	jobs    map[string]*Job
	order   []string // job ids in creation order, used by the retention cap
	current *Job
	clock   func() time.Time
	maxJobs int
	timeout time.Duration
}

// NewManager builds a manager over an existing workspace.
func NewManager(cli CLIInfo, ws *Workspace) *Manager {
	return &Manager{
		cli:     cli,
		ws:      ws,
		jobs:    map[string]*Job{},
		order:   []string{},
		maxJobs: DefaultMaxJobs,
		timeout: DefaultJobTimeout,
		clock:   time.Now,
	}
}

// Workspace exposes the scratch area (uploads, output paths).
func (m *Manager) Workspace() *Workspace { return m.ws }

// CLI returns the current CLI info.
func (m *Manager) CLI() CLIInfo {
	m.mu.Lock()
	defer m.mu.Unlock()
	return m.cli
}

// SetCLI replaces the CLI info (used after a late discovery / in tests).
func (m *Manager) SetCLI(info CLIInfo) {
	m.mu.Lock()
	m.cli = info
	m.mu.Unlock()
}

// Rediscover re-runs discovery, keeping the previously explicit path.
func (m *Manager) Rediscover(explicit string) CLIInfo {
	info := Discover(explicit)
	if info.Found {
		m.SetCLI(info)
	}
	return info
}

// SetEnv overrides the environment for spawned CLI processes (tests).
func (m *Manager) SetEnv(env []string) {
	m.mu.Lock()
	m.env = env
	m.mu.Unlock()
}

// SetTimeout overrides the wall clock budget of one CLI run. A value <= 0
// restores DefaultJobTimeout. main.go wires --job-timeout here.
func (m *Manager) SetTimeout(d time.Duration) {
	m.mu.Lock()
	m.timeout = d
	m.mu.Unlock()
}

// jobTimeout returns the effective per-job budget.
func (m *Manager) jobTimeout() time.Duration {
	m.mu.Lock()
	defer m.mu.Unlock()
	if m.timeout <= 0 {
		return DefaultJobTimeout
	}
	return m.timeout
}

// SetClock overrides time.Now (tests).
func (m *Manager) SetClock(clock func() time.Time) {
	m.mu.Lock()
	m.clock = clock
	m.mu.Unlock()
}

// MaxJobs reports the retention cap.
func (m *Manager) MaxJobs() int {
	m.mu.Lock()
	defer m.mu.Unlock()
	return m.maxJobs
}

// SetMaxJobs changes the retention cap and prunes immediately. A value below 1
// falls back to DefaultMaxJobs. Running jobs are never dropped, so the live
// count can briefly exceed the cap while a run is in flight.
func (m *Manager) SetMaxJobs(n int) {
	if n < 1 {
		n = DefaultMaxJobs
	}
	m.mu.Lock()
	m.maxJobs = n
	victims := m.pruneLocked()
	m.mu.Unlock()
	m.evict(victims)
}

// pruneLocked drops the oldest finished jobs until the retained count fits the
// cap. A job that is still running is never a candidate, and an id whose job is
// already gone is forgotten instead of counted. The caller holds m.mu and must
// run evict on the result after unlocking, because freeing a job touches the
// filesystem.
func (m *Manager) pruneLocked() []*Job {
	var victims []*Job
	limit := m.maxJobs
	if limit < 1 {
		limit = DefaultMaxJobs
	}
	for len(m.order) > limit {
		idx := -1
		for i, id := range m.order {
			j := m.jobs[id]
			if j == nil || !j.isRunning() {
				idx = i
				break
			}
		}
		if idx < 0 {
			return victims // every retained job is still running
		}
		id := m.order[idx]
		m.order = append(m.order[:idx], m.order[idx+1:]...)
		j := m.jobs[id]
		if j == nil {
			continue
		}
		delete(m.jobs, id)
		if m.current == j {
			m.current = nil
		}
		victims = append(victims, j)
	}
	return victims
}

// evict releases the memory an evicted job held and removes its result file
// through the workspace, the same path Close uses. A cleanup failure is logged
// rather than returned: eviction must never fail a request, and RemoveOutput
// already treats an already-gone file as success.
func (m *Manager) evict(victims []*Job) {
	for _, v := range victims {
		v.release()
		if m.ws != nil {
			if err := m.ws.RemoveOutput(v.ID()); err != nil {
				log.Printf("autoremesher-gui: evict job %s: %v", v.ID(), err)
			}
		}
	}
}

// Get returns a job by id.
func (m *Manager) Get(id string) *Job {
	m.mu.Lock()
	defer m.mu.Unlock()
	return m.jobs[id]
}

// Current returns the most recent job, if any.
func (m *Manager) Current() *Job {
	m.mu.Lock()
	defer m.mu.Unlock()
	return m.current
}

// Start validates params, allocates the workspace output and launches the CLI
// in the background. It returns ErrBusy when another job is still running.
func (m *Manager) Start(p Params) (*Job, error) {
	if err := p.Validate(); err != nil {
		return nil, err
	}
	in, ok := m.ws.Get(p["inputId"])
	if !ok {
		return nil, ErrUnknownInput
	}
	m.mu.Lock()
	if m.current != nil && m.current.isRunning() {
		m.mu.Unlock()
		return nil, ErrBusy
	}
	if !m.cli.Found {
		m.mu.Unlock()
		return nil, ErrNoCLI
	}
	id := NewID()
	out := m.ws.OutputPath(id)
	cmdline := append([]string{m.cli.Path}, p.Args(in.Path, out)...)
	j := newJob(id, p, in.Path, out, cmdline, m.clock)
	m.jobs[id] = j
	m.order = append(m.order, id)
	m.current = j
	victims := m.pruneLocked()
	m.mu.Unlock()

	// Freeing a victim touches the filesystem, so it happens outside the lock
	// and before the new job starts producing events.
	m.evict(victims)
	// The CLI reads the input file for the whole run, so the upload is pinned
	// until run returns; otherwise the retention cap could unlink it mid-read.
	m.ws.Pin(in.ID)
	go m.run(j, in.ID)
	return j, nil
}

// stripAutoRemesherEnv removes host AR_* and AUTO_REMESH_* switches so a
// developer's shell environment cannot silently alter GUI runs.
func stripAutoRemesherEnv(env []string) []string {
	out := make([]string, 0, len(env))
	for _, entry := range env {
		key := entry
		if idx := strings.IndexByte(entry, '='); idx >= 0 {
			key = entry[:idx]
		}
		upper := strings.ToUpper(key)
		if strings.HasPrefix(upper, "AR_") || strings.HasPrefix(upper, "AUTO_REMESH_") {
			continue
		}
		out = append(out, entry)
	}
	return out
}

func (m *Manager) envSnapshot() []string {
	m.mu.Lock()
	defer m.mu.Unlock()
	if m.env == nil {
		return stripAutoRemesherEnv(os.Environ())
	}
	return m.env
}

// run executes one job and then settles it. It is the only caller of finish()
// for a launched job, so the terminal state and the cleanup below are decided
// once per job. inputID is pinned for the duration of the run (see Start).
func (m *Manager) run(j *Job, inputID string) {
	defer m.ws.Unpin(inputID)
	state, msg := m.execute(j)
	if state != StateDone {
		// The CLI writes "<out>.obj.tmp" and renames it into place only after a
		// complete write (writeObj in src/cli/cli_mesh_io.cpp). A killed or
		// failed run can leave that sidecar behind; a Done run keeps its result.
		m.discardOutput(j)
	}
	j.finish(state, msg)
}

// discardOutput removes the result and the temp sidecar of a job that did not
// produce a valid result. A failure is logged, not returned: the job is already
// settling, and RemoveOutput already treats missing files as success.
func (m *Manager) discardOutput(j *Job) {
	if m.ws == nil {
		return
	}
	if err := m.ws.RemoveOutput(j.ID()); err != nil {
		log.Printf("autoremesher-gui: discard output %s: %v", j.ID(), err)
	}
}

// execute runs the CLI under the manager's timeout and returns the terminal
// state the evidence supports. Context cancellation is the timeout path: a
// wedged CLI cannot hold the single job slot forever.
func (m *Manager) execute(j *Job) (State, string) {
	budget := m.jobTimeout()
	ctx, cancel := context.WithTimeout(context.Background(), budget)
	defer cancel()

	cmd := exec.CommandContext(ctx, j.command[0], j.command[1:]...)
	cmd.Env = m.envSnapshot()
	setProcAttr(cmd)
	// On timeout the context asks for a kill; killTree reaches the process tree
	// the CLI may have spawned, not just the direct child.
	cmd.Cancel = func() error { return killTree(cmd) }

	stdout, err := cmd.StdoutPipe()
	if err != nil {
		msg := fmt.Sprintf("stdout pipe: %v", err)
		j.publish(Event{Type: "error", Message: msg})
		return StateFailed, msg
	}
	stderr, err := cmd.StderrPipe()
	if err != nil {
		msg := fmt.Sprintf("stderr pipe: %v", err)
		j.publish(Event{Type: "error", Message: msg})
		return StateFailed, msg
	}

	j.setCmd(cmd)
	if err := cmd.Start(); err != nil {
		msg := fmt.Sprintf("failed to start %s: %v", j.command[0], err)
		if ctx.Err() == context.DeadlineExceeded {
			msg = fmt.Sprintf("CLI timed out after %s", budget)
		}
		j.publish(Event{Type: "error", Message: msg})
		return StateFailed, msg
	}
	j.markStarted()
	j.publish(Event{Type: "log", Level: "info", Message: strings.Join(j.command, " ")})

	parser := NewParser()
	var wg sync.WaitGroup
	wg.Add(1)
	go func() {
		defer wg.Done()
		sc := bufio.NewScanner(stderr)
		sc.Buffer(make([]byte, 0, 64*1024), scanBuffer)
		for sc.Scan() {
			line := strings.TrimRight(sc.Text(), "\r")
			if strings.TrimSpace(line) == "" {
				continue
			}
			j.publish(Event{Type: "log", Level: "stderr", Message: line})
		}
	}()

	sc := bufio.NewScanner(stdout)
	sc.Buffer(make([]byte, 0, 64*1024), scanBuffer)
	for sc.Scan() {
		for _, ev := range parser.Line(sc.Text(), j.clock()) {
			j.publish(ev)
		}
		if j.cancelled() {
			break
		}
	}
	scanErr := sc.Err()
	for _, ev := range parser.Flush(j.clock()) {
		j.publish(ev)
	}
	wg.Wait()
	waitErr := cmd.Wait()
	return m.classify(j, ctx, parser, scanErr, waitErr, budget)
}

// classify decides the terminal state from what the CLI actually produced. A
// result wins over a cancel click that raced it: the CLI emits "result" only
// after the write was renamed into place, so discarding it would throw away a
// real output. The remaining order is independent of the cancel interaction (a
// read error on stdout still fails a job that saw a result).
// Cancelled and failed runs are the ones that own the cleanup in run().
func (m *Manager) classify(j *Job, ctx context.Context, parser *Parser, scanErr, waitErr error, budget time.Duration) (State, string) {
	snap := j.Snapshot()
	switch {
	case j.cancelled() && snap.Result == nil:
		j.publish(Event{Type: "log", Level: "warn", Message: "job cancelled by user"})
		return StateCancelled, "cancelled"
	case snap.Result != nil && scanErr == nil:
		return StateDone, ""
	case ctx.Err() == context.DeadlineExceeded:
		msg := fmt.Sprintf("CLI timed out after %s", budget)
		j.publish(Event{Type: "error", Message: msg})
		return StateFailed, msg
	case scanErr != nil:
		msg := fmt.Sprintf("reading CLI stdout: %v", scanErr)
		j.publish(Event{Type: "error", Message: msg})
		return StateFailed, msg
	case waitErr != nil:
		code := -1
		var ee *exec.ExitError
		if errors.As(waitErr, &ee) {
			code = ee.ExitCode()
		}
		msg := fmt.Sprintf("CLI exited with status %d", code)
		if snap.Error != "" {
			msg = snap.Error
		}
		j.publish(Event{Type: "error", Message: msg})
		return StateFailed, msg
	case snap.Error != "":
		return StateFailed, snap.Error
	case !parser.TerminalSeen():
		msg := "CLI stream ended without a result event"
		j.publish(Event{Type: "error", Message: msg})
		return StateFailed, msg
	default:
		return StateFailed, "remeshing failed"
	}
}

// Cancel reports whether a job's cancellation was accepted. accepted is false
// for a terminal job (idempotent no-op) and for a job whose CLI process does
// not exist yet; the HTTP layer maps that to 409.
func (m *Manager) Cancel(id string) (bool, error) {
	j := m.Get(id)
	if j == nil {
		return false, ErrUnknownJob
	}
	return j.Cancel()
}

// Close terminates a running job and removes the workspace.
func (m *Manager) Close() error {
	m.mu.Lock()
	current := m.current
	ws := m.ws
	m.mu.Unlock()
	if current != nil && current.isRunning() {
		_, _ = current.Cancel()
		select {
		case <-current.Done():
		case <-time.After(5 * time.Second):
		}
	}
	if ws != nil {
		return ws.Close()
	}
	return nil
}
