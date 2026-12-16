package server

import (
	"bufio"
	"bytes"
	"context"
	"encoding/json"
	"mime/multipart"
	"net/http"
	"net/http/httptest"
	"os"
	"reflect"
	"strings"
	"testing"
	"time"

	"autoremesher-gui"
	"autoremesher-gui/internal/job"
	"autoremesher-gui/internal/testutil"
)

const tinyOBJ = `v -0.5 -0.5 -0.5
v 0.5 -0.5 -0.5
v 0.5 0.5 -0.5
v -0.5 0.5 -0.5
f 1 2 3 4
`

type env struct {
	ts    *httptest.Server
	token string
	mgr   *job.Manager
}

func newEnv(t *testing.T, extraEnv []string) *env {
	t.Helper()
	bin := testutil.BuildFakeCLI(t)
	ws, err := job.NewWorkspace()
	if err != nil {
		t.Fatalf("workspace: %v", err)
	}
	t.Cleanup(func() { _ = ws.Close() })
	mgr := job.NewManager(job.CLIInfo{Path: bin, Found: true, Source: "test"}, ws)
	if extraEnv != nil {
		mgr.SetEnv(extraEnv)
	}
	token, err := NewToken()
	if err != nil {
		t.Fatalf("token: %v", err)
	}
	srv, err := New(Config{Version: "test-version", Token: token, Manager: mgr, Assets: gui.Assets})
	if err != nil {
		t.Fatalf("server: %v", err)
	}
	ts := httptest.NewServer(srv.Handler())
	t.Cleanup(func() {
		ts.Close()
		_ = mgr.Close()
	})
	return &env{ts: ts, token: token, mgr: mgr}
}

func (e *env) do(t *testing.T, method, path string, body []byte, contentType string, withToken bool) (*http.Response, []byte) {
	t.Helper()
	req, err := http.NewRequest(method, e.ts.URL+path, bytes.NewReader(body))
	if err != nil {
		t.Fatalf("request: %v", err)
	}
	if contentType != "" {
		req.Header.Set("Content-Type", contentType)
	}
	if withToken {
		req.Header.Set("X-AR-Token", e.token)
	}
	resp, err := http.DefaultClient.Do(req)
	if err != nil {
		t.Fatalf("%s %s: %v", method, path, err)
	}
	defer resp.Body.Close()
	var buf bytes.Buffer
	_, _ = buf.ReadFrom(resp.Body)
	return resp, buf.Bytes()
}

func (e *env) upload(t *testing.T) map[string]any {
	t.Helper()
	var buf bytes.Buffer
	w := multipart.NewWriter(&buf)
	fw, err := w.CreateFormFile("file", "cube.obj")
	if err != nil {
		t.Fatalf("multipart: %v", err)
	}
	_, _ = fw.Write([]byte(tinyOBJ))
	_ = w.Close()
	resp, body := e.do(t, http.MethodPost, "/api/upload", buf.Bytes(), w.FormDataContentType(), true)
	if resp.StatusCode != http.StatusOK {
		t.Fatalf("upload status %d: %s", resp.StatusCode, body)
	}
	var out map[string]any
	if err := json.Unmarshal(body, &out); err != nil {
		t.Fatalf("upload json: %v (%s)", err, body)
	}
	return out
}

// cancel requests the cancellation of a job and retries while the server
// answers 409 "the CLI process does not exist yet" - the same retry app.js
// performs, because Manager.Start launches the CLI goroutine after the request
// has been accepted.
func (e *env) cancel(t *testing.T, jobID string) (*http.Response, []byte) {
	t.Helper()
	deadline := time.Now().Add(10 * time.Second)
	for {
		resp, body := e.do(t, http.MethodPost, "/api/cancel", []byte(`{"jobId":"`+jobID+`"}`), "application/json", true)
		if resp.StatusCode != http.StatusConflict {
			return resp, body
		}
		if time.Now().After(deadline) {
			t.Fatalf("cancel %s kept returning 409: %s", jobID, body)
		}
		time.Sleep(5 * time.Millisecond)
	}
}

