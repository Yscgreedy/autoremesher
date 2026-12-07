/* Diagnostic heatmap maths for the viewport (#107): sampling the CLI's palette
   stops and mapping a measured value into that ramp.

   Why this is its own file and not inlined in app.js: these two functions are the
   only pure logic the heatmap layer has, and they are what a test can actually
   pin down. A wrong window here shows up as "the ramp is drawn but every face is
   the same colour", which is the failure mode the whole feature exists to avoid.

   Dual mode on purpose: a browser gets window.HeatmapMath, node (the Go test that
   runs this file) gets module.exports. No bundler, no imports - the surrounding
   viewer is hand-written ES5 and this follows it. */
(function (root, factory) {
  var api = factory();
  if (typeof module === 'object' && module.exports) {
    module.exports = api;
  } else {
    root.HeatmapMath = api;
  }
})(typeof self !== 'undefined' ? self : this, function () {
  'use strict';

  // rampColor samples a stop table the CLI wrote (0..1 RGB triples) with the same
  // linear interpolation diagnosticPaletteColor uses, so a colour on screen is the
  // colour the sidecar GLB carries.
  function rampColor(stops, t) {
    if (!stops || !stops.length) return [0.5, 0.5, 0.5];
    if (!isFinite(t)) t = 0.5;
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    var last = stops.length - 1;
    var scaled = t * last;
    var lower = Math.floor(scaled);
    if (lower < 0) lower = 0;
    if (lower > last) lower = last;
    var upper = lower < last ? lower + 1 : last;
    var f = scaled - lower;
    var a = stops[lower];
    var b = stops[upper];
    return [a[0] + f * (b[0] - a[0]), a[1] + f * (b[1] - a[1]), a[2] + f * (b[2] - a[2])];
  }

  // normalizeValue maps one measured value through the layer's window.
  //
  // The window is the CLI's (p05..p95 for the continuous layers, a fixed [3,5] for
  // valence); this only applies it, so the browser and the sidecar cannot disagree.
  // An unmeasured entry (null / NaN) returns NaN and is drawn grey by the caller.
  function normalizeValue(layer, value) {
    if (value === null || value === undefined) return NaN;
    if (typeof value !== 'number' || !isFinite(value)) return NaN;
    var w = (layer && layer.window) || {};
    if (layer && layer.name === 'valence') {
      // Valence is discrete and the CLI pins its window to [3, 5] so the quad value
      // sits mid-ramp; a window the CLI did send wins, so this stays one definition
      // when that constant moves.
      var lo = w.low === undefined ? 3 : w.low;
      var hi = w.high === undefined ? 5 : w.high;
      if (!(hi > lo)) return 0.5;
      return clamp01((value - lo) / (hi - lo));
    }
    if (w.low === undefined || w.high === undefined) return 0.5;
    if (!(w.high > w.low)) return 0.5; // uniform layer: the CLI's own fallback
    return clamp01((value - w.low) / (w.high - w.low));
  }

  function clamp01(t) {
    if (!(t > 0)) return 0;
    return t > 1 ? 1 : t;
  }

  // legendGradient is the CSS the colour bar is painted with: 11 samples of the
  // same ramp the mesh uses, so the bar cannot show a hue the surface does not.
  function legendGradient(stops, steps) {
    var n = steps || 10;
    var parts = [];
    for (var i = 0; i <= n; i++) {
      var c = rampColor(stops, n === 0 ? 0 : i / n);
      parts.push('rgb(' + Math.round(c[0] * 255) + ',' + Math.round(c[1] * 255) + ',' +
        Math.round(c[2] * 255) + ')');
    }
    return 'linear-gradient(to right,' + parts.join(',') + ')';
  }

  return { rampColor: rampColor, normalizeValue: normalizeValue, legendGradient: legendGradient };
});
