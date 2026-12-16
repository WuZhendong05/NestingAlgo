#!/usr/bin/env python3
"""Serve files from a configured directory over HTTP with FB-MES-compatible API endpoints.

Implements the interfaces described in:
- doc/input/FB-MES接口调用_V1.2.md     (fileUpload, filePreview)

The server reads its settings from ``file_ser.json`` by default.  Relative
directory values are resolved against the config file location.  If the config
omits ``directory``, the config file directory itself is served.  Uploaded files
are stored in ``uploadDirectory`` when configured, otherwise in ``directory``.

On startup every file in the configured directory is registered in memory
with a generated ``fileKey`` and listed in the terminal.
"""

from __future__ import annotations

import argparse
import json
import logging
import logging.handlers
import os
import re
import shutil
import sys
import uuid
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass
from datetime import datetime, timezone
from email.parser import BytesParser
from email.policy import default
from functools import partial
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, HTTPServer, SimpleHTTPRequestHandler
from threading import Lock
from pathlib import Path
from typing import Iterable
from urllib.parse import quote, urlparse


SCRIPT_DIR = Path(__file__).resolve().parent
DEFAULT_CONFIG_PATH = SCRIPT_DIR / "file_ser.json"
DEFAULT_HOST = "0.0.0.0"
DEFAULT_PORT = 8000
DEFAULT_LOG_LEVEL = "INFO"
DEFAULT_LOG_MAX_BYTES = 30 * 1024 * 1024  # 30 MB
DEFAULT_LOG_BACKUP_COUNT = 5  # 6 files total (1 current + 5 backups), spdlog-style
MANIFEST_FILE_NAME = "manifest.jsonl"
KEY_MAP_FILE_NAME = ".file_key_map.json"
UPLOAD_FILES_TRACKER_NAME = ".uploaded_files.json"
MAX_RETAINED_FILES = 100
DEFAULT_MAX_WORKERS = 10
COPY_BUFFER_SIZE = 256 * 1024
FILENAME_SANITIZE_PATTERN = re.compile(r"[^A-Za-z0-9._-]+")

UPLOAD_PATH = "/mes-fb-basic/mes/basic/api/v1/apsFunction/fromAps/fileUpload"
UPLOAD_FIELD_NAME = "multipartFiles"
FB_MES_PREVIEW_PATH = "/mes-fb-basic/mes/basic/api/v1/apsFunction/fromAps/filePreview"


@dataclass(frozen=True)
class FileServerConfig:
    host: str
    port: int
    directory: Path
    upload_directory: Path
    log_directory: Path
    log_level: str
    log_max_bytes: int
    log_backup_count: int
    max_workers: int


@dataclass(frozen=True)
class UploadedFile:
    field_name: str
    original_name: str
    content_type: str
    payload: bytes


class RequestError(Exception):
    def __init__(self, status: HTTPStatus, code: str, message: str) -> None:
        super().__init__(message)
        self.status = status
        self.code = code
        self.message = message


class FileDownloadServer(HTTPServer):
    allow_reuse_address = True

    def __init__(
        self,
        server_address: tuple[str, int],
        handler_class,
        config: FileServerConfig,
        registered_files: Iterable[dict],
    ) -> None:
        super().__init__(server_address, handler_class)
        self.config = config
        self.file_registry: dict[str, dict] = {}
        self.file_registry_lock = Lock()
        self._thread_pool = ThreadPoolExecutor(
            max_workers=config.max_workers,
            thread_name_prefix="http_file_server",
        )
        for entry in registered_files:
            self.register_file(entry)

    def process_request(self, request: object, client_address: tuple[str, int]) -> None:
        self._thread_pool.submit(self.process_request_thread, request, client_address)

    def process_request_thread(self, request: object, client_address: tuple[str, int]) -> None:
        try:
            self.finish_request(request, client_address)
        except Exception:
            self.handle_error(request, client_address)
        finally:
            self.shutdown_request(request)

    def server_close(self) -> None:
        self._thread_pool.shutdown(wait=True)
        super().server_close()

    def register_file(self, entry: dict) -> None:
        file_key = entry.get("fileKey")
        if not isinstance(file_key, str) or not file_key:
            raise ValueError("Registered file entry must contain a non-empty fileKey.")
        with self.file_registry_lock:
            self.file_registry[file_key] = dict(entry)

    def lookup_file(self, file_key: str) -> dict | None:
        with self.file_registry_lock:
            entry = self.file_registry.get(file_key)
            return dict(entry) if entry is not None else None

    def register_and_persist_key(self, entry: dict, stored_name: str) -> None:
        """Register file in memory and persist its key to the key-map file."""
        self.register_file(entry)
        file_key = entry.get("fileKey", "")
        with self.file_registry_lock:
            key_map = _load_key_map(self.config.directory)
            key_map[stored_name] = file_key
            _save_key_map(self.config.directory, key_map)


