#!/usr/bin/env python3
"""Static security isolation, REST endpoint parity, admin auth, and partition checks."""

import re
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent

FORBIDDEN_XIAOZHI_TOKENS = [
    "lab_door",
    "relay_controller",
    "GPIO_NUM_32",
    "board_relay",
    "board_cam_uart",
    "face_access",
    "atoms3r",
    "open_door",
    "unlock",
    "relay",
]

EXPECTED_MCP_TOOLS = {
    "lab.get_door_schedule",
    "lab.get_system_status",
    "lab.ring_doorbell",
}


def check_xiaozhi_isolation() -> list[str]:
    errors: list[str] = []
    xz_dir = REPO_ROOT / "main" / "xiaozhi"
    if not xz_dir.is_dir():
        return [f"Missing directory: {xz_dir}"]

    files = sorted(p for p in xz_dir.rglob("*") if p.is_file())
    if not files:
        return [f"No files found in {xz_dir}"]

    for path in files:
        text = path.read_text(encoding="utf-8", errors="replace")
        for lineno, line in enumerate(text.splitlines(), start=1):
            lower = line.lower()
            for tok in FORBIDDEN_XIAOZHI_TOKENS:
                if tok.lower() in lower:
                    errors.append(
                        f"Forbidden token '{tok}' found in {path.relative_to(REPO_ROOT)}:{lineno}: {line.strip()}"
                    )

    mcp_file = xz_dir / "lab_mcp_tools.cc"
    if not mcp_file.is_file():
        errors.append("Missing main/xiaozhi/lab_mcp_tools.cc")
    else:
        mcp_text = mcp_file.read_text(encoding="utf-8", errors="replace")
        found_tools = set(re.findall(r'"(lab\.[a-zA-Z0-9_]+)"', mcp_text))
        if found_tools != EXPECTED_MCP_TOOLS:
            errors.append(
                f"MCP tool set mismatch: found={sorted(found_tools)}, expected={sorted(EXPECTED_MCP_TOOLS)}"
            )

    return errors


def parse_cpp_routes(api_path: Path) -> dict[tuple[str, str], str]:
    text = api_path.read_text(encoding="utf-8", errors="replace")
    pattern = re.compile(
        r'\{\s*"(/api/[^"]+)"\s*,\s*HTTP_(GET|POST|PUT|DELETE)\s*,\s*([a-zA-Z0-9_]+)\s*,'
    )
    routes: dict[tuple[str, str], str] = {}
    for uri, method, handler in pattern.findall(text):
        routes[(method, uri)] = handler
    return routes


def extract_js_calls(js_dir: Path) -> list[tuple[str, str, str]]:
    calls: list[tuple[str, str, str]] = []
    call_pattern = re.compile(
        r'(?:api|fetch)\s*\(\s*(["\'])(/api/[^"\'\s?]+)(?:\?[^"\']*)?\1(?:\s*\+\s*[^,)]+)?\s*(?:,\s*\{([^}]*)\})?',
        re.DOTALL,
    )
    method_pattern = re.compile(r'method\s*:\s*(["\'])(GET|POST|PUT|DELETE)\1', re.IGNORECASE)

    for js_file in sorted(js_dir.glob("*.js")):
        text = js_file.read_text(encoding="utf-8", errors="replace")
        for m in call_pattern.finditer(text):
            uri = m.group(2)
            opts = m.group(3) or ""
            mm = method_pattern.search(opts)
            method = mm.group(2).upper() if mm else "GET"
            calls.append((js_file.name, method, uri))
    return calls


