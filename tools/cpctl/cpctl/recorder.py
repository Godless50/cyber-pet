"""JSONL recorder. Every data file begins with a header record that names the tool version, the port
and the INFO reported by the device (firmware version and git SHA), so a log is always attributable to a build.

Records (one JSON object per line, key "rec"):
  header  - first line of the file
  frame   - every received ("rx") and sent ("tx") frame: host monotonic t_ns, wall-clock ISO time, decoded fields, raw hex
  rx_error- CRC failure or receive-sequence gap seen by the reader
  mark    - test/scenario markers written by the tool (analysis reads them back from the file)
  footer  - link statistics at close
"""

from __future__ import annotations

import json
import platform
import sys
import threading
from datetime import datetime, timezone
from typing import Any, Iterator

from . import __version__
from .protocol import Frame, Message, type_name

FORMAT_ID = "cpctl-jsonl/1"


def wall_iso() -> str:
    return datetime.now(timezone.utc).isoformat(timespec="microseconds")


class Recorder:
    """Thread-safe JSONL writer. Records produced before write_header() are buffered so that the header
    (which needs the device INFO) is always the first line."""

    def __init__(self, path: str, *, port: str = "", baud: int = 0, argv: list[str] | None = None,
                 start_mono_ns: int = 0) -> None:
        self.path = path
        self._file = open(path, "w", encoding="utf-8", newline="\n")
        self._lock = threading.Lock()
        self._header_written = False
        self._pending: list[str] = []
        self._closed = False
        self._meta = {
            "format": FORMAT_ID,
            "tool": "cpctl",
            "tool_version": __version__,
            "port": port,
            "baud": baud,
            "argv": list(argv) if argv is not None else list(sys.argv),
            "python": sys.version.split()[0],
            "platform": platform.platform(),
            "start_wall": wall_iso(),
            "start_mono_ns": start_mono_ns,
        }

    # -- low level
    def _emit(self, obj: dict[str, Any]) -> None:
        line = json.dumps(obj, separators=(",", ":"), allow_nan=False)
        with self._lock:
            if self._closed:
                return
            if self._header_written:
                self._file.write(line + "\n")
                self._file.flush()
            else:
                self._pending.append(line)

    def write_header(self, info: dict[str, Any] | None, note: str | None = None) -> None:
        """Write the header (first call wins) and flush buffered records after it."""
        with self._lock:
            if self._header_written or self._closed:
                return
            header = {"rec": "header", **self._meta, "device_info": info}
            if info is None:
                header["device_info_note"] = note or "INFO was not received from the device"
            self._file.write(json.dumps(header, separators=(",", ":"), allow_nan=False) + "\n")
            for line in self._pending:
                self._file.write(line + "\n")
            self._pending.clear()
            self._header_written = True
            self._file.flush()

    @property
    def header_written(self) -> bool:
        return self._header_written

    # -- records
    def frame(self, direction: str, t_ns: int, frame: Frame, msg: Message | None,
              decode_error: str | None = None) -> None:
        rec: dict[str, Any] = {
            "rec": "frame",
            "dir": direction,
            "t_ns": t_ns,
            "wall": wall_iso(),
            "type": frame.type,
            "type_name": type_name(frame.type),
            "seq": frame.seq,
            "len": len(frame.payload),
            "fields": msg.to_fields() if msg is not None else None,
            "raw": frame.encode().hex(),
        }
        if decode_error:
            rec["decode_error"] = decode_error
        self._emit(rec)

    def rx_error(self, kind: str, t_ns: int, **fields: Any) -> None:
        self._emit({"rec": "rx_error", "kind": kind, "t_ns": t_ns, "wall": wall_iso(), **fields})

    def mark(self, name: str, t_ns: int, **fields: Any) -> None:
        self._emit({"rec": "mark", "name": name, "t_ns": t_ns, "wall": wall_iso(), **fields})

    def write_footer(self, stats: dict[str, Any], t_ns: int) -> None:
        self._emit({"rec": "footer", "t_ns": t_ns, "wall": wall_iso(), "stats": stats})

    def close(self) -> None:
        if not self._header_written:
            self.write_header(None)
        with self._lock:
            if not self._closed:
                self._closed = True
                self._file.close()


def read_records(path: str) -> list[dict[str, Any]]:
    """Read a JSONL log back. A truncated last line (killed process) is ignored."""
    records: list[dict[str, Any]] = []
    with open(path, encoding="utf-8") as fh:
        for line in fh:
            line = line.strip()
            if not line:
                continue
            try:
                records.append(json.loads(line))
            except json.JSONDecodeError:
                continue
    return records


def iter_frames(records: list[dict[str, Any]], direction: str | None = None,
                type_name_: str | None = None) -> Iterator[dict[str, Any]]:
    for r in records:
        if r.get("rec") != "frame":
            continue
        if direction and r.get("dir") != direction:
            continue
        if type_name_ and r.get("type_name") != type_name_:
            continue
        yield r