class FileDownloadHandler(SimpleHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server: FileDownloadServer

    def end_headers(self) -> None:
        self.send_header("Cache-Control", "no-store, no-cache, must-revalidate, max-age=0")
        self.send_header("Pragma", "no-cache")
        self.send_header("Expires", "0")
        super().end_headers()

    def copyfile(self, source: object, output: object) -> None:
        shutil.copyfileobj(source, output, length=COPY_BUFFER_SIZE)

    def do_GET(self) -> None:
        parsed = urlparse(self.path)
        if parsed.path == FB_MES_PREVIEW_PATH:
            self._handle_fb_mes_file_preview_get(parsed)
            return
        super().do_GET()
        # Log regular file download with actual filename
        translated = self.translate_path(self.path)
        if os.path.isfile(translated):
            logging.getLogger("file_server").info(
                "DOWNLOAD: %s (%s)", Path(translated).name,
                _format_size(os.path.getsize(translated)),
            )
        else:
            logging.getLogger("file_server").warning(
                "DOWNLOAD: file not found: %s (translated: %s)", self.path, translated,
            )

    def do_POST(self) -> None:
        parsed = urlparse(self.path)
        path = parsed.path

        if path == UPLOAD_PATH:
            self._handle_file_upload()
            return
        if path == FB_MES_PREVIEW_PATH:
            self._handle_fb_mes_file_preview()
            return

        self._write_json(HTTPStatus.NOT_FOUND, {"code": "NOT_FOUND", "reason": "Unknown path."})

    def _handle_fb_mes_file_preview_get(self, parsed) -> None:
        from urllib.parse import parse_qs
        params = parse_qs(parsed.query)
        file_key = params.get("fileKey", [None])[0]
        if not file_key:
            self._write_json(HTTPStatus.BAD_REQUEST, {"code": "MISSING_PARAM", "reason": "Missing fileKey query parameter."})
            return

        stored_name = self._lookup_stored_name(file_key)
        if stored_name is None:
            logging.getLogger("file_server").warning(
                "PREVIEW GET: fileKey=%s NOT FOUND in registry", file_key,
            )
            self._write_json(HTTPStatus.NOT_FOUND, {"code": "NOT_FOUND", "reason": f"fileKey not found: {file_key}"})
            return

        host = self.headers.get("Host", "127.0.0.1:8000")
        url = f"http://{host}/{quote(stored_name)}"
        logging.getLogger("file_server").info(
            "PREVIEW: fileKey=%s -> %s", file_key, stored_name,
        )
        self._write_json(HTTPStatus.OK, {"data": url})

    def _handle_fb_mes_file_preview(self) -> None:
        content_length = self.headers.get("Content-Length")
        if content_length is None:
            self._write_json(
                HTTPStatus.LENGTH_REQUIRED,
                {"rt_code": 1, "rt_msg": "Missing Content-Length header."},
            )
            return

        try:
            body = self.rfile.read(int(content_length))
            keys = json.loads(body.decode("utf-8"))
        except (json.JSONDecodeError, ValueError) as exc:
            self._write_json(
                HTTPStatus.BAD_REQUEST,
                {"rt_code": 1, "rt_msg": f"Invalid JSON body: {exc}"},
            )
            return

        if not isinstance(keys, list) or not all(isinstance(k, str) for k in keys):
            self._write_json(
                HTTPStatus.BAD_REQUEST,
                {"rt_code": 1, "rt_msg": "Body must be a JSON array of file key strings."},
            )
            return

        host = self.headers.get("Host", "127.0.0.1:8000")
        data: list[dict[str, str]] = []
        matched = 0
        for file_key in keys:
            stored_name = self._lookup_stored_name(file_key)
            if stored_name is not None:
                entry = self._lookup_manifest_entry(file_key)
                file_name = entry.get("fileName", stored_name) if entry else stored_name
                data.append({
                    "fileKey": file_key,
                    "fileName": file_name,
                    "url": f"http://{host}/{quote(stored_name)}",
                })
                logging.getLogger("file_server").info(
                    "PREVIEW: fileKey=%s -> %s", file_key, file_name,
                )
                matched += 1
            else:
                logging.getLogger("file_server").warning(
                    "PREVIEW: fileKey=%s NOT FOUND in registry", file_key,
                )
        logging.getLogger("file_server").info(
            "PREVIEW: matched %d/%d keys", matched, len(keys),
        )

        self._write_json(
            HTTPStatus.OK,
            {"rt_code": 0, "rt_msg": "success", "data": data},
        )

    def _handle_file_upload(self) -> None:
        try:
            uploads = self._parse_uploads()
            response_payload = self._persist_uploads(uploads)
        except RequestError as exc:
            self._write_json(exc.status, {"code": exc.code, "reason": exc.message})
            return
        except Exception as exc:
            self.log_error("unexpected upload failure: %s", exc)
            self._write_json(
                HTTPStatus.INTERNAL_SERVER_ERROR,
                {"code": "INTERNAL_ERROR", "reason": "Failed to store uploaded files."},
            )
            return

        for u in uploads:
            logging.getLogger("file_server").info(
                "UPLOAD: %s (%s)", u.original_name, _format_size(len(u.payload)),
            )
        self._write_json(HTTPStatus.OK, {"rt_code": 0, "rt_msg": "success", "data": response_payload})

    def _parse_uploads(self) -> list[UploadedFile]:
        content_type = self.headers.get("Content-Type", "")
        if "multipart/form-data" not in content_type.lower():
            raise RequestError(
                HTTPStatus.BAD_REQUEST,
                "INVALID_CONTENT_TYPE",
                "Content-Type must be multipart/form-data.",
            )

        content_length = self.headers.get("Content-Length")
        if content_length is None:
            raise RequestError(
                HTTPStatus.LENGTH_REQUIRED,
                "MISSING_CONTENT_LENGTH",
                "Content-Length header is required.",
            )

        try:
            body_length = int(content_length)
        except ValueError as exc:
            raise RequestError(
                HTTPStatus.BAD_REQUEST,
                "INVALID_CONTENT_LENGTH",
                "Content-Length must be an integer.",
            ) from exc

        if body_length <= 0:
            raise RequestError(
                HTTPStatus.BAD_REQUEST,
                "EMPTY_BODY",
                "Request body must contain at least one file.",
            )

        body = self.rfile.read(body_length)
        message = BytesParser(policy=default).parsebytes(
            f"Content-Type: {content_type}\r\nMIME-Version: 1.0\r\n\r\n".encode("utf-8") + body
        )

        if not message.is_multipart():
            raise RequestError(
                HTTPStatus.BAD_REQUEST,
                "INVALID_MULTIPART",
                "Request body is not a valid multipart payload.",
            )

        uploads: list[UploadedFile] = []
        for part in message.iter_parts():
            field_name = part.get_param("name", header="content-disposition") or ""
            if field_name != UPLOAD_FIELD_NAME:
                continue

            original_name = part.get_filename()
            if not original_name:
                continue

            payload = part.get_payload(decode=True) or b""
            uploads.append(
                UploadedFile(
                    field_name=field_name,
                    original_name=Path(original_name).name,
                    content_type=part.get_content_type(),
                    payload=payload,
                )
            )

        if not uploads:
            raise RequestError(
                HTTPStatus.BAD_REQUEST,
                "MISSING_FILES",
                f"At least one '{UPLOAD_FIELD_NAME}' file is required.",
            )

        return uploads

    def _persist_uploads(self, uploads: Iterable[UploadedFile]) -> list[dict[str, str]]:
        results: list[dict[str, str]] = []
        persistent_keys: list[str] = []
        timestamp = datetime.now(timezone.utc).isoformat()

        for upload in uploads:
            file_key = uuid.uuid4().hex
            suffix = Path(upload.original_name).suffix
            sanitized_stem = _sanitize_filename(Path(upload.original_name).stem)
            stored_name = f"{file_key}_{sanitized_stem}{suffix}"
            stored_path = self.server.config.upload_directory / stored_name
            stored_path.write_bytes(upload.payload)
            try:
                registry_name = stored_path.relative_to(self.server.config.directory).as_posix()
            except ValueError:
                registry_name = stored_name

            is_temp = stored_path.parent != self.server.config.directory

            file_entry = {
                "fileKey": file_key,
                "fileName": upload.original_name,
                "storedName": registry_name,
                "contentType": upload.content_type,
                "size": len(upload.payload),
                "storedAt": timestamp,
            }
            if is_temp:
                self.server.register_file(file_entry)
            else:
                self.server.register_and_persist_key(file_entry, stored_name)
            persistent_keys.append(file_key)
            results.append({"fileKey": file_key, "fileName": upload.original_name})

        if persistent_keys:
            _track_uploaded_files(self.server, persistent_keys, timestamp)
            _cleanup_old_files(self.server, logging.getLogger("file_server"))

        return results

    def _lookup_stored_name(self, file_key: str) -> str | None:
        entry = self.server.lookup_file(file_key)
        if entry is None:
            return None
        stored_name = entry.get("storedName")
        return stored_name if isinstance(stored_name, str) else None

    def _lookup_manifest_entry(self, file_key: str) -> dict | None:
        return self.server.lookup_file(file_key)

    def _write_json(self, status: HTTPStatus, payload: object) -> None:
        body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Cache-Control", "no-store, no-cache, must-revalidate, max-age=0")
        self.send_header("Pragma", "no-cache")
        self.send_header("Expires", "0")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def send_head(self):
        path = self.translate_path(self.path)
        if os.path.isdir(path):
            if not self.path.endswith("/"):
                self.send_response(301)
                self.send_header("Location", self.path + "/")
                self.send_header("Content-Length", "0")
                self.end_headers()
                return None
            return self.list_directory(path)

        try:
            file_handle = open(path, "rb")
        except OSError:
            self.send_error(404, "File not found")
            return None

        try:
            file_stats = os.fstat(file_handle.fileno())
            self.send_response(200)
            self.send_header("Content-Type", self.guess_type(path))
            self.send_header("Content-Length", str(file_stats.st_size))
            self.send_header("Last-Modified", self.date_time_string(file_stats.st_mtime))
            self.send_header("Content-Disposition", _build_content_disposition(Path(path).name))
            self.end_headers()
            return file_handle
        except Exception:
            file_handle.close()
            raise

    def log_message(self, format: str, *args) -> None:
        logging.getLogger("file_server").info(
            "%s - - [%s] %s",
            self.address_string(), self.log_date_time_string(), format % args,
        )


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Serve files from a configured directory over HTTP with FB-MES-compatible API endpoints."
    )
    parser.add_argument(
        "--config",
        default=str(DEFAULT_CONFIG_PATH),
        help="Path to file_ser.json. Relative directory values are resolved against the config file location.",
    )
    return parser.parse_args()


