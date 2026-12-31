#!/usr/bin/env python3
"""Verify that core headers under include/stuttometer/ do not include Win32 SDK headers
or escape include/stuttometer/ via relative local includes.

Only the grandfathered ETW boundary headers are allowed to include banned Win32
headers directly or transitively:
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

HEADER_EXTENSIONS = {".hpp", ".h", ".hh", ".hxx", ".inl"}

BANNED_WIN32_HEADERS = {
    "windows.h",
    "winbase.h",
    "winuser.h",
    "windef.h",
    "winnt.h",
    "winerror.h",
    "wingdi.h",
    "guiddef.h",
    "cguid.h",
    "winsock2.h",
    "objbase.h",
    "evntrace.h",
    "evntcons.h",
    "tdh.h",
    "psapi.h",
    "tlhelp32.h",
    "dwmapi.h",
    "uxtheme.h",
    "commctrl.h",
    "commdlg.h",
    "shellapi.h",
    "shlobj.h",
    "shobjidl.h",
    "mmsystem.h",
    "gdiplus.h",
    "objidl.h",
    "dxgi.h",
    "d3d12.h",
    "fileapi.h",
    "handleapi.h",
    "processthreadsapi.h",
    "synchapi.h",
    "sysinfoapi.h",
    "memoryapi.h",
    "libloaderapi.h",
    "errhandlingapi.h",
    "profileapi.h",
    "securitybaseapi.h",
    "stringapiset.h",
}

INCLUDE_RE = re.compile(r'^[ \t]*#[ \t]*include[ \t]*([<"])([^>"]+)[>"]', re.MULTILINE)


def join_continuations(text: str) -> str:
    """Normalize line endings and join backslash-newline line continuations."""
    normalized = text.replace("\r\n", "\n").replace("\r", "\n")
    return normalized.replace("\\\n", "")


def strip_comments_preserving_literals(text: str) -> str:
    """Single-pass C++ lexer that strips // and /* */ comments while preserving
    string literals, character literals, and raw string literals."""
    if text.startswith("\ufeff"):
        text = text[1:]
    src = join_continuations(text)
    out: list[str] = []
    n = len(src)
    i = 0

    while i < n:
        ch = src[i]

        # Line comment: //...
        if ch == "/" and i + 1 < n and src[i + 1] == "/":
            i += 2
            while i < n and src[i] != "\n":
                i += 1
            if i < n:
                out.append("\n")
                i += 1
            continue

        # Block comment: /*...*/
        if ch == "/" and i + 1 < n and src[i + 1] == "*":
            i += 2
            has_newline = False
            while i < n:
                if src[i] == "*" and i + 1 < n and src[i + 1] == "/":
                    i += 2
                    break
                if src[i] == "\n":
                    has_newline = True
                i += 1
            out.append("\n" if has_newline else " ")
            continue

        # Raw string literal: [u8|u|U|L]R"delim(...)delim"
        if ch == "R" and i + 1 < n and src[i + 1] == '"':
            # Check that 'R' is not part of a larger identifier other than valid string prefix
            is_prefix = False
            if i == 0:
                is_prefix = True
            else:
                prev = src[i - 1]
                if not (prev.isalnum() or prev == "_"):
                    is_prefix = True
                elif prev in ("u", "U", "L") and (
                    i == 1 or not (src[i - 2].isalnum() or src[i - 2] == "_")
                ):
                    is_prefix = True
                elif (
                    prev == "8"
                    and i >= 2
                    and src[i - 2] == "u"
                    and (i == 2 or not (src[i - 3].isalnum() or src[i - 3] == "_"))
                ):
                    is_prefix = True

            if is_prefix:
                delim_start = i + 2
                paren_pos = src.find("(", delim_start)
                if paren_pos != -1:
                    delim = src[delim_start:paren_pos]
                    if "\n" not in delim and "\\" not in delim:
                        end_marker = ")" + delim + '"'
                        end_pos = src.find(end_marker, paren_pos + 1)
                        if end_pos != -1:
                            # Replace raw-string contents with spaces (preserving newlines) so
                            # embedded #include lines never trigger false positives.
                            raw_slice = src[i : end_pos + len(end_marker)]
                            out.append("".join("\n" if ch_r == "\n" else " " for ch_r in raw_slice))
                            i = end_pos + len(end_marker)
                            continue
                        else:
                            raw_slice = src[i:]
                            out.append("".join("\n" if ch_r == "\n" else " " for ch_r in raw_slice))
                            break

        # Regular string literal: "..."
        if ch == '"':
            out.append(ch)
            i += 1
            while i < n:
                c = src[i]
                if c == "\n":
                    break
                out.append(c)
                i += 1
                if c == "\\" and i < n and src[i] != "\n":
                    out.append(src[i])
                    i += 1
                elif c == '"':
                    break
            continue

        # C++ preprocessing number (pp-number), including C++14 digit separators (e.g. 1'000ULL, 0xAB'CD, 1e+1'0)
        if (
            (ch.isdigit() and (i == 0 or not (src[i - 1].isalnum() or src[i - 1] == "_")))
            or (
                ch == "."
                and i + 1 < n
                and src[i + 1].isdigit()
                and (i == 0 or not (src[i - 1].isalnum() or src[i - 1] == "_"))
            )
        ):
            out.append(ch)
            i += 1
            while i < n:
                c = src[i]
                if c in ("e", "E", "p", "P") and i + 1 < n and src[i + 1] in ("+", "-"):
                    out.append(c)
                    out.append(src[i + 1])
                    i += 2
                elif c == "'" and i + 1 < n and (src[i + 1].isalnum() or src[i + 1] == "_"):
                    out.append(c)
                    out.append(src[i + 1])
                    i += 2
                elif c.isalnum() or c in ("_", "."):
                    out.append(c)
                    i += 1
                else:
                    break
            continue

        # Character literal: '...'
        if ch == "'":
            out.append(ch)
            i += 1
            while i < n:
                c = src[i]
                if c == "\n":
                    break
                out.append(c)
                i += 1
                if c == "\\" and i < n and src[i] != "\n":
                    out.append(src[i])
                    i += 1
                elif c == "'":
                    break
            continue

        out.append(ch)
        i += 1

    return "".join(out)


def rel_posix(path: pathlib.Path) -> str:
    return path.resolve().relative_to(REPO_ROOT).as_posix()


def resolve_local_include(
    current_file: pathlib.Path, inc_name: str
) -> tuple[pathlib.Path | None, pathlib.Path | None]:
    """Resolve an #include relative to local search paths.

    Returns (in_scan_root_path, escaped_path).
    If the include resolves to an existing file outside include/stuttometer/,
    escaped_path is set to that resolved path.
    """
    scan_root_resolved = SCAN_ROOT.resolve()
    candidates = [
        current_file.parent / inc_name,
        INCLUDE_ROOT / inc_name,
        SCAN_ROOT / inc_name,
        REPO_ROOT / "src" / inc_name,
        REPO_ROOT / "src" / "gui" / inc_name,
    ]
    for cand in candidates:
        if cand.is_file():
            resolved = cand.resolve()
            try:
                resolved.relative_to(scan_root_resolved)
                return resolved, None
            except ValueError:
                return None, resolved
    return None, None


def find_banned_chain(
    header: pathlib.Path,
    includes_map: dict[pathlib.Path, tuple[list[str], list[pathlib.Path]]],
    visiting: set[pathlib.Path],
) -> list[str] | None:
    direct_banned, local_deps = includes_map[header]
    if direct_banned:
        return [rel_posix(header), f"<{direct_banned[0]}>"]
    if header in visiting:
        return None
    visiting.add(header)
    for dep in local_deps:
        sub = find_banned_chain(dep, includes_map, visiting)
        if sub is not None:
            visiting.remove(header)
            return [rel_posix(header), *sub]
    visiting.remove(header)
    return None


def run_self_test() -> int:
    def has_banned_include(snippet: str) -> bool:
        cleaned = strip_comments_preserving_literals(snippet)
        for m in INCLUDE_RE.finditer(cleaned):
            base = m.group(2).replace("\\", "/").lower().rsplit("/", 1)[-1]
            if base in BANNED_WIN32_HEADERS:
                return True
        return False

    # Digit separators (odd and even) followed by commented include -> must NOT trigger
    commented_cases = [
        "constexpr auto a = 1'000ULL;\n// #include <windows.h>\n",
        "constexpr auto b = 0xAB'CD;\n// #include <windows.h>\n",
        "constexpr auto c = 10'000'000ULL;\n/* #include <windows.h> */\n",
        "constexpr auto d = 0b1010'0101;\n// #include <windows.h>\n",
        "constexpr float e = .5'0f;\n// #include <windows.h>\n",
        "constexpr double f = 1e+1'0;\n// #include <windows.h>\n",
        "constexpr char g = '\\'';\n// #include <windows.h>\n",
        "constexpr wchar_t h = L'a';\n// #include <windows.h>\n",
        "constexpr char8_t j = u8'x';\n// #include <windows.h>\n",
        'const char* s = "\\"#include <windows.h>\\"";\n',
        'const char* r = R"delim(#include <windows.h>)delim";\n',
        'const char* mr = R"(\n#include <windows.h>\n#include <d3d12.h>\n)";\n',
        '\ufeff// BOM-prefixed header comment\n// #include <windows.h>\n',
        'const char* uq = "unterminated\n// #include <windows.h>\n',
    ]
    for idx, case in enumerate(commented_cases):
        if has_banned_include(case):
            print(f"Self-test FAILED: false positive on case {idx}: {case!r}", file=sys.stderr)
            return 1

    # Odd/even digit separators and literals followed by live include -> MUST trigger
    live_cases = [
        "constexpr auto a = 1'000ULL;\n#include <windows.h>\n",
        "constexpr auto b = 0xAB'CD;\n#include <windows.h>\n",
        "constexpr auto c = 10'000'000ULL;\n#include <windows.h>\n",
        "constexpr auto d = 0b1010'0101;\n#include <windows.h>\n",
        "constexpr float e = .5'0f;\n#include <windows.h>\n",
        "constexpr double f = 1e+1'0;\n#include <windows.h>\n",
        "constexpr char g = '\\'';\n#include <windows.h>\n",
        "constexpr char* p = nullptr; /* don't hide */\n#include <windows.h>\n",
        "#\\\ninclude <windows.h>\n",
        'const char* uq = "unterminated\n#include <windows.h>\n',
        '\ufeff#include <winerror.h>\n',
        'const char* mr = R"(\n#include <windows.h>\n)";\n#include <dxgi.h>\n',
    ]
    for idx, case in enumerate(live_cases):
        if not has_banned_include(case):
            print(f"Self-test FAILED: missed banned include on case {idx}: {case!r}", file=sys.stderr)
            return 1

    # Verify src/ include escape detection
    _, esc = resolve_local_include(SCAN_ROOT / "dummy.hpp", "gui/theme.hpp")
    if esc is None:
        print("Self-test FAILED: expected src/gui/theme.hpp to be flagged as escape", file=sys.stderr)
        return 1

    print(f"Header hygiene self-test PASSED ({len(commented_cases)} negative, {len(live_cases)} positive cases + src/ escape check).")
    return 0


def main() -> int:
    if "--self-test" in sys.argv[1:]:
        return run_self_test()
    if not SCAN_ROOT.is_dir():
        print(f"ERROR: Missing directory {SCAN_ROOT}", file=sys.stderr)
        return 1

    headers = sorted(
        p.resolve()
        for p in SCAN_ROOT.rglob("*")
        if p.is_file() and p.suffix.lower() in HEADER_EXTENSIONS
    )

    includes_map: dict[pathlib.Path, tuple[list[str], list[pathlib.Path]]] = {}
    escape_violations: list[tuple[str, str, str]] = []

    for hdr in headers:
        raw = hdr.read_text(encoding="utf-8-sig", errors="replace")
        cleaned = strip_comments_preserving_literals(raw)
        direct_banned: list[str] = []
        local_deps: list[pathlib.Path] = []
        for match in INCLUDE_RE.finditer(cleaned):
            delim = match.group(1)
            inc = match.group(2).replace("\\", "/")
            inc_lower = inc.lower()
            inc_base = inc_lower.rsplit("/", 1)[-1]
            if inc_base in BANNED_WIN32_HEADERS:
                direct_banned.append(inc)
            else:
                resolved, escaped = resolve_local_include(hdr, inc)
                if escaped is not None:
                    try:
                        esc_rel = rel_posix(escaped)
                    except ValueError:
                        esc_rel = escaped.as_posix()
                    escape_violations.append((rel_posix(hdr), f'{delim}{inc}{">" if delim == "<" else delim}', esc_rel))
                elif resolved is not None and resolved != hdr:
                    local_deps.append(resolved)
        includes_map[hdr] = (direct_banned, local_deps)

    violations: list[list[str]] = []
    for hdr in headers:
        rel = rel_posix(hdr)
        if rel in ALLOWED:
            continue
        chain = find_banned_chain(hdr, includes_map, set())
        if chain is not None:
            violations.append(chain)

    failed = False
    if violations:
        failed = True
        print("Header hygiene check FAILED: disallowed Win32 SDK inclusion(s):", file=sys.stderr)
        for chain in violations:
            print("  " + " -> ".join(chain), file=sys.stderr)

    if escape_violations:
        failed = True
        print("Header hygiene check FAILED: local #include escapes include/stuttometer/:", file=sys.stderr)
        for hdr_rel, inc_text, esc_rel in escape_violations:
            print(f"  {hdr_rel}: #include {inc_text} -> {esc_rel}", file=sys.stderr)

    if failed:
        return 1

    print(
        f"Header hygiene check PASSED ({len(headers)} headers scanned, "
        f"{len(ALLOWED)} grandfathered, {len(BANNED_WIN32_HEADERS)} banned Win32 headers)."
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
