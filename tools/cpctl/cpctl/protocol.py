"""CyberPet link protocol v1: CRC, framing, streaming parser and message codecs.

Normative description: docs/protocol.md. Names mirror components/cp_proto/include/cp_proto.h.
"""

from __future__ import annotations

import dataclasses
import struct
from dataclasses import dataclass
from enum import IntEnum, IntFlag
from typing import Any, ClassVar

PROTO_VERSION = 1
SYNC0 = 0xAA
SYNC1 = 0x55
MAX_PAYLOAD = 255
FRAME_OVERHEAD = 7
MAX_FRAME = MAX_PAYLOAD + FRAME_OVERHEAD

HEARTBEAT_PERIOD_MS = 100
HEARTBEAT_TIMEOUT_MS = 250
MOTION_MAX_DURATION_MS = 2000
STEER_POS_UNKNOWN = -32768  # INT16_MIN


class ProtocolError(ValueError):
    """Malformed frame or payload."""


class MsgType(IntEnum):
    HEARTBEAT = 0x01
    MOTION_CMD = 0x02
    GESTURE = 0x03
    STOP = 0x04
    SERVICE = 0x06
    TELEMETRY = 0x10
    SECTORS = 0x11
    EVENT = 0x12
    INFO = 0x13
    LOG = 0x14
    MOOD = 0x20
    FACE = 0x21
    ACK = 0x7E
    NACK = 0x7F


class State(IntEnum):
    BOOT = 0
    ARMING = 1
    IDLE = 2
    MOVING = 3
    ESTOP = 4
    FAULT = 5


class Flag(IntFlag):
    HEARTBEAT_OK = 1 << 0
    STEER_CALIBRATED = 1 << 1
    STEER_CALIBRATING = 1 << 2
    DRIVE_BATT_WARN = 1 << 3
    DRIVE_BATT_CUTOFF = 1 << 4
    LOGIC_BATT_WARN = 1 << 5
    LOGIC_BATT_CUTOFF = 1 << 6
    ESC_ARMED = 1 << 7


class Fault(IntFlag):
    STEER_STALL = 1 << 0
    STEER_CALIB_FAILED = 1 << 1
    STEER_ADC_RANGE = 1 << 2
    LOOP_OVERRUN = 1 << 3
    LINK_RX_OVERFLOW = 1 << 4


class ServiceOp(IntEnum):
    STEER_CALIBRATE = 1
    CLEAR_FAULT = 2
    SET_THROTTLE_LIMIT = 3
    REQUEST_INFO = 4
    SET_TELEMETRY_PERIOD = 5


class StopReason(IntEnum):
    USER = 0
    UPPER_SAFETY = 1
    TEST = 2


class EventId(IntEnum):
    BOOT = 1
    ESC_ARMED = 2
    HEARTBEAT_LOST = 3
    HEARTBEAT_RESTORED = 4
    STEER_STALL = 5
    STEER_CALIB_DONE = 6
    STEER_CALIB_FAILED = 7
    DRIVE_BATT_WARN = 8
    DRIVE_BATT_CUTOFF = 9
    LOGIC_BATT_WARN = 10
    LOGIC_BATT_CUTOFF = 11
    FAULT_CLEARED = 12
    MOTION_EXPIRED = 13


class NackReason(IntEnum):
    BAD_LENGTH = 1
    BAD_VALUE = 2
    UNKNOWN_TYPE = 3
    UNSUPPORTED = 4
    NOT_READY = 5
    INHIBITED = 6
    BUSY = 7


class GestureId(IntEnum):
    STEER_LOOK = 1
    PET_WIGGLE = 2
    SUSPENSION_NOD = 3
    SLY_CREEP = 4
    STARTLED_BACK = 5
    AIR_PANIC_WIGGLE = 6
    GRUMPY_SHIMMY = 7


def enum_name(enum_cls: type, value: int) -> str:
    try:
        return enum_cls(value).name
    except ValueError:
        return f"UNKNOWN({value})"


def flag_names(flag_cls: type, value: int) -> list[str]:
    return [m.name for m in flag_cls if value & m.value]


def type_name(type_id: int) -> str:
    return enum_name(MsgType, type_id)


# --------------------------------------------------------------------------- CRC

