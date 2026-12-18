#!/usr/bin/env python3
"""Audit the metric inventory and report scoped, observed evidence without running workloads."""

import argparse
import hashlib
import json
import math
from pathlib import Path
import re
import sys

import engineering_bench

ROOT = Path(__file__).resolve().parents[2]
INVENTORY = ROOT / "tools/metrics/coverage_inventory.json"
REGISTRY = ROOT / "tools/gates/manifest.json"
GROUPS = {
    "topology", "preservation", "fidelity", "usability", "uv", "robustness", "diagnostics",
}
PRIORITIES = {"P0", "P1", "P2", "diagnostic", "not_applicable"}
GATE_STATES = {"pass", "fail", "skip", "known_failure"}
BASES = {"absolute", "no_regression", "measurement", "diagnostic"}
EVIDENCE_LANES = ("local_real", "synthetic_ci")
METRIC_EXTRA_GROUPS = {
    "seconds": "robustness",
    "boundary_pierced_ring_pct": "diagnostics",
    "boundary_edge_count": "diagnostics",
    "boundary_loop_count": "diagnostics",
}
SHA256 = re.compile(r"[a-f0-9]{64}")
COUNT_FIELDS = {
    "animations", "boundary_edges", "boundary_edge_count", "boundary_loop_count", "images", "meshes",
    "non_manifold_edges", "output_triangles", "quads", "self_intersections", "skins", "valence_above_six",
    "valence_max", "valence_max_boundary", "valence_max_interior",
}
BOUNDED_PERCENT_FIELDS = {
    "angle_60_120_pct", "boundary_pierced_ring_pct", "crease_align_within15_pct", "crease_cov_pct",
    "poles_pct", "quad_ratio_pct", "ring_closed_pct", "sj_neg_pct", "spiral_ring_pct",
}



def unique_object(pairs):
    value = {}
    for key, item in pairs:
        require(key not in value, f"duplicate JSON key {key!r}")
        value[key] = item
    return value


def load(path):
    document = json.loads(Path(path).read_text(encoding="utf-8"), object_pairs_hook=unique_object)
    require(isinstance(document, dict), f"{Path(path).name}: expected a JSON object at the root")
    return document


def require(condition, message):
    if not condition:
        raise ValueError(message)


def valid_number(value):
    return type(value) in (float, int) and math.isfinite(value)


def metric_number(field, value):
    if not valid_number(value):
        return False
    if field in COUNT_FIELDS:
        return type(value) is int and value >= 0
    if field in BOUNDED_PERCENT_FIELDS:
        return 0 <= value <= 100
    if field in {"normal_p95_deg", "twist_p95_deg"}:
        return 0 <= value <= 180
    if field in {"sj_min", "sj_p05", "volume_err_pct"}:
        return True  # signed producer fields
    return value >= 0


def local_rules():
    # Existing runner constants are the authoritative policy; do not copy thresholds.
    sys.path.insert(0, str(ROOT / "tools/gates"))
    from local_real_assets import PARETO_RULES, TIER_A_LIMITS
    return PARETO_RULES, TIER_A_LIMITS


def case_key(row):
    name, target = row["name"], row["target_quads"]
    require(isinstance(name, str) and name and "@" not in name, "invalid case name")
    require(type(target) is int and target > 0, f"{name}: invalid target")
    return f"{name}@{target}"


def case_rows(report):
    rows = {}
    for row in report["cases"]:
        key = case_key(row)
        require(key not in rows, f"duplicate case {key}")
        rows[key] = row
    require(bool(rows), "no cases in the report")
    return rows


