#!/usr/bin/env bash
# Probe: compile each module's TUs with only its declared lower layers visible.
set -u
cd /e/AI/autoremesher || exit 1
FL="-std=c++17 -Iinclude -Ithirdparty/eigen -Ithirdparty/meshoptimizer/src -Ithirdparty/isotropicremesher -Ithirdparty/tbb/include -DNOMINMAX -D_USE_MATH_DEFINES -D__TBB_NO_IMPLICIT_LINKAGE=1"
declare -A ALLOW=( [base]="base" [geom]="base geom" [numeric]="base numeric" [field]="base geom numeric field" [cover]="base geom numeric cover" [param]="base geom numeric field cover param" [extract]="base geom numeric field cover param extract" [pipeline]="base geom numeric field cover param extract pipeline" )
for m in base geom numeric field cover param extract pipeline; do
  root=build/reaudit-split/iso/$m
  rm -rf "$root"; mkdir -p "$root/core"
  for a in ${ALLOW[$m]}; do ln -s "/e/AI/autoremesher/src/core/$a" "$root/core/$a"; done
  pass=0; fail=0; first=""
  for f in src/core/$m/*.cpp; do
    out=$(g++ $FL -I"$root" -fsyntax-only "$f" 2>&1); rc=$?
    if [ $rc -eq 0 ]; then pass=$((pass+1)); else fail=$((fail+1)); [ -z "$first" ] && first=$(printf '%s\n' "$out" | grep -m1 'error:' | cut -c1-150); fi
  done
  printf '%-9s pass=%d fail=%d  %s\n' "$m" "$pass" "$fail" "$first"
done
