#!/usr/bin/env python3
"""Pick the C++ sources clang-tidy must check for a pull request.

Usage: tidy-targets.py ROOT... < changed-paths
Prints one source per line, or the single word ALL when the change is not
limited to C++ under the ROOT directories (build files, configs, vendored code).
A changed header selects every source that includes it, directly or through
other headers, matched by include basename (so it may over-select, never under-select).
"""
from __future__ import annotations

import re
import sys
from collections import defaultdict, deque
from pathlib import Path

INCLUDE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]', re.MULTILINE)
IGNORED = re.compile(r"^(docs|assets|examples|\.github)/|\.md$")
SOURCE_SUFFIXES = {".cpp"}
HEADER_SUFFIXES = {".h", ".hpp"}


def targets(changed: list[str], roots: list[str]) -> list[str] | None:
    """Sources to tidy, or None for a full run."""
    under_roots = tuple(f"{root}/" for root in roots)
    sources: set[str] = set()
    headers: list[str] = []
    for path in changed:
        suffix = Path(path).suffix
        if IGNORED.search(path):
            continue
        if path.startswith(under_roots) and suffix in SOURCE_SUFFIXES:
            sources.add(path)
        elif path.startswith(under_roots) and suffix in HEADER_SUFFIXES:
            headers.append(path)
        else:
            return None
    if headers:
        includers: dict[str, list[str]] = defaultdict(list)
        for root in roots:
            for file in Path(root).rglob("*"):
                if file.suffix in SOURCE_SUFFIXES | HEADER_SUFFIXES:
                    for name in INCLUDE.findall(file.read_text(errors="replace")):
                        includers[Path(name).name].append(file.as_posix())
        queue = deque(Path(header).name for header in headers)
        seen = set(queue)
        while queue:
            for file in includers[queue.popleft()]:
                if Path(file).suffix in SOURCE_SUFFIXES:
                    sources.add(file)
                elif Path(file).name not in seen:
                    seen.add(Path(file).name)
                    queue.append(Path(file).name)
    return sorted(sources)


def main() -> int:
    result = targets([line.strip() for line in sys.stdin if line.strip()], sys.argv[1:])
    if result is None:
        print("ALL")
    elif result:
        print("\n".join(result))
    return 0


if __name__ == "__main__":
    sys.exit(main())