def verify_inventory(inventory, registry, root=ROOT):
    """Fail when requirements, source identities or recorded fixture/field classifications drift."""
    require(inventory["schema"] == 1, "unsupported inventory schema")
    require(set(inventory["groups"]) == GROUPS, "incorrect required group inventory")
    gates = {gate["id"]: gate for gate in registry["gates"]}
    for key, source in inventory["sources"].items():
        require(source["lane"] in {*EVIDENCE_LANES, "optional", "none"}
                and source["basis"] in BASES and bool(source["detail"]), f"{key}: invalid source")
        if "gate" in source:
            require(source["gate"] in gates, f"{key}: unknown registered gate {source['gate']}")
            require(gates[source["gate"]]["ci"] == (source["lane"] == "synthetic_ci"),
                    f"{key}: declared CI/local lane differs from the registered gate")
        if "path" in source:
            require((root / source["path"]).is_file(), f"{key}: missing producer {source['path']}")

    baselines = {}
    for lane, spec in inventory["baselines"].items():
        rows = case_rows(load(root / spec["path"]))
        cases = {key: row.get("category", "synthetic") for key, row in rows.items()}
        fields = {field for row in rows.values() for field in row}
        require(cases == spec["cases"], f"{lane}: classify added/removed/re-categorized baseline cases")
        require(fields == spec["fields"].keys(),
                f"{lane}: field inventory differs; unclassified={sorted(fields - spec['fields'].keys())}, "
                f"stale={sorted(spec['fields'].keys() - fields)}")
        require(set(spec["fields"].values()) <= GROUPS | {"metadata"}, f"{lane}: unrecognized field group")
        for field in {"ring_closed_pct", "spiral_ring_pct"} & fields:
            require(spec["fields"][field] == "diagnostics", f"{lane}: {field} must remain diagnostic")
        baselines[lane] = rows

    require(bool(inventory["profiles"]), "no asset profiles")
    seen = {"real": set(), "engineering": set()}
    known_sources = inventory["sources"].keys()
    for profile, spec in inventory["profiles"].items():
        require(set(spec["groups"]) == GROUPS, f"{profile}: missing/unknown group")
        require(bool(spec["scope"]), f"{profile}: missing scope")
        for group, cell in spec["groups"].items():
            prefix = f"{profile}.{group}"
            priority, checks = cell["priority"], cell["checks"]
            require(priority in PRIORITIES and bool(cell["gap"]), f"{prefix}: invalid applicability or gap")
            require(group == "diagnostics" or priority != "diagnostic", f"{prefix}: wrong diagnostics priority")
            require(group != "diagnostics" or priority in {"diagnostic", "not_applicable"},
                    f"{prefix}: diagnostics never gate")
            require(bool(checks) and len(checks) == len(set(checks)) and set(checks) <= known_sources,
                    f"{prefix}: empty, duplicate or unknown check")
            require("none" not in checks or checks == ["none"], f"{prefix}: contradictory coverage")
            require(priority != "not_applicable" or checks == ["none"], f"{prefix}: evidence for N/A")
            for qualifier in cell.get("qualifiers", []):
                require(qualifier["priority"] in PRIORITIES
                        and qualifier["applicability"] in {"optional", "conditional", "not_applicable"}
                        and bool(qualifier["scope"]), f"{prefix}: invalid submetric applicability")
        for key in spec["real_cases"]:
            require(key in baselines["real"] and baselines["real"][key]["category"] in spec["real_categories"],
                    f"{profile}: unmapped or wrong-scope local case {key}")
            require(key not in seen["real"], f"duplicate local case profile {key}")
            seen["real"].add(key)
        for key in spec["synthetic"]:
            require(key in baselines["engineering"] and key not in seen["engineering"],
                    f"{profile}: unmapped or duplicate synthetic case {key}")
            seen["engineering"].add(key)
    for lane, keys in seen.items():
        require(keys == baselines[lane].keys(), f"{lane}: every baseline case must belong to exactly one profile")
    rule_fields = {metric for metric, _, _ in engineering_bench.PARETO_RULES}
    require(rule_fields <= inventory["baselines"]["engineering"]["fields"].keys(),
            "classify all engineering regression rule fields")
    real_pareto, real_floors = local_rules()
    local_fields = {metric for metric, _, _ in (*real_pareto, *real_floors)}
    require(local_fields <= inventory["baselines"]["real"]["fields"].keys(),
            "classify all local rollback/absolute rule fields")
    return baselines


def gate_status(row, states):
    status, code = row["status"], row.get("exit")
    require(status in states and (status == "pass" and type(code) is int and code == 0
                                  or status == "fail" and type(code) is int and code != 0
                                  or status in {"skip", "known_failure"} and code is None),
            "inconsistent runner status and exit")
    return status


