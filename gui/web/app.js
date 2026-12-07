/* AutoRemesher GUI front end: parameter panel, job control, SSE log, preview. */
(function () {
  'use strict';

  var TOKEN = (function () {
    var m = location.pathname.match(/\/s\/([0-9a-zA-Z]+)\//);
    if (m) return m[1];
    var q = new URLSearchParams(location.search).get('token');
    return q || '';
  })();

  function api(path, params) {
    var url = path + (path.indexOf('?') >= 0 ? '&' : '?') + 'token=' + encodeURIComponent(TOKEN);
    if (params) {
      Object.keys(params).forEach(function (k) {
        if (params[k] !== undefined && params[k] !== null) {
          url += '&' + encodeURIComponent(k) + '=' + encodeURIComponent(params[k]);
        }
      });
    }
    return url;
  }

  function $(id) { return document.getElementById(id); }

  var el = {
    log: $('log'), logCount: $('logcount'), logPane: $('logpane'),
    bar: $('bar'), pct: $('pct'), status: $('status'), elapsed: $('elapsed'),
    meta: document.querySelector('.meta'),
    run: $('run'), cancel: $('cancel'), download: $('download'),
    drop: $('drop'), file: $('file'), dropInfo: $('drop-info'),
    overlay: $('overlay'), stats: $('stats'), canvas: $('gl'),
    cliChip: $('cli-chip'), cliDot: $('cli-dot'), cliText: $('cli-text'),
    verChip: $('ver-chip'), mode: $('mode'),
    logToggle: $('logtoggle'), logClear: $('logclear'),
    layer: $('layer'), legend: $('legend'), legendTitle: $('legend-title'),
    legendBar: $('legend-bar'), legendTicks: $('legend-ticks')
  };

  var state = {
    input: null,
    jobId: null,
    running: false,
    startedAt: 0,
    timer: null,
    es: null,
    result: null,
    terminal: false,
    logLines: 0,
    topology: null,
    warnings: [],
    // #107: the diagnostic sidecar of the current result, fetched lazily the first
    // time a heatmap layer is selected, and the layer currently drawn.
    diagnostic: null,
    layer: 'material'
  };

  var params = {};

  var viewer = null;
  if (window.Viewer) {
    try { viewer = new window.Viewer(el.canvas); } catch (e) { viewer = null; }
  }
  if (!viewer || !viewer.ready) {
    el.overlay.textContent = 'WebGL is unavailable in this browser — the log and export still work.';
  }

  // --------------------------------------------------------------- formatting
  function fmtInt(n) {
    if (n === undefined || n === null || isNaN(n)) return '—';
    return Number(n).toLocaleString('en-US');
  }
  function fmtBytes(n) {
    if (!n && n !== 0) return '—';
    var u = ['B', 'KB', 'MB', 'GB'];
    var i = 0;
    var v = n;
    while (v >= 1024 && i < u.length - 1) { v /= 1024; i++; }
    return (i === 0 ? v : v.toFixed(1)) + ' ' + u[i];
  }
  function nowLabel() {
    var d = new Date();
    function p(x, w) { return String(x).padStart(w, '0'); }
    return p(d.getHours(), 2) + ':' + p(d.getMinutes(), 2) + ':' + p(d.getSeconds(), 2);
  }

  // --------------------------------------------------------------------- log
  function addLog(level, message) {
    if (message === undefined || message === null) return;
    var line = document.createElement('div');
    line.className = 'line ' + (level || 'info');
    var t = document.createElement('span');
    t.className = 't';
    t.textContent = nowLabel();
    var m = document.createElement('span');
    m.className = 'm';
    m.textContent = String(message);
    line.appendChild(t);
    line.appendChild(m);
    var atBottom = el.log.scrollTop + el.log.clientHeight >= el.log.scrollHeight - 24;
    el.log.appendChild(line);
    state.logLines++;
    while (el.log.childElementCount > 2000) {
      el.log.removeChild(el.log.firstChild);
    }
    el.logCount.textContent = state.logLines + ' lines';
    if (atBottom) el.log.scrollTop = el.log.scrollHeight;
  }

  el.logClear.addEventListener('click', function () {
    el.log.innerHTML = '';
    state.logLines = 0;
    el.logCount.textContent = '';
  });

  el.logToggle.addEventListener('click', function () {
    var collapsed = el.logPane.classList.toggle('collapsed');
    el.logToggle.setAttribute('aria-expanded', String(!collapsed));
    el.logToggle.firstChild.nodeValue = collapsed ? 'Log ▲' : 'Log ▼';
    if (viewer) viewer.requestRender();
  });

  // ------------------------------------------------------------------- params
  function initParams() {
    var rows = document.querySelectorAll('.row[data-param]');
    Array.prototype.forEach.call(rows, function (row) {
      var name = row.getAttribute('data-param');
      var type = row.getAttribute('data-type') || 'range';
      // An empty data-default is a real value for a text row (--lods has no
      // default), and "|| '0'" turned it into the string "0": the LOD list then
      // read "0" on every run and validation rejected it, which made the page's
      // Run button fail on every request. Only a missing attribute falls back.
      var raw = row.getAttribute('data-default');
      var def = raw === null ? '0' : raw;
      var num = row.querySelector('.num');
      var rng = row.querySelector('.rng');
      var sel = row.querySelector('.sel');
      var txt = row.querySelector('.txt');
      var chk = row.querySelector('input[type="checkbox"]');

      if (type === 'bool') {
        params[name] = def === 'true';
        chk.checked = params[name];
        chk.addEventListener('change', function () { params[name] = chk.checked; });
        return;
      }
      if (type === 'select') {
        params[name] = def;
        sel.value = def;
        sel.addEventListener('change', function () { params[name] = sel.value; });
        return;
      }
      if (type === 'text') {
        params[name] = def;
        txt.value = def;
        txt.addEventListener('input', function () { params[name] = txt.value.trim(); });
        return;
      }
      if (type === 'float') {
        params[name] = Number(def);
        num.value = String(params[name]);
        num.addEventListener('input', function () {
          var v = Number(num.value);
          if (!isFinite(v)) return;
          params[name] = v;
        });
        num.addEventListener('blur', function () {
          var lo = Number(row.getAttribute('data-min') || 0);
          var hi = Number(row.getAttribute('data-max') || 0);
          var v = Number(num.value);
          if (!isFinite(v)) v = Number(def);
          if (v < lo) v = lo;
          if (v > hi) v = hi;
          params[name] = v;
          num.value = String(v);
        });
        return;
      }
      if (type === 'int') {
        params[name] = Number(def);
        num.value = String(params[name]);
        num.addEventListener('input', function () {
          var v = Number(num.value);
          if (!isFinite(v)) return;
          params[name] = Math.round(v);
        });
        num.addEventListener('blur', function () {
          var lo = Number(row.getAttribute('data-min') || 0);
          var hi = Number(row.getAttribute('data-max') || 0);
          var v = Math.round(Number(num.value) || 0);
          if (v < lo) v = lo;
          if (v > hi) v = hi;
          params[name] = v;
          num.value = String(v);
        });
        return;
      }

      var min = Number(row.getAttribute('data-min'));
      var max = Number(row.getAttribute('data-max'));
      var step = Number(row.getAttribute('data-step') || '1');
      var logScale = type === 'log';
      var toSlider = function (v) {
        if (!logScale) return v;
        v = Math.min(max, Math.max(min, v));
        return Math.round(1000 * Math.log(v / min) / Math.log(max / min));
      };
      var fromSlider = function (t) {
        if (!logScale) return Number(t);
        return Math.round(min * Math.pow(max / min, t / 1000));
      };

      params[name] = Number(def);
      rng.min = logScale ? 0 : min;
      rng.max = logScale ? 1000 : max;
      rng.step = logScale ? 1 : step;
      rng.value = String(toSlider(params[name]));
      num.value = String(params[name]);

      rng.addEventListener('input', function () {
        var v = fromSlider(Number(rng.value));
        params[name] = v;
        num.value = String(v);
      });
      num.addEventListener('input', function () {
        var v = Number(num.value);
        if (!isFinite(v)) return;
        params[name] = v;
        rng.value = String(toSlider(v));
      });
      num.addEventListener('blur', function () {
        var v = Number(num.value);
        if (!isFinite(v)) v = Number(def);
        var lo = Math.min(min, max);
        if (v < lo) v = lo;
        if (v > max) v = max;
        var snapped = logScale ? Math.round(v) : Math.round(v / step) * step;
        if (logScale) snapped = Math.round(snapped);
        else snapped = Number(snapped.toFixed(4));
        params[name] = snapped;
        num.value = String(snapped);
        rng.value = String(toSlider(snapped));
      });
    });
  }

  // The preset dropdown is the front door to the four remeshing knobs: picking
  // one moves the sliders to that preset's values, exactly the table the CLI
  // applies when a flag is left out.  Moving a slider afterwards still wins.
  var PRESETS = {
    organic: { sharpEdge: 60, smoothNormal: 0, adaptivity: 0.5, anisotropy: 0, edgeScaling: 1 },
    'hard-surface': { sharpEdge: 40, smoothNormal: 30, adaptivity: 0.2, anisotropy: 0, edgeScaling: 1 }
  };

  function setParamValue(name, value) {
    var row = document.querySelector('.row[data-param="' + name + '"]');
    if (!row) return;
    var num = row.querySelector('.num');
    if (!num) return;
    num.value = String(value);
    num.dispatchEvent(new Event('input'));
  }

  function initPresets() {
    var row = document.querySelector('.row[data-param="modelType"]');
    if (!row) return;
    var sel = row.querySelector('.sel');
    if (!sel) return;
    sel.addEventListener('change', function () {
      var preset = PRESETS[sel.value];
      if (!preset) return;
      Object.keys(preset).forEach(function (name) { setParamValue(name, preset[name]); });
    });
  }

  function collectParams() {
    var out = { inputId: state.input ? state.input.id : '' };
    Object.keys(params).forEach(function (k) { out[k] = params[k]; });
    return out;
  }

  // ------------------------------------------------------------------ status
  function setStatus(text, kind) {
    el.status.textContent = text;
    el.meta.classList.remove('error', 'done');
    if (kind === 'error') el.meta.classList.add('error');
    if (kind === 'done') el.meta.classList.add('done');
  }
  function setProgress(v) {
    var pct = Math.max(0, Math.min(1, v || 0)) * 100;
    el.bar.style.width = pct.toFixed(1) + '%';
    el.pct.textContent = pct.toFixed(0) + '%';
  }
  function startTimer() {
    stopTimer();
    state.startedAt = Date.now();
    el.elapsed.textContent = '0.0s';
    state.timer = setInterval(function () {
      el.elapsed.textContent = ((Date.now() - state.startedAt) / 1000).toFixed(1) + 's';
    }, 100);
  }
  function stopTimer() {
    if (state.timer) { clearInterval(state.timer); state.timer = null; }
    if (state.startedAt) {
      el.elapsed.textContent = ((Date.now() - state.startedAt) / 1000).toFixed(1) + 's';
    }
  }

  function busy(on) {
    state.running = on;
    el.run.disabled = on || !state.input;
    el.cancel.disabled = !on;
    el.download.disabled = !state.result;
  }

  // ------------------------------------------------------------------ upload
  function handleFiles(files) {
    if (!files || !files.length) return;
    var f = files[0];
    if (!/\.(obj|glb)$/i.test(f.name)) {
      addLog('warn', 'expected an .obj or .glb file, got ' + f.name);
    }
    var fd = new FormData();
    fd.append('file', f, f.name);
    setStatus('uploading ' + f.name, '');
    el.dropInfo.textContent = 'uploading…';
    fetch(api('/api/upload'), {
      method: 'POST',
      headers: { 'X-AR-Token': TOKEN },
      body: fd
    }).then(function (r) {
      return r.json().then(function (j) { return { ok: r.ok, body: j }; });
    }).then(function (res) {
      if (!res.ok) throw new Error(res.body && res.body.error ? res.body.error : 'upload failed');
      var b = res.body;
      state.input = b;
      el.drop.classList.add('hasfile');
      el.dropInfo.textContent = b.name + ' · ' + fmtBytes(b.size) + ' · ' + fmtInt(b.vertices) + ' v · ' +
        fmtInt(b.triangles) + ' tri';
      addLog('info', 'loaded ' + b.name + ' (' + fmtInt(b.vertices) + ' vertices, ' + fmtInt(b.triangles) +
        ' triangles)');
      setStatus('ready', '');
      el.run.disabled = state.running;
    }).catch(function (err) {
      el.dropInfo.textContent = 'upload failed';
      el.drop.classList.remove('hasfile');
      state.input = null;
      el.run.disabled = true;
      addLog('error', err.message);
      setStatus('upload failed', 'error');
    });
  }

  el.drop.addEventListener('click', function () { el.file.click(); });
  el.drop.addEventListener('keydown', function (e) {
    if (e.key === 'Enter' || e.key === ' ') { e.preventDefault(); el.file.click(); }
  });
  el.file.addEventListener('change', function () {
    handleFiles(el.file.files);
    el.file.value = '';
  });
  ['dragenter', 'dragover'].forEach(function (ev) {
    el.drop.addEventListener(ev, function (e) {
      e.preventDefault();
      el.drop.classList.add('hot');
    });
  });
  ['dragleave', 'dragend'].forEach(function (ev) {
    el.drop.addEventListener(ev, function () { el.drop.classList.remove('hot'); });
  });
  el.drop.addEventListener('drop', function (e) {
    e.preventDefault();
    el.drop.classList.remove('hot');
    handleFiles(e.dataTransfer && e.dataTransfer.files);
  });
  ['dragover', 'drop'].forEach(function (ev) {
    window.addEventListener(ev, function (e) { e.preventDefault(); });
  });

  // --------------------------------------------------------------------- run
  function runJob() {
    if (state.running) return;
    if (!state.input) { addLog('warn', 'choose an .obj first'); return; }
    var body = collectParams();
    busy(true);
    el.cancel.disabled = false;
    state.result = null;
    state.terminal = false;
    state.topology = null;
    state.warnings = [];
    el.download.disabled = true;
    el.stats.hidden = true;
    setProgress(0);
    setStatus('starting', '');
    addLog('start', 'run: target ' + fmtInt(body.targetQuads) + ' quads, adaptivity ' + body.adaptivity);

    fetch(api('/api/run'), {
      method: 'POST',
      headers: { 'Content-Type': 'application/json', 'X-AR-Token': TOKEN },
      body: JSON.stringify(body)
    }).then(function (r) {
      return r.json().then(function (j) { return { ok: r.ok, status: r.status, body: j }; });
    }).then(function (res) {
      if (!res.ok) {
        var msg = res.body && res.body.error ? res.body.error : ('run failed (' + res.status + ')');
        throw new Error(msg);
      }
      state.jobId = res.body.jobId;
      addLog('info', 'job ' + res.body.jobId);
      startTimer();
      attach(res.body.jobId);
    }).catch(function (err) {
      addLog('error', err.message);
      setStatus(err.message, 'error');
      busy(false);
      stopTimer();
    });
  }

  function attach(jobId) {
    detach();
    var url = api('/api/events', { job: jobId });
    var es = new EventSource(url);
    state.es = es;
    es.onmessage = function (ev) {
      var e;
      try { e = JSON.parse(ev.data); } catch (err) { return; }
      handleEvent(e);
    };
    es.onerror = function () {
      if (state.running) setStatus('event stream interrupted', 'error');
    };
  }

  function detach() {
    if (state.es) {
      try { state.es.close(); } catch (e) { }
      state.es = null;
    }
  }

  // ------------------------------------------------------------- CLI warnings
  // One entry per code src/cli emits: the emitWarning() call sites plus the
  // literal in main.cpp:277. The log line leads with the code so a reader can
  // grep the contract, and the label/hint below are the display layer only - an
  // unknown code still prints its own code and message instead of being dropped,
  // which is what the old raw-log fallback forced on the reader.
  var WARNINGS = {
    // input health (reportInputHealth)
    input_open_boundary: { label: 'open boundary', hint: 'the input is not closed; the remesh keeps a border there' },
    input_non_manifold: { label: 'non-manifold input', hint: 'an edge is shared by more than two faces; the output can inherit it' },
    input_multiple_components: { label: 'multiple components', hint: 'every shell is remeshed on its own, so expect several islands' },
    input_degenerate_faces: { label: 'degenerate faces', hint: 'zero-area faces were dropped before the remesh started' },
    input_corners_dropped: { label: 'polygon corners dropped', hint: 'a face had more corners than the reader accepts' },
    input_faces_skipped: { label: 'faces skipped', hint: 'malformed face lines were not loaded' },
    material_groups_ignored: { label: 'material groups ignored', hint: 'the file has usemtl groups; pass --material-boundaries to use them' },
    // holes and the quad budget
    holes_left_open: { label: 'holes left open', hint: 'a boundary loop was too long to seal and stayed a boundary' },
    closed_input_left_open: { label: 'closed input left open', hint: 'a closed input still ended with boundary edges after sealing' },
    target_quads_off: { label: 'target missed', hint: 'the delivered quad count left the +/-5% window' },
    budget_overshoot: { label: 'budget overshoot', hint: 'small budgets overshoot by design; request more and decimate' },
    budget_calibration_stale: { label: 'stale budget calibration', hint: 'the measured yield disagreed with the one the solve used' },
    cover_attempts_capped: { label: 'cover attempts capped', hint: 'the cover scale search hit its attempt limit' },
    // UV layout
    uv_vertex_channel_dropped: { label: 'vertex UV channel dropped', hint: 'the layout fell back to the per-corner channel' },
    uv_pack_skipped: { label: 'packing skipped', hint: 'no packer ran for the channel this run wrote' },
    uv_vertex_channel_incomplete: { label: 'vertex UVs incomplete', hint: 'some corners fell back to per-corner UVs' },
    uv_face_channel_incomplete: { label: 'face UVs incomplete', hint: 'some faces kept no packed box' },
    uv_mode_seam_is_corner: { label: 'seam == corner', hint: '--uv-mode seam now writes the packed per-corner layout' },
    material_boundaries_dropped: { label: 'material seams dropped', hint: 'the output has no usemtl partition' },
    seam_on_every_edge: { label: 'seam on every edge', hint: 'face packing cuts every face; a texture shows a border per face' },
    seam_budget_exceeded: { label: 'seam budget exceeded', hint: 'the UV repair stopped on its seam budget, not on the target' },
    chart_overlap_high: { label: 'chart overlap high', hint: 'texels are claimed twice, so a bake smears them' },
    chart_partition_dropped: { label: 'chart partition dropped', hint: 'the run had no chart ids, so the layout is one flat chart' },
    // output and quality
    island_extraction_refused: { label: 'island refused', hint: 'an island failed extraction and was dropped from the output' },
    island_parameterize_failed: { label: 'island not parameterized', hint: 'parameterization failed before extraction, so that surface is absent' },
    shell_split: { label: 'shell split', hint: 'the output has more shells than the input' },
    ring_closure_low: { label: 'ring closure low', hint: 'few quads sit in closed edge rings, so loops stop mid-surface' },
    output_reload_failed: { label: 'output reload failed', hint: 'the written OBJ could not be re-read; the exported block is missing' },
    symmetry_mismatch: { label: 'symmetry mismatch', hint: 'the mesh is not symmetric about the plane the run used' },
    symmetry_clip_heavy: { label: 'symmetry clip heavy', hint: 'the mirror plane cut away a large share of the mesh' }
  };

  function warningText(e) {
    var code = e.code || 'unnamed_warning';
    var meta = WARNINGS[code];
    var text = code + (meta ? ' (' + meta.label + ')' : '') + ': ' + (e.message || 'no message');
    if (e.value !== undefined && e.value !== null) text += ' [' + fmtInt(e.value) + ']';
    if (meta && meta.hint) text += ' -> ' + meta.hint;
    if (e.suggestion) text += ' | try: ' + e.suggestion;
    if (!meta) text += ' (code not in app.js WARNINGS: a newer CLI added it)';
    return text;
  }

  // The "input" event is the topology of the mesh as handed in, so a reader can
  // refuse a shell with thousands of boundary edges before paying for the run.
  function topologyText(t) {
    if (!t) return 'input topology: none reported';
    var text = 'input topology: ' + fmtInt(t.vertices) + ' v, ' + fmtInt(t.faces) + ' faces (' +
      fmtInt(t.quads) + ' quads, ' + fmtInt(t.nonQuads) + ' non-quads, ' + fmtInt(t.triangles) + ' tris), ' +
      'boundary ' + fmtInt(t.boundaryEdges) + ' edges in ' + fmtInt(t.boundaryLoops) + ' loops, ' +
      'non-manifold ' + fmtInt(t.nonManifoldEdges) + ', ' + fmtInt(t.components) + ' components';
    if (t.degenerateFaces) text += ', ' + fmtInt(t.degenerateFaces) + ' degenerate';
    return text;
  }

  // A terminal frame is applied once. The server settles a job exactly once,
  // but a late frame from a reconnecting EventSource, or an error followed by
  // end, must not overwrite the final status.
  function claimTerminal() {
    if (state.terminal) return false;
    state.terminal = true;
    return true;
  }

  function handleEvent(e) {
    switch (e.type) {
      case 'start':
        addLog('start', 'input ' + fmtInt(e.vertices) + ' v / ' + fmtInt(e.triangles) +
          ' tri → target ' + fmtInt(e.targetQuads) + ' quads');
        break;
      case 'progress':
        setProgress(e.value);
        if (e.status) setStatus(e.status, '');
        break;
      case 'input':
        // Arrives once, before the work starts. Kept on state so a later frame
        // (a warning, the result) can be read against the mesh it came from.
        state.topology = e.topology || null;
        addLog('input', topologyText(e.topology));
        break;
      case 'warning':
        state.warnings.push(e);
        addLog('warning', warningText(e));
        break;
      case 'abort':
        addLog('error', 'CLI interrupted' + (e.phase ? ' during "' + e.phase + '"' : '') +
          ' (exit 130); the run wrote no result');
        break;
      case 'log':
        addLog(e.level || 'info', e.message);
        break;
      case 'report':
        (e.lines || []).forEach(function (line) { addLog('report', line); });
        break;
      case 'result':
        if (!claimTerminal()) break;
        finishOk(e);
        break;
      case 'error':
        if (!claimTerminal()) break;
        addLog('error', e.message || 'unknown error');
        setStatus(e.message || 'failed', 'error');
        busy(false);
        stopTimer();
        detach();
        break;
      case 'end':
        detach();
        if (claimTerminal() && state.running) {
          busy(false);
          stopTimer();
          if (e.state === 'cancelled') {
            setStatus('cancelled', '');
            addLog('warn', 'job cancelled');
          } else if (e.state === 'failed') {
            setStatus('failed', 'error');
          } else if (!state.result) {
            setStatus('finished without a result', 'error');
          }
        }
        break;
      default:
        break;
    }
  }

  function finishOk(e) {
    state.result = e;
    busy(false);
    stopTimer();
    detach();
    setProgress(1);
    setStatus('done in ' + (e.seconds || 0).toFixed(2) + 's', 'done');
    addLog('info', 'result: ' + fmtInt(e.vertices) + ' v, ' + fmtInt(e.quads) + ' quads, ' +
      fmtInt(e.nonQuads) + ' non-quads, ' + (e.seconds || 0).toFixed(2) + 's');
    if (e.deviation && e.deviation.samples) {
      addLog('info', 'deviation: mean ' + fmtDev(e.deviation.mean) + ', p95 ' +
        fmtDev(e.deviation.p95) + ', max ' + fmtDev(e.deviation.max) +
        ' (' + fmtInt(e.deviation.samples) + ' samples)');
    }
    if (e.upsample && e.upsample.applied) {
      addLog('info', 'upsample: level ' + e.upsample.levels + ', ' +
        fmtInt(e.upsample.trianglesBefore) + ' → ' + fmtInt(e.upsample.trianglesAfter) + ' tris');
    }
    if (e.output) addLog('info', 'output ' + e.output);
    renderStats(e);
    el.download.disabled = false;
    loadModel();
  }

  function fmtDev(value) {
    if (!isFinite(value)) return '—';
    if (value === 0) return '0';
    return Number(value).toPrecision(3);
  }

  // A chip is the only unit this overlay speaks: a label and a value on the pill the
  // viewport already styles (.stat / .stat b). The label is a literal from this file
  // and the value goes in through textContent, so a path or a CLI message can never
  // be read as markup.
  function statChip(label, value, title) {
    var chip = document.createElement('div');
    chip.className = 'stat';
    chip.innerHTML = label + ' <b></b>';
    chip.querySelector('b').textContent = value;
    if (title) chip.title = title;
    return chip;
  }

  // ------------------------------------------------------- result detail chips
  // The six counts above were the whole result when the CLI reported seven numbers.
  // It now also says what the budget was judged against, which recoveries the run
  // absorbed, and whether the mirror plane was estimated - evidence a reader would
  // otherwise have to dig out of docs/cli-protocol.md. Each chip appears only when
  // its block carries something to read, so a healthy run keeps the pills it had.
  var COVERAGE_LOW = 0.2; // below this the cover was mostly empty (src/cli/cli_report.cpp:702-710)

  function fmtSignedPct(fraction) {
    var pct = fraction * 100;
    return (pct < 0 ? '' : '+') + pct.toFixed(1) + '%';
  }

  function fmtCount(n, word) {
    return fmtInt(n) + ' ' + word + (Math.abs(n) === 1 ? '' : 's');
  }

  // "240 / 200 (+20.0% delivered)": the count against the request, with the side the
  // CLI's withinToleranceBasis names. A basis of "prediction" reads the solve's own
  // promise (predicted vs requested) instead of the delivery - which is the whole
  // reason the CLI reports both errors and says which one the run was judged on.
  function budgetChip(r) {
    var b = r.budget;
    if (!b || !b.requested) return null;
    var delivered = r.quads > 0 ? r.quads : b.actual;
    var predictedSide = b.withinToleranceBasis === 'prediction' && b.predicted > 0;
    var value = predictedSide ? b.predicted : delivered;
    var err = predictedSide ? b.predictionError : b.deliveryError;
    var text = fmtInt(value) + ' / ' + fmtInt(b.requested);
    if (isFinite(err) && Math.abs(err) >= 0.0005) {
      text += ' (' + fmtSignedPct(err) + ' ' + (predictedSide ? 'predicted' : 'delivered') + ')';
    }
    var title = (predictedSide ? 'predicted' : 'delivered') + ' vs requested; withinTolerance judges the ' +
      (predictedSide ? 'prediction' : 'delivery') + ' side';
    if (b.tolerancePct > 0) title += ' (tolerance ' + b.tolerancePct + '%)';
    return statChip('budget', text, title);
  }

  // "extraction 1.048 · post-work 1.169": the two halves of the yield. The first is
  // the cover's promise measured against what the extractor produced (extracted /
  // predicted); the second is what hole filling, the mirror and cleanup did to that
  // count (delivered / extracted). One number would hide which half moved.
  function yieldChip(r) {
    var b = r.budget;
    if (!b) return null;
    var parts = [];
    if (b.qexYield > 0) parts.push('extraction ' + b.qexYield.toFixed(3));
    if (b.postGain > 0) parts.push('post-work ' + b.postGain.toFixed(3));
    if (!parts.length) return null;
    return statChip('yield', parts.join(' · '), 'qexYield = extracted/predicted, postGain = delivered/extracted');
  }

  // Diagnostics are silent on a healthy run, so the chip exists only when a counter
  // moved or the lowest cover coverage fell under the threshold. qexCoverageMin 0 is
  // "not measured" (a run that took no cover path), not "empty cover".
  function diagnosticsChip(r) {
    var d = r.diagnostics;
    if (!d) return null;
    var bits = [];
    if (d.qexFallbackIslands) bits.push(fmtCount(d.qexFallbackIslands, 'fallback island'));
    if (d.chartsInferred) bits.push(fmtCount(d.chartsInferred, 'inferred chart'));
    if (d.islandsRefused) bits.push(fmtCount(d.islandsRefused, 'refused island'));
    if (d.islandsParameterizeFailed) bits.push(fmtInt(d.islandsParameterizeFailed) + ' parameterize failed');
    var lowCover = d.qexCoverageMin > 0 && d.qexCoverageMin < COVERAGE_LOW;
    if (!bits.length && !lowCover) return null;
    if (lowCover) bits.push('coverage min ' + d.qexCoverageMin.toFixed(2) + ' < ' + COVERAGE_LOW);
    return statChip('diagnostics', bits.join(' · '),
      lowCover ? 'the fast extraction path covered only part of the mesh, so the surface can read sparse' : '');
  }

  // "plane ~2.141 (estimated)": shown only when the plane came from the mesh.
  // planeExplicit true means the caller named it, and an estimate of 0 is "not
  // measured", so neither is worth a pill.
  function symmetryChip(r) {
    var s = r.symmetry;
    if (!s || s.planeExplicit || !s.planeEstimate) return null;
    var title = s.matchPct > 0 ? 'mirror match ' + s.matchPct.toFixed(1) + '% of the vertices' : '';
    return statChip('plane', '~' + s.planeEstimate.toFixed(3) + ' (estimated)', title);
  }

  function upsampleChip(r) {
    var u = r.upsample;
    if (!u || !u.applied) return null;
    var prefix = (u.mode ? u.mode + ' ' : '') + 'L' + u.levels;
    return statChip('upsample', prefix + ' · ' + fmtInt(u.trianglesBefore) + ' → ' + fmtInt(u.trianglesAfter) + ' tris',
      u.creaseEdges + ' crease edge(s) locked');
  }

  // "heatmaps 3 · dev p95 0.0205": what --export-diagnostic wrote, and the number
  // the layer switch will label its bar with. A run without the flag has no block,
  // so the pill does not appear at all.
  function heatmapChip(r) {
    var d = r.diagnostic;
    if (!d || !d.layers || !d.layers.length) return null;
    var dev = null;
    for (var i = 0; i < d.layers.length; i++) {
      if (d.layers[i].name === 'deviation') dev = d.layers[i];
    }
    var text = d.layers.length + (d.layers.length === 1 ? ' layer' : ' layers');
    if (dev) text += ' · dev p95 ' + fmtDev(dev.p95);
    return statChip('heatmaps', text, 'switch the viewport to a heatmap layer to see it');
  }

  function renderStats(r) {
    el.stats.innerHTML = '';
    var items = [
      ['vertices', fmtInt(r.vertices)],
      ['quads', fmtInt(r.quads)],
      ['non-quads', fmtInt(r.nonQuads)],
      ['seconds', (r.seconds || 0).toFixed(2)],
      ['triangles', fmtInt(r.triangles)],
      ['output', r.output || '—']
    ];
    if (r.deviation && r.deviation.samples) {
      var dev = r.deviation;
      items.push(['dev mean', fmtDev(dev.mean)]);
      items.push(['dev p95', fmtDev(dev.p95)]);
      items.push(['dev max', fmtDev(dev.max)]);
    }
    // Absent when the CLI's platform reports no resident-set counter; a chip
    // reading "0 MB" would be a measurement nobody made.
    if (r.peakMemoryMb > 0) {
      items.push(['peak mem', fmtInt(r.peakMemoryMb) + ' MB']);
    }
    items.forEach(function (pair) {
      el.stats.appendChild(statChip(pair[0], pair[1], pair[0] === 'output' ? pair[1] : ''));
    });
    [budgetChip(r), yieldChip(r), diagnosticsChip(r), symmetryChip(r), upsampleChip(r), heatmapChip(r)].forEach(function (chip) {
      if (chip) el.stats.appendChild(chip);
    });
    el.stats.hidden = false;
  }

  function loadModel() {
    if (!state.jobId) return;
    fetch(api('/api/model', { job: state.jobId }), { headers: { 'X-AR-Token': TOKEN } })
      .then(function (r) {
        if (!r.ok) throw new Error('model not ready');
        return r.text();
      })
      .then(function (text) {
        if (!viewer || !viewer.ready) {
          el.overlay.textContent = 'WebGL unavailable — result saved to the workspace, use Save result.';
          return;
        }
        var mesh = viewer.loadText(text);
        el.overlay.classList.add('hidden');
        addLog('info', 'preview: ' + fmtInt(mesh.vertices) + ' v, ' + fmtInt(mesh.faces) + ' faces (' +
          fmtInt(mesh.quads) + ' quads)');
        // loadMesh() drops the uploaded colours (new corner order), so the selected
        // layer has to be re-applied; otherwise switching to Deviation before a run
        // and running again would silently fall back to the material view.
        if (state.layer !== 'material') applyLayer(state.layer);
      })
      .catch(function (err) { addLog('warn', 'preview unavailable: ' + err.message); });
  }

  function cancelJob() {
    if (!state.running || !state.jobId) return;
    el.cancel.disabled = true;
    setStatus('cancelling', '');
    requestCancel(0);
  }

  // The server answers 409 while the job exists but its CLI process has not been
  // spawned yet: the cancel did not happen, so retry briefly instead of telling
  // the user it did. This mirrors the job manager's accepted flag.
  function requestCancel(attempt) {
    var jobId = state.jobId;
    if (!state.running || !jobId) return;
    fetch(api('/api/cancel'), {
      method: 'POST',
      headers: { 'Content-Type': 'application/json', 'X-AR-Token': TOKEN },
      body: JSON.stringify({ jobId: jobId })
    }).then(function (r) {
      return r.json().then(function (j) { return { status: r.status, body: j }; });
    }).then(function (res) {
      if (res.status === 409) {
        if (attempt < 20) {
          setTimeout(function () { requestCancel(attempt + 1); }, 100);
          return;
        }
        el.cancel.disabled = false;
        addLog('warn', 'the job did not start in time; cancel was not accepted');
        return;
      }
      if (res.status >= 400) {
        el.cancel.disabled = false;
        addLog('error', res.body && res.body.error ? res.body.error : ('cancel failed (' + res.status + ')'));
        return;
      }
      addLog('warn', res.body && res.body.cancelled ? 'cancel requested' : 'job already finished');
    }).catch(function (err) {
      el.cancel.disabled = false;
      addLog('error', err.message);
    });
  }

  function downloadResult() {
    if (!state.jobId) return;
    fetch(api('/api/model', { job: state.jobId }), { headers: { 'X-AR-Token': TOKEN } })
      .then(function (r) {
        if (!r.ok) throw new Error('nothing to save');
        return r.blob();
      })
      .then(function (blob) {
        var a = document.createElement('a');
        var name = state.input ? state.input.name.replace(/\.(obj|glb)$/i, '') : 'model';
        a.href = URL.createObjectURL(blob);
        // The job always writes an .obj (internal/job/params.go), whatever the
        // input container was, so the saved name follows the artifact and not
        // the upload.  A .glb input is remeshed into the same OBJ product.
        a.download = name + '_remeshed.obj';
        document.body.appendChild(a);
        a.click();
        a.remove();
        setTimeout(function () { URL.revokeObjectURL(a.href); }, 5000);
        addLog('info', 'saved ' + a.download);
      })
      .catch(function (err) { addLog('error', err.message); });
  }

  el.run.addEventListener('click', runJob);
  el.cancel.addEventListener('click', cancelJob);
  el.download.addEventListener('click', downloadResult);

  // ---------------------------------------------------------------- viewport
  var MODES = ['shaded', 'both', 'wire'];
  function setMode(mode) {
    if (viewer && viewer.ready) viewer.setMode(mode);
    Array.prototype.forEach.call(el.mode.querySelectorAll('button'), function (b) {
      b.classList.toggle('on', b.getAttribute('data-mode') === mode);
    });
  }
  el.mode.addEventListener('click', function (e) {
    var b = e.target.closest('button[data-mode]');
    if (b) setMode(b.getAttribute('data-mode'));
  });

  // ------------------------------------------------- diagnostic heatmap layers
  //
  // The CLI writes one sidecar per run: the per-vertex values of every measured
  // layer, the palette stops, and the window each layer is coloured through. The
  // browser does not re-measure anything - it samples the stops the CLI wrote, so
  // a colour on screen is the colour a DCC would read out of the sidecar GLB, and
  // the legend's numbers are the numbers in the result event.
  //
  // Why the values are not in the result event: 20k doubles per layer is a few
  // hundred kilobytes of JSON on a line every log reader parses. The result
  // carries the summary and the path; the array is fetched once, on demand.

  // The ramp and the window mapping live in heatmap.js: they are the two pieces of
  // pure logic this layer has, and the only ones a test can pin down.
  var heatmapMath = (typeof window !== 'undefined' && window.HeatmapMath) || null;
  function rampColor(stops, t) {
    if (!heatmapMath) return [0.5, 0.5, 0.5];
    return heatmapMath.rampColor(stops, t);
  }

  // The window the CLI mapped through, so the browser and the sidecar agree. A
  // uniform layer (every vertex the same value) is drawn mid-ramp, which is what
  // the CLI's own normalize() does for it.
  function normalizeValue(layer, value) {
    if (!heatmapMath) return 0.5;
    return heatmapMath.normalizeValue(layer, value);
  }

  function fmtMetric(value, units) {
    if (value === undefined || value === null || !isFinite(value)) return '—';
    if (units === 'count') return String(Math.round(value));
    if (units === 'ratio') return value.toFixed(3);
    return value.toPrecision(3);
  }

  // The legend is the colour bar plus the two numbers a reviewer quotes: p95 (the
  // top of the window) and max (the value that is clipped at the top stop). p50 is
  // in the middle so a reader can see where the bulk of the mesh sits.
  function renderLegend(layer) {
    if (!layer) {
      el.legend.hidden = true;
      return;
    }
    el.legend.hidden = false;
    var units = layer.units || '';
    var title = layer.name + ' · p95 ' + fmtMetric(layer.p95, units) +
      ' · max ' + fmtMetric(layer.max, units) + ' ' + units;
    el.legendTitle.textContent = title;
    var stops = state.diagnostic && state.diagnostic.stops ? state.diagnostic.stops : [];
    el.legendBar.style.background = heatmapMath
      ? heatmapMath.legendGradient(stops, 10)
      : 'transparent';
    var ticks = [['low', layer.window ? layer.window.low : 0],
      ['p50', layer.p50], ['p95', layer.p95], ['max', layer.max]];
    el.legendTicks.innerHTML = '';
    ticks.forEach(function (pair) {
      var span = document.createElement('span');
      span.textContent = pair[0] + ' ' + fmtMetric(pair[1], units);
      el.legendTicks.appendChild(span);
    });
    if (layer.measured !== undefined && layer.skipped > 0) {
      var note = document.createElement('div');
      note.className = 'legend-note';
      note.textContent = 'measured ' + fmtInt(layer.measured) + ' of ' +
        fmtInt(layer.measured + layer.skipped) + ' vertices';
      el.legendTicks.parentNode.appendChild(note);
    }
  }

  function layerByName(name) {
    var d = state.diagnostic;
    if (!d || !d.layers) return null;
    for (var i = 0; i < d.layers.length; i++) {
      if (d.layers[i].name === name) return d.layers[i];
    }
    return null;
  }

  // Fetched once per result, only when a heatmap layer is actually selected: a
  // run that never switches layers never pays for the array.
  function ensureDiagnostic(cb) {
    var d = state.result && state.result.diagnostic;
    if (!d || !d.json) {
      addLog('warn', 'this run exported no heatmap (choose "Quality heatmap" and run again)');
      cb(null);
      return;
    }
    if (state.diagnostic && state.diagnostic.path === d.json) {
      cb(state.diagnostic);
      return;
    }
    if (!state.jobId) { cb(null); return; }
    fetch(api('/api/diagnostic', { job: state.jobId }), { headers: { 'X-AR-Token': TOKEN } })
      .then(function (r) {
        if (!r.ok) throw new Error('heatmap sidecar not available');
        return r.json();
      })
      .then(function (doc) {
        doc.path = d.json;
        state.diagnostic = doc;
        cb(doc);
      })
      .catch(function (err) { addLog('warn', err.message); cb(null); });
  }

  function clearLayer() {
    if (viewer && viewer.ready) viewer.clearVertexValues();
    el.legend.hidden = true;
  }

  function applyLayer(name) {
    state.layer = name;
    Array.prototype.forEach.call(el.layer.querySelectorAll('button'), function (b) {
      b.classList.toggle('on', b.getAttribute('data-layer') === name);
    });
    if (name === 'material') {
      clearLayer();
      return;
    }
    ensureDiagnostic(function (doc) {
      var layer = null;
      if (doc && doc.layers) {
        for (var i = 0; i < doc.layers.length; i++) {
          if (doc.layers[i].name === name) layer = doc.layers[i];
        }
      }
      if (!layer) {
        addLog('warn', 'layer ' + name + ' was not exported by this run');
        clearLayer();
        return;
      }
      if (!viewer || !viewer.ready) {
        renderLegend(layer);
        return;
      }
      var colors = new Array(layer.values.length);
      for (var v = 0; v < layer.values.length; v++) {
        var raw = layer.values[v];
        if (raw === null || raw === undefined) {
          colors[v] = [0.42, 0.44, 0.47];
          continue;
        }
        colors[v] = rampColor(doc.stops, normalizeValue(layer, raw));
      }
      var drawn = viewer.setHeatmap(layer.values, colors);
      renderLegend(layer);
      addLog('info', 'heatmap ' + name + ': ' + fmtInt(drawn) + ' corners, p95 ' +
        fmtMetric(layer.p95, layer.units) + ', max ' + fmtMetric(layer.max, layer.units));
    });
  }

  if (el.layer) {
    el.layer.addEventListener('click', function (e) {
      var b = e.target.closest('button[data-layer]');
      if (b) applyLayer(b.getAttribute('data-layer'));
    });
  }

  // --------------------------------------------------------------- keybinds
  document.addEventListener('keydown', function (e) {
    var typing = /^(INPUT|TEXTAREA|SELECT)$/.test(e.target.tagName);
    if (e.key === 'Enter' && (e.ctrlKey || e.metaKey)) {
      e.preventDefault();
      runJob();
      return;
    }
    if (e.key === 'Escape') {
      if (state.running) { e.preventDefault(); cancelJob(); }
      return;
    }
    if (typing || e.ctrlKey || e.metaKey || e.altKey) return;
    var k = e.key.toLowerCase();
    if (k === 'w') {
      var cur = MODES.indexOf(viewer && viewer.mode ? viewer.mode : 'shaded');
      setMode(MODES[(cur + 1) % MODES.length]);
    } else if (k === 'o') {
      el.file.click();
    } else if (k === 'd') {
      downloadResult();
    } else if (k === 'l') {
      el.logToggle.click();
    } else if (k === 'f') {
      if (viewer && viewer.ready) { viewer.reset(); addLog('info', 'view reset'); }
    }
  });

  // ------------------------------------------------------------------- boot
  function boot() {
    initParams();
initPresets();
    busy(false);
    fetch(api('/api/info'), { headers: { 'X-AR-Token': TOKEN } })
      .then(function (r) {
        if (!r.ok) throw new Error('info failed (' + r.status + ')');
        return r.json();
      })
      .then(function (info) {
        el.verChip.textContent = 'v' + info.version;
        if (info.cli && info.cli.found) {
          el.cliChip.classList.add('ok');
          el.cliText.textContent = 'CLI ' + (info.cli.version || 'found');
          el.cliChip.title = info.cli.path;
          addLog('info', 'CLI: ' + info.cli.path + ' (' + (info.cli.version || 'unknown') + ', via ' +
            (info.cli.source || '?') + ')');
        } else {
          el.cliChip.classList.add('bad');
          el.cliText.textContent = 'CLI not found';
          el.cliChip.title = 'pass --cli PATH when starting autoremesher-gui';
          addLog('error', 'autoremesher CLI not found — start the GUI with --cli PATH');
        }
        addLog('info', 'session ' + info.platform + ', ' + info.cpus + ' cpus');
      })
      .catch(function (err) {
        el.cliChip.classList.add('bad');
        el.cliText.textContent = 'backend unreachable';
        addLog('error', err.message);
      });
    addLog('info', 'keys: Ctrl+Enter run · Esc cancel · W wireframe · O open · D download · L log · F fit');
  }

  boot();
})();
