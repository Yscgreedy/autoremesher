#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Aggregate #261 downstream benchmark JSON envelopes into a unified report.

Inputs are unified downstream tool envelopes (``schema='autoremesher.downstream.v1'``)
emitted by downstream_subd/deform/uvbake/decal, either read from JSON files
(``--input``) or produced by invoking a tool with arguments (``--call``).
Outputs are deterministic: a unified JSON report plus optional Markdown / plain
text tables with one row per metric (value, direction, unit, baseline, status).
"""

from __future__ import annotations

import argparse
import json
import math
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)

import downstream_common as dc  # noqa: E402

TOOL_LABELS = ("tool", "label", "metric", "value", "direction", "ideal", "unit", "baseline", "status")


def _parse_labeled_spec(spec):
    text = str(spec)
    if "=" in text:
        label, path = text.split("=", 1)
        if label and path:
            return label, path
    return None, text


def _load_json_file(path):
    if path == "-":
        return json.loads(sys.stdin.read())
    with open(path, "r", encoding="utf-8") as handle:
        return json.load(handle)


def _unique_label(base, used):
    label = base or "tool"
    if label not in used:
        used.add(label)
        return label
    i = 2
    while "%s#%d" % (label, i) in used:
        i += 1
    out = "%s#%d" % (label, i)
    used.add(out)
    return out


def _default_label(path, report):
    tool = report.get("tool") if isinstance(report, dict) else None
    if path and path != "-":
        base = os.path.basename(path)
        for ext in (".json", ".JSON"):
            if base.endswith(ext):
                base = base[:-len(ext)]
                break
        if base:
            return base
    return tool or "input"


def load_input_specs(specs):
    entries = []
    used = set()
    for spec in specs:
        label, path = _parse_labeled_spec(spec)
        payload = _load_json_file(path)
        if not isinstance(payload, dict):
            raise ValueError("input %s is not a JSON object" % path)
        label = _unique_label(label or _default_label(path, payload), used)
        entries.append({"label": label, "report": payload, "source": path})
    return entries


def parse_call_specs(call_specs, calls_file=None):
    calls = []
    for spec in call_specs or []:
        text = str(spec)
        if text.startswith("@"):
            with open(text[1:], "r", encoding="utf-8") as handle:
                obj = json.load(handle)
        else:
            obj = json.loads(text)
        if isinstance(obj, list):
            calls.extend(obj)
        else:
            calls.append(obj)
    if calls_file:
        with open(calls_file, "r", encoding="utf-8") as handle:
            obj = json.load(handle)
        if isinstance(obj, list):
            calls.extend(obj)
        else:
            calls.append(obj)
    out = []
    for i, call in enumerate(calls):
        if not isinstance(call, dict):
            raise ValueError("call #%d must be a JSON object" % (i + 1))
        tool = call.get("tool")
        if not tool:
            raise ValueError("call #%d is missing 'tool'" % (i + 1))
        args = call.get("args", [])
        if not isinstance(args, list):
            raise ValueError("call #%d 'args' must be a list" % (i + 1))
        out.append({"tool": tool, "args": [str(a) for a in args], "label": call.get("label")})
    return out


def run_calls(call_specs):
    entries = []
    used = set()
    for call in call_specs:
        payload = dc.invoke_tool(call["tool"], call["args"], return_error=True)
        base = call.get("label") or payload.get("tool") or str(call["tool"])
        label = _unique_label(base, used)
        entries.append({"label": label, "report": payload, "source": "call:%s" % call["tool"]})
    return entries


def load_baseline_rows(specs):
    """Return (rows, source_count) from tool envelopes or downstream report JSON."""
    rows = []
    count = 0
    for spec in specs or []:
        label, path = _parse_labeled_spec(spec)
        payload = _load_json_file(path)
        if not isinstance(payload, dict):
            raise ValueError("baseline %s is not a JSON object" % path)
        if payload.get("schema") == dc.REPORT_SCHEMA and isinstance(payload.get("results"), list):
            for res in payload["results"]:
                if not isinstance(res, dict):
                    continue
                for row in res.get("rows", []) or []:
                    if not isinstance(row, dict):
                        continue
                    rows.append({
                        "tool": res.get("tool"),
                        "label": res.get("label"),
                        "metric": row.get("metric"),
                        "value": row.get("value"),
                        "direction": row.get("direction"),
                        "ideal": row.get("ideal"),
                        "unit": row.get("unit"),
                    })
        elif isinstance(payload.get("directions"), dict):
            tool = payload.get("tool")
            lbl = label or tool
            for row in dc.extract_metric_rows(payload):
                rows.append({
                    "tool": tool,
                    "label": lbl,
                    "metric": row["metric"],
                    "value": row["value"],
                    "direction": row["direction"],
                    "ideal": row["ideal"],
                    "unit": row["unit"],
                })
        else:
            raise ValueError("baseline %s is neither a downstream tool envelope nor a report" % path)
        count += 1
    return rows, count


def _index_baseline(rows):
    exact = {}
    by_tool_metric = {}
    for row in rows:
        tool = row.get("tool")
        metric = row.get("metric")
        if tool is None or metric is None:
            continue
        key = (tool, row.get("label"), metric)
        exact.setdefault(key, []).append(row.get("value"))
        by_tool_metric.setdefault((tool, metric), []).append(row.get("value"))
    return exact, by_tool_metric


def _lookup_baseline(exact, by_tool_metric, tool, label, metric):
    vals = exact.get((tool, label, metric))
    if vals:
        return True, vals[0]
    vals = exact.get((tool, None, metric))
    if vals:
        return True, vals[0]
    vals = by_tool_metric.get((tool, metric), [])
    if len(vals) == 1:
        return True, vals[0]
    if vals:
        first = vals[0]
        try:
            if all((v == first) for v in vals):
                return True, first
        except Exception:
            return False, None
    return False, None


def build_report(entries, baseline_rows=None, baseline_sources=0, rel_tol=1e-9, abs_tol=1e-12):
    baseline_provided = bool(baseline_rows)
    exact, by_tool_metric = _index_baseline(baseline_rows or [])
    results = []
    flat_rows = []
    for entry in entries:
        payload = entry["report"]
        label = entry.get("label") or payload.get("tool") or "input"
        tool = payload.get("tool")
        issues = dc.validate_envelope(payload)
        ok = bool(payload.get("ok")) and not issues
        rows = []
        if payload.get("ok"):
            for row in dc.extract_metric_rows(payload):
                if baseline_provided:
                    found, base_val = _lookup_baseline(exact, by_tool_metric, tool, label, row["metric"])
                    if not found:
                        status = "no_baseline"
                    elif row["value"] is None or base_val is None:
                        status = "not_applicable"
                    else:
                        status = dc.direction_status(row["value"], base_val, row, rel_tol=rel_tol, abs_tol=abs_tol)
                else:
                    base_val = None
                    status = "no_baseline"
                out_row = {
                    "tool": tool,
                    "label": label,
                    "version": payload.get("version"),
                    "metric": row["metric"],
                    "value": row["value"],
                    "direction": row["direction"],
                    "ideal": row["ideal"],
                    "unit": row["unit"],
                    "group": row.get("group", ""),
                    "description": row.get("description", ""),
                    "baseline": base_val,
                    "status": status,
                }
                rows.append(out_row)
                flat_rows.append(out_row)
        results.append({
            "label": label,
            "tool": tool,
            "version": payload.get("version"),
            "ok": bool(payload.get("ok")),
            "schema": payload.get("schema"),
            "input": payload.get("input"),
            "parameters": payload.get("parameters"),
            "warnings": payload.get("warnings", []),
            "error": payload.get("error"),
            "contract_issues": issues,
            "rows": rows,
        })
    counts = {
        "improved": 0, "degraded": 0, "unchanged": 0,
        "no_baseline": 0, "not_applicable": 0, "unknown": 0,
    }
    for row in flat_rows:
        st = row["status"]
        counts[st] = counts.get(st, 0) + 1
    summary = {
        "tools": len(results),
        "ok": sum(1 for r in results if r["ok"]),
        "failed": sum(1 for r in results if not r["ok"]),
        "rows": len(flat_rows),
        "baseline_provided": baseline_provided,
        "baseline_sources": int(baseline_sources),
    }
    summary.update(counts)
    return {
        "schema": dc.REPORT_SCHEMA,
        "ok": bool(results) and all(r["ok"] for r in results),
        "parameters": {"rel_tol": float(rel_tol), "abs_tol": float(abs_tol)},
        "summary": summary,
        "results": results,
        "rows": flat_rows,
    }


def _fmt_value(value):
    if value is None:
        return "-"
    if isinstance(value, bool):
        return "true" if value else "false"
    if isinstance(value, int):
        return str(value)
    if isinstance(value, float):
        if not math.isfinite(value):
            return str(value)
        return "%.6g" % value
    return str(value)


def _md_cell(value):
    text = _fmt_value(value) if not isinstance(value, str) else value
    return text.replace("|", "\\|").replace("\n", " ")


def render_markdown(report):
    s = report["summary"]
    lines = [
        "# Downstream Benchmark Report",
        "",
        "- schema: `%s`" % report["schema"],
        "- ok: %s" % ("true" if report["ok"] else "false"),
        "- tools: %d (ok=%d, failed=%d)" % (s["tools"], s["ok"], s["failed"]),
        "- rows: %d (improved=%d, degraded=%d, unchanged=%d, no_baseline=%d, not_applicable=%d)"
        % (s["rows"], s["improved"], s["degraded"], s["unchanged"], s["no_baseline"], s["not_applicable"]),
    ]
    for res in report["results"]:
        if not res["ok"]:
            err = res.get("error") or {}
            lines.append("- FAILED %s (%s): [%s] %s" % (
                res["label"], res["tool"], err.get("code", "?"), err.get("message", "")))
    lines += [
        "",
        "| Tool | Label | Metric | Value | Direction | Ideal | Unit | Baseline | Status |",
        "|---|---|---|---|---|---|---|---|---|",
    ]
    for row in report["rows"]:
        lines.append("| %s | %s | %s | %s | %s | %s | %s | %s | %s |" % (
            _md_cell(row["tool"]),
            _md_cell(row["label"]),
            _md_cell(row["metric"]),
            _md_cell(row["value"]),
            _md_cell(row["direction"]),
            _md_cell(row["ideal"]),
            _md_cell(row["unit"]),
            _md_cell(row["baseline"]),
            _md_cell(row["status"]),
        ))
    return "\n".join(lines) + "\n"


def render_text(report):
    s = report["summary"]
    lines = [
        "[downstream_report] schema=%s ok=%s tools=%d ok=%d failed=%d rows=%d" % (
            report["schema"], report["ok"], s["tools"], s["ok"], s["failed"], s["rows"]),
        "status: improved=%d degraded=%d unchanged=%d no_baseline=%d not_applicable=%d" % (
            s["improved"], s["degraded"], s["unchanged"], s["no_baseline"], s["not_applicable"]),
    ]
    for res in report["results"]:
        if not res["ok"]:
            err = res.get("error") or {}
            lines.append("FAILED %s (%s): [%s] %s" % (
                res["label"], res["tool"], err.get("code", "?"), err.get("message", "")))
    headers = ["tool", "label", "metric", "value", "direction", "ideal", "unit", "baseline", "status"]
    matrix = [headers]
    for row in report["rows"]:
        matrix.append([
            _fmt_value(row["tool"]), _fmt_value(row["label"]), _fmt_value(row["metric"]),
            _fmt_value(row["value"]), _fmt_value(row["direction"]), _fmt_value(row["ideal"]),
            _fmt_value(row["unit"]), _fmt_value(row["baseline"]), _fmt_value(row["status"]),
        ])
    widths = [max(len(r[i]) for r in matrix) for i in range(len(headers))]
    lines.append("  ".join(headers[i].ljust(widths[i]) for i in range(len(headers))).rstrip())
    lines.append("  ".join("-" * widths[i] for i in range(len(headers))))
    for row in matrix[1:]:
        lines.append("  ".join(row[i].ljust(widths[i]) for i in range(len(headers))).rstrip())
    return "\n".join(lines) + "\n"


def build_parser():
    p = argparse.ArgumentParser(
        prog="downstream_report.py",
        description="Aggregate #261 downstream benchmark JSON envelopes into a unified JSON + Markdown/text report.",
    )
    p.add_argument("--input", action="append", default=[], metavar="[LABEL=]PATH",
                   help="downstream tool JSON envelope to summarize (repeatable; '-' reads stdin)")
    p.add_argument("--call", action="append", default=[], metavar="JSON",
                   help="invoke a tool: JSON object {\"tool\":\"subd|deform|uvbake|decal\",\"args\":[...],\"label\":\"...\"} or @FILE")
    p.add_argument("--calls-file", default=None, metavar="PATH",
                   help="JSON file with one call object or a list of call objects")
    p.add_argument("--baseline", action="append", default=[], metavar="[LABEL=]PATH",
                   help="baseline tool envelope or downstream report JSON (repeatable)")
    p.add_argument("--json", default=None, metavar="PATH", help="write unified report JSON to PATH ('-' for stdout)")
    p.add_argument("--markdown", default=None, metavar="PATH", help="write Markdown table to PATH ('-' for stdout)")
    p.add_argument("--text", default=None, metavar="PATH", help="write plain text table to PATH ('-' for stdout)")
    p.add_argument("--rel-tol", type=float, default=1e-9, help="relative tolerance for baseline status (default 1e-9)")
    p.add_argument("--abs-tol", type=float, default=1e-12, help="absolute tolerance for baseline status (default 1e-12)")
    return p


def main(argv=None):
    args = build_parser().parse_args(argv)
    try:
        entries = load_input_specs(args.input)
        calls = parse_call_specs(args.call, args.calls_file)
        if calls:
            entries.extend(run_calls(calls))
        if not entries:
            raise ValueError("no inputs: use --input and/or --call")
        baseline_rows, baseline_sources = load_baseline_rows(args.baseline)
        report = build_report(entries, baseline_rows=baseline_rows,
                              baseline_sources=baseline_sources,
                              rel_tol=args.rel_tol, abs_tol=args.abs_tol)
    except (ValueError, OSError, json.JSONDecodeError) as exc:
        sys.stderr.write("downstream_report: %s\n" % exc)
        return 2
    if args.json is not None:
        text = dc.json_text(report)
        if args.json == "-":
            sys.stdout.write(text)
        else:
            dc.write_text(args.json, text)
    if args.markdown is not None:
        text = render_markdown(report)
        if args.markdown == "-":
            sys.stdout.write(text)
        else:
            dc.write_text(args.markdown, text)
    if args.text is not None:
        text = render_text(report)
        if args.text == "-":
            sys.stdout.write(text)
        else:
            dc.write_text(args.text, text)
    if args.json is None and args.markdown is None and args.text is None:
        sys.stdout.write(dc.json_text(report))
    return 0


if __name__ == "__main__":
    sys.exit(main())
