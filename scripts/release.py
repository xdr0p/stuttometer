#!/usr/bin/env python3
"""
Stuttometer Automated Release & Version Management Tool
======================================================
Usage:
    python scripts/release.py <version> [options]
    python scripts/release.py --bump {patch,minor,major} [options]

Examples:
    python scripts/release.py 0.5.1 --title "Audio Glitch Timing Polish"
    python scripts/release.py --bump patch --dry-run
    python scripts/release.py 0.5.1 --skip-push
"""

import argparse
import hashlib
import json
import os
import re
import subprocess
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
import uuid
import zipfile

ROOT_DIR = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))

# Canonical version metadata files:
# 1. include/stuttometer/version.hpp is the single C++ and Win32 RC source of truth.
#    All C++ sources and tests dynamically consume stuttometer::TOOL_VERSION.
#    CMakeLists.txt and resources.rc automatically extract from version.hpp.
# 2. src/gui/stuttometer_gui.manifest defines the Windows SxS XML assembly version.
VERSION_TARGETS = [
    {
        "file": "include/stuttometer/version.hpp",
        "multi": [
            {
                "pattern": r'#define STUTTOMETER_VERSION_MAJOR \d+',
                "template": r'#define STUTTOMETER_VERSION_MAJOR {major}'
            },
            {
                "pattern": r'#define STUTTOMETER_VERSION_MINOR \d+',
                "template": r'#define STUTTOMETER_VERSION_MINOR {minor}'
            },
            {
                "pattern": r'#define STUTTOMETER_VERSION_PATCH \d+',
                "template": r'#define STUTTOMETER_VERSION_PATCH {patch}'
            },
            {
                "pattern": r'#define STUTTOMETER_VERSION_STRING "\d+\.\d+\.\d+"',
                "template": r'#define STUTTOMETER_VERSION_STRING "{version}"'
            },
            {
                "pattern": r'#define STUTTOMETER_VERSION_QUAD \d+,\d+,\d+,\d+',
                "template": r'#define STUTTOMETER_VERSION_QUAD {major},{minor},{patch},0'
            },
            {
                "pattern": r'#define STUTTOMETER_VERSION_QUAD_STRING "\d+\.\d+\.\d+\.\d+"',
                "template": r'#define STUTTOMETER_VERSION_QUAD_STRING "{quad}"'
            }
        ]
    },
    {
        "file": "src/gui/stuttometer_gui.manifest",
        "pattern": r'(<assemblyIdentity\b(?=[^>]*\bname="Stuttometer\.GUI")[^>]*\bversion=")\d+\.\d+\.\d+\.\d+(")',
        "template": r'\g<1>{quad}\g<2>'
    }
]


def run_cmd(cmd, check=True, cwd=ROOT_DIR):
    """Executes a command (list with shell=False, or string with shell=True) and streams output."""
    use_shell = isinstance(cmd, str)
    print(f"\n[EXEC] {cmd} (cwd={cwd})")
    res = subprocess.run(
        cmd,
        shell=use_shell,
        cwd=cwd,
        text=True,
        encoding="utf-8",
        errors="replace",
        capture_output=True,
    )
    if res.stdout:
        print(res.stdout.strip())
    if res.stderr:
        print(res.stderr.strip(), file=sys.stderr)
    if check and res.returncode != 0:
        raise RuntimeError(f"Command failed with exit code {res.returncode}: {cmd}")
    return res


def get_current_version():
    """Reads current project version from include/stuttometer/version.hpp."""
    ver_path = os.path.join(ROOT_DIR, "include", "stuttometer", "version.hpp")
    with open(ver_path, "r", encoding="utf-8", newline="") as f:
        content = f.read()
    m = re.search(r'#define STUTTOMETER_VERSION_STRING "(\d+\.\d+\.\d+)"', content)
    if not m:
        raise ValueError("Could not determine current version from include/stuttometer/version.hpp")
    return m.group(1)


def bump_version_string(current, bump_type):
    """Computes next semantic version."""
    parts = [int(p) for p in current.split(".")]
    if bump_type == "patch":
        parts[2] += 1
    elif bump_type == "minor":
        parts[1] += 1
        parts[2] = 0
    elif bump_type == "major":
        parts[0] += 1
        parts[1] = 0
        parts[2] = 0
    else:
        raise ValueError(f"Unknown bump type: {bump_type}")
    return ".".join(str(p) for p in parts)


