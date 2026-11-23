"""Serial link to the S3: transport abstraction, reader thread, drift-free heartbeat, request/ACK matching.

Retry policy (documented bound): requests are retried only on ACK timeout, never on NACK.
  STOP                      up to 3 retries   (idempotent)
  SERVICE (all but CALIBRATE) up to 2 retries (idempotent)
  SERVICE STEER_CALIBRATE   0 retries         (a retry after a lost ACK would hit NACK BUSY)
  MOTION_CMD                0 retries by default, hard cap MAX_MOTION_RETRIES = 1; a retry is sent with the
                            duration reduced by the time already elapsed and is dropped when nothing is left,
                            so a retry can never extend motion past the originally requested end.
  GESTURE                   0 retries
Each retry is a new frame with a new SEQ; an ACK for any attempt of the same request completes it.
"""

from __future__ import annotations

import collections
import queue
import threading
import time
from abc import ABC, abstractmethod
from dataclasses import dataclass, field
from typing import Callable

from .protocol import (
    HEARTBEAT_PERIOD_MS,
    Ack,
    Event,
    EventId,
    Frame,
    FrameParser,
    Heartbeat,
    Info,
    Message,
    MotionCmd,
    MsgType,
    Nack,
    NackReason,
    ProtocolError,
    Service,
    ServiceOp,
    Stop,
    StopReason,
    Telemetry,
    decode_message,
)
from .recorder import Recorder

DEFAULT_BAUD = 921600
MAX_MOTION_RETRIES = 1
DEFAULT_ACK_TIMEOUT_S = 0.25


class LinkError(RuntimeError):
    """Transport failure or link used after it died."""


class RequestTimeout(LinkError):
    """No ACK/NACK for any attempt of a request."""


class TransportClosed(LinkError):
    pass


# ------------------------------------------------------------------- transports

class Transport(ABC):
    @abstractmethod
    def read(self, timeout_s: float) -> bytes:
        """Return at least one byte, or b'' after timeout_s without data. Raise TransportClosed when closed."""

    @abstractmethod
    def write(self, data: bytes) -> None: ...

    @abstractmethod
    def close(self) -> None: ...


class SerialTransport(Transport):
    def __init__(self, port: str, baud: int = DEFAULT_BAUD, read_timeout_s: float = 0.02) -> None:
        import serial  # imported lazily so the codec and tests work without pyserial

        self._serial_mod = serial
        ser = serial.Serial()
        ser.port = port
        ser.baudrate = baud
        ser.timeout = read_timeout_s
        ser.write_timeout = 1.0
        # Keep DTR/RTS de-asserted: on boards with an auto-reset circuit this avoids resetting the chip on open.
        ser.dtr = False
        ser.rts = False
        ser.open()
        self._ser = ser
        self._closed = False

    def read(self, timeout_s: float) -> bytes:
        try:
            self._ser.timeout = timeout_s
            data = self._ser.read(1)
            if data:
                waiting = self._ser.in_waiting
                if waiting:
                    data += self._ser.read(waiting)
            return data
        except (self._serial_mod.SerialException, OSError, TypeError, ValueError) as exc:
            raise TransportClosed(str(exc)) from exc

    def write(self, data: bytes) -> None:
        try:
            self._ser.write(data)
        except (self._serial_mod.SerialException, OSError) as exc:
            raise TransportClosed(str(exc)) from exc

    def close(self) -> None:
        if not self._closed:
            self._closed = True
            try:
                self._ser.close()
            except Exception:  # noqa: BLE001 - closing must never raise
                pass


