package job

import (
	"context"
	"errors"
	"os"
	"strings"
	"sync"
	"testing"
	"time"

	"autoremesher-gui/internal/testutil"
)

const tinyOBJ = `# cube
v -0.5 -0.5 -0.5
v 0.5 -0.5 -0.5
v 0.5 0.5 -0.5
v -0.5 0.5 -0.5
v -0.5 -0.5 0.5
v 0.5 -0.5 0.5
v 0.5 0.5 0.5
v -0.5 0.5 0.5
f 1 4 3 2
f 5 6 7 8
f 1 2 6 5
f 2 3 7 6
f 3 4 8 7
f 4 1 5 8
`

func newTestManager(t *testing.T, env []string) (*Manager, *Workspace) {
	t.Helper()
	bin := testutil.BuildFakeCLI(t)
	ws, err := NewWorkspace()
	if err != nil {
		t.Fatalf("workspace: %v", err)
	}
	t.Cleanup(func() { _ = ws.Close() })
	m := NewManager(CLIInfo{Path: bin, Found: true, Source: "test"}, ws)
	if env != nil {
		m.SetEnv(env)
	}
	t.Cleanup(func() { _ = m.Close() })
	return m, ws
}

func baseParams(inputID string) Params {
	p := DefaultParams()
	p["inputId"] = inputID
	p["targetQuads"] = "400"
	return p
}

// cancelAccepted retries Cancel until the job has spawned its CLI. A click that
// arrives before the goroutine reaches cmd.Start is answered accepted=false
// (HTTP 409) by design; the browser retries the same way (app.js requestCancel).
func cancelAccepted(t *testing.T, j *Job) {
	t.Helper()
	deadline := time.Now().Add(10 * time.Second)
	for {
		accepted, err := j.Cancel()
		if err != nil {
			t.Fatalf("cancel %s: %v", j.ID(), err)
		}
		if accepted {
			return
		}
		if time.Now().After(deadline) {
			t.Fatalf("cancel of %s was never accepted", j.ID())
		}
		time.Sleep(5 * time.Millisecond)
	}
}

func waitDone(t *testing.T, j *Job, timeout time.Duration) {
	t.Helper()
	select {
	case <-j.Done():
	case <-time.After(timeout):
		t.Fatalf("job %s did not finish in %s", j.ID(), timeout)
	}
}

func collect(t *testing.T, j *Job, timeout time.Duration) []Event {
	t.Helper()
	ch, stop := j.Subscribe()
	defer stop()
	deadline := time.NewTimer(timeout)
	defer deadline.Stop()
	var out []Event
	for {
		select {
		case ev, ok := <-ch:
			if !ok {
				return out
			}
			out = append(out, ev)
		case <-deadline.C:
			t.Fatalf("timed out after %s waiting for job %s (%d events)", timeout, j.ID(), len(out))
			return out
		}
	}
}

func TestManagerHappyPath(t *testing.T) {
	m, ws := newTestManager(t, nil)
	in, err := ws.Save("cube.obj", strings.NewReader(tinyOBJ))
	if err != nil {
		t.Fatalf("save: %v", err)
	}
	if in.Vertices != 8 || in.Triangles != 12 {
		t.Fatalf("OBJ header counts: got %d verts / %d tris, want 8 / 12", in.Vertices, in.Triangles)
	}

	j, err := m.Start(baseParams(in.ID))
	if err != nil {
		t.Fatalf("start: %v", err)
	}
	events := collect(t, j, 60*time.Second)

	var sawProgress, sawResult bool
	for _, ev := range events {
		switch ev.Type {
		case "progress":
			sawProgress = true
		case "result":
			sawResult = true
			if ev.Quads == 0 {
				t.Fatalf("result has no quads: %+v", ev)
			}
		}
	}
	if !sawProgress {
		t.Fatal("no progress events forwarded")
	}
	if !sawResult {
		t.Fatalf("no result event; events: %+v", events)
	}

	snap := j.Snapshot()
	if snap.State != StateDone {
		t.Fatalf("state = %s (%s), want done", snap.State, snap.Error)
	}
	if snap.Result == nil || snap.Result.Quads == 0 {
		t.Fatalf("snapshot result missing: %+v", snap.Result)
	}
	if snap.Result.Deviation == nil || snap.Result.Deviation.Samples == 0 {
		t.Fatalf("snapshot deviation missing: %+v", snap.Result.Deviation)
	}
	if snap.Progress != 1 {
		t.Fatalf("progress = %v, want 1", snap.Progress)
	}
	if _, err := os.Stat(j.OutputPath()); err != nil {
		t.Fatalf("output file missing: %v", err)
	}
	if len(snap.Command) < 3 || snap.Command[1] != "--input" {
		t.Fatalf("unexpected CLI argv: %v", snap.Command)
	}
}