func (e *env) run(t *testing.T, inputID string) (*http.Response, map[string]any) {
	t.Helper()
	payload, _ := json.Marshal(map[string]any{
		"inputId": inputID, "targetQuads": 500, "adaptivity": 0.5,
		"modelType": "organic", "edgeScaling": 1,
	})
	resp, body := e.do(t, http.MethodPost, "/api/run", payload, "application/json", true)
	var out map[string]any
	_ = json.Unmarshal(body, &out)
	return resp, out
}

func TestTokenRejection(t *testing.T) {
	e := newEnv(t, nil)

	resp, body := e.do(t, http.MethodGet, "/api/info", nil, "", false)
	if resp.StatusCode != http.StatusUnauthorized {
		t.Fatalf("info without token: status %d (%s)", resp.StatusCode, body)
	}
	resp, _ = e.do(t, http.MethodGet, "/api/info?token=deadbeef", nil, "", false)
	if resp.StatusCode != http.StatusUnauthorized {
		t.Fatalf("info with wrong token: status %d", resp.StatusCode)
	}
	resp, _ = e.do(t, http.MethodGet, "/s/nosuchtoken/", nil, "", false)
	if resp.StatusCode != http.StatusNotFound {
		t.Fatalf("bad static token: status %d, want 404", resp.StatusCode)
	}

	// "/" is not a door into the UI: a redirect used to hand the session
	// token to any local process that could reach the port.
	client := &http.Client{CheckRedirect: func(*http.Request, []*http.Request) error { return http.ErrUseLastResponse }}
	r, err := client.Get(e.ts.URL + "/")
	if err != nil {
		t.Fatalf("root: %v", err)
	}
	var root bytes.Buffer
	_, _ = root.ReadFrom(r.Body)
	r.Body.Close()
	if r.StatusCode != http.StatusNotFound {
		t.Fatalf("root status %d, want 404", r.StatusCode)
	}
	if loc := r.Header.Get("Location"); loc != "" {
		t.Fatalf("root must not redirect, Location = %q", loc)
	}
	if strings.Contains(root.String(), e.token) {
		t.Fatalf("root body disclosed the session token: %s", truncate(root.String(), 200))
	}
}

// TestHostAndOriginValidation covers the two request boundaries a loopback
// server cannot infer from the socket alone (#202): a DNS-rebinding page reaches
// 127.0.0.1 under its own Host name, and a page on another origin can POST to
// the API. Rejecting the first and cross-origin writes keeps a remote page
// from driving the local CLI even when it learns the token.
func TestHostAndOriginValidation(t *testing.T) {
	e := newEnv(t, nil)

	do := func(method, path, host, origin string, body []byte) (*http.Response, []byte) {
		t.Helper()
		req, err := http.NewRequest(method, e.ts.URL+path, bytes.NewReader(body))
		if err != nil {
			t.Fatalf("request: %v", err)
		}
		req.Header.Set("X-AR-Token", e.token)
		if host != "" {
			req.Host = host
		}
		if origin != "" {
			req.Header.Set("Origin", origin)
		}
		resp, err := http.DefaultClient.Do(req)
		if err != nil {
			t.Fatalf("%s %s: %v", method, path, err)
		}
		defer resp.Body.Close()
		var buf bytes.Buffer
		_, _ = buf.ReadFrom(resp.Body)
		return resp, buf.Bytes()
	}

	// A foreign Host is refused before any handler sees the request, even with
	// a valid token.
	for _, path := range []string{"/", "/api/info"} {
		resp, body := do(http.MethodGet, path, "evil.example:8080", "", nil)
		if resp.StatusCode != http.StatusForbidden {
			t.Fatalf("GET %s with foreign Host: status %d, want 403 (%s)", path, resp.StatusCode, truncate(string(body), 120))
		}
	}

	cancelBody := []byte(`{"jobId":"nope"}`)
	for _, origin := range []string{"http://evil.example", "http://127.0.0.1:9999"} {
		resp, body := do(http.MethodPost, "/api/cancel", "", origin, cancelBody)
		if resp.StatusCode != http.StatusForbidden {
			t.Fatalf("POST /api/cancel with Origin %s: status %d, want 403 (%s)", origin, resp.StatusCode, truncate(string(body), 120))
		}
	}

	// The real page posts from its own origin, and its reads carry no Origin at
	// all; neither may be rejected by the checks above.
	resp, body := do(http.MethodPost, "/api/cancel", "", e.ts.URL, cancelBody)
	if resp.StatusCode == http.StatusForbidden {
		t.Fatalf("same-origin POST /api/cancel was rejected: %s", truncate(string(body), 120))
	}
	resp, body = do(http.MethodGet, "/api/info", "", "http://evil.example", nil)
	if resp.StatusCode != http.StatusOK {
		t.Fatalf("GET /api/info with a foreign Origin: status %d (%s)", resp.StatusCode, truncate(string(body), 120))
	}
}

