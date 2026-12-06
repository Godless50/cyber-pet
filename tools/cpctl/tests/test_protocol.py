import binascii
import random

import pytest

from cpctl.protocol import (
    Ack, Event, EventId, Fault, Flag, Frame, FrameParser, Gesture, Heartbeat, Info, Log, MotionCmd, Nack,
    NackReason, ProtocolError, Sectors, Service, ServiceOp, State, Stop, Telemetry, UnknownMessage,
    crc16_ccitt_false, decode_message, encode_frame, MESSAGE_CLASSES, STEER_POS_UNKNOWN,
)


def crc_bitwise(data: bytes) -> int:
    crc = 0xFFFF
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


def test_crc_check_value():
    assert crc16_ccitt_false(b"123456789") == 0x29B1


def test_crc_matches_independent_implementations():
    rng = random.Random(1)
    for n in (0, 1, 2, 7, 64, 255, 262):
        data = bytes(rng.randrange(256) for _ in range(n))
        assert crc16_ccitt_false(data) == crc_bitwise(data) == binascii.crc_hqx(data, 0xFFFF)


def test_crc_chunked_continuation():
    data = b"hello world, cyberpet"
    assert crc16_ccitt_false(data[10:], crc16_ccitt_false(data[:10])) == crc16_ccitt_false(data)


# (name, message, seq, golden frame hex). Payloads were laid out by hand from docs/protocol.md section 2 and the
# CRC computed with an independent implementation (binascii.crc_hqx); nothing here comes from cpctl.encode.
GOLDEN = [
    ("heartbeat", Heartbeat(0x01020304), 0, "aa5501000404030201254b"),
    ("motion", MotionCmd(500, -250, 1000), 5, "aa55020506f40106ffe8034b40"),
    ("stop", Stop(2), 255, "aa5504ff01029221"),
    ("service", Service(ServiceOp.SET_THROTTLE_LIMIT, 300), 7, "aa55060705032c0100004a2e"),
    ("telemetry", Telemetry(10000, 7784, 5000, 300, 150, 1500, -250, -240, 2048, -24, -1,
                            State.IDLE, 0x83, 0), 9,
     "aa5510091c10270000681e88132c019600dc0506ff10ff0008e8ffffff028300004b7d"),
    ("event", Event(1000, EventId.STEER_CALIB_DONE, (0x0DAF << 16) | 0x0A00), 3,
     "aa55120309e803000006000aaf0d9803"),
    ("info", Info(1, 0, 1, 2, 0xA1B2C3D4, 300, 3, 1), 1, "aa5513010c01000102d4c3b2a12c0103015155"),
    ("ack", Ack(2, 5), 10, "aa557e0a020205f32e"),
    ("nack", Nack(2, 5, NackReason.BAD_VALUE), 11, "aa557f0b03020502487b"),
    ("log", Log("hi"), 12, "aa55140c026869c20e"),
    ("sectors", Sectors((1000, 0xFFFF, 256)), 13, "aa55110d0703e803ffff0001a70a"),
]


@pytest.mark.parametrize("name,msg,seq,hexframe", GOLDEN, ids=[g[0] for g in GOLDEN])
def test_golden_frames(name, msg, seq, hexframe):
    golden = bytes.fromhex(hexframe)
    assert msg.to_frame(seq).encode() == golden
    parser = FrameParser()
    frames = parser.feed(golden)
    assert len(frames) == 1 and frames[0].type == msg.TYPE and frames[0].seq == seq
    assert decode_message(frames[0]) == msg


def test_golden_empty_payload_frame():
    assert encode_frame(0x30, 0, b"") == bytes.fromhex("aa553000000939")


def test_frame_size_is_len_plus_seven():
    for n in (0, 1, 28, 255):
        assert len(encode_frame(0x14, 3, bytes(n))) == n + 7


def test_encode_frame_limits():
    with pytest.raises(ValueError):
        encode_frame(1, 0, bytes(256))
    with pytest.raises(ValueError):
        encode_frame(1, 256, b"")
    with pytest.raises(ValueError):
        encode_frame(256, 0, b"")


def test_telemetry_layout_offsets():
    t = Telemetry(uptime_ms=0x04030201, vbat_drive_mv=0x0605, vbat_logic_mv=0x0807, throttle_target_permille=-2,
                  throttle_applied_permille=0x0C0B, esc_pulse_us=0x0E0D, steer_target_permille=0x100F,
                  steer_pos_permille=STEER_POS_UNKNOWN, steer_adc_raw=0x1413, steer_drive_permille=0x1615,
                  speed_mm_s=0x1817, state=0x19, flags=0x1A, fault_flags=0x1C1B)
    p = t.encode()
    assert len(p) == 28
    assert p[0:4] == bytes([1, 2, 3, 4]) and p[8:10] == b"\xfe\xff" and p[16:18] == b"\x00\x80"
    assert p[24] == 0x19 and p[25] == 0x1A and p[26:28] == bytes([0x1B, 0x1C])
    assert not Telemetry.decode(p).steer_pos_known


