#!/usr/bin/env python3
"""Regression cases for the flag -> Options -> configureRemesher gate."""

import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import gen_cli_spec as spec


PARSER = """
if (arg == "--symmetry") {
    options->symmetryAxis = 1;
    options->symmetryMode = axis;
} else if (arg == "--symmetry-mode") {
    options->symmetryMode = mode;
    if (0 == options->symmetryAxis)
        options->symmetryAxis = 1;
} else if (arg == "--intent-map") {
    options->intentMap.insert(options->intentMap.end(), parsed.begin(), parsed.end());
    options->intentMapSpec += spec;
}
"""
CONFIGURE = """
void configureRemesher() {
    use(options.symmetryMode);
    use(options.symmetryAxis);
    use(options.intentMap);
    use(options.intentMapSpec);
}
"""


class ConfigureWiringTest(unittest.TestCase):
    def check(self, parser=PARSER, configure=CONFIGURE):
        rows = [{"long": name, "pushedToCore": True} for name in ("--symmetry", "--symmetry-mode", "--intent-map")]
        with tempfile.TemporaryDirectory() as directory, patch.object(spec, "CORE_RUN_CONFIG", {}):
            args = Path(directory) / "args.cpp"
            source = Path(directory) / "configure.cpp"
            args.write_text(parser, encoding="utf-8")
            source.write_text(configure, encoding="utf-8")
            problems, count = spec.check_core_configure(rows, source, [], parser_paths=[args])
            self.assertEqual(count, len(rows))
            return problems

    def test_valid_primary_fields(self):
        self.assertEqual(self.check(), [])

    def test_side_effect_does_not_replace_consumption(self):
        for flag, field in [("--symmetry", "symmetryAxis"), ("--symmetry-mode", "symmetryMode"),
                            ("--intent-map", "intentMap")]:
            with self.subTest(flag=flag):
                read = "use(options.%s);" % field
                source = CONFIGURE.replace(read, '// %s\n    log("%s");' % (read, read))
                problems = self.check(configure=source)
                self.assertEqual(len(problems), 1, problems)
                self.assertTrue(problems[0].startswith(flag + " "), problems)
                self.assertIn(field, problems[0])

    def test_secondary_write_and_primary_read_are_not_a_primary_write(self):
        parser = PARSER.replace("options->symmetryMode = mode;", "use(options->symmetryMode);")
        problems = self.check(parser=parser)
        self.assertEqual(problems, ["--symmetry-mode parser must write Options.symmetryMode"])


if __name__ == "__main__":
    unittest.main()
