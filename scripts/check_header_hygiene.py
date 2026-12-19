#!/usr/bin/env python3
"""Verify that core headers under include/stuttometer/ do not include <windows.h>.

Only the grandfathered ETW boundary headers are allowed to include <windows.h>
directly or transitively:
  - include/stuttometer/etw_session.hpp
  - include/stuttometer/internal/session_helpers.hpp
"""

from __future__ import annotations

import pathlib
import re
import sys

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
INCLUDE_ROOT = REPO_ROOT / "include"
SCAN_ROOT = INCLUDE_ROOT / "stuttometer"

ALLOWED = {
    "include/stuttometer/etw_session.hpp",
    "include/stuttometer/internal/session_helpers.hpp",
}

COMMENT_RE = re.compile(r"//[^\n]*|/\*.*?\*/", re.DOTALL)
INCLUDE_RE = re.compile(r'^\s*#\s*include\s*([<"])([^>"]+)[>"]', re.MULTILINE)


def strip_comments(text: str) -> str:
    return COMMENT_RE.sub("", text)


def rel_posix(path: pathlib.Path) -> str:
    return path.resolve().relative_to(REPO_ROOT).as_posix()


def resolve_local_include(current_file: pathlib.Path, inc_name: str) -> pathlib.Path | None:
    candidates = [
        current_file.parent / inc_name,
        INCLUDE_ROOT / inc_name,
        SCAN_ROOT / inc_name,
    ]
    for cand in candidates:
        if cand.is_file():
            resolved = cand.resolve()
            try:
                resolved.relative_to(SCAN_ROOT.resolve())
            except ValueError:
                return None
            return resolved
    return None


def find_windows_chain(
    header: pathlib.Path,
    includes_map: dict[pathlib.Path, tuple[bool, list[pathlib.Path]]],
    visiting: set[pathlib.Path],
) -> list[str] | None:
    direct_win, local_deps = includes_map[header]
    if direct_win:
        return [rel_posix(header), "<windows.h>"]
    if header in visiting:
        return None
    visiting.add(header)
    for dep in local_deps:
        sub = find_windows_chain(dep, includes_map, visiting)
        if sub is not None:
            visiting.remove(header)
            return [rel_posix(header), *sub]
    visiting.remove(header)
    return None


def main() -> int:
    if not SCAN_ROOT.is_dir():
        print(f"ERROR: Missing directory {SCAN_ROOT}", file=sys.stderr)
        return 1

    headers = sorted(
        p.resolve()
        for p in SCAN_ROOT.rglob("*")
        if p.is_file() and p.suffix.lower() in {".hpp", ".h"}
    )

    includes_map: dict[pathlib.Path, tuple[bool, list[pathlib.Path]]] = {}
    for hdr in headers:
        raw = hdr.read_text(encoding="utf-8", errors="replace")
        cleaned = strip_comments(raw)
        direct_win = False
        local_deps: list[pathlib.Path] = []
        for match in INCLUDE_RE.finditer(cleaned):
            inc = match.group(2).replace("\\", "/")
            if inc.lower() == "windows.h":
                direct_win = True
            else:
                resolved = resolve_local_include(hdr, inc)
                if resolved is not None and resolved != hdr:
                    local_deps.append(resolved)
        includes_map[hdr] = (direct_win, local_deps)

    violations: list[list[str]] = []
    for hdr in headers:
        rel = rel_posix(hdr)
        if rel in ALLOWED:
            continue
        chain = find_windows_chain(hdr, includes_map, set())
        if chain is not None:
            violations.append(chain)

    if violations:
        print("Header hygiene check FAILED: disallowed <windows.h> inclusion(s):", file=sys.stderr)
        for chain in violations:
            print("  " + " -> ".join(chain), file=sys.stderr)
        return 1

    print(f"Header hygiene check PASSED ({len(headers)} headers scanned, {len(ALLOWED)} grandfathered).")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