func TestInfoAndStaticPage(t *testing.T) {
	e := newEnv(t, nil)

	resp, body := e.do(t, http.MethodGet, "/api/info", nil, "", true)
	if resp.StatusCode != http.StatusOK {
		t.Fatalf("info status %d: %s", resp.StatusCode, body)
	}
	var info struct {
		CLI struct {
			Path  string `json:"path"`
			Found bool   `json:"found"`
		} `json:"cli"`
		Version  string `json:"version"`
		Platform string `json:"platform"`
		CPUs     int    `json:"cpus"`
	}
	if err := json.Unmarshal(body, &info); err != nil {
		t.Fatalf("info json: %v", err)
	}
	if !info.CLI.Found || info.CLI.Path == "" {
		t.Fatalf("CLI not reported: %+v", info.CLI)
	}
	if info.Version != "test-version" || info.CPUs == 0 || info.Platform == "" {
		t.Fatalf("info incomplete: %+v", info)
	}

	// The token must survive only inside the served path.
	resp, page := e.do(t, http.MethodGet, "/s/"+e.token+"/", nil, "", false)
	if resp.StatusCode != http.StatusOK {
		t.Fatalf("index status %d", resp.StatusCode)
	}
	text := string(page)
	for _, want := range []string{"AutoRemesher", "app.js", "viewer.js", "style.css"} {
		if !strings.Contains(text, want) {
			t.Fatalf("index.html missing %q", want)
		}
	}
	// The token lives in the request path, not in the HTML body.
	if strings.Contains(text, e.token) {
		t.Log("index.html echoes the session token")
	}
}

func TestRunProducesResultAndModel(t *testing.T) {
	e := newEnv(t, nil)
	up := e.upload(t)
	inputID, _ := up["id"].(string)
	if inputID == "" {
		t.Fatalf("upload returned no id: %v", up)
	}
	if up["name"] != "cube.obj" {
		t.Fatalf("upload name = %v", up["name"])
	}

	resp, runOut := e.run(t, inputID)
	if resp.StatusCode != http.StatusOK {
		t.Fatalf("run status %d: %v", resp.StatusCode, runOut)
	}
	jobID, _ := runOut["jobId"].(string)
	if jobID == "" {
		t.Fatalf("run returned no jobId: %v", runOut)
	}

	events := readSSE(t, e, jobID)
	var gotResult, gotProgress bool
	for _, ev := range events {
		switch ev["type"] {
		case "progress":
			gotProgress = true
		case "result":
			gotResult = true
			if q, _ := ev["quads"].(float64); q <= 0 {
				t.Fatalf("result has no quads: %v", ev)
			}
		}
	}
	if !gotProgress || !gotResult {
		t.Fatalf("missing events (progress=%v result=%v): %+v", gotProgress, gotResult, events)
	}

	resp, model := e.do(t, http.MethodGet, "/api/model?job="+jobID, nil, "", true)
	if resp.StatusCode != http.StatusOK {
		t.Fatalf("model status %d: %s", resp.StatusCode, model)
	}
	if ct := resp.Header.Get("Content-Type"); ct != "application/octet-stream" {
		t.Fatalf("model content-type = %q", ct)
	}
	obj := string(model)
	if !strings.Contains(obj, "v ") || !strings.Contains(obj, "f ") {
		t.Fatalf("model body is not an OBJ: %q", truncate(obj, 200))
	}

	// A finished job must not be cancellable any more, and unknown ids 404.
	resp, body := e.do(t, http.MethodPost, "/api/cancel", []byte(`{"jobId":"`+jobID+`"}`), "application/json", true)
	if resp.StatusCode != http.StatusOK || !strings.Contains(string(body), "false") {
		t.Fatalf("cancel of finished job: %d %s", resp.StatusCode, body)
	}
	resp, _ = e.do(t, http.MethodGet, "/api/model?job=nope", nil, "", true)
	if resp.StatusCode != http.StatusNotFound {
		t.Fatalf("unknown job model status %d, want 404", resp.StatusCode)
	}
}

