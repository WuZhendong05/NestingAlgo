from __future__ import annotations

import argparse
import json
import os
import sys
import webbrowser
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.error import HTTPError, URLError
from urllib.request import Request, urlopen


SCRIPT_DIR = Path(__file__).resolve().parent
DEFAULT_API_BASE_URL = "http://127.0.0.1:8080"


def is_frozen_executable() -> bool:
    return bool(getattr(sys, "frozen", False))


def resolve_frozen_layout() -> tuple[Path, str]:
    executable = Path(sys.executable).resolve()
    executable_dir = executable.parent

    # New packaged layout:
    #   pack_dir/
    #     tool/
    #       integrate_test_tool(.exe)
    #       integrate_test_tool/
    #         integrate_test_tool.html
    if executable_dir.name == "tool":
        package_root = executable_dir.parent
        tool_route = "/tool/integrate_test_tool/integrate_test_tool.html"
        return package_root, tool_route

    # Backward-compatible layout:
    #   package_root/
    #     bin/tools/integrate_test_tool(.exe)
    #     tools/integrate_test_tool/integrate_test_tool.html
    package_root = executable.parents[2]
    tool_route = "/tools/integrate_test_tool/integrate_test_tool.html"
    return package_root, tool_route


def resolve_repo_root() -> Path:
    if is_frozen_executable():
        return resolve_frozen_layout()[0]
    return SCRIPT_DIR.parent.parent


def resolve_tool_route() -> str:
    if is_frozen_executable():
        return resolve_frozen_layout()[1]
    default_route = "/script/integrate_test_tool/integrate_test_tool.html"
    if (REPO_ROOT / default_route.lstrip("/")).is_file():
        return default_route
    # Release layout: this script sits next to integrate_test_tool.html
    # (e.g. <root>/tool/integrate_test_tool/), so derive the route from
    # the HTML file's actual location relative to the served root.
    local_html = SCRIPT_DIR / "integrate_test_tool.html"
    if local_html.is_file():
        return "/" + local_html.relative_to(REPO_ROOT).as_posix()
    return default_route


REPO_ROOT = resolve_repo_root()
TOOL_ROUTE = resolve_tool_route()


def resolve_tool_asset_version() -> str:
    if is_frozen_executable():
        tool_path = REPO_ROOT / TOOL_ROUTE.lstrip("/")
    else:
        tool_path = SCRIPT_DIR / "integrate_test_tool.html"
    try:
        return str(int(tool_path.stat().st_mtime))
    except OSError:
        return "0"


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Serve the integrate test tool over HTTP and open it in the browser."
    )
    parser.add_argument("--host", default="127.0.0.1", help="Host to bind to. Default: 127.0.0.1")
    parser.add_argument("--port", type=int, default=5510, help="Preferred port. Default: 5510")
    parser.add_argument(
        "--strict-port",
        action="store_true",
        help="Fail if the requested port is unavailable instead of trying the next ports.",
    )
    parser.add_argument(
        "--no-browser",
        action="store_true",
        help="Start the server without opening the browser automatically.",
    )
    parser.add_argument(
        "--api-base-url",
        default=DEFAULT_API_BASE_URL,
        help="Upstream NestingAlgo HTTP API root used for /nest and /tasks proxying.",
    )
    return parser.parse_args()


def should_proxy_request(method: str, path: str) -> bool:
    if method == "GET" and path.startswith("/tasks/"):
        return True
    if method == "POST" and (path == "/nest" or path == "/recover" or path.startswith("/tasks/")):
        return True
    if method == "OPTIONS" and (path == "/nest" or path == "/recover" or path.startswith("/tasks/")):
        return True
    return False