def gate_receipt(report, registry_digest, gate_ids):
    """Validate runner JSON as context, not proof a command executed (e.g. dry runs)."""
    require(report.get("schema") == 1 and report.get("registry_sha256") == registry_digest,
            "runner receipt is not from this gate registry")
    selection, selected = report["selection"], report["selected"]
    require(type(selection["strict"]) is bool and isinstance(selected, list) and bool(selected)
            and len(selected) == len(set(selected)) and set(selected) <= gate_ids, "invalid gate selection")
    statuses, first_error = {}, None
    for index, row in enumerate(report["results"]):
        require(index < len(selected) and row["id"] == selected[index], "runner results must be a selection prefix")
        status = gate_status(row, GATE_STATES)
        exit_code = row["exit"] if status == "fail" else None
        for negative in row.get("negatives") or []:
            if gate_status(negative, {"pass", "fail", "skip"}) == "fail" and exit_code is None:
                exit_code, status = negative["exit"], "fail"
        statuses[row["id"]] = status
        if first_error is None and exit_code is not None:
            first_error = exit_code
    require(len(statuses) == len(selected) or first_error is not None, "truncated runner receipt without failure")
    expected_exit = first_error if first_error is not None else int(
        selection["strict"] and any(state in {"skip", "known_failure"} for state in statuses.values()))
    require(type(report["exit"]) is int and report["exit"] == expected_exit, "inconsistent runner aggregate exit")
    return {gate: {"declared_status": statuses.get(gate, "not_measured"), "origin": "supplied_receipt"}
            for gate in selected}


def local_rows(report, inventory):
    rows = case_rows(report)
    selection = report.get("measurement")
    require(isinstance(selection, dict), "local receipt needs --case measurements and provenance")
    required = selection["required_cases"]
    require(isinstance(required, list) and len(required) == len(set(required)) and rows.keys() == set(required),
            "local receipt requires explicit and exact --case coverage")
    require(bool(SHA256.fullmatch(selection.get("binary_sha256") or "")), "local receipt has no binary SHA-256")
    require(set(selection["incomplete_cases"]) == {k for k, r in rows.items() if r["measurement_complete"] is False},
            "local receipt's incompleteness list contradicts the rows")
    for key, row in rows.items():
        require(type(row["measurement_complete"]) is bool and type(row.get("ok")) is bool
                and type(row.get("rc")) is int and isinstance(row.get("note"), str), f"{key}: invalid producer status")
        category = inventory["baselines"]["real"]["cases"].get(key)
        require(category is not None and category == row.get("category")
                and selection["suite"] in {category, "all"}, f"{key}: case outside local inventory scope")
        provenance = row.get("provenance") or {}
        require(bool(SHA256.fullmatch(provenance.get("input_sha256") or "")), f"{key}: missing input SHA-256")
    return rows


def assessment(basis, case, metric, value, state, reference=None, tolerance=None, direction=None):
    result = dict(basis=basis, case=case, metric=metric, value=value, status=state)
    if reference is not None:
        result.update(reference=reference, tolerance=tolerance, direction=direction)
    return result


def rule_result(basis, case, row, field, reference, tolerance, direction):
    value = row.get(field)
    if not metric_number(field, value) or not metric_number(field, reference):
        return assessment(basis, case, field, None, "not_measured")
    limit = reference + tolerance if direction == "lower" else reference - tolerance
    exceeded = value > limit if direction == "lower" else value < limit
    return assessment(basis, case, field, value, "fail" if exceeded else "pass", reference, tolerance, direction)


def reported(item, scope, producer_ok=True):
    state = item["status"]
    item.update(declared_status=state if producer_ok or state == "fail" else "not_measured",
                status="not_measured", scope=scope)
    return item


def producer_failure(case, metric, note, code):
    return dict(reported(assessment("absolute", case, metric, False, "fail"), "producer_case"),
                producer_status="fail", note=note, exit=code)


def local_evidence(key, row, field_groups, tier_a_limits):
    """An attached producer outcome is independent from its readout and never first-hand."""
    code, complete = row["rc"], row["measurement_complete"]
    producer_ok = row["ok"] and complete and code == 0
    if not producer_ok:
        yield "robustness", producer_failure(key, "case_contract", row["note"], code)
    else:
        yield "robustness", reported(assessment("absolute", key, "case_contract", True, "pass"), "producer_case")
    if not complete or code:
        return
    for field, group in field_groups.items():
        if group in GROUPS and metric_number(field, row.get(field)):
            basis = "diagnostic" if group == "diagnostics" else "measurement"
            yield group, assessment(basis, key, field, row[field], "observed")
    for field, direction, floor in tier_a_limits if row["category"] == "clean" else ():
        result = rule_result("absolute", key, row, field, floor, 0, direction)
        yield field_groups[field], reported(result, "producer_tier_a", producer_ok)


