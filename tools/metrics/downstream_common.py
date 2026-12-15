#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Shared contract helpers for the #261 downstream benchmark tools.

This module is the single seam for the unified downstream JSON envelope
(``autoremesher.downstream.v1``), metric direction metadata, and deterministic
metric extraction used by ``downstream_report.py`` and the contract tests.

Envelope (top-level keys, old tool-specific keys remain for backward compatibility)::

    schema        "autoremesher.downstream.v1"
    tool          downstream_subd / downstream_deform / downstream_uvbake / downstream_decal
    version       integer tool version
    ok            true on success, false on error (error envelope also carries error{code,message})
    input         normalized input description
    parameters    normalized run parameters
    metrics       normalized metric block (report/gate facing)
    definitions   measurement definitions / conventions
    limitations   list of known limits
    directions    metric_id -> {path,direction,ideal,unit,group,description}
    warnings      list of warnings

Direction values: ``lower`` (smaller is better), ``higher`` (larger is better),
``ideal`` (closer to ``ideal`` is better).  Every direction entry points to a
value inside the envelope using a dotted path with ``[*]`` list wildcards.
"""

from __future__ import annotations

import json
import math
import os
import re
import subprocess
import sys

SCHEMA = "autoremesher.downstream.v1"
REPORT_SCHEMA = "autoremesher.downstream_report.v1"
VALID_DIRECTIONS = ("lower", "higher", "ideal")
ENVELOPE_KEYS = (
    "schema", "tool", "version", "ok", "input", "parameters",
    "metrics", "definitions", "limitations", "directions", "warnings",
)

TOOL_SCRIPTS = {
    "subd": "downstream_subd.py",
    "deform": "downstream_deform.py",
    "uvbake": "downstream_uvbake.py",
    "decal": "downstream_decal.py",
    "downstream_subd": "downstream_subd.py",
    "downstream_deform": "downstream_deform.py",
    "downstream_uvbake": "downstream_uvbake.py",
    "downstream_decal": "downstream_decal.py",
}

HERE = os.path.dirname(os.path.abspath(__file__))
MISSING = object()


def metric(path, direction, unit, ideal=None, group="", description=""):
    """Build one direction metadata entry."""
    if direction not in VALID_DIRECTIONS:
        raise ValueError("invalid metric direction: %r" % (direction,))
    if not isinstance(unit, str) or not unit:
        raise ValueError("metric direction needs a non-empty unit")
    if ideal is not None and not isinstance(ideal, (int, float)):
        raise ValueError("metric ideal must be numeric or None")
    return {
        "path": str(path),
        "direction": direction,
        "ideal": None if ideal is None else float(ideal),
        "unit": unit,
        "group": group,
        "description": description,
    }


def finalize_success(payload, *, tool, version, input, parameters, metrics,
                     definitions, limitations, directions, warnings):
    """Return a unified envelope while preserving all legacy payload keys.

    Envelope keys are emitted first; any remaining keys from ``payload`` are
    carried over unchanged.  If ``payload`` used a tool-specific old schema
    string it is preserved as ``legacy_schema``.
    """
    legacy = dict(payload or {})
    out = {
        "schema": SCHEMA,
        "tool": tool,
        "version": version,
        "ok": True,
        "input": input if input is not None else {},
        "parameters": parameters if parameters is not None else {},
        "metrics": metrics if metrics is not None else {},
        "definitions": definitions if definitions is not None else {},
        "limitations": list(limitations or []),
        "directions": directions if directions is not None else {},
        "warnings": list(warnings or []),
    }
    old_schema = legacy.get("schema")
    if old_schema is not None and old_schema != SCHEMA:
        out["legacy_schema"] = old_schema
    for key, value in legacy.items():
        if key not in out and key != "schema":
            out[key] = value
    return out


def error_envelope(tool, version, code, message, *, input=None, parameters=None,
                   definitions=None, limitations=None, directions=None,
                   warnings=None, legacy_schema=None):
    """Build the unified error envelope (``ok=false``, exit code 2 at CLI)."""
    out = {
        "schema": SCHEMA,
        "tool": tool,
        "version": version,
        "ok": False,
        "input": input if input is not None else {},
        "parameters": parameters if parameters is not None else {},
        "metrics": {},
        "definitions": definitions if definitions is not None else {},
        "limitations": list(limitations or []),
        "directions": directions if directions is not None else {},
        "warnings": list(warnings or []),
        "error": {"code": str(code), "message": str(message)},
    }
    if legacy_schema:
        out["legacy_schema"] = legacy_schema
    return out


def validate_envelope(payload):
    """Return a list of contract issues (empty list means valid)."""
    issues = []
    if not isinstance(payload, dict):
        return ["payload is not a JSON object"]
    for key in ENVELOPE_KEYS:
        if key not in payload:
            issues.append("missing envelope key: %s" % key)
    if payload.get("schema") != SCHEMA:
        issues.append("schema is not %s: %r" % (SCHEMA, payload.get("schema")))
    if not isinstance(payload.get("tool"), str) or not payload.get("tool"):
        issues.append("tool must be a non-empty string")
    ver = payload.get("version")
    if isinstance(ver, bool) or not isinstance(ver, (int, float)) or not math.isfinite(float(ver)):
        issues.append("version must be a finite number")
    if not isinstance(payload.get("ok"), bool):
        issues.append("ok must be boolean")
    for key in ("input", "parameters", "metrics", "definitions", "directions"):
        if key in payload and not isinstance(payload[key], dict):
            issues.append("%s must be an object" % key)
    for key in ("limitations", "warnings"):
        if key in payload and not isinstance(payload[key], list):
            issues.append("%s must be a list" % key)
    if payload.get("ok") is False:
        err = payload.get("error")
        if not isinstance(err, dict):
            issues.append("error envelope must carry error{code,message}")
        else:
            if not isinstance(err.get("code"), str) or not err.get("code"):
                issues.append("error.code must be a non-empty string")
            if not isinstance(err.get("message"), str) or not err.get("message"):
                issues.append("error.message must be a non-empty string")
    directions = payload.get("directions")
    if isinstance(directions, dict):
        for metric_id, meta in directions.items():
            if not isinstance(meta, dict):
                issues.append("direction %s must be an object" % metric_id)
                continue
            if meta.get("direction") not in VALID_DIRECTIONS:
                issues.append("direction %s has invalid direction %r" % (metric_id, meta.get("direction")))
            if not isinstance(meta.get("unit"), str) or not meta.get("unit"):
                issues.append("direction %s needs a unit" % metric_id)
            if not isinstance(meta.get("path"), str) or not meta.get("path"):
                issues.append("direction %s needs a path" % metric_id)
            ideal = meta.get("ideal")
            if ideal is not None and (isinstance(ideal, bool) or not isinstance(ideal, (int, float))):
                issues.append("direction %s ideal must be numeric or null" % metric_id)
    return issues


_TOKEN_RE = re.compile(r"[^.\[\]]+|\[\*\]|\[\d+\]")


def _resolve_wildcards(root, path):
    tokens = _TOKEN_RE.findall(path)
    results = [((), root)]
    for tok in tokens:
        nxt = []
        if tok == "[*]":
            for idxs, value in results:
                if isinstance(value, list):
                    for i, item in enumerate(value):
                        nxt.append((idxs + (i,), item))
                elif value is MISSING:
                    nxt.append((idxs + (None,), MISSING))
                else:
                    nxt.append((idxs + (None,), MISSING))
        elif tok.startswith("[") and tok.endswith("]"):
            i = int(tok[1:-1])
            for idxs, value in results:
                if isinstance(value, list) and 0 <= i < len(value):
                    nxt.append((idxs, value[i]))
                else:
                    nxt.append((idxs, MISSING))
        else:
            for idxs, value in results:
                if isinstance(value, dict) and tok in value:
                    nxt.append((idxs, value[tok]))
                else:
                    nxt.append((idxs, MISSING))
        results = nxt
    return results


def _substitute_indices(metric_id, idxs):
    text = metric_id
    for idx in idxs:
        if idx is None:
            continue
        text = text.replace("[]", "[%d]" % idx, 1)
    return text


def extract_metric_rows(payload):
    """Expand ``directions`` of one tool envelope into concrete metric rows.

    Returns a deterministic list in direction-declaration order::

        {metric, value, direction, ideal, unit, group, description}
    """
    rows = []
    directions = payload.get("directions") if isinstance(payload, dict) else None
    if not isinstance(directions, dict):
        return rows
    for metric_id, meta in directions.items():
        if not isinstance(meta, dict):
            continue
        path = meta.get("path") or metric_id
        resolved = _resolve_wildcards(payload, path)
        for idxs, raw in resolved:
            if any(i is None for i in idxs):
                label = metric_id
                value = None
            else:
                label = _substitute_indices(metric_id, idxs)
                value = None if raw is MISSING else raw
            if isinstance(value, bool) or isinstance(value, (dict, list)):
                value = None
            if isinstance(value, (int, float)) and not math.isfinite(float(value)):
                value = None
            rows.append({
                "metric": label,
                "value": value,
                "direction": meta.get("direction"),
                "ideal": meta.get("ideal"),
                "unit": meta.get("unit"),
                "group": meta.get("group", ""),
                "description": meta.get("description", ""),
            })
    return rows


def direction_status(value, baseline, meta, rel_tol=1e-9, abs_tol=1e-12):
    """Compare a metric against its baseline using the declared direction.

    Returns one of: improved, degraded, unchanged, no_baseline, not_applicable, unknown.
    """
    if baseline is None:
        return "no_baseline"
    if value is None or baseline is None:
        return "not_applicable"
    if isinstance(value, bool) or isinstance(baseline, bool):
        return "not_applicable"
    try:
        v = float(value)
        b = float(baseline)
    except (TypeError, ValueError):
        return "not_applicable"
    if not (math.isfinite(v) and math.isfinite(b)):
        return "not_applicable"
    direction = (meta or {}).get("direction")
    tol = max(float(abs_tol), float(rel_tol) * max(abs(v), abs(b)))
    if direction == "lower":
        diff = v - b
        if diff < -tol:
            return "improved"
        if diff > tol:
            return "degraded"
        return "unchanged"
    if direction == "higher":
        diff = v - b
        if diff > tol:
            return "improved"
        if diff < -tol:
            return "degraded"
        return "unchanged"
    if direction == "ideal":
        ideal = (meta or {}).get("ideal")
        if ideal is None:
            return "unknown"
        dv = abs(v - float(ideal))
        db = abs(b - float(ideal))
        if dv < db - tol:
            return "improved"
        if dv > db + tol:
            return "degraded"
        return "unchanged"
    return "unknown"


def json_text(obj):
    return json.dumps(obj, ensure_ascii=False, indent=2, allow_nan=False) + "\n"


def write_text(path, text):
    parent = os.path.dirname(os.path.abspath(path))
    if parent and not os.path.isdir(parent):
        os.makedirs(parent, exist_ok=True)
    with open(path, "w", encoding="utf-8", newline="\n") as handle:
        handle.write(text)
    return path


def script_for_tool(tool):
    name = TOOL_SCRIPTS.get(str(tool))
    if name is None:
        raise ValueError("unknown downstream tool: %r" % (tool,))
    return os.path.join(HERE, name)


def invoke_tool(tool, args, timeout=300, return_error=False):
    """Run a downstream tool CLI and return its JSON envelope.

    Raises ValueError if the process fails or does not emit a JSON envelope.
    """
    script = script_for_tool(tool)
    argv = [sys.executable, script] + [str(a) for a in (args or [])]
    canonical = os.path.splitext(os.path.basename(script))[0]
    if canonical == "downstream_decal":
        if "--json" not in args:
            argv += ["--json", "-"]
    elif canonical == "downstream_deform":
        argv = [a for a in argv if a != "--quiet"]
    env = dict(os.environ)
    env["PYTHONUTF8"] = "1"
    proc = subprocess.run(argv, capture_output=True, text=True, encoding="utf-8",
                          errors="replace", env=env, timeout=timeout)
    text = (proc.stdout or "").strip()
    if proc.returncode != 0:
        if return_error and text:
            try:
                err_payload = json.loads(text)
            except json.JSONDecodeError:
                err_payload = None
            if (isinstance(err_payload, dict) and err_payload.get("ok") is False
                    and isinstance(err_payload.get("error"), dict)):
                return err_payload
        detail = text or (proc.stderr or "").strip()
        raise ValueError("tool %s failed (rc=%d): %s"
                         % (canonical, proc.returncode, detail[-400:]))
    if not text:
        # fall back to an explicit --json path for tools that support --quiet
        if "--json" in argv:
            jp = argv[argv.index("--json") + 1]
            if jp != "-" and os.path.isfile(jp):
                with open(jp, "r", encoding="utf-8") as handle:
                    text = handle.read().strip()
    if not text:
        raise ValueError("tool %s produced no JSON on stdout" % canonical)
    try:
        payload = json.loads(text)
    except json.JSONDecodeError as exc:
        raise ValueError("tool %s output is not valid JSON: %s" % (canonical, exc))
    if not isinstance(payload, dict):
        raise ValueError("tool %s output is not a JSON object" % canonical)
    return payload