def _make_crc_table() -> tuple[int, ...]:
    table = []
    for i in range(256):
        crc = i << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
        table.append(crc)
    return tuple(table)


_CRC_TABLE = _make_crc_table()


def crc16_ccitt_false(data: bytes | bytearray | memoryview, crc: int = 0xFFFF) -> int:
    """CRC-16/CCITT-FALSE (poly 0x1021, init 0xFFFF, no reflection, xorout 0)."""
    for b in data:
        crc = ((crc << 8) & 0xFFFF) ^ _CRC_TABLE[((crc >> 8) ^ b) & 0xFF]
    return crc


# ------------------------------------------------------------------------- frame

@dataclass(frozen=True)
class Frame:
    type: int
    seq: int
    payload: bytes = b""

    def encode(self) -> bytes:
        return encode_frame(self.type, self.seq, self.payload)


def encode_frame(type_: int, seq: int, payload: bytes = b"") -> bytes:
    if not 0 <= type_ <= 0xFF:
        raise ValueError(f"type out of range: {type_}")
    if not 0 <= seq <= 0xFF:
        raise ValueError(f"seq out of range: {seq}")
    if len(payload) > MAX_PAYLOAD:
        raise ValueError(f"payload too long: {len(payload)} > {MAX_PAYLOAD}")
    body = bytes((type_, seq, len(payload))) + bytes(payload)
    crc = crc16_ccitt_false(body)
    return bytes((SYNC0, SYNC1)) + body + bytes((crc >> 8, crc & 0xFF))


class FrameParser:
    """Streaming parser with the resync rule of protocol.md section 1.

    On CRC failure exactly one byte (the failed candidate's first sync byte) is discarded and scanning
    restarts from the next buffered byte, so a valid frame that begins inside a corrupt candidate is found.
    """

    def __init__(self) -> None:
        self._buf = bytearray()
        self.frames_ok = 0
        self.crc_errors = 0
        self.dropped_bytes = 0

    def feed(self, data: bytes | bytearray) -> list[Frame]:
        self._buf += data
        buf = self._buf
        out: list[Frame] = []
        while True:
            i = self._find_sync(buf)
            if i < 0:
                keep = 1 if buf and buf[-1] == SYNC0 else 0
                drop = len(buf) - keep
                self.dropped_bytes += drop
                del buf[:drop]
                break
            if i:
                self.dropped_bytes += i
                del buf[:i]
            if len(buf) < 5:
                break
            total = buf[4] + FRAME_OVERHEAD
            if len(buf) < total:
                break
            got = (buf[total - 2] << 8) | buf[total - 1]
            if crc16_ccitt_false(memoryview(buf)[2:total - 2]) == got:
                out.append(Frame(buf[2], buf[3], bytes(buf[5:total - 2])))
                self.frames_ok += 1
                del buf[:total]
            else:
                self.crc_errors += 1
                self.dropped_bytes += 1
                del buf[:1]
        return out

    @staticmethod
    def _find_sync(buf: bytearray) -> int:
        return buf.find(b"\xaa\x55")

    @property
    def pending(self) -> int:
        return len(self._buf)


# ---------------------------------------------------------------------- messages

class Message:
    TYPE: ClassVar[int]
    FORMAT: ClassVar[str]

    def validate(self) -> None:
        """Raise ValueError if the message violates the contract. Default: nothing to check."""

    def encode(self, validate: bool = True) -> bytes:
        if validate:
            self.validate()
        return self._pack()

    def _pack(self) -> bytes:
        raise NotImplementedError

    @classmethod
    def decode(cls, payload: bytes) -> "Message":
        raise NotImplementedError

    def to_fields(self) -> dict[str, Any]:
        return dataclasses.asdict(self)  # type: ignore[call-overload]

    def to_frame(self, seq: int, validate: bool = True) -> Frame:
        return Frame(self.TYPE, seq, self.encode(validate))