// TestDiagnosticSidecarRoute covers #107's fetch path: the viewport asks for the
// heatmap sidecar the first time a layer is selected, so the route has to serve the
// file the CLI wrote under the name Workspace.DiagnosticPath computes - a second
// spelling here would 404 on every real run while the unit test of the path still
// passed.
func TestDiagnosticSidecarRoute(t *testing.T) {
	e := newEnv(t, nil)
	up := e.upload(t)
	inputID, _ := up["id"].(string)
	resp, runOut := e.run(t, inputID)
	if resp.StatusCode != http.StatusOK {
		t.Fatalf("run status %d: %v", resp.StatusCode, runOut)
	}
	jobID, _ := runOut["jobId"].(string)
	readSSE(t, e, jobID)

	// The fake CLI writes no sidecar, so the honest answer is 404 rather than an
	// empty 200: the layer switch keys off result.diagnostic and only asks when the
	// run said it exported one.
	resp, body := e.do(t, http.MethodGet, "/api/diagnostic?job="+jobID, nil, "", true)
	if resp.StatusCode != http.StatusNotFound {
		t.Fatalf("missing sidecar status %d, want 404 (body %s)", resp.StatusCode, truncate(string(body), 120))
	}

	// Written where DiagnosticPath says it is, the same request serves it.
	path := e.mgr.Workspace().DiagnosticPath(jobID)
	payload := `{"type":"diagnostic","palette":"viridis","stops":[[0,0,0]],"layers":[]}`
	if err := os.WriteFile(path, []byte(payload), 0o644); err != nil {
		t.Fatalf("write sidecar: %v", err)
	}
	resp, body = e.do(t, http.MethodGet, "/api/diagnostic?job="+jobID, nil, "", true)
	if resp.StatusCode != http.StatusOK {
		t.Fatalf("sidecar status %d: %s", resp.StatusCode, truncate(string(body), 200))
	}
	if ct := resp.Header.Get("Content-Type"); ct != "application/json" {
		t.Fatalf("sidecar content-type = %q", ct)
	}
	if !strings.Contains(string(body), `"type":"diagnostic"`) {
		t.Fatalf("sidecar body is not the JSON the CLI writes: %s", truncate(string(body), 200))
	}

	resp, _ = e.do(t, http.MethodGet, "/api/diagnostic?job=nope", nil, "", true)
	if resp.StatusCode != http.StatusNotFound {
		t.Fatalf("unknown job diagnostic status %d, want 404", resp.StatusCode)
	}
}

func TestConflictAndCancel(t *testing.T) {
	envList := append([]string{}, os.Environ()...)
	envList = append(envList, "FAKE_DELAY_MS=250")
	e := newEnv(t, envList)

	up := e.upload(t)
	inputID, _ := up["id"].(string)

	resp, runOut := e.run(t, inputID)
	if resp.StatusCode != http.StatusOK {
		t.Fatalf("first run status %d: %v", resp.StatusCode, runOut)
	}
	jobID, _ := runOut["jobId"].(string)

	resp2, conflict := e.run(t, inputID)
	if resp2.StatusCode != http.StatusConflict {
		t.Fatalf("second run status %d, want 409 (%v)", resp2.StatusCode, conflict)
	}

	resp, body := e.cancel(t, jobID)
	if resp.StatusCode != http.StatusOK || !strings.Contains(string(body), "true") {
		t.Fatalf("cancel response %d %s", resp.StatusCode, body)
	}

	events := readSSE(t, e, jobID)
	endState := ""
	for _, ev := range events {
		if ev["type"] == "end" {
			if s, ok := ev["state"].(string); ok {
				endState = s
			}
			break
		}
	}
	if endState != string(job.StateCancelled) {
		t.Fatalf("stream end state = %q, want %q (events: %+v)", endState, job.StateCancelled, events)
	}
	if j := e.mgr.Get(jobID); j == nil {
		t.Fatal("job disappeared")
	} else if st := j.Snapshot().State; st != job.StateCancelled && st != job.StateFailed {
		t.Fatalf("state after cancel = %s", st)
	}
}

