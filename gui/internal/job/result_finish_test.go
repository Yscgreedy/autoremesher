package job

import (
	"encoding/json"
	"os/exec"
	"path/filepath"
	"runtime"
	"strings"
	"testing"
)

// runResultEventHarness loads the page's real scripts (heatmap, params, stats,
// app) in a browser-like VM with a minimal DOM stub and drives the real run flow:
// upload a file, click Run, then deliver a result event with deviation samples on
// the EventSource the page opened. It returns the JSON summary the harness prints.
func runResultEventHarness(t *testing.T, withParams bool) string {
	t.Helper()
	node := nodeBinary(t)
	files := []string{"heatmap.js"}
	if withParams {
		files = append(files, "params.js")
	}
	files = append(files, "stats.js", "app.js")
	paths := make([]string, len(files))
	for i, name := range files {
		p := filepath.Join("..", "..", "web", name)
		if runtime.GOOS == "windows" {
			p = strings.ReplaceAll(p, "\\", "/")
		}
		paths[i] = p
	}
	pathJSON, err := json.Marshal(paths)
	if err != nil {
		t.Fatalf("marshal script paths: %v", err)
	}
	source := "const vm = require('vm');\n" +
		"const fs = require('fs');\n" +
		"const scriptPaths = " + string(pathJSON) + ";\n" +
		harnessJS
	out, err := exec.Command(node, "-e", source).CombinedOutput()
	if err != nil {
		t.Fatalf("node: %v\n%s", err, string(out))
	}
	return strings.TrimSpace(string(out))
}