func TestManagerSecondJobRejectedAndCancelled(t *testing.T) {
	env := append(os.Environ(), "FAKE_DELAY_MS=180")
	m, ws := newTestManager(t, env)
	in, err := ws.Save("cube.obj", strings.NewReader(tinyOBJ))
	if err != nil {
		t.Fatalf("save: %v", err)
	}
	params := baseParams(in.ID)
	j1, err := m.Start(params)
	if err != nil {
		t.Fatalf("first start: %v", err)
	}
	if _, err := m.Start(params); !errors.Is(err, ErrBusy) {
		t.Fatalf("second start error = %v, want ErrBusy", err)
	}
	time.Sleep(120 * time.Millisecond)
	cancelAccepted(t, j1)
	waitDone(t, j1, 30*time.Second)
	snap := j1.Snapshot()
	if snap.State != StateCancelled {
		t.Fatalf("state = %s, want cancelled", snap.State)
	}

	// A new job must be accepted once the previous one finished.
	j2, err := m.Start(params)
	if err != nil {
		t.Fatalf("start after cancel: %v", err)
	}
	cancelAccepted(t, j2)
	waitDone(t, j2, 30*time.Second)
}

func TestManagerErrorPath(t *testing.T) {
	env := append(os.Environ(), "FAKE_MODE=error")
	m, ws := newTestManager(t, env)
	in, err := ws.Save("cube.obj", strings.NewReader(tinyOBJ))
	if err != nil {
		t.Fatalf("save: %v", err)
	}
	j, err := m.Start(baseParams(in.ID))
	if err != nil {
		t.Fatalf("start: %v", err)
	}
	events := collect(t, j, 60*time.Second)
	var sawError bool
	for _, ev := range events {
		if ev.Type == "error" {
			sawError = true
		}
	}
	if !sawError {
		t.Fatalf("expected an error event, got %+v", events)
	}
	if snap := j.Snapshot(); snap.State != StateFailed {
		t.Fatalf("state = %s, want failed", snap.State)
	}
}

func TestManagerUnknownInput(t *testing.T) {
	m, _ := newTestManager(t, nil)
	if _, err := m.Start(baseParams("does-not-exist")); !errors.Is(err, ErrUnknownInput) {
		t.Fatalf("err = %v, want ErrUnknownInput", err)
	}
}

func TestParamsValidate(t *testing.T) {
	cases := []struct {
		name string
		mut  func(*Params)
		ok   bool
	}{
		{"default", func(p *Params) {}, true},
		{"target too small", func(p *Params) { (*p)["targetQuads"] = "99" }, false},
		{"target too large", func(p *Params) { (*p)["targetQuads"] = "2000001" }, false},
		{"target at max", func(p *Params) { (*p)["targetQuads"] = "2000000" }, true},
		{"adaptivity high", func(p *Params) { (*p)["adaptivity"] = "1.01" }, false},
		{"anisotropy low", func(p *Params) { (*p)["anisotropy"] = "-0.1" }, false},
		{"sharp edge high", func(p *Params) { (*p)["sharpEdge"] = "181" }, false},
		{"smooth normal ok", func(p *Params) { (*p)["smoothNormal"] = "180" }, true},
		{"threads high", func(p *Params) { (*p)["threads"] = "257" }, false},
		{"threads ok", func(p *Params) { (*p)["threads"] = "256" }, true},
		{"keep fraction high", func(p *Params) { (*p)["keepIslandFraction"] = "2" }, false},
		{"edge scaling low", func(p *Params) { (*p)["edgeScaling"] = "0" }, false},
		{"bad model type", func(p *Params) { (*p)["modelType"] = "voxel" }, false},
		{"missing input", func(p *Params) { (*p)["inputId"] = "" }, false},
	}
	for _, c := range cases {
		t.Run(c.name, func(t *testing.T) {
			p := baseParams("in")
			c.mut(&p)
			err := p.Validate()
			if c.ok && err != nil {
				t.Fatalf("unexpected error: %v", err)
			}
			if !c.ok && err == nil {
				t.Fatal("expected a validation error")
			}
		})
	}
}