class _FixedMessage(Message):
    """Fixed-layout message; subclasses are dataclasses whose fields follow FORMAT order."""

    @classmethod
    def _size(cls) -> int:
        return struct.calcsize(cls.FORMAT)

    def _pack(self) -> bytes:
        values = [getattr(self, f.name) for f in dataclasses.fields(self)]  # type: ignore[arg-type]
        try:
            return struct.pack(self.FORMAT, *values)
        except struct.error as exc:
            raise ValueError(f"{type(self).__name__}: field out of range: {exc}") from exc

    @classmethod
    def decode(cls, payload: bytes):  # type: ignore[override]
        if len(payload) != cls._size():
            raise ProtocolError(f"{cls.__name__}: payload length {len(payload)} != {cls._size()}")
        return cls(*struct.unpack(cls.FORMAT, payload))


@dataclass
class Heartbeat(_FixedMessage):
    TYPE: ClassVar[int] = MsgType.HEARTBEAT
    FORMAT: ClassVar[str] = "<I"
    sender_uptime_ms: int = 0


@dataclass
class MotionCmd(_FixedMessage):
    TYPE: ClassVar[int] = MsgType.MOTION_CMD
    FORMAT: ClassVar[str] = "<hhH"
    throttle_permille: int = 0
    steer_permille: int = 0
    duration_ms: int = 1

    def validate(self) -> None:
        if not -1000 <= self.throttle_permille <= 1000:
            raise ValueError(f"throttle_permille {self.throttle_permille} outside -1000..1000")
        if not -1000 <= self.steer_permille <= 1000:
            raise ValueError(f"steer_permille {self.steer_permille} outside -1000..1000")
        if not 1 <= self.duration_ms <= MOTION_MAX_DURATION_MS:
            raise ValueError(f"duration_ms {self.duration_ms} outside 1..{MOTION_MAX_DURATION_MS}")


@dataclass
class Gesture(_FixedMessage):
    TYPE: ClassVar[int] = MsgType.GESTURE
    FORMAT: ClassVar[str] = "<BhH"
    gesture_id: int = 0
    param: int = 0
    duration_ms: int = 0


@dataclass
class Stop(_FixedMessage):
    TYPE: ClassVar[int] = MsgType.STOP
    FORMAT: ClassVar[str] = "<B"
    reason: int = StopReason.USER


@dataclass
class Service(_FixedMessage):
    TYPE: ClassVar[int] = MsgType.SERVICE
    FORMAT: ClassVar[str] = "<Bi"
    op: int = 0
    arg: int = 0

    def validate(self) -> None:
        if self.op == ServiceOp.SET_THROTTLE_LIMIT and not 0 <= self.arg <= 1000:
            raise ValueError(f"throttle limit {self.arg} outside 0..1000")
        if self.op == ServiceOp.SET_TELEMETRY_PERIOD and not 20 <= self.arg <= 1000:
            raise ValueError(f"telemetry period {self.arg} outside 20..1000 ms")


@dataclass
class Telemetry(_FixedMessage):
    TYPE: ClassVar[int] = MsgType.TELEMETRY
    FORMAT: ClassVar[str] = "<IHHhhHhhHhhBBH"
    uptime_ms: int = 0
    vbat_drive_mv: int = 0
    vbat_logic_mv: int = 0
    throttle_target_permille: int = 0
    throttle_applied_permille: int = 0
    esc_pulse_us: int = 1500
    steer_target_permille: int = 0
    steer_pos_permille: int = STEER_POS_UNKNOWN
    steer_adc_raw: int = 0
    steer_drive_permille: int = 0
    speed_mm_s: int = 0
    state: int = State.BOOT
    flags: int = 0
    fault_flags: int = 0

    @property
    def steer_pos_known(self) -> bool:
        return self.steer_pos_permille != STEER_POS_UNKNOWN

    def has_flag(self, flag: Flag) -> bool:
        return bool(self.flags & flag)

    def has_fault(self, fault: Fault) -> bool:
        return bool(self.fault_flags & fault)

    def to_fields(self) -> dict[str, Any]:
        d = super().to_fields()
        d["state_name"] = enum_name(State, self.state)
        d["flag_names"] = flag_names(Flag, self.flags)
        d["fault_names"] = flag_names(Fault, self.fault_flags)
        return d