def load_config(config_path: Path) -> FileServerConfig:
    if not config_path.is_file():
        raise FileNotFoundError(f"Config file not found: {config_path}")

    with config_path.open("r", encoding="utf-8") as handle:
        payload = json.load(handle)

    if not isinstance(payload, dict):
        raise ValueError("Config file must contain a JSON object.")

    host_value = payload.get("host", DEFAULT_HOST)
    if not isinstance(host_value, str) or not host_value.strip():
        raise ValueError("Config field 'host' must be a non-empty string.")
    host = host_value.strip()

    port_value = payload.get("port", DEFAULT_PORT)
    try:
        port = int(port_value)
    except (TypeError, ValueError) as exc:
        raise ValueError("Config field 'port' must be an integer.") from exc
    if port < 0 or port > 65535:
        raise ValueError("Config field 'port' must be between 0 and 65535.")

    directory_value = payload.get("directory")
    if directory_value is None:
        directory = config_path.parent
    elif not isinstance(directory_value, str) or not directory_value.strip():
        raise ValueError("Config field 'directory' must be a non-empty string when provided.")
    else:
        directory = Path(directory_value.strip())
        if not directory.is_absolute():
            directory = (config_path.parent / directory).resolve()
        else:
            directory = directory.resolve()

    if not directory.is_dir():
        raise FileNotFoundError(f"Configured directory not found: {directory}")

    upload_directory_value = payload.get("uploadDirectory")
    if upload_directory_value is None:
        upload_directory = directory
    elif not isinstance(upload_directory_value, str) or not upload_directory_value.strip():
        raise ValueError("Config field 'uploadDirectory' must be a non-empty string when provided.")
    else:
        upload_directory = Path(upload_directory_value.strip())
        if not upload_directory.is_absolute():
            upload_directory = (config_path.parent / upload_directory).resolve()
        else:
            upload_directory = upload_directory.resolve()

    upload_directory.mkdir(parents=True, exist_ok=True)
    if not upload_directory.is_dir():
        raise FileNotFoundError(f"Configured upload directory not found: {upload_directory}")

    # --- log directory ---
    log_directory_value = payload.get("logDirectory")
    if log_directory_value is None:
        log_directory = SCRIPT_DIR / "logs"
    elif not isinstance(log_directory_value, str) or not log_directory_value.strip():
        raise ValueError("Config field 'logDirectory' must be a non-empty string when provided.")
    else:
        log_directory = Path(log_directory_value.strip())
        if not log_directory.is_absolute():
            log_directory = (config_path.parent / log_directory).resolve()
        else:
            log_directory = log_directory.resolve()

    # --- log level ---
    log_level_value = payload.get("logLevel", DEFAULT_LOG_LEVEL)
    if not isinstance(log_level_value, str) or not log_level_value.strip():
        raise ValueError("Config field 'logLevel' must be a non-empty string when provided.")
    log_level = log_level_value.strip().upper()

    # --- log rotation ---
    log_max_bytes = int(payload.get("logMaxBytes", DEFAULT_LOG_MAX_BYTES))
    log_backup_count = int(payload.get("logBackupCount", DEFAULT_LOG_BACKUP_COUNT))

    # --- max workers ---
    max_workers_value = payload.get("maxWorkers", DEFAULT_MAX_WORKERS)
    try:
        max_workers = int(max_workers_value)
    except (TypeError, ValueError) as exc:
        raise ValueError("Config field 'maxWorkers' must be an integer.") from exc
    if max_workers < 1:
        raise ValueError("Config field 'maxWorkers' must be at least 1.")

    return FileServerConfig(
        host=host,
        port=port,
        directory=directory,
        upload_directory=upload_directory,
        log_directory=log_directory,
        log_level=log_level,
        log_max_bytes=log_max_bytes,
        log_backup_count=log_backup_count,
        max_workers=max_workers,
    )


