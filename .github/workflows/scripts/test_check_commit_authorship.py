from __future__ import annotations

import importlib.util
import unittest
from pathlib import Path

PATH = Path(__file__).with_name("check-commit-authorship.py")
SPEC = importlib.util.spec_from_file_location("check_commit_authorship", PATH)
assert SPEC is not None and SPEC.loader is not None
check = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(check)


class OffendingLinesTest(unittest.TestCase):
    def test_flags_tool_credit_trailers_and_footers(self) -> None:
        for line in (
            "Co-authored-by: Claude <noreply@anthropic.com>",
            "Co-Authored-By: Copilot <223556219+Copilot@users.noreply.github.com>",
            "Co-authored-by: Cursor <cursoragent@cursor.com>",
            "Assisted-by: some tool",
            "Generated-by: some tool",
            "🤖 Generated with some tool",
        ):
            with self.subTest(line=line):
                self.assertEqual(check.offending_lines(f"fix: thing\n\n{line}"), [line.strip()])

    def test_allows_human_co_authors_and_plain_prose(self) -> None:
        message = (
            "fix(bar): handle copilot-style names in prose\n\n"
            "Co-authored-by: Ada Lovelace <ada@example.com>\n"
            "Signed-off-by: Ada Lovelace <ada@example.com>"
        )
        self.assertEqual(check.offending_lines(message), [])


if __name__ == "__main__":
    unittest.main()
