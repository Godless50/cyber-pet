"""Opening a link (real serial port or the built-in simulator) with logging, INFO and clean shutdown."""

from __future__ import annotations

import sys
from contextlib import contextmanager
from typing import Iterator

from .link import DEFAULT_BAUD, Link, MemoryTransport, SerialTransport, Transport
from .recorder import Recorder
from .sim import FakeS3, SimConfig

SIM_PORT = "sim"


def make_transport(port: str, baud: int, sim_config: SimConfig | None = None) -> tuple[Transport, FakeS3 | None]:
    if port == SIM_PORT:
        host, dev = MemoryTransport.pair()
        return host, FakeS3(dev, sim_config).start()
    return SerialTransport(port, baud), None


@contextmanager
def open_session(port: str, baud: int = DEFAULT_BAUD, *, log_path: str | None = None, request_info: bool = True,
                 heartbeat: bool = True, argv: list[str] | None = None,
                 sim_config: SimConfig | None = None) -> Iterator[Link]:
    transport, sim = make_transport(port, baud, sim_config)
    recorder = None
    link = Link(transport)
    if log_path:
        recorder = Recorder(log_path, port=port, baud=baud, argv=argv, start_mono_ns=link.clock.monotonic_ns())
        link.recorder = recorder
    try:
        link.start(heartbeat=heartbeat)
        if request_info:
            info = link.attach_info_to_log()
            if info is None:
                print("warning: no INFO received from the device (logs will not name the firmware build)",
                      file=sys.stderr)
        yield link
    finally:
        try:
            link.close()
        finally:
            if recorder is not None:
                recorder.close()
            if sim is not None:
                sim.stop()
