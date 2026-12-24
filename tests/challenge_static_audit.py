#!/usr/bin/env python3
"""Gate 2 Challenger: Static Security Isolation, REST API Parity & Web Asset Budget Audit."""

import re
import subprocess
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent


def check_xiaozhi_isolation() -> list[str]:
    failures = []
    xz_dir = REPO_ROOT / "main" / "xiaozhi"
    if not xz_dir.is_dir():
        return [f"Missing directory: {xz_dir}"]

    forbidden_patterns = [
        r"lab_door",
        r"relay_controller",
        r"face_access",
        r"GPIO_NUM_32",
        r"board_relay",
        r"board_cam_uart",
        r"atoms3r",
        r"open_door",
        r"\bunlock\b",
        r"\brelay\b",
        r"driver/gpio\.h",
    ]
    combined = re.compile("|".join(forbidden_patterns), re.IGNORECASE)

    for path in sorted(xz_dir.rglob("*")):
        if path.is_file() and path.suffix in {".c", ".cc", ".cpp", ".h", ".hpp"}:
            text = path.read_text(encoding="utf-8", errors="replace")
            for lineno, line in enumerate(text.splitlines(), 1):
                m = combined.search(line)
                if m:
                    failures.append(
                        f"Xiaozhi isolation violation in {path.relative_to(REPO_ROOT)}:{lineno}: "
                        f"matched '{m.group(0)}' in line: {line.strip()}"
                    )
    return failures


def check_mcp_tools() -> list[str]:
    failures = []
    mcp_file = REPO_ROOT / "main" / "xiaozhi" / "lab_mcp_tools.cc"
    text = mcp_file.read_text(encoding="utf-8")
    # Extract tool names from kReadOnlyTools
    m = re.search(r"kReadOnlyTools\[\]\s*=\s*\{(.*?)\};", text, re.DOTALL)
    if not m:
        return ["Could not locate kReadOnlyTools[] in lab_mcp_tools.cc"]
    names = re.findall(r'\{\s*"([^"]+)"', m.group(1))
    expected = ["lab.get_door_schedule", "lab.get_system_status", "lab.ring_doorbell"]
    if names != expected:
        failures.append(f"MCP tool list mismatch: got {names}, expected {expected}")
    return failures


def check_rest_parity_and_auth() -> list[str]:
    failures = []
    api_cc = (REPO_ROOT / "main" / "net_portal" / "api_handlers.cc").read_text(encoding="utf-8")

    # 1. Parse registered routes from api_handlers_register
    route_matches = re.findall(
        r'\{\s*"(/api/[^"]+)"\s*,\s*(HTTP_[A-Z]+)\s*,\s*(handle_[A-Za-z0-9_]+)\s*,',
        api_cc,
    )
    if not route_matches:
        return ["No REST routes found in api_handlers.cc"]

    registered = {(uri, method): handler for uri, method, handler in route_matches}

    # 2. Verify every /api/admin/* handler (except /api/admin/login) calls require_admin(req)
    for (uri, method), handler in sorted(registered.items()):
        if uri.startswith("/api/admin/") and uri != "/api/admin/login":
            fn_pat = re.compile(
                rf"esp_err_t\s+{re.escape(handler)}\s*\(\s*httpd_req_t\*\s*req\s*\)\s*\{{(.*?)\n\}}",
                re.DOTALL,
            )
            fm = fn_pat.search(api_cc)
            if not fm:
                failures.append(f"Handler body not found for {method} {uri} ({handler})")
                continue
            body_head = fm.group(1).strip().splitlines()[:5]
            if not any("require_admin(req" in ln for ln in body_head):
                failures.append(
                    f"Missing require_admin(req) guard at start of {method} {uri} ({handler})"
                )

    # 3. Extract endpoints called from web_ui/js/*.js
    js_endpoints = set()
    for js_path in sorted((REPO_ROOT / "web_ui" / "js").glob("*.js")):
        js_text = js_path.read_text(encoding="utf-8")
        # Match "/api/..." or '/api/...'
        for m in re.finditer(r'["\'](/api/[a-zA-Z0-9_/\-]+)', js_text):
            ep = m.group(1)
            js_endpoints.add((js_path.name, ep))

    registered_uris = {uri for uri, _ in registered.keys()}
    for js_name, ep in sorted(js_endpoints):
        if ep not in registered_uris:
            failures.append(f"Web UI JS {js_name} calls unregistered endpoint: {ep}")

    return failures


def check_web_fs_budget() -> list[str]:
    failures = []
    cmd = [sys.executable, str(REPO_ROOT / "scripts" / "build_web_fs.py"), "--verify-only"]
    res = subprocess.run(cmd, capture_output=True, text=True, check=False)
    if res.returncode != 0:
        failures.append(
            f"build_web_fs.py --verify-only failed (rc={res.returncode}):\n{res.stdout}\n{res.stderr}"
        )
    return failures


def main() -> int:
    all_failures = []
    checks = [
        ("Xiaozhi Static Isolation", check_xiaozhi_isolation),
        ("MCP Tool Allowlist", check_mcp_tools),
        ("REST Parity & Admin 401 Guard", check_rest_parity_and_auth),
        ("Web UI Gzip Budget (<40KB)", check_web_fs_budget),
    ]
    for name, fn in checks:
        errs = fn()
        if errs:
            print(f"[FAIL] {name}:")
            for e in errs:
                print(f"  - {e}")
            all_failures.extend(errs)
        else:
            print(f"[PASS] {name}")

    return 1 if all_failures else 0


if __name__ == "__main__":
    sys.exit(main())
