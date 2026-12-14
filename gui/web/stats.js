/* The result overlay's stat pills (#165): the six headline counts, the deviation
   and peak-memory readouts, and the six detail chips the CLI's extra blocks feed.

   Why this is its own file and not inlined in app.js: the chip builders are pure
   functions of the CLI's result event, so they are what a test can pin down. A
   wrong basis or a chip that renders "0" for a measurement nobody made is exactly
   the failure this overlay exists to avoid.

   Dual mode on purpose: a browser gets window.StatsChips, node (the Go test that
   runs this file) gets module.exports. No bundler, no imports - the surrounding
   page is hand-written ES5 and this follows it. */
(function (root, factory) {
  var api = factory();
  if (typeof module === 'object' && module.exports) {
    module.exports = api;
  } else {
    root.StatsChips = api;
  }
})(typeof self !== 'undefined' ? self : this, function () {
  'use strict';

  // Kept byte-for-byte in step with the overlay's own spelling: an absent value
  // reads as an em dash, never as 0.
  function fmtInt(n) {
    if (n === undefined || n === null || isNaN(n)) return '—';
    return Number(n).toLocaleString('en-US');
  }

  // A chip is the only unit this overlay speaks: a label and a value on the pill the
  // viewport already styles (.stat / .stat b). The label is a literal from this file
  // and the value goes in through textContent, so a path or a CLI message can never
  // be read as markup.
  function statChip(document, label, value, title) {
    var chip = document.createElement('div');
    chip.className = 'stat';
    chip.innerHTML = label + ' <b></b>';
    chip.querySelector('b').textContent = value;
    if (title) chip.title = title;
    return chip;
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
  // ------------------------------------------------------- result detail chips
  // The six counts above were the whole result when the CLI reported seven numbers.
  // It now also says what the budget was judged against, which recoveries the run
  // absorbed, and whether the mirror plane was estimated - evidence a reader would
  // otherwise have to dig out of docs/cli-protocol.md. Each chip appears only when
  // its block carries something to read, so a healthy run keeps the pills it had.
  var COVERAGE_LOW = 0.2; // below this the cover was mostly empty (diagnosticsJson in src/cli/cli_report.cpp)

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
  function budgetChip(document, r) {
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
    return statChip(document, 'budget', text, title);
  }

  // "extraction 1.048 · post-work 1.169": the two halves of the yield. The first is
  // the cover's promise measured against what the extractor produced (extracted /
  // predicted); the second is what hole filling, the mirror and cleanup did to that
  // count (delivered / extracted). One number would hide which half moved.
  function yieldChip(document, r) {
    var b = r.budget;
    if (!b) return null;
    var parts = [];
    if (b.qexYield > 0) parts.push('extraction ' + b.qexYield.toFixed(3));
    if (b.postGain > 0) parts.push('post-work ' + b.postGain.toFixed(3));
    if (!parts.length) return null;
    return statChip(document, 'yield', parts.join(' · '), 'qexYield = extracted/predicted, postGain = delivered/extracted');
  }

  // Diagnostics are silent on a healthy run, so the chip exists only when a counter
  // moved or the lowest cover coverage fell under the threshold. qexCoverageMin 0 is
  // "not measured" (a run that took no cover path), not "empty cover".
  function diagnosticsChip(document, r) {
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
    return statChip(document, 'diagnostics', bits.join(' · '),
      lowCover ? 'the fast extraction path covered only part of the mesh, so the surface can read sparse' : '');
  }

  // "plane ~2.141 (estimated)": shown only when the plane came from the mesh.
  // planeExplicit true means the caller named it, and an estimate of 0 is "not
  // measured", so neither is worth a pill.
  function symmetryChip(document, r) {
    var s = r.symmetry;
    if (!s || s.planeExplicit || !s.planeEstimate) return null;
    var title = s.matchPct > 0 ? 'mirror match ' + s.matchPct.toFixed(1) + '% of the vertices' : '';
    return statChip(document, 'plane', '~' + s.planeEstimate.toFixed(3) + ' (estimated)', title);
  }

  function upsampleChip(document, r) {
    var u = r.upsample;
    if (!u || !u.applied) return null;
    var prefix = (u.mode ? u.mode + ' ' : '') + 'L' + u.levels;
    return statChip(document, 'upsample', prefix + ' · ' + fmtInt(u.trianglesBefore) + ' → ' + fmtInt(u.trianglesAfter) + ' tris',
      u.creaseEdges + ' crease edge(s) locked');
  }

  // "heatmaps 3 · dev p95 0.0205": what --export-diagnostic wrote, and the number
  // the layer switch will label its bar with. A run without the flag has no block,
  // so the pill does not appear at all.
  function heatmapChip(document, r) {
    var d = r.diagnostic;
    if (!d || !d.layers || !d.layers.length) return null;
    var dev = null;
    for (var i = 0; i < d.layers.length; i++) {
      if (d.layers[i].name === 'deviation') dev = d.layers[i];
    }
    var text = d.layers.length + (d.layers.length === 1 ? ' layer' : ' layers');
    if (dev) text += ' · dev p95 ' + fmtDev(dev.p95);
    return statChip(document, 'heatmaps', text, 'switch the viewport to a heatmap layer to see it');
  }

  // The pills for one result, in the order the overlay shows them: the headline
  // counts first, then the detail chips that have something to say.  Returning the
  // list instead of touching the DOM is what lets a test read it.
  function build(document, r) {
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
    var chips = [budgetChip(document, r), yieldChip(document, r), diagnosticsChip(document, r),
      symmetryChip(document, r), upsampleChip(document, r), heatmapChip(document, r)];
    for (var i = 0; i < chips.length; i++) {
      if (chips[i]) items.push(chips[i]);
    }
    return items;
  }

  // render() writes build()'s list onto the overlay: a label/value pair becomes a
  // plain pill, a pair whose second element is a node is a chip that already knows
  // how to present itself.
  function render(document, container, r) {
    container.innerHTML = '';
    var items = build(document, r);
    for (var i = 0; i < items.length; i++) {
      var item = items[i];
      if (typeof item[1] === 'string') {
        container.appendChild(statChip(document, item[0], item[1], item[0] === 'output' ? item[1] : ''));
      } else {
        container.appendChild(item);
      }
    }
    container.hidden = false;
  }

  return {
    fmtInt: fmtInt,
    fmtDev: fmtDev,
    statChip: statChip,
    budgetChip: budgetChip,
    yieldChip: yieldChip,
    diagnosticsChip: diagnosticsChip,
    symmetryChip: symmetryChip,
    upsampleChip: upsampleChip,
    heatmapChip: heatmapChip,
    build: build,
    render: render
  };
});