def engineering_rows(report, baseline):
    rows = case_rows(report)
    require(rows.keys() <= baseline.keys(), "engineering report contains cases outside the default fixture inventory")
    for case, row in rows.items():
        require(type(row.get("ok")) is bool, f"{case}: no engineering producer status")
        if row["ok"]:
            require(metric_number("seconds", row.get("seconds")) and metric_number("quads", row.get("quads"))
                    and row["quads"] > 0, f"{case}: incomplete engineering producer row")
            require(row != baseline[case], f"{case}: tracked engineering baseline is not a current receipt")
        else:
            require(type(row.get("rc")) is int, f"{case}: invalid engineering producer failure")
    return rows


def engineering_evidence(key, row, baseline, field_groups):
    """Interpret comparator fixture values; missing native fields can be zero-filled by that producer."""
    if not row["ok"]:
        failure = producer_failure(key, "fixture_execution", "engineering fixture did not complete", row["rc"])
        yield "robustness", failure
        return
    for field, direction, tolerance in engineering_bench.PARETO_RULES:
        group = field_groups[field]
        comparison = rule_result("no_regression", key, row, field, baseline.get(field), tolerance, direction)
        if group == "diagnostics":
            comparison.update(basis="diagnostic", legacy_comparison_status=comparison.pop("status"),
                              status="observed" if comparison["value"] is not None else "not_measured")
        else:
            comparison = reported(comparison, "fixture_comparator")
        yield group, comparison


def sha_file(path):
    with path.open("rb") as file:
        return hashlib.file_digest(file, "sha256").hexdigest()


def declared_check_status(cell, lane, basis):
    if cell["priority"] in {"diagnostic", "not_applicable"}:
        return "not_applicable"
    states = [item["declared_status"] for item in cell["evidence"]
              if item["basis"] == basis and item["lane"] == lane]
    if "fail" in states:
        return "fail"
    if states and all(state == "pass" for state in states):
        return "pass"
    return "not_measured"


def build_report(inventory, baselines, receipts, engineering_rows, real_rows, tier_a_limits):
    profiles = []
    metadata = inventory["baselines"]
    real_fields = dict(metadata["real"]["fields"], **METRIC_EXTRA_GROUPS)
    engineering_fields = metadata["engineering"]["fields"]
    for profile, spec in inventory["profiles"].items():
        cells = {}
        for group, item in spec["groups"].items():
            checks = []
            for check in item["checks"]:
                source = inventory["sources"][check]
                gate = source.get("gate")
                checks.append(dict(id=check, **source,
                                   runner_receipts=[r[gate] for r in receipts if gate in r] if gate else []))
            cells[group] = dict(priority=item["priority"], gap=item["gap"], qualifiers=item.get("qualifiers", []),
                                checks=checks, evidence=[])
        for case in spec["real_cases"]:
            if case in real_rows:
                for group, item in local_evidence(case, real_rows[case], real_fields, tier_a_limits):
                    cells[group]["evidence"].append(dict(lane="local_real", **item))
        for case in spec["synthetic"]:
            if case in engineering_rows:
                for group, item in engineering_evidence(case, engineering_rows[case],
                                                       baselines["engineering"][case], engineering_fields):
                    cells[group]["evidence"].append(dict(lane="synthetic_ci", **item))

        for cell in cells.values():
            # Never fold synthetic or historical evidence into real case results.
            cell["declared_checks"] = {
                lane: {basis: declared_check_status(cell, lane, basis) for basis in ("absolute", "no_regression")}
                for lane in EVIDENCE_LANES
            }
        profiles.append(dict(id=profile, scope=spec["scope"], real_cases=spec["real_cases"],
                             synthetic_cases=spec["synthetic"], groups=cells,
                             not_supplied={"local_real": [case for case in spec["real_cases"] if case not in real_rows],
                                           "synthetic_ci": [case for case in spec["synthetic"] if case not in
                                                            engineering_rows]}))
    return {"schema": 1, "first_hand_evaluation": False, "profiles": profiles, "runner_receipts": receipts}


