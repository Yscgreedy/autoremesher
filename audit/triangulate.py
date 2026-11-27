#!/usr/bin/env python3
"""Two independence tests on the current FR-DP matrix (ARCHITECTURE.md section 3).

Test 1 - prefix (weak lower triangular): can FRs and DPs be ordered so that every X sits
at or below the diagonal?  Greedy: place an FR whose unplaced columns number <= 1.

Test 2 - leaf elimination (unique owner): repeatedly remove a DP that only one remaining
FR depends on, together with that FR.  If every row goes, no DP is shared as the *last*
thing to change for two FRs, i.e. the dependencies can be ordered without a cycle.
"""

M = {
 "FR1  input parse + measure":       ["DP1"],
 "FR2  quad budget promise":         ["DP2", "DP11"],
 "FR3  feature/boundary keep":       ["DP3", "DP5"],
 "FR4  guidance field effect":       ["DP2", "DP4"],
 "FR5  topology quality":            ["DP2", "DP4", "DP5"],
 "FR6  shells and holes":            ["DP5", "DP6"],
 "FR7  bakeable UV":                 ["DP5", "DP7"],
 "FR8  symmetry":                    ["DP5", "DP8"],
 "FR9  observability and report":    ["DP1", "DP5", "DP6", "DP9", "DP11"],
 "FR10 config contract + selection": ["DP5", "DP9", "DP10"],
}

print("test 1 - prefix order (weak lower triangular)")
rows = dict(M)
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
print("  placed %d/%d, triangularisable = %s" % (len(placed), len(M), not rows))
for name, cols in rows.items():
    print("    stuck: %-34s needs %s" % (name, cols))

print()
print("test 2 - leaf elimination (one owner per DP)")
rows = dict(M)
order = []
while rows:
    owners = {}
    for name, cols in rows.items():
        for c in cols:
            owners.setdefault(c, []).append(name)
    leaf = next(((c, names[0]) for c, names in sorted(owners.items()) if len(names) == 1), None)
    if leaf is None:
        break
    dp, fr = leaf
    order.append((fr, dp))
    del rows[fr]
print("  eliminated %d/%d rows" % (len(order), len(M)))
for fr, dp in order:
    print("    %-34s <- last DP %s" % (fr, dp))
print("  remaining rows: %s" % (sorted(rows) if rows else "none"))
print()
print("verdict: %s" % ("acyclic unique-owner order exists (decoupled, not strictly "
                       "lower triangular)" if not rows else "an irreducible core remains"))