def update_file_version(target_def, new_version, dry_run=False):
    """Updates version patterns in a specific file."""
    rel_path = target_def["file"]
    full_path = os.path.join(ROOT_DIR, rel_path)
    if not os.path.exists(full_path):
        raise FileNotFoundError(f"Target file not found: {full_path}")

    with open(full_path, "r", encoding="utf-8", newline="") as f:
        content = f.read()

    major, minor, patch = new_version.split(".")
    quad = f"{major}.{minor}.{patch}.0"

    subs = target_def.get("multi", [target_def])
    new_content = content
    replaced_count = 0

    for sub in subs:
        pat = sub["pattern"]
        tmpl = sub["template"].format(
            version=new_version,
            major=major,
            minor=minor,
            patch=patch,
            quad=quad
        )
        matches = len(re.findall(pat, new_content))
        if matches == 0:
            raise RuntimeError(f"Pattern not found in {rel_path}: {pat}")
        new_content, count = re.subn(pat, tmpl, new_content)
        replaced_count += count

    if not dry_run and new_content != content:
        with open(full_path, "w", encoding="utf-8", newline="") as f:
            f.write(new_content)

    print(f"  [OK] {rel_path} ({replaced_count} replacement{'s' if replaced_count > 1 else ''})")


def audit_codebase_for_stray_versions(old_version, allow_stray=False):
    """Scans the codebase to ensure no old version literals were left behind in C++ files."""
    print(f"\n=== Auditing Codebase for Stray '{old_version}' References ===")
    cmd = [
        "git", "grep", "-n", "-F", old_version,
        "--", "src/", "include/", "tests/",
        ":!include/stuttometer/version.hpp",
        ":!src/gui/stuttometer_gui.manifest"
    ]
    res = subprocess.run(
        cmd,
        cwd=ROOT_DIR,
        text=True,
        encoding="utf-8",
        errors="replace",
        capture_output=True,
    )
    if res.returncode not in (0, 1):
        raise RuntimeError(
            f"git grep failed with exit code {res.returncode}: {res.stderr.strip()}"
        )
    matches = res.stdout.strip()
    if matches:
        print(f"[ERROR] Found hardcoded old version literal(s) in codebase:")
        for line in matches.splitlines():
            print(f"  {line}")
        print("\nAll C++ source files and tests must reference stuttometer::TOOL_VERSION instead of literal strings.")
        if not allow_stray:
            raise RuntimeError(f"Release gate failed: {len(matches.splitlines())} stray version reference(s) found. Fix them or pass --allow-stray-versions.")
    else:
        print(f"  [PASS] Zero hardcoded '{old_version}' literals found in C++ codebase.")


def get_manifest_version():
    """Reads assembly version (X.Y.Z.W) from src/gui/stuttometer_gui.manifest."""
    manifest_path = os.path.join(ROOT_DIR, "src", "gui", "stuttometer_gui.manifest")
    with open(manifest_path, "r", encoding="utf-8", newline="") as f:
        content = f.read()
    m = re.search(
        r'<assemblyIdentity\b(?=[^>]*\bname="Stuttometer\.GUI")[^>]*\bversion="(\d+\.\d+\.\d+\.\d+)"',
        content,
    )
    if not m:
        raise ValueError(
            "Could not determine Stuttometer.GUI assemblyIdentity version from src/gui/stuttometer_gui.manifest"
        )
    return m.group(1)


def check_version_parity():
    """Verifies version.hpp quad string matches src/gui/stuttometer_gui.manifest."""
    current_ver = get_current_version()
    expected_quad = f"{current_ver}.0"
    manifest_quad = get_manifest_version()
    if manifest_quad != expected_quad:
        raise RuntimeError(
            f"Version parity check FAILED: version.hpp={expected_quad}, "
            f"stuttometer_gui.manifest={manifest_quad}"
        )
    print(f"  [PASS] Version parity OK ({expected_quad}).")


def check_header_hygiene():
    """Runs scripts/check_header_hygiene.py and fails if violations are found."""
    script_path = os.path.join(ROOT_DIR, "scripts", "check_header_hygiene.py")
    run_cmd([sys.executable, script_path], check=True)


def run_preflight_checks(target_ver, dry_run=False, skip_push=False):
    """Runs pre-flight validation checks before modifying version files."""
    print("\n=== Pre-Flight Checks ===")
    check_header_hygiene()
    check_version_parity()

    if dry_run or skip_push:
        return

    status_res = run_cmd(["git", "status", "--porcelain"], check=True)
    if status_res.stdout.strip():
        raise RuntimeError(
            "Pre-flight check FAILED: working tree is not clean. "
            "Commit or stash changes before running a release."
        )
    print("  [PASS] Working tree is clean.")

    branch_res = run_cmd(["git", "rev-parse", "--abbrev-ref", "HEAD"], check=True)
    branch = branch_res.stdout.strip()
    if branch != "main":
        raise RuntimeError(
            f"Pre-flight check FAILED: current branch is '{branch}', expected 'main'."
        )
    print("  [PASS] Branch is main.")

    run_cmd(["git", "fetch", "origin", "main"], check=True)
    head_sha = run_cmd(["git", "rev-parse", "HEAD"], check=True).stdout.strip()
    origin_sha = run_cmd(["git", "rev-parse", "origin/main"], check=True).stdout.strip()
    if head_sha != origin_sha:
        raise RuntimeError(
            f"Pre-flight check FAILED: HEAD ({head_sha[:12]}) != origin/main ({origin_sha[:12]}). "
            "Pull/rebase or push local commits before releasing."
        )
    print(f"  [PASS] HEAD matches origin/main ({head_sha[:12]}).")

    tag_name = f"v{target_ver}"
    local_tag = run_cmd(["git", "tag", "--list", tag_name], check=True)
    if local_tag.stdout.strip():
        raise RuntimeError(
            f"Pre-flight check FAILED: local tag '{tag_name}' already exists."
        )
    remote_tag = run_cmd(["git", "ls-remote", "--tags", "origin", f"refs/tags/{tag_name}"], check=True)
    if remote_tag.stdout.strip():
        raise RuntimeError(
            f"Pre-flight check FAILED: remote tag '{tag_name}' already exists on origin."
        )
    print(f"  [PASS] Tag '{tag_name}' is unused locally and on origin.")

    verify_github_auth(get_github_token())