class SpdlogRotatingFileHandler(logging.handlers.RotatingFileHandler):
    """Rotating file handler with spdlog-style file naming convention.

    spdlog names rotated files as:  ``basename.1.log``, ``basename.2.log``, …
    (the rotation number is placed *before* the file extension).

    Python's ``RotatingFileHandler`` uses ``basename.log.1``, ``basename.log.2``, …
    (the number is *after* the extension).

    This subclass only overrides ``rotation_filename`` to produce the spdlog
    convention; the parent ``doRollover`` already calls ``rotation_filename``
    for every file path, so it works out of the box.
    """

    def rotation_filename(self, default_name: str) -> str:
        """Convert e.g. ``/path/to/file_server.log.3`` → ``/path/to/file_server.3.log``."""
        path = Path(default_name)
        parent = path.parent
        stem = path.stem       # e.g. "file_server.log"
        suffix = path.suffix   # e.g. ".3" (backup number)

        # Split stem further: "file_server.log" → base="file_server", ext=".log"
        base = Path(stem).stem
        ext = Path(stem).suffix

        return str(parent / f"{base}{suffix}{ext}")


def setup_logging(config: FileServerConfig) -> None:
    """Configure logging to both console and a rotating log file.

    The file handler uses ``SpdlogRotatingFileHandler`` which produces 6 files
    total (1 current + 5 backups) with spdlog-style naming:

        logs/file_server.log       (current)
        logs/file_server.1.log     (oldest backup)
        logs/file_server.2.log
        logs/file_server.3.log
        logs/file_server.4.log
        logs/file_server.5.log     (newest backup)
    """
    config.log_directory.mkdir(parents=True, exist_ok=True)

    root_logger = logging.getLogger()
    root_logger.setLevel(logging.DEBUG)

    # File handler with rotation (spdlog-style)
    log_file = config.log_directory / "file_server.log"
    file_handler = SpdlogRotatingFileHandler(
        log_file,
        maxBytes=config.log_max_bytes,
        backupCount=config.log_backup_count,
        encoding="utf-8",
    )
    file_handler.setLevel(_log_level_value(config.log_level))
    file_handler.setFormatter(logging.Formatter(
        "%(asctime)s [%(levelname)-8s] %(name)s: %(message)s",
        datefmt="%Y-%m-%d %H:%M:%S",
    ))
    root_logger.addHandler(file_handler)

    # Console handler (stderr for warnings/errors, stdout for info/debug)
    console_handler = logging.StreamHandler(sys.stdout)
    console_handler.setLevel(_log_level_value(config.log_level))
    console_handler.setFormatter(logging.Formatter(
        "%(asctime)s [%(levelname)-8s] %(message)s",
        datefmt="%H:%M:%S",
    ))
    root_logger.addHandler(console_handler)

    # Suppress noisy urllib3 / requests logs
    for noisy in ("urllib3", "requests"):
        logging.getLogger(noisy).setLevel(logging.WARNING)


