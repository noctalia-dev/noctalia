#!/usr/bin/env python3
"""Fail when a pull request commit credits a tool in a trailer or footer.

Reads one JSON object per line ({"sha": ..., "message": ...}) on stdin.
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


def offending_lines(message: str) -> list[str]:
    found = []
    for line in message.splitlines():
        trailer = CREDIT_TRAILER.match(line.strip())
        if trailer:
            kind, value = trailer.group(1).lower(), trailer.group(2)
            if kind != "co-authored-by" or TOOL_NAMES.search(value):
                found.append(line.strip())
        elif GENERATED_FOOTER.match(line.strip()):
            found.append(line.strip())
    return found


def main() -> int:
    failed = False
    for raw in sys.stdin:
        if not raw.strip():
            continue
        commit = json.loads(raw)
        for line in offending_lines(commit["message"]):
            failed = True
            print(f"{commit['sha'][:10]}: {line}")
    if failed:
        print(
            "\nCommits are authored by the people who make them: no tool credit lines. Remove these lines "
            "(for example with `git rebase -i` and reword); see Commit Messages in CONTRIBUTING.md."
        )
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
