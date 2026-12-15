#!/usr/bin/env python3
"""Static hygiene checks for the environment variable registry."""

from __future__ import annotations

import re
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
ENV_HEADER = REPO / "src" / "core" / "base" / "environment.h"

ROW = re.compile(
    r'^\s*X\((\w+),\s*"([^"]+)",\s*(\w+),\s*"([^"]*)",\s*"([^"]*)",\s*(true|false)\)',
    re.MULTILINE,
)


def source_files():
    for path in sorted((REPO / "src").rglob("*")):
        if path.suffix in (".h", ".hpp", ".cpp", ".cc") and path.is_file():
            yield path


def strip_comments(text: str) -> str:
    return re.sub(r'/\*.*?\*/|//[^\n]*', '', text, flags=re.DOTALL)


class EnvironmentHygieneTest(unittest.TestCase):
    def test_registry_is_well_formed(self):
        rows = ROW.findall(ENV_HEADER.read_text(encoding="utf-8"))
        self.assertGreater(len(rows), 0, "registry rows are present")
        ids = [row[0] for row in rows]
        names = [row[1] for row in rows]
        self.assertEqual(len(ids), len(set(ids)), "enum ids are unique")
        self.assertEqual(len(names), len(set(names)), "variable names are unique")
        self.assertEqual(names, sorted(names), "registry is sorted by name")
        for row in rows:
            self.assertIn(row[2], ("Presence", "Integer", "Decimal"), row)
            self.assertTrue(row[3], "default is documented: %s" % row[1])
            self.assertTrue(row[4], "description is present: %s" % row[1])

    def test_no_direct_getenv_outside_contract(self):
        for path in source_files():
            if path == ENV_HEADER:
                continue
            code = strip_comments(path.read_text(encoding="utf-8"))
            self.assertIsNone(
                re.search(r'\b(?:std::)?getenv\s*\(', code),
                "raw getenv bypasses the recorder: %s" % path.relative_to(REPO),
            )
            self.assertIsNone(
                re.search(r'getEnvironment\s*\(\s*"', code),
                "call sites must use EnvironmentVariable from the registry: %s" % path.relative_to(REPO),
            )

    def test_registered_variables_are_used(self):
        rows = ROW.findall(ENV_HEADER.read_text(encoding="utf-8"))
        corpus = "\n".join(
            strip_comments(path.read_text(encoding="utf-8"))
            for path in source_files()
            if path != ENV_HEADER
        )
        for enum_id, name, *_ in rows:
            self.assertIn(
                "EnvironmentVariable::" + enum_id,
                corpus,
                "registered variable has no registry call site: %s" % name,
            )

    def test_gltf_weld_switches_are_registered(self):
        text = (REPO / "src" / "cli" / "cli_gltf_weld.cpp").read_text(encoding="utf-8")
        self.assertIn("EnvironmentVariable::NoVertexCache", text)
        self.assertIn("EnvironmentVariable::NoVertexFetch", text)


if __name__ == "__main__":
    unittest.main()