def _log_level_value(level_name: str) -> int:
    """Convert a log-level string to its numeric value, defaulting to INFO."""
    return getattr(logging, level_name.upper(), logging.INFO)


def _format_size(size: int) -> str:
    """Format byte count as a human-readable string (e.g. "2.5 MiB")."""
    for unit in ("bytes", "KiB", "MiB", "GiB"):
        if size < 1024:
            return f"{size:.1f} {unit}" if unit != "bytes" else f"{size} {unit}"
        size /= 1024
    return f"{size:.1f} TiB"


def _build_content_disposition(filename: str) -> str:
    fallback_name = filename.encode("ascii", "ignore").decode("ascii") or "download"
    fallback_name = fallback_name.replace("\\", "_").replace('"', "_")
    return f"attachment; filename=\"{fallback_name}\"; filename*=UTF-8\'\'{quote(filename)}"


def _sanitize_filename(value: str) -> str:
    sanitized = FILENAME_SANITIZE_PATTERN.sub("_", value).strip("._")
    return sanitized or "upload"


def _browser_host_for(host: str) -> str:
    if host in {"0.0.0.0", "", "::"}:
        return "127.0.0.1"
    return host


def _load_key_map(directory: Path) -> dict[str, str]:
    """Load the persistent file-name → file-key mapping from disk."""
    map_path = directory / KEY_MAP_FILE_NAME
    if not map_path.is_file():
        return {}
    try:
        with map_path.open("r", encoding="utf-8") as f:
            data = json.load(f)
        if isinstance(data, dict):
            return data
    except (json.JSONDecodeError, OSError):
        pass
    return {}