def snapshot_version_targets():
    """Reads original raw contents of all VERSION_TARGETS files for rollback."""
    snapshots = {}
    for target in VERSION_TARGETS:
        full_path = os.path.join(ROOT_DIR, target["file"])
        with open(full_path, "rb") as f:
            snapshots[full_path] = f.read()
    return snapshots


def rollback_version_targets(snapshots):
    """Restores original contents of VERSION_TARGETS files on failure."""
    print("\n[ROLLBACK] Restoring modified version target files...")
    for full_path, data in snapshots.items():
        try:
            with open(full_path, "wb") as f:
                f.write(data)
            rel = os.path.relpath(full_path, ROOT_DIR)
            print(f"  [RESTORED] {rel}")
        except OSError as exc:
            print(f"  [ERROR] Failed to restore {full_path}: {exc}", file=sys.stderr)


def verify_github_auth(token):
    """Validates GitHub token against /user endpoint."""
    headers = {
        "Authorization": f"Bearer {token}",
        "Accept": "application/vnd.github.v3+json",
        "User-Agent": "Stuttometer-Release-Script"
    }
    req = urllib.request.Request("https://api.github.com/user", headers=headers)
    with urllib.request.urlopen(req, timeout=60) as resp:
        user_data = json.loads(resp.read().decode("utf-8", errors="replace"))
        login = user_data.get("login")
        print(f"[AUTH] Authenticated as GitHub user: {login}")
        return login