@dataclass
class Sectors(Message):
    TYPE: ClassVar[int] = MsgType.SECTORS
    distances_mm: tuple[int, ...] = ()

    def _pack(self) -> bytes:
        n = len(self.distances_mm)
        if n > 127:
            raise ValueError("too many sectors (max 127)")
        return struct.pack(f"<B{n}H", n, *self.distances_mm)

    @classmethod
    def decode(cls, payload: bytes) -> "Sectors":
        if not payload or len(payload) != 1 + 2 * payload[0]:
            raise ProtocolError(f"Sectors: bad payload length {len(payload)}")
        n = payload[0]
        return cls(tuple(struct.unpack(f"<{n}H", payload[1:])))

    def to_fields(self) -> dict[str, Any]:
        return {"distances_mm": list(self.distances_mm)}


@dataclass
class Event(_FixedMessage):
    TYPE: ClassVar[int] = MsgType.EVENT
    FORMAT: ClassVar[str] = "<IBi"
    uptime_ms: int = 0
    event_id: int = 0
    arg: int = 0

    def to_fields(self) -> dict[str, Any]:
        d = super().to_fields()
        d["event_name"] = enum_name(EventId, self.event_id)
        return d


@dataclass
class Info(_FixedMessage):
    TYPE: ClassVar[int] = MsgType.INFO
    FORMAT: ClassVar[str] = "<BBBBIHBB"
    proto_version: int = PROTO_VERSION
    fw_major: int = 0
    fw_minor: int = 0
    fw_patch: int = 0
    git_sha_short: int = 0
    throttle_limit_permille: int = 0
    reset_reason: int = 0
    board_role: int = 1

    @property
    def git_sha(self) -> str:
        """Hex commit prefix (the u32 value printed as 8 hex digits); 'unknown' when 0."""
        return f"{self.git_sha_short:08x}" if self.git_sha_short else "unknown"

    @property
    def fw_version(self) -> str:
        return f"{self.fw_major}.{self.fw_minor}.{self.fw_patch}"

    def to_fields(self) -> dict[str, Any]:
        d = super().to_fields()
        d["git_sha"] = self.git_sha
        d["fw_version"] = self.fw_version
        return d


@dataclass
class Log(Message):
    TYPE: ClassVar[int] = MsgType.LOG
    text: str = ""

    def _pack(self) -> bytes:
        raw = self.text.encode("utf-8")
        if not 1 <= len(raw) <= MAX_PAYLOAD:
            raise ValueError(f"log line must be 1..{MAX_PAYLOAD} bytes, got {len(raw)}")
        return raw

    @classmethod
    def decode(cls, payload: bytes) -> "Log":
        if not 1 <= len(payload) <= MAX_PAYLOAD:
            raise ProtocolError(f"Log: bad payload length {len(payload)}")
        return cls(payload.decode("utf-8", errors="replace"))

    def to_fields(self) -> dict[str, Any]:
        return {"text": self.text}


@dataclass
class Ack(_FixedMessage):
    TYPE: ClassVar[int] = MsgType.ACK
    FORMAT: ClassVar[str] = "<BB"
    acked_type: int = 0
    acked_seq: int = 0


@dataclass
class Nack(_FixedMessage):
    TYPE: ClassVar[int] = MsgType.NACK
    FORMAT: ClassVar[str] = "<BBB"
    nacked_type: int = 0
    nacked_seq: int = 0
    reason: int = 0

    def to_fields(self) -> dict[str, Any]:
        d = super().to_fields()
        d["reason_name"] = enum_name(NackReason, self.reason)
        return d


@dataclass
class UnknownMessage(Message):
    """Frame with a TYPE this tool does not decode (MOOD, FACE, future types)."""

    type_id: int = 0
    payload: bytes = b""

    def _pack(self) -> bytes:
        return self.payload

    def to_fields(self) -> dict[str, Any]:
        return {"payload_hex": self.payload.hex()}


MESSAGE_CLASSES: dict[int, type[Message]] = {
    cls.TYPE: cls  # type: ignore[misc]
    for cls in (Heartbeat, MotionCmd, Gesture, Stop, Service, Telemetry, Sectors, Event, Info, Log, Ack, Nack)
}


def decode_message(frame: Frame) -> Message:
    """Decode a frame payload. Raises ProtocolError on a length mismatch of a known TYPE."""
    cls = MESSAGE_CLASSES.get(frame.type)
    if cls is None:
        return UnknownMessage(frame.type, frame.payload)
    return cls.decode(frame.payload)