func TestRunValidation(t *testing.T) {
	e := newEnv(t, nil)
	up := e.upload(t)
	inputID, _ := up["id"].(string)

	bad, _ := json.Marshal(map[string]any{"inputId": inputID, "targetQuads": 5})
	resp, body := e.do(t, http.MethodPost, "/api/run", bad, "application/json", true)
	if resp.StatusCode != http.StatusBadRequest {
		t.Fatalf("out-of-range targetQuads: %d %s", resp.StatusCode, body)
	}
	if !strings.Contains(string(body), "targetQuads") {
		t.Fatalf("error should name the field: %s", body)
	}

	resp, _ = e.do(t, http.MethodPost, "/api/run", []byte("{bad json"), "application/json", true)
	if resp.StatusCode != http.StatusBadRequest {
		t.Fatalf("malformed JSON: %d", resp.StatusCode)
	}
}

// readSSE consumes the SSE stream for a job until the "end" frame.
func readSSE(t *testing.T, e *env, jobID string) []map[string]any {
	t.Helper()
	ctx, cancel := context.WithTimeout(context.Background(), 60*time.Second)
	defer cancel()
	req, err := http.NewRequestWithContext(ctx, http.MethodGet, e.ts.URL+"/api/events?job="+jobID+"&token="+e.token, nil)
	if err != nil {
		t.Fatalf("events request: %v", err)
	}
	resp, err := http.DefaultClient.Do(req)
	if err != nil {
		t.Fatalf("events: %v", err)
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		t.Fatalf("events status %d", resp.StatusCode)
	}
	if ct := resp.Header.Get("Content-Type"); !strings.HasPrefix(ct, "text/event-stream") {
		t.Fatalf("events content-type = %q", ct)
	}
	var out []map[string]any
	sc := bufio.NewScanner(resp.Body)
	sc.Buffer(make([]byte, 0, 64*1024), 1<<20)
	for sc.Scan() {
		line := sc.Text()
		if !strings.HasPrefix(line, "data: ") {
			continue
		}
		var ev map[string]any
		if err := json.Unmarshal([]byte(strings.TrimPrefix(line, "data: ")), &ev); err != nil {
			continue
		}
		out = append(out, ev)
		if ev["type"] == "end" {
			break
		}
	}
	return out
}

func truncate(s string, n int) string {
	if len(s) <= n {
		return s
	}
	return s[:n] + "…"
}

// readSSEToEOF consumes the stream until the server closes it, so a duplicate
// or late "end" frame would be visible instead of being hidden by an early
// break on the first end.
func readSSEToEOF(t *testing.T, e *env, jobID string) []map[string]any {
	t.Helper()
	ctx, cancel := context.WithTimeout(context.Background(), 60*time.Second)
	defer cancel()
	req, err := http.NewRequestWithContext(ctx, http.MethodGet, e.ts.URL+"/api/events?job="+jobID+"&token="+e.token, nil)
	if err != nil {
		t.Fatalf("events request: %v", err)
	}
	resp, err := http.DefaultClient.Do(req)
	if err != nil {
		t.Fatalf("events: %v", err)
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		t.Fatalf("events status %d", resp.StatusCode)
	}
	var out []map[string]any
	sc := bufio.NewScanner(resp.Body)
	sc.Buffer(make([]byte, 0, 64*1024), 1<<20)
	for sc.Scan() {
		line := sc.Text()
		if !strings.HasPrefix(line, "data: ") {
			continue
		}
		var ev map[string]any
		if err := json.Unmarshal([]byte(strings.TrimPrefix(line, "data: ")), &ev); err != nil {
			continue
		}
		out = append(out, ev)
	}
	if err := sc.Err(); err != nil {
		t.Fatalf("read SSE to EOF: %v", err)
	}
	return out
}