def check_rest_parity_and_admin_auth() -> tuple[list[str], int, int]:
    errors: list[str] = []
    api_path = REPO_ROOT / "main" / "net_portal" / "api_handlers.cc"
    js_dir = REPO_ROOT / "web_ui" / "js"
    if not api_path.is_file():
        return [f"Missing {api_path}"], 0, 0
    if not js_dir.is_dir():
        return [f"Missing {js_dir}"], 0, 0

    cpp_routes = parse_cpp_routes(api_path)
    if not cpp_routes:
        return ["No /api/* routes parsed from api_handlers.cc"], 0, 0

    js_calls = extract_js_calls(js_dir)
    if not js_calls:
        return ["No /api/* calls parsed from web_ui/js/*.js"], len(cpp_routes), 0

    for fname, method, uri in js_calls:
        if (method, uri) not in cpp_routes:
            errors.append(f"REST parity mismatch: {fname} calls {method} {uri}, not registered in api_handlers.cc")

    # Verify every /api/admin/* route (except /api/admin/login) enforces require_admin() -> 401
    api_text = api_path.read_text(encoding="utf-8", errors="replace")
    if "401 Unauthorized" not in api_text:
        errors.append("api_handlers.cc missing '401 Unauthorized' response in require_admin()")

    for (method, uri), handler in sorted(cpp_routes.items()):
        if not uri.startswith("/api/admin/"):
            continue
        if uri == "/api/admin/login":
            continue
        fn_match = re.search(
            rf'esp_err_t\s+{re.escape(handler)}\s*\(\s*httpd_req_t\s*\*\s*req\s*\)\s*\{{(.*?)\n\}}',
            api_text,
            re.DOTALL,
        )
        if not fn_match:
            errors.append(f"Could not locate handler body for {handler} ({method} {uri})")
            continue
        body = fn_match.group(1)
        if "require_admin(" not in body:
            errors.append(f"Admin auth missing: {method} {uri} ({handler}) does not call require_admin()")

    return errors, len(cpp_routes), len(js_calls)


def parse_csv_size(raw: str) -> int:
    s = raw.strip().upper()
    if s.startswith("0X"):
        return int(s, 16)
    if s.endswith("M"):
        return int(s[:-1]) * 1024 * 1024
    if s.endswith("K"):
        return int(s[:-1]) * 1024
    return int(s)


def check_partitions() -> list[str]:
    errors: list[str] = []
    part_path = REPO_ROOT / "partitions_core2_16m.csv"
    if not part_path.is_file():
        return [f"Missing {part_path}"]

    parts: dict[str, int] = {}
    for line in part_path.read_text(encoding="utf-8", errors="replace").splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        cols = [c.strip() for c in line.split(",")]
        if len(cols) >= 5:
            parts[cols[0]] = parse_csv_size(cols[4])

    expected_ota0 = 4 * 1024 * 1024
    expected_www = 2 * 1024 * 1024
    if parts.get("ota_0") != expected_ota0:
        errors.append(f"Partition ota_0 size mismatch: got={parts.get('ota_0')} expected={expected_ota0} (4MB)")
    if parts.get("www_fs") != expected_www:
        errors.append(f"Partition www_fs size mismatch: got={parts.get('www_fs')} expected={expected_www} (2MB)")
    return errors


def main() -> int:
    all_errors: list[str] = []

    xz_errs = check_xiaozhi_isolation()
    print(f"[{'PASS' if not xz_errs else 'FAIL'}] Xiaozhi static isolation & 3-tool MCP check")
    all_errors.extend(xz_errs)

    rest_errs, route_cnt, call_cnt = check_rest_parity_and_admin_auth()
    print(
        f"[{'PASS' if not rest_errs else 'FAIL'}] REST parity ({call_cnt} JS calls vs {route_cnt} C++ routes) & /api/admin/* 401 auth"
    )
    all_errors.extend(rest_errs)

    part_errs = check_partitions()
    print("[{}] Partition table check (ota_0 == 4MB, www_fs == 2MB)".format("PASS" if not part_errs else "FAIL"))
    all_errors.extend(part_errs)

    if all_errors:
        print("\nFailures:")
        for err in all_errors:
            print(f"  - {err}")
        return 1

    print("\nAll security and contract parity checks passed.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