func TestParamsArgs(t *testing.T) {
	p := DefaultParams()
	p["localRemesh"] = "true"
	p["weldPatches"] = "true"
	p["modelType"] = ModelHardSurface
	p["threads"] = "8"
	joined := strings.Join(p.Args("/in/a.obj", "/out/a.obj"), " ")
	for _, want := range []string{
		"--json", "--log-level debug",
		"--input /in/a.obj", "--output /out/a.obj",
		"--target-quads 20000",
		"--adaptivity 0.5",
		"--sharp-edge 60",
		"--threads 8",
		"--preset hard-surface",
		"--local-remesh", "--weld-patches", "--deviation",
	} {
		if !strings.Contains(joined, want) {
			t.Fatalf("argv missing %q: %s", want, joined)
		}
	}
	if strings.Contains(joined, "--legacy-holes") {
		t.Fatalf("legacy holes should only be passed when enabled: %s", joined)
	}
}

func TestDecodeParamsAppliesDefaults(t *testing.T) {
	p, err := DecodeParams(strings.NewReader(`{"inputId":"abc","targetQuads":1000}`))
	if err != nil {
		t.Fatalf("decode: %v", err)
	}
	if p["targetQuads"] != "1000" || p["adaptivity"] != "0.5" || p["sharpEdge"] != "60" ||
		p["modelType"] != ModelOrganic || p["edgeScaling"] != "1" {
		t.Fatalf("defaults not applied: %+v", p)
	}
	// numeric strings from an HTML input are accepted too
	p2, err := DecodeParams(strings.NewReader(`{"inputId":"abc","adaptivity":"0.25","threads":"4","localRemesh":"true"}`))
	if err != nil {
		t.Fatalf("decode strings: %v", err)
	}
	if p2["adaptivity"] != "0.25" || p2["threads"] != "4" || p2["localRemesh"] != "true" {
		t.Fatalf("string coercion failed: %+v", p2)
	}
}

// runOneJob starts one job and waits until it reaches a terminal state.
func runOneJob(t *testing.T, m *Manager, inputID string) *Job {
	t.Helper()
	j, err := m.Start(baseParams(inputID))
	if err != nil {
		t.Fatalf("start: %v", err)
	}
	select {
	case <-j.Done():
	case <-time.After(60 * time.Second):
		t.Fatalf("job %s did not finish", j.ID())
	}
	if snap := j.Snapshot(); snap.State != StateDone {
		t.Fatalf("job %s state = %s (%s), want done", j.ID(), snap.State, snap.Error)
	}
	return j
}

func retainedJobs(m *Manager) int {
	m.mu.Lock()
	defer m.mu.Unlock()
	return len(m.jobs)
}

func retainedEvents(j *Job) int {
	j.mu.Lock()
	defer j.mu.Unlock()
	return len(j.history)
}