class MemoryTransport(Transport):
    """One end of an in-memory byte pipe; create connected ends with MemoryTransport.pair()."""

    def __init__(self) -> None:
        self._rx: "queue.Queue[bytes | None]" = queue.Queue()
        self._peer: "MemoryTransport | None" = None
        self._closed = False
        self.written: list[bytes] = []  # everything written by this end (tests inspect it)

    @classmethod
    def pair(cls) -> tuple["MemoryTransport", "MemoryTransport"]:
        a, b = cls(), cls()
        a._peer, b._peer = b, a
        return a, b

    def read(self, timeout_s: float) -> bytes:
        if self._closed:
            raise TransportClosed("closed")
        try:
            item = self._rx.get(timeout=timeout_s)
        except queue.Empty:
            return b""
        if item is None:
            raise TransportClosed("peer closed")
        chunks = [item]
        while True:
            try:
                nxt = self._rx.get_nowait()
            except queue.Empty:
                break
            if nxt is None:
                self._rx.put(None)
                break
            chunks.append(nxt)
        return b"".join(chunks)

    def write(self, data: bytes) -> None:
        if self._closed or self._peer is None or self._peer._closed:
            raise TransportClosed("closed")
        self.written.append(bytes(data))
        self._peer._rx.put(bytes(data))

    def close(self) -> None:
        if not self._closed:
            self._closed = True
            if self._peer is not None:
                self._peer._rx.put(None)


# ------------------------------------------------------------------------ clock

class Clock(ABC):
    @abstractmethod
    def monotonic_ns(self) -> int: ...

    @abstractmethod
    def wait_until(self, deadline_ns: int, stop: threading.Event) -> bool:
        """Block until the deadline or until stop is set. Returns True when stop is set."""


class SystemClock(Clock):
    def monotonic_ns(self) -> int:
        return time.monotonic_ns()

    def wait_until(self, deadline_ns: int, stop: threading.Event) -> bool:
        while True:
            remaining = deadline_ns - time.monotonic_ns()
            if remaining <= 0:
                return stop.is_set()
            if stop.wait(remaining / 1e9):
                return True


# -------------------------------------------------------------------- heartbeat

class HeartbeatTicker:
    """Drift-free schedule: deadlines are start + k*period. If a beat is late by a whole period or more the
    missed grid slots are skipped (counted) instead of being sent as a burst."""

    def __init__(self, period_ns: int, start_ns: int) -> None:
        if period_ns <= 0:
            raise ValueError("period must be positive")
        self.period_ns = period_ns
        self.next_ns = start_ns
        self.sent = 0
        self.skipped = 0

    def advance(self, now_ns: int) -> None:
        """Call right after a beat was handled at now_ns."""
        self.sent += 1
        self.next_ns += self.period_ns
        late = now_ns - self.next_ns
        if late >= self.period_ns:
            missed = late // self.period_ns
            self.skipped += missed
            self.next_ns += missed * self.period_ns


class HeartbeatLoop:
    def __init__(self, clock: Clock, ticker: HeartbeatTicker, send: Callable[[], None],
                 stop: threading.Event) -> None:
        self.clock = clock
        self.ticker = ticker
        self.send = send
        self.stop = stop

    def step(self) -> bool:
        """Wait for the next slot and send one beat. Returns False when stopped."""
        if self.clock.wait_until(self.ticker.next_ns, self.stop):
            return False
        self.send()
        self.ticker.advance(self.clock.monotonic_ns())
        return True

    def run(self) -> None:
        while self.step():
            pass


# ------------------------------------------------------------------------- link

@dataclass
class RxEvent:
    t_ns: int
    frame: Frame
    msg: Message | None
    decode_error: str | None = None


class Subscription:
    """Receive-side queue of every frame the reader decodes, from the moment of subscription."""

    def __init__(self, link: "Link") -> None:
        self._link = link
        self.queue: "queue.Queue[RxEvent]" = queue.Queue()

    def get(self, timeout_s: float) -> RxEvent | None:
        try:
            return self.queue.get(timeout=timeout_s)
        except queue.Empty:
            return None

    def wait_for(self, pred: Callable[[RxEvent], bool], timeout_s: float) -> RxEvent | None:
        deadline = time.monotonic() + timeout_s
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                return None
            ev = self.get(min(remaining, 0.05))
            if ev is not None and pred(ev):
                return ev
            self._link.check()

    def close(self) -> None:
        self._link._unsubscribe(self)

    def __enter__(self) -> "Subscription":
        return self

    def __exit__(self, *exc: object) -> None:
        self.close()


@dataclass
class Response:
    kind: str  # "ack" or "nack"
    seq: int
    attempts: int
    rtt_ms: float
    nack_reason: int | None = None

    @property
    def ok(self) -> bool:
        return self.kind == "ack"

    def describe(self) -> str:
        if self.ok:
            return "ACK"
        try:
            return f"NACK({NackReason(self.nack_reason).name})"
        except ValueError:
            return f"NACK({self.nack_reason})"