def print_report(report):
    print("Producer-reported outcomes only; no first-hand pass/fail. Every policy gap remains open.")
    for profile in report["profiles"]:
        print(f"\n{profile['id']}: {profile['scope']}")
        for lane, missing in profile["not_supplied"].items():
            if missing:
                print(f"  No {lane} receipt for: {', '.join(missing)}")
        for group, cell in profile["groups"].items():
            print(f"  {group:13} {cell['priority']}")
            for lane, summary in cell["declared_checks"].items():
                print(f"    {lane}, reported: absolute={summary['absolute']}; no_regression={summary['no_regression']}")
            print(f"    GAP: {cell['gap']}")
            for qualifier in cell["qualifiers"]:
                print(f"    {qualifier['priority']} {qualifier['applicability']}: {qualifier['scope']}")
            for check in cell["checks"]:
                if check["id"] != "none":
                    print(f"    {check['id']} ({check['lane']}/{check['basis']}): {check['detail']}")
            for row in cell["evidence"]:
                if row["basis"] in ("absolute", "no_regression"):
                    context = f" ({row['note']}; exit={row['exit']})" if "producer_status" in row else ""
                    label = f"{row['lane']} {row['case']} {row['metric']}"
                    print(f"    {label}: reported {row['declared_status']}{context}")
    if report["runner_receipts"]:
        print("\nAttached runner receipts (not per-row measurements):")
        for receipt in report["runner_receipts"]:
            print("  " + ", ".join(f"{gate}={value['declared_status']}" for gate, value in receipt.items()))


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true", help="validate inventory/fixture completeness only")
    parser.add_argument("--gate-receipt", type=Path, action="append", default=[],
                        help="attach registered tools/gates/run.py --json verdicts for context")
    parser.add_argument("--engineering-report", type=Path, help="attach unverified engineering --out JSON")
    parser.add_argument("--real-report", type=Path, help="attach unverified scoped local --out JSON")
    parser.add_argument("--json", action="store_true", help="write the policy evidence report to stdout as JSON")
    args = parser.parse_args(argv)
    if args.check and (args.gate_receipt or args.engineering_report or args.real_report or args.json):
        parser.error("--check validates inventory independently; omit it when reporting evidence")

    try:
        inventory, registry = load(INVENTORY), load(REGISTRY)
        baselines = verify_inventory(inventory, registry)
        if args.check:
            print(f"coverage inventory: {len(inventory['profiles'])} profiles x {len(GROUPS)} groups; "
                  f"{sum(len(rows) for rows in baselines.values())} baseline cases classified")
            return 0
        digest = sha_file(REGISTRY)
        gate_ids = {gate["id"] for gate in registry["gates"]}
        receipts = [gate_receipt(load(path), digest, gate_ids) for path in args.gate_receipt]
        sources = {}
        engineering, real, floors = {}, {}, []
        if args.engineering_report:
            engineering = engineering_rows(load(args.engineering_report), baselines["engineering"])
            sources["synthetic_ci"] = {"origin": "supplied_receipt", "credit": "not_verified",
                                       "receipt_sha256": sha_file(args.engineering_report)}
        if args.real_report:
            _, floors = local_rules()
            local_doc = load(args.real_report)
            real = local_rows(local_doc, inventory)
            sources["local_real"] = {
                "origin": "supplied_receipt",
                "credit": "not_verified",
                "declared_binary_sha256": local_doc["measurement"]["binary_sha256"],
                "declared_inputs": {case: row["provenance"]["input_sha256"] for case, row in real.items()},
            }
        report = build_report(inventory, baselines, receipts, engineering, real, floors)
        report["measurement_sources"] = sources
        if args.json:
            print(json.dumps(report, ensure_ascii=True, indent=2, allow_nan=False))
        else:
            print_report(report)
        return 0
    except (KeyError, ValueError, TypeError, OSError, OverflowError) as problem:
        parser.exit(2, f"coverage inventory: {problem}\n")


if __name__ == "__main__":
    sys.exit(main())
