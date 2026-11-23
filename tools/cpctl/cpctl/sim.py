"""Software model of the S3 spine: enough of docs/protocol.md to exercise the tool without hardware.

Used by the unit tests (fault injection through SimConfig) and by `cpctl --port sim ...` as a dry run.
It is a behavioural model, not a firmware emulator: timings and the steering plant are invented.
"""

from __future__ import annotations

import queue
import threading
import time
from dataclasses import dataclass, field

from .link import MemoryTransport, Transport, TransportClosed
from .protocol import (
    Ack,
    Event,
    EventId,
    Fault,
    Flag,
    Frame,
    FrameParser,
    Info,
    Log,
    MotionCmd,
    MsgType,
    Nack,
    NackReason,
    ProtocolError,
    Service,
    ServiceOp,
    State,
    Stop,
    Telemetry,
    STEER_POS_UNKNOWN,
    decode_message,
)

_FIXED_LEN = {
    MsgType.HEARTBEAT: 4, MsgType.MOTION_CMD: 6, MsgType.GESTURE: 5, MsgType.STOP: 1, MsgType.SERVICE: 5,
}


@dataclass
class SimConfig:
    telemetry_period_ms: int = 50
    hb_timeout_ms: float = 250.0       # actual emergency-stop delay; raise it to model a firmware defect
    arm_time_s: float = 0.3
    never_arm: bool = False
    boot_on_start: bool = True
    boot_garbage: bytes = b"ESP-ROM:esp32s3-20210327\r\nrst:0x1 (POWERON),boot:0x8 (SPI_FAST_FLASH_BOOT)\r\n"
    fw_version: tuple[int, int, int] = (0, 1, 0)
    git_sha_short: int = 0xA1B2C3D4
    throttle_limit: int = 300
    steer_rate: float = 4000.0         # permille per second
    steer_offset: int = 0              # steady-state error of the steering loop, permille
    steer_chatter: bool = False        # drive flips sign every telemetry frame at standstill
    stall_at_lock: bool = False        # steering stalls when driven to a lock
    calibrated: bool = True
    calib_time_s: float = 0.2
    vbat_drive_mv: int = 7800
    vbat_logic_mv: int = 5000
    vbat_drive_gain: float = 1.0       # reported = true * gain (models a wrong ADC scale)
    vbat_logic_gain: float = 1.0
    reboot_after_s: float | None = None
    drop_acks: int = 0                 # swallow the next N ACKs (link retry tests)
    corrupt_every: int = 0             # corrupt every Nth telemetry frame (CRC error counting)
    drop_every: int = 0                # lose every Nth telemetry frame (SEQ gap counting)