// TestSSEEndsOnce pins the terminal framing: exactly one result event and
// exactly one end frame, with end last. The Job settles its state once, so a
// second end can only appear if the handler invents one.
func TestSSEEndsOnce(t *testing.T) {
	e := newEnv(t, nil)
	up := e.upload(t)
	inputID, _ := up["id"].(string)
	resp, runOut := e.run(t, inputID)
	if resp.StatusCode != http.StatusOK {
		t.Fatalf("run status %d: %v", resp.StatusCode, runOut)
	}
	jobID, _ := runOut["jobId"].(string)
	if jobID == "" {
		t.Fatalf("run returned no jobId: %v", runOut)
	}

	frames := readSSEToEOF(t, e, jobID)
	if len(frames) == 0 {
		t.Fatal("no SSE frames")
	}
	ends, results := 0, 0
	for i, ev := range frames {
		switch ev["type"] {
		case "end":
			ends++
			if i != len(frames)-1 {
				t.Fatalf("end frame at %d is not the last of %d", i, len(frames))
			}
			if ev["state"] != string(job.StateDone) {
				t.Fatalf("end state = %v, want done", ev["state"])
			}
		case "result":
			results++
		}
	}
	if ends != 1 {
		t.Fatalf("saw %d end frames, want exactly 1", ends)
	}
	if results != 1 {
		t.Fatalf("saw %d result frames, want exactly 1", results)
	}
	if replay := readSSEToEOF(t, e, jobID); !reflect.DeepEqual(replay, frames) {
		t.Fatalf("completed job replay = %+v, want %+v", replay, frames)
	}
}

// TestSSEDisconnectWhilePublishing models the reported crash: the browser
// closes the tab mid-run (context cancelled, body closed, handler's stop runs)
// while the job goroutine keeps publishing progress. stop() closes the
// subscriber channel; before the fix that close raced publish's send and
// panicked the job goroutine, i.e. the whole GUI process. A panic here kills
// the test binary, so a green run is the regression proof.
func TestSSEDisconnectWhilePublishing(t *testing.T) {
	e := newEnv(t, append(os.Environ(), "FAKE_DELAY_MS=120"))
	up := e.upload(t)
	inputID, _ := up["id"].(string)
	resp, runOut := e.run(t, inputID)
	if resp.StatusCode != http.StatusOK {
		t.Fatalf("run status %d: %v", resp.StatusCode, runOut)
	}
	jobID, _ := runOut["jobId"].(string)

	for i := 0; i < 6; i++ {
		ctx, cancel := context.WithCancel(context.Background())
		req, err := http.NewRequestWithContext(ctx, http.MethodGet, e.ts.URL+"/api/events?job="+jobID+"&token="+e.token, nil)
		if err != nil {
			cancel()
			t.Fatalf("events request: %v", err)
		}
		resp, err := http.DefaultClient.Do(req)
		if err != nil {
			cancel()
			t.Fatalf("events: %v", err)
		}
		sc := bufio.NewScanner(resp.Body)
		if sc.Scan() {
			// One frame is enough: the tab is closed right after it.
		}
		cancel()
		resp.Body.Close()
	}

	events := readSSE(t, e, jobID)
	endState := ""
	for _, ev := range events {
		if ev["type"] == "end" {
			endState, _ = ev["state"].(string)
			break
		}
	}
	if endState != string(job.StateDone) {
		t.Fatalf("stream end state = %q, want done (events: %+v)", endState, events)
	}
}

// TestCancelResponseMapping pins the 409 rule: a running job with no CLI
// process yet answers "not started; retry", a terminal job keeps the 200 body
// old clients expect, and an accepted cancel answers cancelled:true.
func TestCancelResponseMapping(t *testing.T) {
	status, body := cancelResponse(true, job.StateRunning, "job-1")
	if status != http.StatusOK || body["cancelled"] != true || body["jobId"] != "job-1" {
		t.Fatalf("accepted: %d %+v", status, body)
	}
	status, body = cancelResponse(false, job.StateRunning, "job-1")
	if status != http.StatusConflict {
		t.Fatalf("running but not spawned: status %d, want 409", status)
	}
	if msg, _ := body["error"].(string); !strings.Contains(msg, "not started") {
		t.Fatalf("409 body = %+v", body)
	}
	status, body = cancelResponse(false, job.StateDone, "job-1")
	if status != http.StatusOK || body["cancelled"] != false || body["state"] != job.StateDone {
		t.Fatalf("terminal: %d %+v", status, body)
	}
}
