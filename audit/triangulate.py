
M = {
 "FR1 输入解析与度量": ["DP1"],
 "FR2 预算可控":       ["DP2","DP4","DP5"],
 "FR3 特征与边界保持": ["DP3","DP5"],
 "FR4 引导场生效":     ["DP2","DP4"],
 "FR5 拓扑质量":       ["DP2","DP4","DP5"],
 "FR6 多壳体与孔洞":   ["DP5","DP6"],
 "FR7 UV 可打包":      ["DP5","DP7"],
 "FR8 对称性":         ["DP5","DP8"],
 "FR9 可观测与报告":   ["DP1","DP5","DP6","DP9"],
 "FR10 契约与选优":    ["DP5","DP9","DP10"],
}
assigned, placed, steps = set(), [], []
rows = dict(M)
while rows:
    pick = None
    for r, cols in rows.items():
        new = [c for c in cols if c not in assigned]
        if len(new) <= 1:
            pick = (r, new); break
    if pick is None:
        break
    r, new = pick
    assigned |= set(new); placed.append(r); del rows[r]
    steps.append("place %-22s with new DP %s" % (r, new or "-"))
print("\n".join(steps))
print("\nplaced %d/%d FRs; triangulable = %s" % (len(placed), len(M), not rows))
if rows:
    print("stuck rows:")
    for r, cols in rows.items():
        print("   %-22s needs %s  (unassigned: %s)" % (r, cols, [c for c in cols if c not in assigned]))
    print("unassigned DPs:", sorted(assigned))
