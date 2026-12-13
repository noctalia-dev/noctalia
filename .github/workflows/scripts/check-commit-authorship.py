#!/usr/bin/env python3
"""Fail when what a squash merge keeps credits a tool.

Squash merges keep the PR title and the Co-authored-by trailers of the PR's commits,
so those are checked; other commit text never reaches the default branch.

Reads one JSON object per line ({"sha": ..., "message": ..., "title": bool}) on stdin.
"""
from __future__ import annotations

import json
import re
import sys

# Tools are not credited in commit messages.
TOOL_NAMES = re.compile(
    r"claude|anthropic|copilot|cursor|chatgpt|openai|codex|gemini|aider|codeium|windsurf|devin-ai|\[bot\]",
    re.IGNORECASE,
)
CREDIT_TRAILER = re.compile(r"^(co-authored-by|generated-by|assisted-by):\s*(.*)$", re.IGNORECASE)
GENERATED_FOOTER = re.compile(r"^\W*generated (with|by)\b", re.IGNORECASE)


def offending_lines(message: str, title: bool = False) -> list[str]:
    found = []
    for line in message.splitlines():
        trailer = CREDIT_TRAILER.match(line.strip())
        if trailer:
            kind, value = trailer.group(1).lower(), trailer.group(2)
            if (title and kind != "co-authored-by") or TOOL_NAMES.search(value):
                found.append(line.strip())
        elif title and GENERATED_FOOTER.match(line.strip()):
            found.append(line.strip())
    return found


def main() -> int:
    failed = False
    for raw in sys.stdin:
        if not raw.strip():
            continue
        commit = json.loads(raw)
        for line in offending_lines(commit["message"], commit.get("title", False)):
            failed = True
            print(f"{commit['sha'][:10]}: {line}")
    if failed:
        print(
            "\nCommits are authored by the people who make them: no tool credit lines. Remove these lines "
            "(from the PR title, or by rewording the commit and force-pushing); see Commit Messages in CONTRIBUTING.md."
        )
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