func TestManagerRetentionCap(t *testing.T) {
	m, ws := newTestManager(t, nil)
	in, err := ws.Save("cube.obj", strings.NewReader(tinyOBJ))
	if err != nil {
		t.Fatalf("save: %v", err)
	}
	if got := m.MaxJobs(); got != DefaultMaxJobs {
		t.Fatalf("default cap = %d, want %d", got, DefaultMaxJobs)
	}
	m.SetMaxJobs(2)

	var jobs []*Job
	for i := 0; i < 3; i++ {
		jobs = append(jobs, runOneJob(t, m, in.ID))
	}

	if got := retainedJobs(m); got != 2 {
		t.Fatalf("retained %d jobs, want 2", got)
	}
	if m.Get(jobs[0].ID()) != nil {
		t.Fatal("the oldest finished job should have been evicted")
	}
	for _, keep := range jobs[1:] {
		if m.Get(keep.ID()) == nil {
			t.Fatalf("job %s was evicted but should have been kept", keep.ID())
		}
	}

	// Eviction must release both halves of the memory: the retained events and
	// the result file inside the workspace.
	if n := retainedEvents(jobs[0]); n != 0 {
		t.Fatalf("evicted job still retains %d events", n)
	}
	if _, err := os.Stat(jobs[0].OutputPath()); !os.IsNotExist(err) {
		t.Fatalf("evicted job left its output behind (stat err = %v)", err)
	}
	if _, err := os.Stat(jobs[2].OutputPath()); err != nil {
		t.Fatalf("surviving job lost its output: %v", err)
	}
}

func TestManagerNeverEvictsRunningJob(t *testing.T) {
	env := append(os.Environ(), "FAKE_DELAY_MS=400")
	m, ws := newTestManager(t, env)
	in, err := ws.Save("cube.obj", strings.NewReader(tinyOBJ))
	if err != nil {
		t.Fatalf("save: %v", err)
	}
	m.SetMaxJobs(1)

	finished := runOneJob(t, m, in.ID)
	running, err := m.Start(baseParams(in.ID))
	if err != nil {
		t.Fatalf("start: %v", err)
	}
	// The cap is exceeded by exactly one job, and the only candidate is the
	// finished one.
	if m.Get(finished.ID()) != nil {
		t.Fatal("the finished job should have been evicted to make room")
	}
	if m.Get(running.ID()) == nil {
		t.Fatal("the running job must never be evicted")
	}

	cancelAccepted(t, running)
	waitDone(t, running, 30*time.Second)
}

func TestPruneLockedKeepsRunningJobs(t *testing.T) {
	m := &Manager{
		jobs:    map[string]*Job{},
		maxJobs: 1,
		clock:   time.Now,
	}
	p := DefaultParams()
	for _, id := range []string{"a", "b", "c"} {
		m.jobs[id] = newJob(id, p, "/in.obj", "/out.obj", []string{"autoremesher"}, time.Now)
		m.order = append(m.order, id)
	}

	if victims := m.pruneLocked(); len(victims) != 0 {
		t.Fatalf("evicted %d running jobs, want 0", len(victims))
	}
	if len(m.jobs) != 3 || len(m.order) != 3 {
		t.Fatalf("running jobs were dropped: jobs=%d order=%d", len(m.jobs), len(m.order))
	}

	// A finished job becomes a candidate; an id whose job is already gone is
	// forgotten instead of counting against the cap forever.
	m.jobs["b"].finish(StateDone, "")
	m.order = append([]string{"stale"}, m.order...)
	victims := m.pruneLocked()
	if len(victims) != 1 || victims[0].ID() != "b" {
		t.Fatalf("victims = %v, want exactly b", victims)
	}
	if _, ok := m.jobs["b"]; ok {
		t.Fatal("job b should have been deleted from the map")
	}
	if len(m.order) != 2 {
		t.Fatalf("order = %v, want the two running jobs", m.order)
	}
	for _, id := range m.order {
		if id == "stale" {
			t.Fatal("stale id was not forgotten")
		}
	}
}

// TestStopWhilePublishing reproduces the browser-closes-the-tab crash: a
// subscriber is removed (stop) and the job is settled (finish) while publish is
// sending on the same channel. Before the fix publish sent outside j.mu, so the
// close performed by stop and the send could overlap and the job goroutine
// panicked with "send on closed channel", taking the whole GUI process with it.
// Two hundred rounds here, multiplied by -count=200 in the acceptance command.
func TestStopWhilePublishing(t *testing.T) {
	for i := 0; i < 200; i++ {
		j := newJob("race", DefaultParams(), "/in.obj", "/out.obj", []string{"autoremesher"}, time.Now)
		ch, stop := j.Subscribe()
		var wg sync.WaitGroup
		wg.Add(4)
		go func() {
			defer wg.Done()
			for k := 0; k < 8; k++ {
				j.publish(Event{Type: "progress", Value: float64(k) / 8, Status: "quad extraction"})
			}
		}()
		go func() { defer wg.Done(); stop() }()
		go func() { defer wg.Done(); j.finish(StateDone, "") }()
		go func() {
			defer wg.Done()
			for range ch {
			}
		}()
		wg.Wait()
		if got := j.Snapshot().State; got != StateDone {
			t.Fatalf("round %d: state = %s, want done", i, got)
		}
	}
}