class IntegrateTestToolHandler(SimpleHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def __init__(self, *args, directory: str, api_base_url: str, **kwargs) -> None:
        self.api_base_url = api_base_url.rstrip("/")
        super().__init__(*args, directory=directory, **kwargs)

    def end_headers(self) -> None:
        self.send_header("Cache-Control", "no-store, no-cache, must-revalidate, max-age=0")
        self.send_header("Pragma", "no-cache")
        self.send_header("Expires", "0")
        self.send_header("Access-Control-Allow-Origin", "*")
        self.send_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS")
        self.send_header(
            "Access-Control-Allow-Headers",
            "Content-Type, X-Api-Key, X-Task-Id, X-Request-Hash, Authorization, Accept, Origin, X-Requested-With",
        )
        super().end_headers()

    def do_OPTIONS(self) -> None:
        if should_proxy_request("OPTIONS", self.path):
            self.send_response(204)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        super().do_OPTIONS()

    def do_GET(self) -> None:
        if should_proxy_request("GET", self.path):
            self.proxy_request()
            return
        super().do_GET()

    def do_POST(self) -> None:
        if should_proxy_request("POST", self.path):
            self.proxy_request()
            return
        super().do_POST()

    def proxy_request(self) -> None:
        content_length = int(self.headers.get("Content-Length", "0") or "0")
        body = self.rfile.read(content_length) if content_length > 0 else None
        upstream_url = f"{self.api_base_url}{self.path}"
        headers = {
            key: value
            for key, value in self.headers.items()
            if key.lower() not in {"host", "content-length", "connection"}
        }
        request = Request(upstream_url, data=body, headers=headers, method=self.command)

        try:
            with urlopen(request, timeout=30) as response:
                payload = response.read()
                self.write_proxy_response(response.status, response.headers.items(), payload)
        except HTTPError as exc:
            payload = exc.read()
            self.write_proxy_response(exc.code, exc.headers.items(), payload)
        except URLError as exc:
            payload = json.dumps(
                {
                    "error": "upstream unavailable",
                    "detail": str(exc.reason),
                    "upstream": self.api_base_url,
                }
            ).encode("utf-8")
            self.write_proxy_response(
                502,
                (("Content-Type", "application/json; charset=utf-8"),),
                payload,
            )

    def write_proxy_response(self, status: int, headers: object, payload: bytes) -> None:
        self.send_response(status)
        for key, value in headers:
            if key.lower() in {"connection", "content-length", "date", "server", "transfer-encoding"}:
                continue
            self.send_header(key, value)
        self.send_header("Content-Length", str(len(payload)))
        self.end_headers()
        if payload:
            self.wfile.write(payload)


def create_server(host: str, port: int, strict_port: bool, api_base_url: str) -> ThreadingHTTPServer:
    handler = partial(IntegrateTestToolHandler, directory=str(REPO_ROOT), api_base_url=api_base_url)

    if port == 0:
        return ThreadingHTTPServer((host, port), handler)

    candidates = [port] if strict_port else range(port, port + 20)
    last_error: OSError | None = None
    for candidate in candidates:
        try:
            return ThreadingHTTPServer((host, candidate), handler)
        except OSError as exc:
            last_error = exc

    if last_error is None:
        raise OSError("No port candidates were available.")
    raise last_error


def browser_host_for(host: str) -> str:
    if host in {"0.0.0.0", "", "::"}:
        return "127.0.0.1"
    return host


def main() -> int:
    args = parse_args()

    if is_frozen_executable():
        os.chdir(REPO_ROOT)

    if not (0 <= args.port <= 65535):
        print(f"Invalid port: {args.port}", file=sys.stderr)
        return 2

    try:
        server = create_server(args.host, args.port, args.strict_port, args.api_base_url)
    except OSError as exc:
        print(f"Failed to start static server: {exc}", file=sys.stderr)
        return 1

    with server:
        actual_port = server.server_port
        page_url = f"http://{browser_host_for(args.host)}:{actual_port}{TOOL_ROUTE}?v={resolve_tool_asset_version()}"

        print(f"Serving repo root: {REPO_ROOT}")
        print(f"Static server: http://{browser_host_for(args.host)}:{actual_port}/")
        print(f"API proxy upstream: {args.api_base_url.rstrip('/')}")
        print(f"Tool page: {page_url}")
        print("Press Ctrl+C to stop.")

        if not args.no_browser:
            opened = webbrowser.open(page_url)
            if not opened:
                print("Warning: browser was not opened automatically.", file=sys.stderr)

        try:
            server.serve_forever()
        except KeyboardInterrupt:
            print("\nStopping static server.")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())