def _save_key_map(directory: Path, key_map: dict[str, str]) -> None:
    """Persist the file-name → file-key mapping to disk."""
    map_path = directory / KEY_MAP_FILE_NAME
    tmp_path = map_path.with_suffix(".tmp")
    with tmp_path.open("w", encoding="utf-8") as f:
        json.dump(key_map, f, ensure_ascii=False, indent=2)
    tmp_path.replace(map_path)


def _load_uploaded_files(directory: Path) -> list[dict]:
    """Load the uploaded files tracking list from disk."""
    path = directory / UPLOAD_FILES_TRACKER_NAME
    if not path.is_file():
        return []
    try:
        with path.open("r", encoding="utf-8") as f:
            data = json.load(f)
        if isinstance(data, list):
            return data
    except (json.JSONDecodeError, OSError):
        pass
    return []


def _save_uploaded_files(directory: Path, files: list[dict]) -> None:
    """Persist the uploaded files tracking list to disk."""
    path = directory / UPLOAD_FILES_TRACKER_NAME
    tmp_path = path.with_suffix(".tmp")
    with tmp_path.open("w", encoding="utf-8") as f:
        json.dump(files, f, ensure_ascii=False, indent=2)
    tmp_path.replace(path)


def _track_uploaded_files(server: FileDownloadServer, file_keys: list[str], timestamp: str) -> None:
    """Append newly uploaded file entries to the tracking list and persist."""
    files = _load_uploaded_files(server.config.directory)
    for file_key in file_keys:
        entry = server.lookup_file(file_key)
        if entry is not None:
            files.append({
                "fileKey": file_key,
                "storedName": entry.get("storedName", ""),
                "storedAt": timestamp,
            })
    _save_uploaded_files(server.config.directory, files)