def test_roundtrip_all_messages_random():
    rng = random.Random(42)
    for _ in range(200):
        msgs = [
            Heartbeat(rng.randrange(2**32)),
            MotionCmd(rng.randint(-1000, 1000), rng.randint(-1000, 1000), rng.randint(1, 2000)),
            Gesture(rng.randint(1, 7), rng.randint(-32768, 32767), rng.randrange(65536)),
            Stop(rng.randrange(256)),
            Service(rng.randint(1, 5), rng.randint(-2**31, 2**31 - 1)),
            Telemetry(rng.randrange(2**32), rng.randrange(65536), rng.randrange(65536), rng.randint(-32768, 32767),
                      rng.randint(-32768, 32767), rng.randrange(65536), rng.randint(-32768, 32767),
                      rng.randint(-32768, 32767), rng.randrange(65536), rng.randint(-32768, 32767),
                      rng.randint(-32768, 32767), rng.randrange(256), rng.randrange(256), rng.randrange(65536)),
            Event(rng.randrange(2**32), rng.randrange(256), rng.randint(-2**31, 2**31 - 1)),
            Info(rng.randrange(256), rng.randrange(256), rng.randrange(256), rng.randrange(256), rng.randrange(2**32),
                 rng.randrange(65536), rng.randrange(256), rng.randrange(256)),
            Ack(rng.randrange(256), rng.randrange(256)),
            Nack(rng.randrange(256), rng.randrange(256), rng.randrange(256)),
            Sectors(tuple(rng.randrange(65536) for _ in range(rng.randrange(0, 20)))),
            Log("x" * rng.randint(1, 255)),
        ]
        for m in msgs:
            seq = rng.randrange(256)
            frame = FrameParser().feed(m.to_frame(seq, validate=False).encode())
            assert len(frame) == 1
            assert decode_message(frame[0]) == m


def test_every_defined_message_class_is_registered():
    assert set(MESSAGE_CLASSES) == {0x01, 0x02, 0x03, 0x04, 0x06, 0x10, 0x11, 0x12, 0x13, 0x14, 0x7E, 0x7F}


@pytest.mark.parametrize("cls,length", [(Heartbeat, 4), (MotionCmd, 6), (Gesture, 5), (Stop, 1), (Service, 5),
                                        (Telemetry, 28), (Event, 9), (Info, 12), (Ack, 2), (Nack, 3)])
def test_decode_rejects_wrong_length(cls, length):
    cls.decode(bytes(length))
    for bad in (0, length - 1, length + 1):
        if bad != length:
            with pytest.raises(ProtocolError):
                cls.decode(bytes(bad))


def test_sectors_and_log_length_rules():
    with pytest.raises(ProtocolError):
        Sectors.decode(b"")
    with pytest.raises(ProtocolError):
        Sectors.decode(b"\x02\x01\x00")
    with pytest.raises(ProtocolError):
        Log.decode(b"")
    with pytest.raises(ValueError):
        Log("").encode()
    with pytest.raises(ValueError):
        Log("a" * 256).encode()


def test_unknown_type_decodes_to_unknown_message():
    m = decode_message(Frame(0x21, 1, b"\x01\x02"))
    assert isinstance(m, UnknownMessage) and m.payload == b"\x01\x02"


@pytest.mark.parametrize("thr,steer,dur,ok", [
    (0, 0, 1, True), (1000, 1000, 2000, True), (-1000, -1000, 2000, True),
    (1001, 0, 100, False), (-1001, 0, 100, False), (0, 1001, 100, False), (0, -1001, 100, False),
    (0, 0, 0, False), (0, 0, 2001, False), (0, 0, 65535, False),
])
def test_motion_cmd_range_validation(thr, steer, dur, ok):
    m = MotionCmd(thr, steer, dur)
    if ok:
        m.encode()
    else:
        with pytest.raises(ValueError):
            m.encode()
        # the escape hatch exists so tests can provoke NACK(BAD_VALUE) from the device
        assert len(m.encode(validate=False)) == 6


def test_motion_cmd_unrepresentable_value_is_value_error():
    with pytest.raises(ValueError):
        MotionCmd(40000, 0, 100).encode(validate=False)


def test_service_validation():
    Service(ServiceOp.SET_THROTTLE_LIMIT, 1000).encode()
    with pytest.raises(ValueError):
        Service(ServiceOp.SET_THROTTLE_LIMIT, 1001).encode()
    with pytest.raises(ValueError):
        Service(ServiceOp.SET_TELEMETRY_PERIOD, 19).encode()
    Service(ServiceOp.SET_TELEMETRY_PERIOD, 20).encode()


def test_enum_values_match_contract():
    assert [s.value for s in State] == [0, 1, 2, 3, 4, 5]
    assert Flag.ESC_ARMED == 0x80 and Flag.HEARTBEAT_OK == 1
    assert Fault.LINK_RX_OVERFLOW == 16
    assert EventId.MOTION_EXPIRED == 13
    assert NackReason.BUSY == 7


def test_info_and_telemetry_names():
    assert Info(1, 0, 1, 2, 0xA1B2C3D4, 0, 0, 1).git_sha == "a1b2c3d4"
    assert Info(1, 0, 1, 2, 0, 0, 0, 1).git_sha == "unknown"
    f = Telemetry(state=State.ESTOP, flags=0x81, fault_flags=0x01).to_fields()
    assert f["state_name"] == "ESTOP" and f["flag_names"] == ["HEARTBEAT_OK", "ESC_ARMED"]
    assert f["fault_names"] == ["STEER_STALL"]