class FakeS3:
    def __init__(self, transport: Transport, config: SimConfig | None = None) -> None:
        self.t = transport
        self.cfg = config or SimConfig()
        self.parser = FrameParser()
        self._stop = threading.Event()
        self._thread = threading.Thread(target=self._main, name="fake-s3", daemon=True)
        self._cmds: "queue.Queue[str]" = queue.Queue()
        self.received: list[tuple[float, Frame]] = []  # (monotonic s, frame), for assertions
        self._seq = 0
        self._tel_count = 0
        self._chatter = 1
        self._boot_reset()
        self.reboot_at = time.monotonic() + self.cfg.reboot_after_s if self.cfg.reboot_after_s else None

    # ---------------------------------------------------------------- control
    def start(self) -> "FakeS3":
        self._thread.start()
        return self

    def stop(self) -> None:
        self._stop.set()
        self._thread.join(timeout=1.0)

    def power_cycle(self) -> None:
        self._cmds.put("reboot")

    # ------------------------------------------------------------------ model
    def _boot_reset(self) -> None:
        c = self.cfg
        now = time.monotonic()
        self.boot_t = now
        self.state = State.ARMING
        self.armed = False
        self.faults = 0
        self.calibrated = c.calibrated
        self.calibrating_until: float | None = None
        self.limit = c.throttle_limit
        self.tel_period = c.telemetry_period_ms
        self.throttle_target = 0
        self.throttle_applied = 0
        self.motion_end: float | None = None
        self.steer_target = 0.0
        self.steer_pos = 0.0
        self.steer_drive = 0
        self.last_hb: float | None = None
        self.hb_ok = False
        self.next_tel = now
        self.last_step = now

    def _uptime_ms(self) -> int:
        return int((time.monotonic() - self.boot_t) * 1000) & 0xFFFFFFFF

    def _send(self, msg_or_frame: object, *, drop: bool = False, corrupt: bool = False) -> None:
        if isinstance(msg_or_frame, Frame):
            type_, payload = msg_or_frame.type, msg_or_frame.payload
        else:
            type_, payload = msg_or_frame.TYPE, msg_or_frame.encode(validate=False)  # type: ignore[attr-defined]
        seq = self._seq
        self._seq = (self._seq + 1) & 0xFF
        if drop:
            return
        data = bytearray(Frame(type_, seq, payload).encode())
        if corrupt:
            data[-1] ^= 0xFF
        try:
            self.t.write(bytes(data))
        except TransportClosed:
            self._stop.set()

    def _event(self, event_id: EventId, arg: int = 0) -> None:
        self._send(Event(self._uptime_ms(), int(event_id), arg))

    def _ack(self, f: Frame) -> None:
        if self.cfg.drop_acks > 0:
            self.cfg.drop_acks -= 1
            return
        self._send(Ack(f.type, f.seq))

    def _nack(self, f: Frame, reason: NackReason) -> None:
        self._send(Nack(f.type, f.seq, int(reason)))

    def _reboot(self) -> None:
        self._boot_reset()
        self._seq = 0
        try:
            self.t.write(self.cfg.boot_garbage)
        except TransportClosed:
            self._stop.set()
            return
        self._event(EventId.BOOT, 1)
        self._send(Log("boot: cp sim"))

    # --------------------------------------------------------------- handlers
    def _handle(self, f: Frame) -> None:
        self.received.append((time.monotonic(), f))
        want = _FIXED_LEN.get(f.type) if f.type in MsgType._value2member_map_ else None
        known = f.type in (MsgType.HEARTBEAT, MsgType.MOTION_CMD, MsgType.GESTURE, MsgType.STOP, MsgType.SERVICE)
        if not known:
            self._nack(f, NackReason.UNKNOWN_TYPE)
            return
        if len(f.payload) != want:
            self._nack(f, NackReason.BAD_LENGTH)
            return
        msg = decode_message(f)
        now = time.monotonic()
        if f.type == MsgType.HEARTBEAT:
            self.last_hb = now
            self.hb_ok = True
            if self.state == State.ESTOP:
                self.state = State.IDLE
                self._event(EventId.HEARTBEAT_RESTORED)
        elif isinstance(msg, MotionCmd):
            self._on_motion(f, msg, now)
        elif isinstance(msg, Stop):
            self._ack(f)
            self._cancel_motion()
            self.steer_target = self.steer_pos
            if self.state == State.MOVING:
                self.state = State.IDLE
        elif isinstance(msg, Service):
            self._on_service(f, msg, now)
        else:  # GESTURE
            self._nack(f, NackReason.UNSUPPORTED)

    def _cancel_motion(self) -> None:
        self.throttle_target = 0
        self.throttle_applied = 0
        self.motion_end = None

    def _on_motion(self, f: Frame, m: MotionCmd, now: float) -> None:
        try:
            m.validate()
        except ValueError:
            self._nack(f, NackReason.BAD_VALUE)
            return
        if self.state in (State.ESTOP, State.FAULT):
            self._nack(f, NackReason.INHIBITED)
            return
        if not self.armed:
            self._nack(f, NackReason.NOT_READY)
            return
        if self.calibrating_until is not None:
            self._nack(f, NackReason.BUSY)
            return
        if m.steer_permille != 0 and not self.calibrated:
            self._nack(f, NackReason.NOT_READY)
            return
        self._ack(f)
        self.throttle_target = m.throttle_permille
        self.throttle_applied = m.throttle_permille * self.limit // 1000
        if self.calibrated:
            self.steer_target = float(m.steer_permille)
        self.motion_end = now + m.duration_ms / 1000.0
        self.state = State.MOVING if m.throttle_permille else State.IDLE

    def _on_service(self, f: Frame, m: Service, now: float) -> None:
        op = m.op
        if op == ServiceOp.STEER_CALIBRATE:
            if not self.armed:
                self._nack(f, NackReason.NOT_READY)
            elif self.calibrating_until is not None:
                self._nack(f, NackReason.BUSY)
            else:
                self._ack(f)
                self.calibrating_until = now + self.cfg.calib_time_s
                self.calibrated = False
        elif op == ServiceOp.CLEAR_FAULT:
            self._ack(f)
            prev, self.faults = self.faults, 0
            if self.state == State.FAULT:
                self.state = State.IDLE
            self._event(EventId.FAULT_CLEARED, prev)
        elif op == ServiceOp.SET_THROTTLE_LIMIT:
            if not 0 <= m.arg <= 1000:
                self._nack(f, NackReason.BAD_VALUE)
            else:
                self._ack(f)
                self.limit = min(m.arg, self.cfg.throttle_limit)
        elif op == ServiceOp.REQUEST_INFO:
            self._ack(f)
            c = self.cfg
            self._send(Info(1, *c.fw_version, c.git_sha_short, self.limit, 1, 1))
        elif op == ServiceOp.SET_TELEMETRY_PERIOD:
            if not 20 <= m.arg <= 1000:
                self._nack(f, NackReason.BAD_VALUE)
            else:
                self._ack(f)
                self.tel_period = m.arg
        else:
            self._nack(f, NackReason.BAD_VALUE)

    # ------------------------------------------------------------------- loop
    def _step(self, now: float) -> None:
        c = self.cfg
        dt = now - self.last_step
        self.last_step = now
        if self.reboot_at is not None and now >= self.reboot_at:
            self.reboot_at = None
            self._reboot()
            return
        if not self.armed and not c.never_arm and now - self.boot_t >= c.arm_time_s:
            self.armed = True
            self.state = State.IDLE
            self._event(EventId.ESC_ARMED)
        if self.calibrating_until is not None and now >= self.calibrating_until:
            self.calibrating_until = None
            self.calibrated = True
            self.steer_pos = 0.0
            self.steer_target = 0.0
            self._event(EventId.STEER_CALIB_DONE, (500 << 16) | 3500)
        if self.motion_end is not None and now >= self.motion_end:
            self._cancel_motion()
            self._event(EventId.MOTION_EXPIRED)
            if self.state == State.MOVING:
                self.state = State.IDLE
        if (self.last_hb is not None and self.state in (State.IDLE, State.MOVING)
                and (now - self.last_hb) * 1000 > c.hb_timeout_ms):
            self._cancel_motion()
            self.steer_target = self.steer_pos
            self.state = State.ESTOP
            self.hb_ok = False
            self._event(EventId.HEARTBEAT_LOST, int((now - self.last_hb) * 1000))
        # steering plant
        if self.calibrated and self.calibrating_until is None and not (self.faults & Fault.STEER_STALL):
            target = max(-1000.0, min(1000.0, self.steer_target + c.steer_offset))
            err = target - self.steer_pos
            step = max(-c.steer_rate * dt, min(c.steer_rate * dt, err))
            self.steer_pos += step
            err = target - self.steer_pos
            self.steer_drive = 0 if abs(err) < 1.0 else int(max(-1000, min(1000, err * 2)))
            if c.stall_at_lock and abs(self.steer_target) >= 1000 and abs(self.steer_pos) >= 990:
                self.faults |= Fault.STEER_STALL
                self.state = State.FAULT
                self.steer_drive = 0
                self._cancel_motion()
                self._event(EventId.STEER_STALL, 3500)
        else:
            self.steer_drive = 0
        if now >= self.next_tel:
            self.next_tel += self.tel_period / 1000.0
            if self.next_tel < now:
                self.next_tel = now + self.tel_period / 1000.0
            self._telemetry()

    def _telemetry(self) -> None:
        c = self.cfg
        self._tel_count += 1
        flags = 0
        if self.hb_ok:
            flags |= Flag.HEARTBEAT_OK
        if self.calibrated:
            flags |= Flag.STEER_CALIBRATED
        if self.calibrating_until is not None:
            flags |= Flag.STEER_CALIBRATING
        if self.armed:
            flags |= Flag.ESC_ARMED
        drive = self.steer_drive
        if c.steer_chatter and drive == 0 and self.calibrated:
            self._chatter = -self._chatter
            drive = 40 * self._chatter
        pulse = 1500 + self.throttle_applied // 2 if self.armed else 1500
        known = self.calibrated and self.calibrating_until is None
        msg = Telemetry(
            uptime_ms=self._uptime_ms(),
            vbat_drive_mv=int(c.vbat_drive_mv * c.vbat_drive_gain),
            vbat_logic_mv=int(c.vbat_logic_mv * c.vbat_logic_gain),
            throttle_target_permille=self.throttle_target,
            throttle_applied_permille=self.throttle_applied,
            esc_pulse_us=pulse,
            steer_target_permille=int(self.steer_target),
            steer_pos_permille=int(round(self.steer_pos)) if known else STEER_POS_UNKNOWN,
            steer_adc_raw=int(2000 + self.steer_pos * 1.5),
            steer_drive_permille=drive,
            speed_mm_s=0,
            state=int(self.state),
            flags=int(flags),
            fault_flags=int(self.faults),
        )
        drop = bool(c.drop_every) and self._tel_count % c.drop_every == 0
        corrupt = bool(c.corrupt_every) and self._tel_count % c.corrupt_every == 0
        self._send(msg, drop=drop, corrupt=corrupt)

    def _main(self) -> None:
        if self.cfg.boot_on_start:
            self._reboot()
        while not self._stop.is_set():
            try:
                cmd = self._cmds.get_nowait()
            except queue.Empty:
                cmd = None
            if cmd == "reboot":
                self._reboot()
            try:
                data = self.t.read(0.001)
            except TransportClosed:
                return
            if data:
                for f in self.parser.feed(data):
                    self._handle(f)
            self._step(time.monotonic())


def make_sim(config: SimConfig | None = None) -> tuple[MemoryTransport, FakeS3]:
    """Connected (host transport, running simulator)."""
    host, dev = MemoryTransport.pair()
    sim = FakeS3(dev, config).start()
    return host, sim