def _cleanup_old_files(server: FileDownloadServer, logger: logging.Logger) -> None:
    """Remove oldest uploaded files, keeping only the most recent
    MAX_RETAINED_FILES files."""
    files = _load_uploaded_files(server.config.directory)

    if len(files) <= MAX_RETAINED_FILES:
        return

    # Sort by storedAt ascending (oldest first), missing timestamps last
    files.sort(key=lambda f: f.get("storedAt", ""))

    files_to_remove = files[:-MAX_RETAINED_FILES]
    remaining_files = files[-MAX_RETAINED_FILES:]

    # Collect file info before removing from registry
    files_to_delete: list[tuple[str, str]] = []  # (file_key, stored_name)
    file_keys_to_remove: set[str] = {f["fileKey"] for f in files_to_remove}

    with server.file_registry_lock:
        for file_key in file_keys_to_remove:
            entry = server.file_registry.pop(file_key, None)
            if entry is not None:
                stored_name = entry.get("storedName")
                if isinstance(stored_name, str):
                    files_to_delete.append((file_key, stored_name))

    # Delete physical files from upload_directory
    for _file_key, stored_name in files_to_delete:
        file_path = server.config.upload_directory / stored_name
        try:
            if file_path.is_file():
                file_path.unlink()
        except OSError as exc:
            logger.warning("Failed to remove old cache file %s: %s", file_path, exc)

    # Also try directory if different from upload_directory (for legacy files)
    if server.config.upload_directory != server.config.directory:
        for _file_key, stored_name in files_to_delete:
            file_path = server.config.directory / stored_name
            try:
                if file_path.is_file():
                    file_path.unlink()
            except OSError:
                pass

    # Clean up key_map entries
    key_map = _load_key_map(server.config.directory)
    changed = False
    for _file_key, stored_name in files_to_delete:
        if stored_name in key_map:
            del key_map[stored_name]
            changed = True
    if changed:
        _save_key_map(server.config.directory, key_map)

    _save_uploaded_files(server.config.directory, remaining_files)

    if files_to_delete:
        logger.info(
            "Cleaned up %d old uploaded file(s), keeping %d most recent.",
            len(files_to_delete), MAX_RETAINED_FILES,
        )


