from __future__ import annotations

import importlib.util
import os
import tempfile
import unittest
from pathlib import Path

PATH = Path(__file__).with_name("tidy-targets.py")
SPEC = importlib.util.spec_from_file_location("tidy_targets", PATH)
assert SPEC is not None and SPEC.loader is not None
tidy_targets = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(tidy_targets)


class TargetsTest(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        previous = os.getcwd()
        self.addCleanup(os.chdir, previous)
        os.chdir(self.tmp.name)
        for name, text in {
            "src/a.h": "",
            "src/b.h": '#include "a.h"\n',
            "src/b.cpp": '#include "b.h"\n',
            "src/c.cpp": '#include "x/a.h"\n',
            "src/d.cpp": "#include <vector>\n",
            "tests/t.cpp": '#include "b.h"\n',
        }.items():
            Path(name).parent.mkdir(parents=True, exist_ok=True)
            Path(name).write_text(text)

    def test_changed_source_is_tidied_alone(self) -> None:
        self.assertEqual(tidy_targets.targets(["src/d.cpp", "docs/x.md"], ["src", "tests"]), ["src/d.cpp"])

    def test_header_selects_direct_and_transitive_includers(self) -> None:
        self.assertEqual(
            tidy_targets.targets(["src/a.h"], ["src", "tests"]),
            ["src/b.cpp", "src/c.cpp", "tests/t.cpp"],
        )

    def test_unrelated_changes_need_a_full_run(self) -> None:
        for path in ("meson.build", "justfile", ".clang-tidy", "third_party/x/y.cpp"):
            with self.subTest(path=path):
                self.assertIsNone(tidy_targets.targets(["src/d.cpp", path], ["src", "tests"]))

    def test_docs_only_selects_nothing(self) -> None:
        self.assertEqual(tidy_targets.targets(["README.md", "docs/a.mdx"], ["src"]), [])


if __name__ == "__main__":
    unittest.main()
