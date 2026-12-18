"""Regression tests for metric coverage policy; no geometry workloads or assets needed."""

import copy
import hashlib
import json
import subprocess
import sys
import tempfile
import unittest

import coverage_policy as policy


class CoveragePolicyTests(unittest.TestCase):
    def setUp(self):
        self.inventory = policy.load(policy.INVENTORY)
        self.registry = policy.load(policy.REGISTRY)
        self.baselines = policy.verify_inventory(self.inventory, self.registry)
        self.digest = hashlib.sha256(policy.REGISTRY.read_bytes()).hexdigest()

    def test_inventory_rejects_missing_cell_field_case_and_gate(self):
        changes = [
            (lambda i: i["profiles"]["open-obj"]["groups"].pop("topology"), "missing/unknown group"),
            (lambda i: i["baselines"]["real"]["fields"].pop("valence_max"), "field inventory differs"),
            (lambda i: i["profiles"]["open-obj"]["real_cases"].pop(), "exactly one profile"),
            (lambda i: i["sources"]["asset_controls"].update(gate="missing"), "unknown registered gate"),
        ]
        for change, error in changes:
            with self.subTest(error=error):
                inventory = copy.deepcopy(self.inventory)
                change(inventory)
                with self.assertRaisesRegex(ValueError, error):
                    policy.verify_inventory(inventory, self.registry)

    def runner_context(self):
        return {
            "schema": 1,
            "registry_sha256": self.digest,
            "selection": {"strict": True},
            "selected": ["engineering-pareto", "asset-preservation", "metrics"],
            "results": [{"id": "engineering-pareto", "status": "pass", "exit": 0},
                        {"id": "asset-preservation", "status": "fail", "exit": 1}],
            "exit": 1,
        }

    def test_runner_receipt_does_not_cover_any_cell(self):
        ids = {g["id"] for g in self.registry["gates"]}
        states = policy.gate_receipt(self.runner_context(), self.digest, ids)
        self.assertEqual({k: v["declared_status"] for k, v in states.items()},
                         {"engineering-pareto": "pass", "asset-preservation": "fail", "metrics": "not_measured"})
        out = policy.build_report(self.inventory, self.baselines, [states], {}, {}, [])
        for profile in out["profiles"]:
            for cell in profile["groups"].values():
                self.assertFalse(cell["evidence"])
                for basis in cell["declared_checks"].values():
                    self.assertNotIn("pass", basis.values())

    def test_runner_receipt_rejects_inconsistent_status_and_unknown_gate(self):
        ids = {g["id"] for g in self.registry["gates"]}
        report = self.runner_context()
        report["results"][0]["exit"] = 7
        with self.assertRaisesRegex(ValueError, "inconsistent runner status"):
            policy.gate_receipt(report, self.digest, ids)
        report = self.runner_context()
        report["selected"][-1] = "unknown"
        with self.assertRaisesRegex(ValueError, "invalid gate selection"):
            policy.gate_receipt(report, self.digest, ids)
        report = self.runner_context()
        report["exit"] = 0
        with self.assertRaisesRegex(ValueError, "aggregate exit"):
            policy.gate_receipt(report, self.digest, ids)
        with self.assertRaisesRegex(ValueError, "not from this gate registry"):
            policy.gate_receipt(report, "wrong digest", ids)

    def local_fandisk(self):
        row = dict(self.baselines["real"]["fandisk@2000"])
        row.update(rc=0, ok=True, note="ok", measurement_complete=True, self_intersections=13, sj_neg_pct=None,
                   provenance={"input_sha256": "a" * 64})
        return {"cases": [row], "measurement": {"suite": "clean", "required_cases": ["fandisk@2000"],
                                                "incomplete_cases": [], "binary_sha256": "b" * 64}}

    def test_local_case_scope_membership_and_required_artifact(self):
        receipt = self.local_fandisk()
        self.assertEqual(set(policy.local_rows(receipt, self.inventory)), {"fandisk@2000"})
        receipt["cases"][0]["category"] = "rigged"
        with self.assertRaisesRegex(ValueError, "outside local inventory"):
            policy.local_rows(receipt, self.inventory)
        receipt["measurement"]["required_cases"].append("spot@2000")
        with self.assertRaisesRegex(ValueError, "explicit and exact"):
            policy.local_rows(receipt, self.inventory)
        missing = self.local_fandisk()
        row = missing["cases"][0]
        row.update(rc=1, measurement_complete=False)
        missing["measurement"]["incomplete_cases"] = ["fandisk@2000"]
        rows = policy.local_rows(missing, self.inventory)
        evidence = list(policy.local_evidence("fandisk@2000", rows["fandisk@2000"], {}, []))
        self.assertEqual([(g, r["declared_status"]) for g, r in evidence], [("robustness", "fail")])

    def test_lanes_target_and_ring_proxy_are_separate(self):
        local = policy.local_rows(self.local_fandisk(), self.inventory)
        case = "beveled_box@1000"
        bench = dict(self.baselines["engineering"][case], self_intersections=0, ring_closed_pct=0)
        floors = [("self_intersections", "lower", 0), ("sj_neg_pct", "lower", 0)]
        out = policy.build_report(self.inventory, self.baselines, [], {case: bench}, local, floors)
        hard = next(p for p in out["profiles"] if p["id"] == "hard-surface-obj")
        self.assertEqual(hard["groups"]["topology"]["declared_checks"], {
            "local_real": {"absolute": "fail", "no_regression": "not_measured"},
            "synthetic_ci": {"absolute": "not_measured", "no_regression": "pass"},
        })
        evidence = hard["groups"]["topology"]["evidence"]
        self.assertTrue(any(r["metric"] == "sj_neg_pct" and r["declared_status"] == "not_measured" for r in evidence))
        ring = next(r for r in hard["groups"]["diagnostics"]["evidence"] if r["metric"] == "ring_closed_pct"
                    and r["lane"] == "synthetic_ci")
        self.assertEqual((ring["status"], ring["legacy_comparison_status"]), ("observed", "fail"))
        self.assertEqual(hard["groups"]["diagnostics"]["declared_checks"]["synthetic_ci"]["no_regression"],
                         "not_applicable")
        self.assertFalse(out["profiles"][0]["groups"]["topology"]["evidence"])
        self.assertIn("torus_organic@1000", out["profiles"][0]["not_supplied"]["synthetic_ci"])

    def test_nonmanifold_timeout_or_unknown_producer_failure_blocks_late_passes(self):
        fields = self.inventory["baselines"]["real"]["fields"]
        key = "fandisk@2000"
        for note in ("nonManifold=2", "slow(60.0s>45.0s)", "new producer violation"):
            with self.subTest(note=note):
                raw = self.local_fandisk()
                raw["cases"][0].update(ok=False, note=note, non_manifold_edges=2, self_intersections=0)
                row = policy.local_rows(raw, self.inventory)[key]
                rows = list(policy.local_evidence(key, row, fields, [("self_intersections", "lower", 0)]))
                self.assertEqual((rows[0][1]["declared_status"], rows[0][1]["note"]), ("fail", note))
                self.assertNotIn("pass", [item.get("declared_status") for _, item in rows])

    def test_copied_baseline_and_engineering_failure(self):
        known = self.baselines["engineering"]
        key = "beveled_box@1000"
        with self.assertRaisesRegex(ValueError, "tracked engineering baseline"):
            policy.engineering_rows({"cases": [known[key]]}, known)
        failure = dict(name="beveled_box", target_quads=1000, ok=False, rc=42)
        rows = policy.engineering_rows({"cases": [failure]}, known)
        group, item = next(policy.engineering_evidence(key, rows[key], known[key], {}))
        self.assertEqual((group, item["declared_status"], item["exit"]), ("robustness", "fail", 42))

    def test_digest_looking_external_data_and_invalid_metrics_cannot_pass(self):
        real = policy.local_rows(self.local_fandisk(), self.inventory)
        known = self.baselines["engineering"]
        key = "beveled_box@1000"
        bench = dict(known[key], seconds=1.25)
        result = policy.build_report(self.inventory, self.baselines, [], {key: bench}, real, [])
        for profile in result["profiles"]:
            for item in profile["groups"].values():
                self.assertNotIn("pass", [row["status"] for row in item["evidence"]])
        for key, invalid in [("self_intersections", -1), ("self_intersections", 0.5),
                             ("quad_ratio_pct", 103), ("normal_p95_deg", True), ("seconds", float("inf"))]:
            self.assertFalse(policy.metric_number(key, invalid))

    def test_cli_rejects_non_object_receipt_roots(self):
        from pathlib import Path

        base = [sys.executable, str(policy.INVENTORY.with_name("coverage_policy.py"))]
        with tempfile.TemporaryDirectory() as tmp:
            receipt = Path(tmp) / "receipt.json"
            for flag in ("--gate-receipt", "--engineering-report", "--real-report"):
                for value in ([], None, "text", 42, True):
                    with self.subTest(flag=flag, value=value):
                        receipt.write_text(json.dumps(value), encoding="utf-8")
                        run = subprocess.run([*base, flag, str(receipt)], capture_output=True, text=True)
                        self.assertEqual(run.returncode, 2)
                        self.assertEqual(run.stdout, "")
                        self.assertIn("receipt.json: expected a JSON object at the root", run.stderr)
                        self.assertNotIn("Traceback", run.stderr)

    def test_cli_actual_entrypoint(self):
        base = [sys.executable, str(policy.INVENTORY.with_name("coverage_policy.py"))]
        self.assertIn("profiles x", subprocess.check_output([*base, "--check"], text=True))
        baseline = policy.ROOT / self.inventory["baselines"]["engineering"]["path"]
        rejected = subprocess.run([*base, "--engineering-report", str(baseline)], capture_output=True, text=True)
        self.assertEqual(rejected.returncode, 2)
        self.assertIn("not a current receipt", rejected.stderr)
        with tempfile.TemporaryDirectory() as tmp:
            from pathlib import Path
            receipt = Path(tmp) / "real.json"
            receipt.write_text(json.dumps(self.local_fandisk()), encoding="utf-8")
            result = subprocess.run([*base, "--real-report", str(receipt), "--json"], check=True,
                                    capture_output=True, text=True)
        document = json.loads(result.stdout)
        self.assertFalse(document["first_hand_evaluation"])
        self.assertEqual(document["measurement_sources"]["local_real"]["declared_binary_sha256"], "b" * 64)
        self.assertEqual(document["measurement_sources"]["local_real"]["credit"], "not_verified")
        unsupported = subprocess.run([*base, "--run-engineering"], capture_output=True, text=True)
        self.assertEqual(unsupported.returncode, 2)


if __name__ == "__main__":
    unittest.main()
