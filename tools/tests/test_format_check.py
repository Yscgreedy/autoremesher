#!/usr/bin/env python3
"""Run with python tools/tests/test_format_check.py; no clang-format required."""

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import format_check


class FormatCheckTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        root = patch.object(format_check, "ROOT", str(self.root))
        root.start()
        self.addCleanup(root.stop)
        self.git("init", "-q")

    def git(self, *args):
        subprocess.run(["git", "-c", "user.name=Test", "-c", "user.email=test@example.invalid",
                        *args], cwd=self.root, check=True, capture_output=True)

    def write(self, path, content="int x;\n"):
        file = self.root / path
        file.parent.mkdir(parents=True, exist_ok=True)
        file.write_text(content, encoding="utf-8")

    def test_all_uses_index_and_documented_roots(self):
        owned = ["src/core/hello.cpp", "bench/run.cpp", "tools/tests/格式 test.h"]
        for name in owned + ["src/cli/cli_usage_generated.h", "thirdparty/a.cpp", "tools/thirdparty/b.h",
                             "src/build/generated.cpp", "docs/demo.cpp", "tools/ignored.hpp"]:
            self.write(name)
        self.write(".gitignore", ".agents/\nbuild2/\n")
        self.git("add", ".")
        for name in [".agents/other/src/a.cpp", "build2/CMakeFiles/probe.cpp", "tools/copied/extra.h"]:
            self.write(name)
        self.git("init", "-q", "tools/nested")
        self.write("tools/nested/src/other.cpp")
        self.assertEqual(format_check.all_files(), (sorted(owned), None))

    def test_changed_includes_renames_into_scope_not_out(self):
        self.write("docs/a.cpp")
        self.write("src/b.h", "int b;\n")
        self.git("add", ".")
        self.git("commit", "-qm", "before")
        self.git("mv", "docs/a.cpp", "src/new name.cpp")
        self.git("mv", "src/b.h", "docs/b.h")
        self.git("commit", "-qm", "after")
        self.assertEqual(format_check.changed_files("HEAD~1"), (["src/new name.cpp"], None))

    def test_archive_inside_another_checkout_does_not_pass(self):
        self.write("archive/tools/format_check.py", Path(format_check.__file__).read_text(encoding="utf-8"))
        self.write("archive/src/probe.cpp")
        self.git("add", ".")
        result = subprocess.run([sys.executable, "archive/tools/format_check.py", "--all",
                                 "--clang-format", sys.executable], cwd=self.root, capture_output=True, text=True)
        self.assertEqual(result.returncode, 2)
        self.assertIn("Git checkout", result.stderr)

    def test_missing_git_is_reported(self):
        with patch.object(subprocess, "run", side_effect=FileNotFoundError("missing git")):
            self.assertEqual(format_check.all_files(), (None, "missing git"))
            self.assertEqual(format_check.changed_files("HEAD~1"), (None, "missing git"))


if __name__ == "__main__":
    unittest.main()