@dataclass
class LinkStats:
    frames_rx: int = 0
    frames_tx: int = 0
    crc_errors: int = 0
    dropped_bytes: int = 0
    decode_errors: int = 0
    seq_gap_events: int = 0
    seq_missing_frames: int = 0
    boot_events: int = 0
    heartbeats_sent: int = 0
    heartbeat_slots_skipped: int = 0
    request_timeouts: int = 0
    rx_by_type: dict[str, int] = field(default_factory=dict)


class _Waiter:
    def __init__(self) -> None:
        self.event = threading.Event()
        self.kind = ""
        self.seq = 0
        self.reason: int | None = None
        self.rx_ns = 0


def default_retries(msg: Message) -> int:
    if isinstance(msg, Stop):
        return 3
    if isinstance(msg, Service):
        return 0 if msg.op == ServiceOp.STEER_CALIBRATE else 2
    return 0


class Link:
    def __init__(self, transport: Transport, *, clock: Clock | None = None, recorder: Recorder | None = None,
                 heartbeat_period_ms: int = HEARTBEAT_PERIOD_MS, read_timeout_s: float = 0.02) -> None:
        self.transport = transport
        self.clock = clock or SystemClock()
        self.recorder = recorder
        self.heartbeat_period_ns = heartbeat_period_ms * 1_000_000
        self.read_timeout_s = read_timeout_s
        self.stats = LinkStats()
        self.info: Info | None = None
        self.error: Exception | None = None

        self._tx_lock = threading.Lock()
        self._seq = 0
        self._pending_lock = threading.Lock()
        self._pending: dict[tuple[int, int], _Waiter] = {}
        self._subs_lock = threading.Lock()
        self._subs: list[Subscription] = []
        self._latest_lock = threading.Lock()
        self._last_telemetry: tuple[int, Telemetry] | None = None
        self._events: list[tuple[int, Event]] = []
        self._history: collections.deque[RxEvent] = collections.deque(maxlen=200)
        self.started_ns = 0
        self._parser = FrameParser()
        self._rx_expected_seq: int | None = None
        self._stop = threading.Event()
        self._reader: threading.Thread | None = None
        self._hb_thread: threading.Thread | None = None
        self._hb_paused = False
        self._hb_start_ns = 0
        self._last_hb_tx_ns: int | None = None
        self._ticker: HeartbeatTicker | None = None
        self._started = False
        self._closed = False

    # ------------------------------------------------------------- lifecycle
    def start(self, heartbeat: bool = True) -> None:
        if self._started:
            raise LinkError("link already started")
        self._started = True
        self.started_ns = self.clock.monotonic_ns()
        self._reader = threading.Thread(target=self._reader_main, name="cpctl-reader", daemon=True)
        self._reader.start()
        if heartbeat:
            self.start_heartbeat()

    def start_heartbeat(self) -> None:
        if self._hb_thread is not None:
            return
        self._hb_start_ns = self.clock.monotonic_ns()
        self._ticker = HeartbeatTicker(self.heartbeat_period_ns, self._hb_start_ns)
        loop = HeartbeatLoop(self.clock, self._ticker, self._send_heartbeat, self._stop)
        self._hb_thread = threading.Thread(target=self._hb_main, args=(loop,), name="cpctl-heartbeat", daemon=True)
        self._hb_thread.start()

    def close(self, send_stop: bool = True) -> None:
        """Send STOP first (best effort, even on Ctrl+C), then stop the threads and close the transport."""
        if self._closed:
            return
        self._closed = True
        if send_stop and self._started and self.error is None:
            self.pause_heartbeat()  # nothing may follow STOP on the wire
            try:
                self.request(Stop(StopReason.USER), timeout_s=0.15)
            except KeyboardInterrupt:
                self._best_effort_stop()
            except Exception:  # noqa: BLE001 - shutdown must continue
                self._best_effort_stop()
        self._stop.set()
        if self.recorder is not None:
            try:
                self.recorder.write_footer(self.stats_dict(), self.clock.monotonic_ns())
            except Exception:  # noqa: BLE001
                pass
        for t in (self._hb_thread, self._reader):
            if t is not None and t is not threading.current_thread():
                t.join(timeout=1.0)
        self.transport.close()
        if self._reader is not None:
            self._reader.join(timeout=1.0)

    def _best_effort_stop(self) -> None:
        try:
            self.send_message(Stop(StopReason.USER))
        except Exception:  # noqa: BLE001
            pass

    def __enter__(self) -> "Link":
        return self

    def __exit__(self, *exc: object) -> None:
        self.close()

    def check(self) -> None:
        if self.error is not None:
            raise LinkError(f"link failed: {self.error}") from self.error

    # ------------------------------------------------------------------ send
    def send_frame(self, type_: int, payload: bytes, msg: Message | None = None) -> tuple[int, int]:
        """Send a raw frame. Returns (seq, t_ns) where t_ns is taken immediately before the write."""
        with self._tx_lock:
            return self._send_locked(type_, payload, msg)

    def _send_locked(self, type_: int, payload: bytes, msg: Message | None) -> tuple[int, int]:
        seq = self._seq
        frame = Frame(type_, seq, payload)
        data = frame.encode()
        t_ns = self.clock.monotonic_ns()
        try:
            self.transport.write(data)
        except Exception as exc:
            self.error = self.error or exc
            raise LinkError(f"write failed: {exc}") from exc
        self._seq = (seq + 1) & 0xFF
        self.stats.frames_tx += 1
        if self.recorder is not None:
            self.recorder.frame("tx", t_ns, frame, msg)
        return seq, t_ns

    def send_message(self, msg: Message, validate: bool = True) -> tuple[int, int]:
        return self.send_frame(msg.TYPE, msg.encode(validate), msg)

    def _send_heartbeat(self) -> None:
        with self._tx_lock:
            if self._hb_paused:
                return
            uptime_ms = ((self.clock.monotonic_ns() - self._hb_start_ns) // 1_000_000) & 0xFFFFFFFF
            msg = Heartbeat(uptime_ms)
            _, t_ns = self._send_locked(msg.TYPE, msg.encode(), msg)
            self._last_hb_tx_ns = t_ns
            self.stats.heartbeats_sent += 1
        if self._ticker is not None:
            self.stats.heartbeat_slots_skipped = self._ticker.skipped

    def pause_heartbeat(self) -> int | None:
        """Stop sending heartbeats. Returns the host monotonic time (taken just before the write) of the last
        heartbeat actually sent, or None when none was sent. No heartbeat is written after this returns."""
        with self._tx_lock:
            self._hb_paused = True
            return self._last_hb_tx_ns

    def resume_heartbeat(self) -> None:
        with self._tx_lock:
            self._hb_paused = False

    @property
    def heartbeat_paused(self) -> bool:
        return self._hb_paused

    def _hb_main(self, loop: HeartbeatLoop) -> None:
        try:
            loop.run()
        except Exception as exc:  # noqa: BLE001
            if not self._stop.is_set():
                self.error = self.error or exc

    # --------------------------------------------------------------- request
    def request(self, msg: Message, timeout_s: float = DEFAULT_ACK_TIMEOUT_S, retries: int | None = None) -> Response:
        """Send msg and wait for the ACK/NACK matched by (type, seq). Raises RequestTimeout when no attempt is
        answered; NACK is returned (not raised) and never retried."""
        if retries is None:
            retries = default_retries(msg)
        if retries < 0:
            raise ValueError("retries must be >= 0")
        if isinstance(msg, MotionCmd) and retries > MAX_MOTION_RETRIES:
            raise ValueError(f"MOTION_CMD retries are capped at {MAX_MOTION_RETRIES}")
        self.check()
        waiter = _Waiter()
        keys: list[tuple[int, int]] = []
        first_ns = self.clock.monotonic_ns()
        attempts = 0
        try:
            for attempt in range(retries + 1):
                to_send = msg
                if attempt > 0 and isinstance(msg, MotionCmd):
                    elapsed_ms = (self.clock.monotonic_ns() - first_ns) // 1_000_000
                    remaining = msg.duration_ms - int(elapsed_ms)
                    if remaining < 1:
                        break  # the command would already have expired; a retry could only extend motion
                    to_send = MotionCmd(msg.throttle_permille, msg.steer_permille, remaining)
                _, t_ns = self._send_registered(to_send, waiter, keys)
                attempts += 1
                if waiter.event.wait(timeout_s):
                    return Response(waiter.kind, waiter.seq, attempts, (waiter.rx_ns - t_ns) / 1e6, waiter.reason)
                self.check()
        finally:
            with self._pending_lock:
                for k in keys:
                    self._pending.pop(k, None)
        self.stats.request_timeouts += 1
        raise RequestTimeout(f"no ACK for {type(msg).__name__} after {attempts} attempt(s)")

    def _send_registered(self, msg: Message, waiter: _Waiter, keys: list[tuple[int, int]]) -> tuple[int, int]:
        # Registering inside the tx lock guarantees the ACK cannot be processed before the key exists.
        with self._tx_lock:
            seq = self._seq
            key = (msg.TYPE, seq)
            with self._pending_lock:
                self._pending[key] = waiter
            keys.append(key)
            return self._send_locked(msg.TYPE, msg.encode(), msg)

    # -------------------------------------------------------------- receive
    def subscribe(self, replay: bool = False) -> Subscription:
        """New receive queue. With replay=True it is pre-loaded with the last non-telemetry frames (events, LOG,
        INFO, decode errors) so a late subscriber still sees what happened at connect time."""
        sub = Subscription(self)
        with self._subs_lock:
            if replay:
                for ev in self._history:
                    sub.queue.put(ev)
            self._subs.append(sub)
        return sub

    def _unsubscribe(self, sub: Subscription) -> None:
        with self._subs_lock:
            if sub in self._subs:
                self._subs.remove(sub)

    @property
    def last_telemetry(self) -> tuple[int, Telemetry] | None:
        with self._latest_lock:
            return self._last_telemetry

    def _reader_main(self) -> None:
        try:
            while not self._stop.is_set():
                try:
                    data = self.transport.read(self.read_timeout_s)
                except TransportClosed:
                    if not self._stop.is_set():
                        self.error = self.error or TransportClosed("transport closed while reading")
                    return
                if not data:
                    continue
                t_ns = self.clock.monotonic_ns()
                crc_before = self._parser.crc_errors
                frames = self._parser.feed(data)
                new_crc = self._parser.crc_errors - crc_before
                self.stats.crc_errors = self._parser.crc_errors
                self.stats.dropped_bytes = self._parser.dropped_bytes
                if new_crc and self.recorder is not None:
                    self.recorder.rx_error("crc", t_ns, count=new_crc, total=self._parser.crc_errors)
                for frame in frames:
                    self._on_frame(t_ns, frame)
        except Exception as exc:  # noqa: BLE001
            self.error = self.error or exc

    def _on_frame(self, t_ns: int, frame: Frame) -> None:
        self.stats.frames_rx += 1
        name = MsgType(frame.type).name if frame.type in MsgType._value2member_map_ else f"0x{frame.type:02x}"
        self.stats.rx_by_type[name] = self.stats.rx_by_type.get(name, 0) + 1
        msg: Message | None = None
        err: str | None = None
        try:
            msg = decode_message(frame)
        except ProtocolError as exc:
            err = str(exc)
            self.stats.decode_errors += 1

        is_boot = isinstance(msg, Event) and msg.event_id == EventId.BOOT
        # After a reboot the S3 restarts SEQ at 0 and sends INFO (SEQ 0) first, then EVENT BOOT (SEQ 1).
        is_restart_info = (type(msg).__name__ == "Info" and frame.seq == 0
                           and self._rx_expected_seq not in (None, 0))
        if is_boot:
            self.stats.boot_events += 1
        if is_restart_info or (is_boot and frame.seq != self._rx_expected_seq):
            self._rx_expected_seq = None  # the S3 restarted its SEQ counter
        if self._rx_expected_seq is None:
            pass
        elif self._rx_expected_seq is not None and frame.seq != self._rx_expected_seq:
            missing = (frame.seq - self._rx_expected_seq) & 0xFF
            if missing > 200:  # duplicate / backwards step, not a loss
                kind, missing = "seq_backwards", 0
            else:
                kind = "seq_gap"
                self.stats.seq_gap_events += 1
                self.stats.seq_missing_frames += missing
            if self.recorder is not None:
                self.recorder.rx_error(kind, t_ns, expected=self._rx_expected_seq, got=frame.seq, missing=missing)
        self._rx_expected_seq = (frame.seq + 1) & 0xFF

        if self.recorder is not None:
            self.recorder.frame("rx", t_ns, frame, msg, err)

        if isinstance(msg, Telemetry):
            with self._latest_lock:
                self._last_telemetry = (t_ns, msg)
        elif isinstance(msg, Event):
            with self._latest_lock:
                self._events.append((t_ns, msg))
                del self._events[:-2000]
        elif isinstance(msg, Info):
            self.info = msg
        elif isinstance(msg, Ack):
            self._complete(msg.acked_type, msg.acked_seq, "ack", None, t_ns)
        elif isinstance(msg, Nack):
            self._complete(msg.nacked_type, msg.nacked_seq, "nack", msg.reason, t_ns)

        ev = RxEvent(t_ns, frame, msg, err)
        with self._subs_lock:
            if not isinstance(msg, (Telemetry, Ack, Nack)):
                self._history.append(ev)
            subs = list(self._subs)
        for s in subs:
            s.queue.put(ev)

    def _complete(self, type_: int, seq: int, kind: str, reason: int | None, t_ns: int) -> None:
        with self._pending_lock:
            waiter = self._pending.get((type_, seq))
        if waiter is not None and not waiter.event.is_set():
            waiter.kind, waiter.seq, waiter.reason, waiter.rx_ns = kind, seq, reason, t_ns
            waiter.event.set()

    # ------------------------------------------------------------ high level
    def mark(self, name: str, **fields: object) -> int:
        """Write a marker record to the log; returns its host monotonic time."""
        t_ns = self.clock.monotonic_ns()
        if self.recorder is not None:
            self.recorder.mark(name, t_ns, **fields)
        return t_ns

    def fetch_info(self, timeout_s: float = 0.5, attempts: int = 3) -> Info | None:
        """Request INFO and wait for the INFO frame. Returns None when the device does not answer."""
        for _ in range(attempts):
            with self.subscribe() as sub:
                try:
                    self.request(Service(ServiceOp.REQUEST_INFO, 0), timeout_s=timeout_s)
                except RequestTimeout:
                    continue
                ev = sub.wait_for(lambda e: isinstance(e.msg, Info), timeout_s)
                if ev is not None:
                    return ev.msg  # type: ignore[return-value]
        return None

    def wait_event(self, event_id: int, timeout_s: float, since_ns: int = 0) -> tuple[int, Event] | None:
        """Wait for an EVENT with event_id received at or after since_ns (history is searched first, so an
        event that arrived before the call is not missed). Returns (t_ns, event) or None on timeout."""
        deadline = time.monotonic() + timeout_s
        while True:
            with self._latest_lock:
                for t_ns, ev in self._events:
                    if t_ns >= since_ns and ev.event_id == event_id:
                        return t_ns, ev
            if time.monotonic() >= deadline:
                return None
            self.check()
            time.sleep(0.01)

    def attach_info_to_log(self) -> Info | None:
        """Fetch INFO and write the log header (which records the firmware build). Safe to call once the
        device is up; without a recorder it only fetches."""
        info = self.fetch_info()
        if self.recorder is not None:
            self.recorder.write_header(info.to_fields() if info else None)
        return info

    def stats_dict(self) -> dict:
        s = self.stats
        return {
            "frames_rx": s.frames_rx, "frames_tx": s.frames_tx, "crc_errors": s.crc_errors,
            "dropped_bytes": s.dropped_bytes, "decode_errors": s.decode_errors,
            "seq_gap_events": s.seq_gap_events, "seq_missing_frames": s.seq_missing_frames,
            "boot_events": s.boot_events, "heartbeats_sent": s.heartbeats_sent,
            "heartbeat_slots_skipped": s.heartbeat_slots_skipped, "request_timeouts": s.request_timeouts,
            "rx_by_type": dict(s.rx_by_type),
        }