// TestCancelBeforeCmdStart pins the 409 case: Manager.Start accepts the job and
// launches its goroutine, but until cmd.Start has run there is no process to
// kill. Cancel must say so (accepted=false) instead of silently succeeding on a
// job it never touched, and it must not move the job's state either.
func TestCancelBeforeCmdStart(t *testing.T) {
	j := newJob("pending", DefaultParams(), "/in.obj", "/out.obj", []string{"autoremesher"}, time.Now)
	accepted, err := j.Cancel()
	if err != nil {
		t.Fatalf("cancel: %v", err)
	}
	if accepted {
		t.Fatal("cancel before the CLI process exists must not be accepted")
	}
	if got := j.Snapshot().State; got != StateRunning {
		t.Fatalf("state = %s, want running (a refused cancel must not move the job)", got)
	}

	// The same call stays a benign no-op once the job is terminal.
	j.finish(StateDone, "")
	if accepted, err := j.Cancel(); accepted || err != nil {
		t.Fatalf("cancel after done = (%v, %v), want (false, nil)", accepted, err)
	}
}

// TestTerminalStateOnce pins the single-writer rule: finish writes the state
// once, later finishes and late events change nothing, Done is closed exactly
// once and the subscriber sees exactly one terminal event.
func TestTerminalStateOnce(t *testing.T) {
	j := newJob("terminal", DefaultParams(), "/in.obj", "/out.obj", []string{"autoremesher"}, time.Now)
	ch, stop := j.Subscribe()
	defer stop()

	j.publish(Event{Type: "progress", Value: 0.4, Status: "quad extraction"})
	j.publish(Event{Type: "result", Output: "out.obj", Seconds: 1.5, Vertices: 4, Quads: 1})
	j.finish(StateDone, "")

	// Everything below must be ignored: a terminal state is immutable.
	j.finish(StateFailed, "late failure")
	j.finish(StateCancelled, "late cancel")
	j.publish(Event{Type: "error", Message: "late error"})
	j.publish(Event{Type: "result", Output: "late.obj", Quads: 99})

	snap := j.Snapshot()
	if snap.State != StateDone {
		t.Fatalf("state = %s, want done", snap.State)
	}
	if snap.Error != "" {
		t.Fatalf("error = %q, want empty", snap.Error)
	}
	if snap.Result == nil || snap.Result.Output != "out.obj" || snap.Result.Quads != 1 {
		t.Fatalf("result was overwritten: %+v", snap.Result)
	}
	if snap.Progress != 1 {
		t.Fatalf("progress = %v, want 1", snap.Progress)
	}
	select {
	case <-j.Done():
	default:
		t.Fatal("Done() is not closed after a terminal state")
	}

	var terminals int
	var types []string
	for ev := range ch {
		types = append(types, ev.Type)
		if ev.Terminal() {
			terminals++
		}
	}
	if terminals != 1 {
		t.Fatalf("subscriber saw %d terminal events (%v), want exactly 1", terminals, types)
	}
	if len(types) != 2 || types[0] != "progress" || types[1] != "result" {
		t.Fatalf("event order = %v, want [progress result]", types)
	}
}

