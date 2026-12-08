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
    def test_flags_tool_co_authors_on_commits(self) -> None:
        for line in (
            "Co-authored-by: Claude <noreply@anthropic.com>",
            "Co-Authored-By: Copilot <223556219+Copilot@users.noreply.github.com>",
            "Co-authored-by: Cursor <cursoragent@cursor.com>",
        ):
            with self.subTest(line=line):
                self.assertEqual(check.offending_lines(f"fix: thing\n\n{line}"), [line])

    def test_allows_human_co_authors_and_ignored_commit_text(self) -> None:
        message = (
            "fix(bar): handle copilot-style names in prose\n\n"
            "Co-authored-by: Ada Lovelace <ada@example.com>\n"
            "Assisted-by: some tool\n"
            "Generated with some tool"
        )
        self.assertEqual(check.offending_lines(message), [])

    def test_title_rejects_every_credit_form(self) -> None:
        for line in ("Assisted-by: some tool", "Generated-by: some tool", "🤖 Generated with some tool"):
            with self.subTest(line=line):
                self.assertEqual(check.offending_lines(f"fix: thing\n{line}", title=True), [line])


if __name__ == "__main__":
    unittest.main()