def get_github_token():
    """Retrieves GitHub token from Git Credential Manager."""
    proc = subprocess.Popen(
        ["git", "credential", "fill"],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    try:
        out, err = proc.communicate("protocol=https\nhost=github.com\n", timeout=60)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.communicate()
        raise RuntimeError("Timed out waiting for git credential fill (60s).")
    if proc.returncode != 0:
        raise RuntimeError(f"git credential fill failed ({proc.returncode}): {err.strip()}")
    for line in out.splitlines():
        if line.startswith("password="):
            return line.split("=", 1)[1]
    raise RuntimeError("Could not find GitHub token from git credential manager.")


def package_release_zip(version):
    """Packages stuttometer.exe and stuttometer_gui.exe into release zip."""
    zip_name = f"stuttometer-v{version}-windows-x64.zip"
    zip_path = os.path.join(ROOT_DIR, "build", "Release", zip_name)
    exe_cli = os.path.join(ROOT_DIR, "build", "Release", "stuttometer.exe")
    exe_gui = os.path.join(ROOT_DIR, "build", "Release", "stuttometer_gui.exe")

    for exe in [exe_cli, exe_gui]:
        if not os.path.exists(exe):
            raise FileNotFoundError(f"Build artifact not found: {exe}")

    print(f"\n[PACKAGE] Compressing {zip_name}...")
    with zipfile.ZipFile(zip_path, "w", zipfile.ZIP_DEFLATED) as zf:
        zf.write(exe_cli, arcname="stuttometer.exe")
        zf.write(exe_gui, arcname="stuttometer_gui.exe")
    size_mb = os.path.getsize(zip_path) / (1024 * 1024)
    print(f"  -> Created {zip_path} ({size_mb:.2f} MB)")
    return zip_path


def compute_sha256(fpath):
    """Computes lowercase hex SHA-256 digest of a file."""
    h = hashlib.sha256()
    with open(fpath, "rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def _vt_request(url, api_key, method="GET", data=None, content_type=None, timeout=30):
    """Executes a VirusTotal v3 API request and returns (status_code, parsed_json_or_none)."""
    headers = {
        "x-apikey": api_key,
        "Accept": "application/json",
        "User-Agent": "Stuttometer-Release-Script",
    }
    if content_type:
        headers["Content-Type"] = content_type
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            return resp.status, json.loads(resp.read().decode("utf-8"))
    except urllib.error.HTTPError as e:
        if e.code == 404:
            return 404, None
        body = e.read().decode("utf-8", errors="replace")
        raise RuntimeError(f"VirusTotal API HTTP {e.code}: {body}")


def _vt_upload_file(fpath, aname, api_key):
    """Uploads a file (<= 32 MB) to VirusTotal v3 and returns the analysis ID."""
    boundary = f"----StuttometerVT{uuid.uuid4().hex}"
    with open(fpath, "rb") as f:
        file_bytes = f.read()

    parts = [
        f"--{boundary}\r\n".encode("utf-8"),
        f'Content-Disposition: form-data; name="file"; filename="{aname}"\r\n'.encode("utf-8"),
        b"Content-Type: application/octet-stream\r\n\r\n",
        file_bytes,
        f"\r\n--{boundary}--\r\n".encode("utf-8"),
    ]
    body = b"".join(parts)
    _, resp_json = _vt_request(
        "https://www.virustotal.com/api/v3/files",
        api_key,
        method="POST",
        data=body,
        content_type=f"multipart/form-data; boundary={boundary}",
        timeout=60,
    )
    return resp_json["data"]["id"]


def _format_vt_stats(stats):
    """Formats VirusTotal last_analysis_stats/stats dict as '(malicious+suspicious)/Total'."""
    malicious = stats.get("malicious", 0)
    suspicious = stats.get("suspicious", 0)
    undetected = stats.get("undetected", 0)
    harmless = stats.get("harmless", 0)
    flagged = malicious + suspicious
    total = flagged + undetected + harmless
    if total == 0:
        return "Pending"
    return f"{flagged}/{total}"


def build_checksums_and_vt_section(assets, vt_api_key="", skip_vt=False):
    """Computes SHA-256 for release assets and optionally scans them via VirusTotal v3 API."""
    use_vt = bool(vt_api_key) and not skip_vt
    if not skip_vt and not vt_api_key:
        print("\n[VT] VT_API_KEY not set; skipping automated VirusTotal upload (links will still be included).")
    elif use_vt:
        print("\n=== VirusTotal Scan (VT_API_KEY detected) ===")

    last_call = 0.0
    min_interval = 16.0  # Stay safely under VirusTotal free tier limit (4 requests/min)

    def rate_limit_wait():
        nonlocal last_call
        if last_call > 0.0:
            elapsed = time.monotonic() - last_call
            if elapsed < min_interval:
                wait_s = min_interval - elapsed
                print(f"  [VT] Rate-limit pause ({wait_s:.1f}s)...")
                time.sleep(wait_s)
        last_call = time.monotonic()

    entries = []
    pending = []
    for fpath, aname, _ in assets:
        if not os.path.exists(fpath):
            continue
        sha256 = compute_sha256(fpath)
        vt_url = f"https://www.virustotal.com/gui/file/{sha256}"
        entry = {"name": aname, "fpath": fpath, "sha256": sha256, "url": vt_url, "label": "Check on VirusTotal", "analysis_id": None, "file_polls": 0}
        entries.append(entry)

        if use_vt:
            try:
                rate_limit_wait()
                status, data = _vt_request(f"https://www.virustotal.com/api/v3/files/{sha256}", vt_api_key)
                if status == 200 and data:
                    stats = data.get("data", {}).get("attributes", {}).get("last_analysis_stats", {})
                    vt_label = _format_vt_stats(stats)
                    if vt_label != "Pending":
                        entry["label"] = vt_label
                        print(f"  [VT] {aname}: existing report {vt_label} ({sha256[:12]}...)")
                    else:
                        entry["label"] = "Pending"
                        print(f"  [VT] {aname}: existing report pending ({sha256[:12]}...), queued for polling...")
                        pending.append(entry)
                else:
                    print(f"  [VT] Uploading {aname} ({os.path.getsize(fpath)} bytes)...")
                    rate_limit_wait()
                    entry["analysis_id"] = _vt_upload_file(fpath, aname, vt_api_key)
                    entry["label"] = "Pending"
                    pending.append(entry)
            except Exception as exc:
                print(f"  [VT WARNING] {aname}: submit failed ({exc}); falling back to link.")

    # Round-robin poll all pending scans so VT processes them in parallel
    max_polls = 40  # ~10.5 min worst case at 16 s/call
    poll_num = 0
    while pending and poll_num < max_polls:
        still_pending = []
        for entry in pending:
            if poll_num >= max_polls:
                still_pending.append(entry)
                continue
            poll_num += 1
            aname = entry["name"]
            sha256 = entry["sha256"]
            try:
                rate_limit_wait()
                if entry["analysis_id"]:
                    a_status, a_data = _vt_request(
                        f"https://www.virustotal.com/api/v3/analyses/{entry['analysis_id']}",
                        vt_api_key,
                    )
                    if a_status == 200 and a_data:
                        attrs = a_data.get("data", {}).get("attributes", {})
                        if attrs.get("status") == "completed":
                            entry["label"] = _format_vt_stats(attrs.get("stats", {}))
                            print(f"  [VT] {aname}: scan complete -> {entry['label']}")
                            continue
                    else:
                        entry["label"] = "Check on VirusTotal"
                        print(f"  [VT WARNING] {aname}: analysis lookup returned HTTP {a_status}; falling back to link.")
                        continue
                else:
                    entry["file_polls"] += 1
                    p_status, p_data = _vt_request(
                        f"https://www.virustotal.com/api/v3/files/{sha256}",
                        vt_api_key,
                    )
                    if p_status == 200 and p_data:
                        p_stats = p_data.get("data", {}).get("attributes", {}).get("last_analysis_stats", {})
                        p_label = _format_vt_stats(p_stats)
                        if p_label != "Pending":
                            entry["label"] = p_label
                            print(f"  [VT] {aname}: scan complete -> {p_label}")
                            continue
                    if entry["file_polls"] >= 3:
                        print(f"  [VT] {aname}: existing report still pending after {entry['file_polls']} polls; uploading for fresh analysis...")
                        rate_limit_wait()
                        entry["analysis_id"] = _vt_upload_file(entry["fpath"], aname, vt_api_key)
                        still_pending.append(entry)
                        continue
                print(f"  [VT] {aname}: waiting for analysis ({poll_num}/{max_polls})...")
                still_pending.append(entry)
            except Exception as exc:
                entry["label"] = "Check on VirusTotal"
                print(f"  [VT WARNING] {aname}: poll failed ({exc}); falling back to link.")
        pending = still_pending

    # Replace any remaining timed-out "Pending" entries with "Check on VirusTotal" (A-54)
    for entry in entries:
        if entry["label"] == "Pending":
            entry["label"] = "Check on VirusTotal"

    rows = [f"| `{e['name']}` | `{e['sha256']}` | [{e['label']}]({e['url']}) |" for e in entries]

    if not rows:
        return ""

    lines = [
        "### Checksums & VirusTotal",
        "",
        "Unsigned MSVC builds compiled from public source (1–3 minor heuristic false positives can occur on fresh binaries).",
        "",
        "| Asset | SHA-256 | VirusTotal |",
        "| :--- | :--- | :--- |",
        *rows,
    ]
    return "\n".join(lines)


def _parse_next_link(link_header):
    """Extracts the rel=\"next\" URL from a GitHub Link response header."""
    if not link_header:
        return None
    for part in link_header.split(","):
        if 'rel="next"' in part:
            m = re.search(r"<([^>]+)>", part)
            if m:
                return m.group(1)
    return None


def publish_github_release(version, title, body_text, skip_vt=False, vt_section=None):
    """Publishes release as a draft, uploads assets, then publishes atomically."""
    token = get_github_token()
    headers = {
        "Authorization": f"Bearer {token}",
        "Accept": "application/vnd.github.v3+json",
        "User-Agent": "Stuttometer-Release-Script",
    }
    json_headers = {**headers, "Content-Type": "application/json"}

    verify_github_auth(token)

    tag_name = f"v{version}"
    release_name = f"Stuttometer {tag_name}" if not title else f"Stuttometer {tag_name} - {title}"

    zip_path = os.path.join(ROOT_DIR, "build", "Release", f"stuttometer-v{version}-windows-x64.zip")
    assets = [
        (zip_path, f"stuttometer-v{version}-windows-x64.zip", "application/zip"),
        (os.path.join(ROOT_DIR, "build", "Release", "stuttometer.exe"), "stuttometer.exe", "application/octet-stream"),
        (os.path.join(ROOT_DIR, "build", "Release", "stuttometer_gui.exe"), "stuttometer_gui.exe", "application/octet-stream")
    ]

    if vt_section is None:
        vt_api_key = os.environ.get("VT_API_KEY", "").strip()
        vt_section = build_checksums_and_vt_section(assets, vt_api_key=vt_api_key, skip_vt=skip_vt)

    release_body = body_text or f"## {release_name}\n\nAutomated release for {tag_name}."
    if vt_section:
        release_body = f"{release_body.rstrip()}\n\n{vt_section}"

    payload = {
        "tag_name": tag_name,
        "target_commitish": "main",
        "name": release_name,
        "body": release_body,
        "draft": True,
        "prerelease": False
    }

    print(f"\n[GITHUB] Creating Draft Release {tag_name}...")
    req = urllib.request.Request(
        "https://api.github.com/repos/xdr0p/stuttometer/releases",
        data=json.dumps(payload).encode("utf-8"),
        headers=json_headers,
        method="POST"
    )

    try:
        with urllib.request.urlopen(req, timeout=60) as resp:
            rel_data = json.loads(resp.read().decode("utf-8", errors="replace"))
    except urllib.error.HTTPError as e:
        err = e.read().decode("utf-8", errors="replace")
        is_already_exists = False
        if e.code == 422:
            try:
                err_json = json.loads(err)
                is_already_exists = any(
                    isinstance(item, dict) and item.get("code") == "already_exists"
                    for item in err_json.get("errors", [])
                )
            except ValueError:
                is_already_exists = "already_exists" in err
        if e.code == 422 and is_already_exists:
            print(f"Release already exists for {tag_name}, fetching existing release...")
            req_get = urllib.request.Request(
                f"https://api.github.com/repos/xdr0p/stuttometer/releases/tags/{tag_name}",
                headers=headers
            )
            try:
                with urllib.request.urlopen(req_get, timeout=60) as resp_get:
                    rel_data = json.loads(resp_get.read().decode("utf-8", errors="replace"))
            except urllib.error.HTTPError as get_err:
                if get_err.code == 404:
                    # Existing release may be a draft; paginate through releases list
                    rel_data = None
                    next_url = "https://api.github.com/repos/xdr0p/stuttometer/releases?per_page=100"
                    while next_url and rel_data is None:
                        req_list = urllib.request.Request(next_url, headers=headers)
                        with urllib.request.urlopen(req_list, timeout=60) as resp_list:
                            releases = json.loads(resp_list.read().decode("utf-8", errors="replace"))
                            rel_data = next((r for r in releases if r.get("tag_name") == tag_name), None)
                            next_url = _parse_next_link(resp_list.headers.get("Link"))
                    if rel_data is None:
                        raise RuntimeError(f"GitHub release 422 for {tag_name}, but could not locate existing release.")
                else:
                    raise

            # Update release notes/metadata on existing release
            patch_url = f"https://api.github.com/repos/xdr0p/stuttometer/releases/{rel_data['id']}"
            patch_payload = {
                "name": release_name,
                "body": release_body,
            }
            req_patch = urllib.request.Request(
                patch_url,
                data=json.dumps(patch_payload).encode("utf-8"),
                headers=json_headers,
                method="PATCH"
            )
            with urllib.request.urlopen(req_patch, timeout=60) as resp_patch:
                rel_data = json.loads(resp_patch.read().decode("utf-8", errors="replace"))
            print(f"  -> Updated existing release notes for {tag_name}.")
        else:
            raise RuntimeError(f"GitHub release creation failed ({e.code}): {err}")

    release_id = rel_data["id"]
    upload_url_base = rel_data["upload_url"].split("{")[0]
    html_url = rel_data["html_url"]
    existing_assets = {a["name"]: a["id"] for a in rel_data.get("assets", []) if "name" in a and "id" in a}
    print(f"  -> GitHub Release (draft): {html_url}")

    upload_failures = []
    for fpath, aname, ctype in assets:
        if not os.path.exists(fpath):
            msg = f"Asset not found: {fpath}"
            print(f"[ERROR] {msg}", file=sys.stderr)
            upload_failures.append(msg)
            continue

        if aname in existing_assets:
            del_id = existing_assets[aname]
            print(f"[ASSET] Deleting duplicate existing asset {aname} (id={del_id})...")
            del_req = urllib.request.Request(
                f"https://api.github.com/repos/xdr0p/stuttometer/releases/assets/{del_id}",
                headers=headers,
                method="DELETE"
            )
            with urllib.request.urlopen(del_req, timeout=60) as del_resp:
                del_resp.read()

        size = os.path.getsize(fpath)
        print(f"[ASSET] Uploading {aname} ({size} bytes)...")
        upload_url = f"{upload_url_base}?name={urllib.parse.quote(aname)}"
        up_headers = {
            "Authorization": f"Bearer {token}",
            "Content-Type": ctype,
            "Content-Length": str(size),
            "User-Agent": "Stuttometer-Release-Script"
        }
        with open(fpath, "rb") as f:
            body = f.read()

        uploaded_ok = False
        last_err_msg = ""
        for attempt in range(1, 4):
            up_req = urllib.request.Request(upload_url, data=body, headers=up_headers, method="POST")
            try:
                with urllib.request.urlopen(up_req, timeout=120) as resp:
                    asset_data = json.loads(resp.read().decode("utf-8", errors="replace"))
                    print(f"  -> Uploaded: {asset_data.get('browser_download_url')}")
                    uploaded_ok = True
                    break
            except urllib.error.HTTPError as e:
                err_body = e.read().decode("utf-8", errors="replace")
                last_err_msg = f"Failed to upload {aname} (HTTP {e.code}, attempt {attempt}/3): {err_body}"
                if e.code in (429, 500, 502, 503, 504) and attempt < 3:
                    print(f"  -> [RETRY] {last_err_msg}", file=sys.stderr)
                    time.sleep(2 ** attempt)
                    continue
                break
            except (urllib.error.URLError, TimeoutError, OSError) as e:
                last_err_msg = f"Failed to upload {aname} (network error, attempt {attempt}/3): {e}"
                if attempt < 3:
                    print(f"  -> [RETRY] {last_err_msg}", file=sys.stderr)
                    time.sleep(2 ** attempt)
                    continue
                break
        if not uploaded_ok:
            print(f"  -> [ERROR] {last_err_msg}", file=sys.stderr)
            upload_failures.append(last_err_msg)

    if upload_failures:
        raise RuntimeError(
            f"GitHub release {tag_name} had {len(upload_failures)} asset upload failure(s) (left in draft):\n"
            + "\n".join(f"  - {m}" for m in upload_failures)
        )

    print(f"[GITHUB] Publishing Release {tag_name} (draft=false)...")
    publish_req = urllib.request.Request(
        f"https://api.github.com/repos/xdr0p/stuttometer/releases/{release_id}",
        data=json.dumps({"draft": False}).encode("utf-8"),
        headers=json_headers,
        method="PATCH"
    )
    with urllib.request.urlopen(publish_req, timeout=60) as pub_resp:
        pub_data = json.loads(pub_resp.read().decode("utf-8", errors="replace"))
        html_url = pub_data.get("html_url", html_url)

    print(f"\n[DONE] Successfully published {tag_name} release to GitHub: {html_url}")


def main():
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    if hasattr(sys.stderr, "reconfigure"):
        sys.stderr.reconfigure(encoding="utf-8", errors="replace")

    parser = argparse.ArgumentParser(description="Stuttometer Automated Release & Version Tool")
    parser.add_argument("version", nargs="?", help="Explicit target semantic version (e.g. 0.5.1)")
    parser.add_argument("--bump", choices=["patch", "minor", "major"], help="Bump version automatically")
    parser.add_argument("--title", "-t", default="", help="Release title summary")
    parser.add_argument("--notes", "-n", default="", help="Custom markdown release notes or path to notes file")
    parser.add_argument("--notes-file", default="", help="Path to UTF-8 markdown release notes file")
    parser.add_argument("--dry-run", action="store_true", help="Perform version replacement check without writing files or pushing")
    parser.add_argument("--skip-build", action="store_true", help="Skip CMake build and tests (e.g. for testing version replacement)")
    parser.add_argument("--force-stale-binaries", action="store_true", help="Allow publishing with --skip-build (ships existing binaries on disk)")
    parser.add_argument("--skip-push", action="store_true", help="Skip git commit, tag, push, and GitHub release publication")
    parser.add_argument("--publish-only", action="store_true", help="Publish/update GitHub release for already-pushed tag (HTTP 422 recovery)")
    parser.add_argument("--allow-stray-versions", action="store_true", help="Allow release even if stray old version literals are found")
    parser.add_argument("--allow-downgrade", action="store_true", help="Allow target version <= current version")
    parser.add_argument("--skip-vt", action="store_true", help="Skip VirusTotal API upload/scan (still includes SHA-256 checksums and VT links)")
    parser.add_argument("--allow-empty-notes", action="store_true", help="Allow publishing a GitHub release without --notes")

    args = parser.parse_args()

    if args.bump and args.version:
        parser.error("Cannot specify both an explicit version and --bump.")

    if args.notes_file:
        if not os.path.isfile(args.notes_file):
            parser.error(f"--notes-file not found: {args.notes_file}")
        with open(args.notes_file, "r", encoding="utf-8-sig") as f:
            notes = f.read().strip()
    else:
        notes = args.notes.strip()
        if notes and os.path.isfile(notes):
            with open(notes, "r", encoding="utf-8-sig") as f:
                notes = f.read().strip()
        elif notes:
            notes = notes.replace("\\r\\n", "\n").replace("\\n", "\n")

    current_ver = get_current_version()
    print(f"[INFO] Current Stuttometer version: v{current_ver}")

    if args.publish_only:
        target_ver = args.version.lstrip("v") if args.version else current_ver
        if not re.match(r"^(0|[1-9]\d*)\.(0|[1-9]\d*)\.(0|[1-9]\d*)$", target_ver):
            raise ValueError(f"Version must follow strict semantic versioning X.Y.Z (got: {target_ver})")
        if any(int(p) > 65535 for p in target_ver.split(".")):
            raise ValueError(f"Version components must be in 0..65535 (got: {target_ver})")
        if not args.allow_empty_notes and not notes:
            parser.error(
                "Release notes are required when publishing to GitHub. "
                "Pass --notes / --notes-file (or --allow-empty-notes to override)."
            )
        print(f"\n=== Publish-Only Recovery for v{target_ver} ===")
        publish_github_release(target_ver, args.title, notes, skip_vt=args.skip_vt)
        return

    if not args.dry_run and not args.skip_push and args.skip_build and not args.force_stale_binaries:
        parser.error(
            "--skip-build cannot be combined with publishing unless --force-stale-binaries is also passed "
            "(risks shipping binaries built before the version bump)."
        )

    if not args.dry_run and not args.skip_push and not args.allow_empty_notes and not notes:
        parser.error(
            "Release notes are required when publishing to GitHub. "
            "Pass --notes \"...\" or --notes path/to/notes.md (or --allow-empty-notes to override)."
        )

    if args.bump:
        target_ver = bump_version_string(current_ver, args.bump)
    elif args.version:
        target_ver = args.version.lstrip("v")
    else:
        parser.error("Must provide a version argument (e.g. 0.5.1) or specify --bump {patch,minor,major}")

    if not re.match(r"^(0|[1-9]\d*)\.(0|[1-9]\d*)\.(0|[1-9]\d*)$", target_ver):
        raise ValueError(f"Version must follow strict semantic versioning X.Y.Z without leading zeros (got: {target_ver})")
    if any(int(p) > 65535 for p in target_ver.split(".")):
        raise ValueError(f"Version components must be in 0..65535 (got: {target_ver})")

    cur_tuple = tuple(int(p) for p in current_ver.split("."))
    tgt_tuple = tuple(int(p) for p in target_ver.split("."))
    if tgt_tuple <= cur_tuple and not args.allow_downgrade:
        parser.error(f"Target version v{target_ver} is not greater than current v{current_ver} (pass --allow-downgrade to override)")

    print(f"[INFO] Target version: v{target_ver} ({'DRY-RUN' if args.dry_run else 'APPLYING'})")

    # Pre-flight validation
    run_preflight_checks(target_ver, dry_run=args.dry_run, skip_push=args.skip_push)

    snapshots = None if args.dry_run else snapshot_version_targets()
    vt_section = None
    try:
        # Step 1: Update version in canonical files
        print("\n=== Step 1: Updating Canonical Version Definitions ===")
        for target in VERSION_TARGETS:
            update_file_version(target, target_ver, dry_run=args.dry_run)

        # Step 2: Audit codebase to guarantee no hardcoded old versions remain
        audit_codebase_for_stray_versions(current_ver, allow_stray=args.allow_stray_versions)

        if args.dry_run:
            print("\n[DRY-RUN] Version substitutions validated successfully.")
            return

        # Step 3: Build and Test
        if not args.skip_build:
            build_dir = os.path.join(ROOT_DIR, "build")
            if not os.path.isdir(build_dir):
                print("\n=== Configuring CMake (build/ missing) ===")
                run_cmd(["cmake", "-S", ".", "-B", "build", "-A", "x64"])

            print("\n=== Step 2: Compiling Release Configuration ===")
            run_cmd(["cmake", "--build", "build", "--config", "Release"])

            print("\n=== Step 3: Running Test Suite ===")
            run_cmd(["ctest", "--test-dir", "build", "-C", "Release", "--output-on-failure"])

        # Step 4: Package Release Zip & run Checksum/VT scan BEFORE git commit/push
        if args.skip_build and args.skip_push:
            print("\n[PACKAGE] Skipping zip packaging (--skip-build --skip-push).")
        else:
            zip_path = package_release_zip(target_ver)
            if not args.skip_push:
                assets = [
                    (zip_path, f"stuttometer-v{target_ver}-windows-x64.zip", "application/zip"),
                    (os.path.join(ROOT_DIR, "build", "Release", "stuttometer.exe"), "stuttometer.exe", "application/octet-stream"),
                    (os.path.join(ROOT_DIR, "build", "Release", "stuttometer_gui.exe"), "stuttometer_gui.exe", "application/octet-stream"),
                ]
                vt_api_key = os.environ.get("VT_API_KEY", "").strip()
                vt_section = build_checksums_and_vt_section(assets, vt_api_key=vt_api_key, skip_vt=args.skip_vt)
    except BaseException:
        if snapshots is not None:
            rollback_version_targets(snapshots)
        raise

    if args.skip_push:
        print(f"\n[LOCAL DONE] v{target_ver} updated and tested locally (--skip-push).")
        return

    # Step 5: Git Commit & Tag
    print("\n=== Step 4: Git Commit & Tag ===")
    commit_msg = f"feat: Stuttometer {target_ver}"
    if args.title:
        commit_msg += f" - {args.title}"

    version_files = [t["file"] for t in VERSION_TARGETS]
    run_cmd(["git", "add", "--", *version_files])
    run_cmd(["git", "commit", "-m", commit_msg])
    tag_msg = f"Stuttometer v{target_ver}" + (f" - {args.title}" if args.title else "")
    run_cmd(["git", "tag", "-a", f"v{target_ver}", "-m", tag_msg])

    # Step 6: Atomic Git Push
    print("\n=== Step 5: Pushing Commit and Tag to Remote ===")
    run_cmd(["git", "push", "--atomic", "origin", "main", f"refs/tags/v{target_ver}"])

    # Step 7: Publish GitHub Release
    print("\n=== Step 6: Publishing GitHub Release ===")
    publish_github_release(target_ver, args.title, notes, skip_vt=args.skip_vt, vt_section=vt_section)


if __name__ == "__main__":
    main()