// TestResultWinsOverLateCancel is the regression for the sticky "cancelling"
// flag: a cancel that arrives after the CLI already emitted its result must not
// classify the job as cancelled and throw a real output away.
func TestResultWinsOverLateCancel(t *testing.T) {
	j := newJob("race-result", DefaultParams(), "/in.obj", "/out.obj", []string{"autoremesher"}, time.Now)
	j.publish(Event{Type: "result", Output: "out.obj", Quads: 8})
	j.mu.Lock()
	j.cancelling = true
	j.mu.Unlock()

	m := &Manager{}
	state, msg := m.classify(j, context.Background(), NewParser(), nil, errors.New("exit status 1"), time.Second)
	if state != StateDone || msg != "" {
		t.Fatalf("classify = (%s, %q), want (done, no error)", state, msg)
	}

	// Without a result the same flags still classify as cancelled.
	k := newJob("race-cancel", DefaultParams(), "/in.obj", "/out.obj", []string{"autoremesher"}, time.Now)
	k.mu.Lock()
	k.cancelling = true
	k.mu.Unlock()
	if state, _ := m.classify(k, context.Background(), NewParser(), nil, errors.New("killed"), time.Second); state != StateCancelled {
		t.Fatalf("state = %s, want cancelled", state)
	}
}

// TestJobTimeout proves the timeout frees the single job slot: a CLI that never
// returns is killed by the context and reported as failed with a timeout.
func TestJobTimeout(t *testing.T) {
	env := append(os.Environ(), "FAKE_MODE=hang")
	m, ws := newTestManager(t, env)
	m.SetTimeout(300 * time.Millisecond)
	in, err := ws.Save("cube.obj", strings.NewReader(tinyOBJ))
	if err != nil {
		t.Fatalf("save: %v", err)
	}
	j, err := m.Start(baseParams(in.ID))
	if err != nil {
		t.Fatalf("start: %v", err)
	}
	waitDone(t, j, 30*time.Second)
	snap := j.Snapshot()
	if snap.State != StateFailed {
		t.Fatalf("state = %s, want failed", snap.State)
	}
	if !strings.Contains(snap.Error, "timed out") {
		t.Fatalf("error = %q, want a timeout message", snap.Error)
	}
}

// TestCancelRemovesTempSidecar covers the leaked file: the CLI writes
// "<out>.obj.tmp" and renames it only on success, so a killed run used to leave
// one temp file behind per cancellation.
func TestCancelRemovesTempSidecar(t *testing.T) {
	env := append(os.Environ(), "FAKE_DELAY_MS=2000")
	m, ws := newTestManager(t, env)
	in, err := ws.Save("cube.obj", strings.NewReader(tinyOBJ))
	if err != nil {
		t.Fatalf("save: %v", err)
	}
	j, err := m.Start(baseParams(in.ID))
	if err != nil {
		t.Fatalf("start: %v", err)
	}
	if err := os.WriteFile(ws.TempPath(j.ID()), []byte("partial write"), 0o644); err != nil {
		t.Fatalf("seed temp sidecar: %v", err)
	}
	cancelAccepted(t, j)
	waitDone(t, j, 30*time.Second)
	if snap := j.Snapshot(); snap.State != StateCancelled {
		t.Fatalf("state = %s (%s), want cancelled", snap.State, snap.Error)
	}
	if _, err := os.Stat(ws.TempPath(j.ID())); !os.IsNotExist(err) {
		t.Fatalf("temp sidecar survived cancellation (stat err = %v)", err)
	}
	if _, err := os.Stat(j.OutputPath()); !os.IsNotExist(err) {
		t.Fatalf("cancelled job left a result behind (stat err = %v)", err)
	}
}

func TestStripAutoRemesherEnv(t *testing.T) {
	in := []string{
		"PATH=/usr/bin",
		"AR_LEGACY_EXTRACT=1",
		"ar_bake_texel_budget=100",
		"AUTO_REMESH_PROFILE=1",
		"FAKE_MODE=ok",
	}
	got := stripAutoRemesherEnv(in)
	want := []string{"PATH=/usr/bin", "FAKE_MODE=ok"}
	if len(got) != len(want) {
		t.Fatalf("stripAutoRemesherEnv() = %v, want %v", got, want)
	}
	for i := range want {
		if got[i] != want[i] {
			t.Fatalf("stripAutoRemesherEnv()[%d] = %q, want %q", i, got[i], want[i])
		}
	}
}
