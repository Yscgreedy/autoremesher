#!/usr/bin/env bash
# Incremental fan-in probe: after each single-header change, how many TUs rebuild?
set -u
cd /e/AI/autoremesher || exit 1
O=build/reaudit-split/out
clean() { ninja -C "$O" -k 0 >/dev/null 2>&1; }          # builds all objects; link may fail (TBB), expected
count() { ninja -C "$O" -n 2>/dev/null | grep -c 'Building CXX object'; }
timeit() { s=$(date +%s%N); ninja -C "$O" -k 0 >/dev/null 2>&1; e=$(date +%s%N); echo $(( (e-s)/1000000 )); }

echo "== baseline =="
clean; echo "baseline_dirty=$(count)"
for h in src/core/base/positionkey.h src/core/geom/topologystats.h src/core/extract/quadextractor_internal.h src/core/pipeline/autoremesher_internal.h src/core/pipeline/autoremesher.h include/AutoRemesher/Vector3 src/core/base/vector3.h; do
  touch "/e/AI/autoremesher/$h"
  d=$(count)
  ms=$(timeit)
  printf '%-48s recompile_TUs=%2d  rebuild_ms=%d\n' "$h" "$d" "$ms"
done
echo "total_TUs=$(ninja -C "$O" -t targets all 2>/dev/null | grep -c 'CXX object')"
