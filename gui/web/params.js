/* The parameter form's state and clamping rules (#165): the values behind the
   sliders, the per-type coercion each row applies, and the presets that move four
   of them at once.

   Why this is its own file and not inlined in app.js: the clamp/snap arithmetic is
   the part that can be wrong silently.  A log slider whose rounding drifts, or a
   text row whose empty default is coerced to "0", produces a request the CLI
   rejects - which reads to the user as "the Run button does nothing".  Those rules
   are pure functions of a spec, so they are what a test can pin down.

   Dual mode on purpose: a browser gets window.Params, node (the Go test that runs
   this file) gets module.exports.  No bundler, no imports - the surrounding page is
   hand-written ES5 and this follows it. */
(function (root, factory) {
  var api = factory();
  if (typeof module === 'object' && module.exports) {
    module.exports = api;
  } else {
    root.Params = api;
  }
})(typeof self !== 'undefined' ? self : this, function () {
  'use strict';

  // An empty data-default is a real value for a text row (--lods has no default),
  // and "|| '0'" turned it into the string "0": the LOD list then read "0" on every
  // run and validation rejected it, which made the page's Run button fail on every
  // request.  Only a missing attribute falls back.
  function defaultValue(spec) {
    return spec.def === null || spec.def === undefined ? '0' : spec.def;
  }

  // The value a row holds when the page first loads, by row type.
  function initialValue(spec) {
    var def = defaultValue(spec);
    if (spec.type === 'bool') return def === 'true';
    if (spec.type === 'select' || spec.type === 'text') return def;
    return Number(def);
  }

  // Clamp an int/float row.  The bounds come from the row's data-min/data-max; a
  // non-finite entry falls back to the default rather than to 0, because a cleared
  // field means "I did not type anything", not "I typed zero".
  function clampNumber(value, spec, round) {
    var def = Number(defaultValue(spec));
    // Number('') is 0, not NaN - and a cleared field means "I typed nothing", not
    // "I typed zero".  Coercing it to 0 would drop a slider to a floor the user
    // never asked for, so the empty string takes the default path with NaN.
    var v = String(value).trim() === '' ? NaN : Number(value);
    if (!isFinite(v)) v = def;
    var lo = Number(spec.min || 0);
    var hi = Number(spec.max || 0);
    if (round) v = Math.round(v);
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    return v;
  }

  // A log row's slider travels 0..1000 over [min, max] geometrically, so the
  // round-trip through the slider is lossy by design: the number field is the
  // authority and the slider follows it.
  function toSlider(value, spec) {
    if (spec.type !== 'log') return value;
    var min = Number(spec.min);
    var max = Number(spec.max);
    var v = Math.min(max, Math.max(min, value));
    return Math.round(1000 * Math.log(v / min) / Math.log(max / min));
  }

  function fromSlider(position, spec) {
    if (spec.type !== 'log') return Number(position);
    var min = Number(spec.min);
    var max = Number(spec.max);
    return Math.round(min * Math.pow(max / min, position / 1000));
  }

  // Blur is where a half-typed value becomes a legal one: the float rows snap to
  // four decimals so the request does not carry 0.30000000000000004, and the log
  // rows round to the integer the slider can represent.
  function snapOnBlur(value, spec) {
    var def = Number(defaultValue(spec));
    var v = String(value).trim() === '' ? NaN : Number(value);
    if (!isFinite(v)) v = def;
    var max = Number(spec.max);
    var lo = Math.min(Number(spec.min), max);
    if (v < lo) v = lo;
    if (v > max) v = max;
    var snapped;
    if (spec.type === 'log') {
      snapped = Math.round(v);
    } else {
      var step = Number(spec.step || '1');
      snapped = Math.round(v / step) * step;
      snapped = Number(snapped.toFixed(4));
    }
    return snapped;
  }

  // Keeping the params object in one place is what makes collectParams() a copy
  // instead of a DOM walk: the DOM is the view, this is the model.
  function createState() {
    return {};
  }

  function setValue(state, name, value) {
    state[name] = value;
  }

  function valueOf(state, name) {
    return state[name];
  }

  // The request body the Run button posts: the uploaded input plus every row.
  function collect(state, inputId) {
    var out = { inputId: inputId || '' };
    Object.keys(state).forEach(function (k) { out[k] = state[k]; });
    return out;
  }

  return {
    defaultValue: defaultValue,
    initialValue: initialValue,
    clampNumber: clampNumber,
    toSlider: toSlider,
    fromSlider: fromSlider,
    snapOnBlur: snapOnBlur,
    createState: createState,
    setValue: setValue,
    valueOf: valueOf,
    collect: collect
  };
});
