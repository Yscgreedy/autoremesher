#!/usr/bin/env python3
"""Independence-test robustness for the FR-DP matrix in ARCHITECTURE.md section 3.

Run:  python audit/axiom/probe_matrix_variants.py

The matrix is definition-dependent, so this script makes the two decisions
explicit instead of burying them:

  * FR2's promise.  The adopted reading (2026-11-28) is the SOLVE PREDICTION:
    |predicted - requested| <= tolerance.  Under it FR2 depends on DP2 and DP11
    only.  The alternative DELIVERY COUNT reading (delivered quads, which include
    hole-fill and mirror faces) would add FR2<-DP6 and FR2<-DP8.  Both readings
    are measured below; the leaf-elimination verdict is the same for both (6/10),
    so the choice moves the cell count, not the axiom-one verdict.

  * FR5<-DP6.  Capping an odd-length hole ring necessarily emits a triangle
    (src/core/extract/quadextractor_holes.cpp:402-404, :414-416) and a 3-edge
    hole becomes one outright (:444-453), so hole capping changes the quad ratio
    and therefore FR5.  V3 is where leaf elimination breaks; it is the single
    load-bearing cell of the whole matrix.

Where the base stands now (P2-REFACTOR-PLAN.md F9): audit/triangulate.py reads
audit/axiom/matrix.json, which is the 28-cell table of ARCHITECTURE.md section 2.3 and
is compared cell by cell with the document by its --check mode.  That file is V3 below,
so the two scripts agree on the published matrix; BASE here stays V0 (24 cells) because
V0..V5 are deltas from the as-published table and V3 is the variant that isolates the
load-bearing cell.
"""
import copy

# FR2 = solve prediction (adopted reading).
FR2_SOLVE = ["DP2", "DP11"]
# FR2 = delivery count (the alternative). Which one is in force is declared in
# ARCHITECTURE.md section 3.1; both are exercised below.
FR2_DELIVERY = ["DP2", "DP11", "DP6", "DP8"]

BASE = {
    "FR1  input parse + measure":       ["DP1"],
    "FR2  quad budget promise":         list(FR2_SOLVE),
    "FR3  feature/boundary keep":       ["DP3", "DP5"],
    "FR4  guidance field effect":       ["DP2", "DP4"],
    "FR5  topology quality":            ["DP2", "DP4", "DP5"],
    "FR6  shells and holes":            ["DP5", "DP6"],
    "FR7  bakeable UV":                 ["DP5", "DP7"],
    "FR8  symmetry":                    ["DP5", "DP8"],
    "FR9  observability and report":    ["DP1", "DP5", "DP6", "DP9", "DP11"],
    "FR10 config contract + selection": ["DP5", "DP9", "DP10"],
}


def test1_prefix(matrix):
    """Greedy prefix order: can every X sit at or below the diagonal?"""
    rows = copy.deepcopy(matrix)
    assigned, placed = set(), []
    while rows:
        pick = None
        for name, cols in rows.items():
            fresh = [c for c in cols if c not in assigned]
            if len(fresh) <= 1:
                pick = (name, fresh)
                break
        if pick is None:
            break
        name, fresh = pick
        assigned |= set(fresh)
        placed.append(name)
        del rows[name]
    return len(placed), len(matrix), list(rows)


def test2_leaf(matrix):
    """Leaf elimination: is there a DP with exactly one remaining owner?"""
    rows = copy.deepcopy(matrix)
    order, stuck = [], []
    while rows:
        owners = {}
        for name, cols in rows.items():
            for col in cols:
                owners.setdefault(col, []).append(name)
        victim = None
        for dp, frs in owners.items():
            if len(frs) == 1:
                victim = (dp, frs[0])
                break
        if victim is None:
            stuck = list(rows)
            break
        dp, fr = victim
        rows.pop(fr, None)
        for name in rows:
            rows[name] = [c for c in rows[name] if c != dp]
        order.append((fr, dp))
    return len(order), len(matrix), stuck


def variants():
    v0 = copy.deepcopy(BASE)
    yield "V0 as published (f2caa27)", v0

    v1 = copy.deepcopy(v0)
    v1["FR10 config contract + selection"] += ["DP2", "DP11"]
    yield "V1 + FR10<-DP2,DP11 (budget gate)", v1

    v2 = copy.deepcopy(v1)
    v2["FR6  shells and holes"] += ["DP1"]
    yield "V2 + FR6<-DP1 (open boundary)", v2

    v3 = copy.deepcopy(v2)
    v3["FR5  topology quality"] += ["DP6"]
    yield "V3 + FR5<-DP6  (LOAD-BEARING: 10/10 -> 6/10)", v3

    v4 = copy.deepcopy(v3)
    v4["FR2  quad budget promise"] = list(FR2_DELIVERY)
    yield "V4 as V3 + FR2 delivery reading", v4

    v5 = copy.deepcopy(v3)
    v5["FR5  topology quality"] = ["DP2", "DP4", "DP5"]
    yield "control: V3 minus FR5<-DP6", v5


def main():
    print("%-50s %-14s %-26s %s" % ("variant", "prefix order", "leaf elimination", "X"))
    for name, matrix in variants():
        placed, total, stuck1 = test1_prefix(matrix)
        elim, total2, stuck2 = test2_leaf(matrix)
        cells = sum(len(cols) for cols in matrix.values())
        print("%-50s %2d/%-2d %-8s %2d/%-2d %-14s %d" % (
            name, placed, total, "FAIL" if stuck1 else "pass",
            elim, total2,
            "FAIL:" + ",".join(s.split()[0] for s in stuck2[:4]) if stuck2 else "pass",
            cells))
    print()
    print("Reading: leaf elimination holds until FR5<-DP6 (V3) and then cannot")
    print("recover. The control row shows that cell is the only reason: remove it")
    print("and 10/10 comes back. FR2's reading (V3 vs V4) does not change the")
    print("verdict, only the cell count.")


if __name__ == "__main__":
    main()
