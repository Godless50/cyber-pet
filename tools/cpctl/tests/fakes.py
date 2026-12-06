"""Test doubles: fake clock and a scripted device that records what the host sends."""

from __future__ import annotations

import threading
import time
from typing import Callable

from cpctl.link import Clock, MemoryTransport, TransportClosed
from cpctl.protocol import Frame, FrameParser


class FakeClock(Clock):
    """Deterministic clock. wait_until jumps to the deadline (plus an optional injected lateness)."""

    def __init__(self, start_ns: int = 1_000_000_000, lateness: Callable[[], int] | None = None) -> None:
        self.now = start_ns
        self.lateness = lateness or (lambda: 0)

    def monotonic_ns(self) -> int:
        return self.now

    def wait_until(self, deadline_ns: int, stop: threading.Event) -> bool:
        if stop.is_set():
            return True
        self.now = max(self.now, deadline_ns) + self.lateness()
        return stop.is_set()


class ScriptedDevice:
    """Parses host frames in a thread, records them and lets the test decide the replies."""

    def __init__(self, transport: MemoryTransport,
                 on_frame: Callable[["ScriptedDevice", Frame], None] | None = None) -> None:
        self.t = transport
        self.on_frame = on_frame
        self.frames: list[Frame] = []
        self.times: list[float] = []
        self.seq = 0
        self._parser = FrameParser()
        self._stop = threading.Event()
        self._thread = threading.Thread(target=self._main, daemon=True)
        self._thread.start()

    def send(self, type_: int, payload: bytes = b"", seq: int | None = None) -> None:
        if seq is None:
            seq = self.seq
            self.seq = (self.seq + 1) & 0xFF
        self.t.write(Frame(type_, seq, payload).encode())

    def send_raw(self, data: bytes) -> None:
        self.t.write(data)

    def _main(self) -> None:
        while not self._stop.is_set():
            try:
                data = self.t.read(0.01)
            except TransportClosed:
                return
            for f in self._parser.feed(data):
                self.frames.append(f)
                self.times.append(time.monotonic())
                if self.on_frame:
                    self.on_frame(self, f)

    def stop(self) -> None:
        self._stop.set()
        self._thread.join(timeout=1.0)

    def of_type(self, type_: int) -> list[Frame]:
        return [f for f in self.frames if f.type == type_]


def wait_until(pred: Callable[[], bool], timeout_s: float = 2.0) -> bool:
    end = time.monotonic() + timeout_s
    while time.monotonic() < end:
        if pred():
            return True
        time.sleep(0.005)
    return pred()