const harnessJS = `
function makeClassList() {
  const set = new Set();
  return {
    add: function () { for (const c of arguments) set.add(c); },
    remove: function () { for (const c of arguments) set.delete(c); },
    toggle: function (c, force) {
      if (force === undefined) {
        if (set.has(c)) { set.delete(c); return false; }
        set.add(c);
        return true;
      }
      if (force) set.add(c); else set.delete(c);
      return !!force;
    },
    contains: function (c) { return set.has(c); }
  };
}
function makeEl(tag) {
  const listeners = {};
  const el = {
    tagName: String(tag || 'div').toUpperCase(),
    className: '', textContent: '', _innerHTML: '',
    hidden: false, disabled: false, value: '', files: null, checked: false,
    style: {}, title: '', children: [], parentNode: null, childElementCount: 0,
    scrollTop: 0, clientHeight: 100, scrollHeight: 100,
    classList: makeClassList(),
    listeners: listeners,
    addEventListener: function (type, fn) {
      (listeners[type] || (listeners[type] = [])).push(fn);
    },
    removeEventListener: function () {},
    appendChild: function (c) {
      this.children.push(c);
      this.childElementCount = this.children.length;
      c.parentNode = this;
      return c;
    },
    removeChild: function (c) {
      const i = this.children.indexOf(c);
      if (i >= 0) this.children.splice(i, 1);
      this.childElementCount = this.children.length;
      return c;
    },
    remove: function () {},
    setAttribute: function (k, v) { this['attr_' + k] = v; },
    getAttribute: function (k) {
      return this['attr_' + k] === undefined ? null : this['attr_' + k];
    },
    querySelector: function (sel) {
      if (sel === 'b') {
        if (!this._b) this._b = makeEl('b');
        return this._b;
      }
      return null;
    },
    querySelectorAll: function () { return []; },
    dispatchEvent: function (ev) {
      (listeners[ev.type] || []).slice().forEach(function (fn) { fn(ev); });
    },
    closest: function () { return null; },
    click: function () {
      (listeners.click || []).slice().forEach(function (fn) {
        fn({ target: this, preventDefault: function () {} });
      }, this);
    }
  };
  Object.defineProperty(el, 'innerHTML', {
    get: function () { return this._innerHTML; },
    set: function (v) {
      this._innerHTML = String(v);
      this.children = [];
      this.childElementCount = 0;
    }
  });
  Object.defineProperty(el, 'firstChild', {
    get: function () { return this.children[0] || null; }
  });
  return el;
}
function fire(el, type, ev) {
  (el.listeners[type] || []).slice().forEach(function (fn) {
    fn(ev || { type: type, target: el, preventDefault: function () {} });
  });
}
const byId = {};
function getEl(id) { return byId[id] || (byId[id] = makeEl(id === 'gl' ? 'canvas' : 'div')); }
// Include real row shapes: an empty DOM would miss dropped form edits and
// incorrectly typed defaults when the parameter helper fails to load.
function paramRow(name, type, def, min, max) {
  const row = makeEl('div');
  const controls = {};
  row.setAttribute('data-param', name);
  row.setAttribute('data-type', type);
  row.setAttribute('data-default', def);
  row.setAttribute('data-min', min);
  row.setAttribute('data-max', max);
  row.querySelector = sel => controls[sel] || (controls[sel] = makeEl('input'));
  return row;
}
const target = paramRow('targetQuads', 'log', '20000', '100', '2000000');
const rows = [target, paramRow('deviation', 'bool', 'true'),
              paramRow('lods', 'text', ''), paramRow('bakeRes', 'select', '2048')];
const document = {
  getElementById: getEl,
  querySelector: function (sel) { return sel === '.meta' ? getEl('__meta') : null; },
  querySelectorAll: function (sel) { return sel === '.row[data-param]' ? rows : []; },
  createElement: function (tag) { return makeEl(tag); },
  addEventListener: function () {},
  body: makeEl('body')
};
const eventSources = [];
function FakeEventSource(url) {
  this.url = url;
  this.closed = false;
  eventSources.push(this);
}
FakeEventSource.prototype.close = function () { this.closed = true; };
const fetchCalls = [];
let runBody = null;
let viewerInstance = null;
function response(obj) {
  return {
    ok: obj.ok !== false,
    status: obj.status || 200,
    json: function () { return Promise.resolve(obj.json); },
    text: function () { return Promise.resolve(obj.text || ''); }
  };
}
const sandbox = {
  console: console,
  Promise: Promise,
  URLSearchParams: URLSearchParams,
  Date: Date,
  document: document,
  location: { pathname: '/s/tok/web/', search: '' },
  addEventListener: function () {},
  removeEventListener: function () {},
  setInterval: function () { return 1; },
  clearInterval: function () {},
  setTimeout: setTimeout,
  clearTimeout: clearTimeout,
  FormData: function FormData() {
    this.entries = {};
    this.append = function (k, v) { this.entries[k] = v; };
  },
  Event: function Event(type) { this.type = type; },
  EventSource: FakeEventSource,
  fetch: function (url, options) {
    fetchCalls.push({ url: url });
    if (url.indexOf('/api/info') === 0) {
      return Promise.resolve(response({ json: { version: '1.0', platform: 'test', cpus: 1, cli: { found: false } } }));
    }
    if (url.indexOf('/api/upload') === 0) {
      return Promise.resolve(response({ json: { id: 'input-1', name: 'demo.obj', size: 2048, vertices: 12, triangles: 20 } }));
    }
    if (url.indexOf('/api/run') === 0) {
      runBody = JSON.parse(options.body);
      return Promise.resolve(response({ json: { jobId: 'job-1' } }));
    }
    if (url.indexOf('/api/model') === 0) {
      return Promise.resolve(response({ text: 'v 0 0 0\n' }));
    }
    return Promise.resolve(response({ ok: false, status: 404 }));
  },
  Viewer: function Viewer() {
    viewerInstance = this;
    this.ready = true;
    this.loadCount = 0;
  }
};
sandbox.Viewer.prototype.loadText = function (text) {
  this.loadCount++;
  return { vertices: 42, faces: 40, quads: 39 };
};
sandbox.Viewer.prototype.requestRender = function () {};
sandbox.Viewer.prototype.clearVertexValues = function () {};
sandbox.Viewer.prototype.setMode = function () {};
sandbox.window = sandbox;
sandbox.self = sandbox;
const ctx = vm.createContext(sandbox);
for (const p of scriptPaths) {
  vm.runInContext(fs.readFileSync(p, 'utf8'), ctx, { filename: p });
}
const tick = function () { return new Promise(function (r) { setTimeout(r, 0); }); };
(async function () {
  await tick();
  const fileInput = document.getElementById('file');
  fileInput.files = [{ name: 'demo.obj', size: 2048 }];
  fire(fileInput, 'change');
  await tick();
  const num = target.querySelector('.num');
  num.value = '12345';
  fire(num, 'input');
  fire(document.getElementById('run'), 'click');
  await tick();
  const es = eventSources[0];
  if (!es || typeof es.onmessage !== 'function') {
    throw new Error('run flow did not open an EventSource with a message handler');
  }
  let messageError = null;
  try {
    es.onmessage({
      data: JSON.stringify({
        type: 'result',
        vertices: 733, quads: 731, nonQuads: 0, triangles: 1462, seconds: 0.369,
        output: '/tmp/out.obj', peakMemoryMb: 42,
        deviation: { samples: 733, mean: 0.00123, p95: 0.0205, max: 0.099 },
        upsample: { applied: true, levels: 2, trianglesBefore: 100, trianglesAfter: 1462 }
      })
    });
  } catch (err) {
    messageError = String((err && err.stack) || err);
  }
  await tick();
  const stats = document.getElementById('stats');
  const log = document.getElementById('log');
  const lines = log.children.map(function (line) {
    return line.children[1] ? line.children[1].textContent : '';
  });
  const pills = stats.children.map(function (chip) {
    return chip._innerHTML.replace(/\s+/g, ' ').trim() + '=' + (chip._b ? chip._b.textContent : '');
  });
  console.log(JSON.stringify({
    runBody: runBody,
    messageError: messageError,
    streamClosed: es.closed,
    status: document.getElementById('status').textContent,
    downloadDisabled: document.getElementById('download').disabled,
    statsHidden: stats.hidden,
    pills: pills,
    logs: lines,
    modelFetched: fetchCalls.some(function (c) { return c.url.indexOf('/api/model') === 0; }),
    previewLoads: viewerInstance ? viewerInstance.loadCount : -1,
    overlayHidden: document.getElementById('overlay').classList.contains('hidden')
  }));
})().catch(function (err) {
  console.error((err && err.stack) || err);
  process.exit(1);
});
`