def _register_directory_files(config: FileServerConfig) -> tuple[list[dict], list[dict]]:
    """Scan directory files and register them for the current server process.

    Uses a persistent key-map file so that existing files keep their original
    fileKey across server restarts.  Only newly-added files receive a fresh key.

    Returns:
        (results, new_entries) — all registered entries and the subset that are new.
    """
    key_map = _load_key_map(config.directory)
    results: list[dict] = []
    new_entries: list[dict] = []
    timestamp = datetime.now(timezone.utc).isoformat()
    changed = False

    for child in sorted(config.directory.iterdir()):
        if not child.is_file():
            continue
        if child.name in (MANIFEST_FILE_NAME, KEY_MAP_FILE_NAME, UPLOAD_FILES_TRACKER_NAME):
            continue

        is_new = child.name not in key_map
        if is_new:
            file_key = uuid.uuid4().hex
            key_map[child.name] = file_key
            changed = True
        else:
            file_key = key_map[child.name]

        file_entry = {
            "fileKey": file_key,
            "fileName": child.name,
            "storedName": child.name,
            "contentType": "application/octet-stream",
            "size": child.stat().st_size,
            "storedAt": timestamp,
        }
        results.append(file_entry)
        if is_new:
            new_entries.append(file_entry)

    # Remove entries for files that no longer exist
    existing_names = {child.name for child in config.directory.iterdir() if child.is_file()}
    stale = [name for name in key_map if name not in existing_names]
    for name in stale:
        del key_map[name]
        changed = True

    if changed:
        _save_key_map(config.directory, key_map)

    return results, new_entries


def create_server(config: FileServerConfig, registered_files: Iterable[dict]) -> FileDownloadServer:
    handler = partial(FileDownloadHandler, directory=str(config.directory))
    return FileDownloadServer((config.host, config.port), handler, config, registered_files)


def main() -> int:
    args = parse_args()
    config_path = Path(args.config).expanduser().resolve()

    try:
        config = load_config(config_path)
    except (FileNotFoundError, ValueError, json.JSONDecodeError) as exc:
        print(f"Failed to load file server config: {exc}", file=sys.stderr)
        return 1

    setup_logging(config)
    logger = logging.getLogger("file_server")

    registered, new_entries = _register_directory_files(config)
    logger.debug("Registered %d files from directory (new: %d).", len(registered), len(new_entries))

    try:
        server = create_server(config, registered)
    except OSError as exc:
        logger.error("Failed to start file server: %s", exc, exc_info=True)
        return 1

    with server:
        logger = logging.getLogger("file_server")
        display_host = _browser_host_for(config.host)
        logger.info("Config: %s", config_path)
        logger.info("Serving directory: %s", config.directory)
        logger.info("Upload directory:  %s", config.upload_directory)
        logger.info("Log directory:     %s", config.log_directory)
        logger.info("Log level:         %s", config.log_level)
        logger.info("Max workers:       %s", config.max_workers)
        logger.info("Copy buffer size:  %s bytes", COPY_BUFFER_SIZE)
        logger.info("File server: http://%s:%s/", display_host, server.server_port)
        logger.info("FB-MES upload:         http://%s:%s%s", display_host, server.server_port, UPLOAD_PATH)
        logger.info("FB-MES file preview:   http://%s:%s%s", display_host, server.server_port, FB_MES_PREVIEW_PATH)

        if registered:
            new_names = {e["fileName"] for e in new_entries}
            logger.info("Loaded files (%d): %d existing, %d new",
                        len(registered),
                        len(registered) - len(new_entries),
                        len(new_entries))
            for entry in registered:
                tag = "[NEW]" if entry["fileName"] in new_names else "     "
                logger.info("  %s key : %s", tag, entry["fileKey"])
                logger.info("         file : %s", entry["fileName"])

        logger.info("Server started. Press Ctrl+C to stop.")

        try:
            server.serve_forever()
        except KeyboardInterrupt:
            logger.info("Keyboard interrupt received — stopping file server.")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