// TestResultEventWithDeviationFinishes is the end-to-end guard for the result
// handler: the default run measures deviation, so a result event carrying
// deviation.samples takes the branch that logs mean/p95/max. When app.js called
// fmtDev that only existed inside stats.js's IIFE, that line threw
// ReferenceError and renderStats()/loadModel() never ran. This drives the real
// page entry with a minimal DOM stub so the fix is checked through the same
// interface the browser uses.
func TestResultEventWithDeviationFinishes(t *testing.T) {
	raw := runResultEventHarness(t, true)
	var got struct {
		MessageError     *string  `json:"messageError"`
		StreamClosed     bool     `json:"streamClosed"`
		Status           string   `json:"status"`
		DownloadDisabled bool     `json:"downloadDisabled"`
		StatsHidden      bool     `json:"statsHidden"`
		Pills            []string `json:"pills"`
		Logs             []string `json:"logs"`
		ModelFetched     bool     `json:"modelFetched"`
		PreviewLoads     int      `json:"previewLoads"`
		OverlayHidden    bool     `json:"overlayHidden"`
	}
	if err := json.Unmarshal([]byte(raw), &got); err != nil {
		t.Fatalf("harness output is not JSON: %v\n%s", err, raw)
	}
	if got.MessageError != nil {
		t.Fatalf("result event threw: %s", *got.MessageError)
	}
	if !strings.Contains(got.Status, "done") {
		t.Fatalf("status = %q, want a done status", got.Status)
	}
	if got.DownloadDisabled {
		t.Fatal("download stayed disabled after the result")
	}
	if !got.StreamClosed {
		t.Fatal("event stream was not closed by finishOk")
	}
	if got.StatsHidden || len(got.Pills) == 0 {
		t.Fatalf("stats overlay was not rendered: hidden=%v pills=%v", got.StatsHidden, got.Pills)
	}
	pills := strings.Join(got.Pills, "|")
	for _, want := range []string{"dev mean", "0.00123", "dev p95", "0.0205", "dev max", "0.0990", "peak mem", "42 MB"} {
		if !strings.Contains(pills, want) {
			t.Fatalf("stats pills missing %q: %v", want, got.Pills)
		}
	}
	logs := strings.Join(got.Logs, "\n")
	if !strings.Contains(logs, "deviation: mean 0.00123") || !strings.Contains(logs, "733 samples") {
		t.Fatalf("deviation log line missing or misspelled: %q", logs)
	}
	if !got.ModelFetched || got.PreviewLoads != 1 || !got.OverlayHidden {
		t.Fatalf("preview was not loaded: modelFetched=%v previewLoads=%d overlayHidden=%v",
			got.ModelFetched, got.PreviewLoads, got.OverlayHidden)
	}
	if !strings.Contains(logs, "preview: 42 v, 40 faces (39 quads)") {
		t.Fatalf("preview log line missing: %q", logs)
	}
}

// An unavailable params.js must not break Run before it reaches /api/run.
func TestRunWithoutParamsScript(t *testing.T) {
	raw := runResultEventHarness(t, false)
	var got struct {
		RunBody      map[string]any `json:"runBody"`
		Status       string         `json:"status"`
		PreviewLoads int            `json:"previewLoads"`
	}
	if err := json.Unmarshal([]byte(raw), &got); err != nil {
		t.Fatalf("harness output is not JSON: %v\n%s", err, raw)
	}
	for key, want := range map[string]any{
		"inputId": "input-1", "targetQuads": float64(12345), "deviation": true,
		"lods": "", "bakeRes": "2048",
	} {
		if got.RunBody[key] != want {
			t.Errorf("run body %s = %#v, want %#v", key, got.RunBody[key], want)
		}
	}
	if !strings.Contains(got.Status, "done") || got.PreviewLoads != 1 {
		t.Fatalf("run did not finish: %s", raw)
	}
}
