"""Cross-check against the C implementation (components/cp_proto) through the cp_frame_dump tool.

Contract: docs/protocol.md section 4. The binary is located through the environment variable CP_FRAME_DUMP or in
common build directories; the test is skipped (with the searched locations) when it is absent."""

import glob
import os
import random
import subprocess

import pytest

from cpctl.protocol import (
    Ack, Event, Frame, FrameParser, Gesture, Heartbeat, Info, Log, MotionCmd, Nack, Sectors, Service, Stop, Telemetry,
    encode_frame,
)

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))


def find_binary():
    searched = []
    env = os.environ.get("CP_FRAME_DUMP")
    if env:
        searched.append(f"$CP_FRAME_DUMP={env}")
        if os.path.isfile(env) and os.access(env, os.X_OK):
            return env, searched
    names = ("cp_frame_dump", "cp_frame_dump.exe")
    patterns = []
    for base in ("build", "build-host", "build_host", "out", "cmake-build-debug", "cmake-build-release",
                 os.path.join("components", "cp_proto", "build"), os.path.join("tests", "build"),
                 os.path.join("tests", "host", "build")):
        for n in names:
            patterns += [os.path.join(REPO, base, n), os.path.join(REPO, base, "**", n)]
    searched.append("<repo>/{build,build-host,out,components/cp_proto/build,...}/**/cp_frame_dump[.exe]")
    for pat in patterns:
        for hit in glob.glob(pat, recursive=True):
            if os.path.isfile(hit) and os.access(hit, os.X_OK):
                return hit, searched
    return None, searched


BINARY, SEARCHED = find_binary()
pytestmark = pytest.mark.skipif(
    BINARY is None,
    reason="cp_frame_dump not found (searched: " + "; ".join(SEARCHED) + "). Build it with the host CMake build of "
           "components/cp_proto or set CP_FRAME_DUMP=/path/to/cp_frame_dump")


def dump(lines):
    proc = subprocess.run([BINARY], input="\n".join(lines) + "\n", capture_output=True, text=True, timeout=30)
    assert proc.returncode == 0, proc.stderr
    return proc.stdout.splitlines()


def expected_line(frame_bytes):
    frames = FrameParser().feed(frame_bytes)
    if len(frames) != 1:
        return "ERR"
    f = frames[0]
    return f"OK {f.type:02x} {f.seq:02x} {len(f.payload)} {f.payload.hex() or '-'}"


def sample_frames():
    rng = random.Random(2024)
    msgs = [Heartbeat(0xDEADBEEF), MotionCmd(-1000, 1000, 2000), Gesture(3, -5, 300), Stop(1),
            Service(3, -123456), Telemetry(1, 2, 3, -4, 5, 1500, -7, -32768, 9, -10, -11, 4, 0x81, 0x11),
            Event(77, 6, -2), Info(1, 0, 1, 2, 0xA1B2C3D4, 300, 3, 1), Ack(2, 9), Nack(2, 9, 6),
            Sectors((1, 0xFFFF, 3)), Log("boot ok")]
    out = [m.to_frame(i * 37 & 0xFF, validate=False).encode() for i, m in enumerate(msgs)]
    out.append(encode_frame(0x30, 5, b""))                       # LEN 0
    out.append(encode_frame(0x14, 6, bytes(range(255))))         # LEN 255
    for _ in range(40):
        out.append(encode_frame(rng.randrange(256), rng.randrange(256),
                                bytes(rng.randrange(256) for _ in range(rng.randrange(0, 60)))))
    return out


def test_valid_frames_match_python_expectation():
    frames = sample_frames()
    out = dump([f.hex() for f in frames])
    assert out == [expected_line(f) for f in frames]
    assert all(line.startswith("OK ") for line in out)


def test_hex_formatting_variants_are_accepted():
    f = Heartbeat(0x01020304).to_frame(1).encode()
    spaced = " ".join(f"{b:02X}" for b in f)
    assert dump([spaced, f.hex().upper(), "", f.hex()]) == [expected_line(f)] * 3


def test_corrupt_frames_are_reported_as_err():
    rng = random.Random(5)
    frames = sample_frames()[:14]
    bad = []
    for f in frames:
        b = bytearray(f)
        i = rng.randrange(2, len(b))
        b[i] ^= 0x10
        bad.append(bytes(b))
    out = dump([b.hex() for b in bad])
    assert out == [expected_line(b) for b in bad]
    assert out.count("ERR") == len(bad)


def test_resync_behaviour_matches_c_parser():
    inner = Heartbeat(0xCAFE).to_frame(9).encode()
    cases = [
        b"ESP-ROM boot text\r\n" + inner,
        bytes([0xAA, 0x55, 0x01, 0x00, 0x08]) + inner,          # candidate swallowing a real frame
        bytes([0xAA, 0xAA, 0x55]) + inner,
        inner + inner,                                          # two frames on one line: a fresh parser per line
    ]
    out = dump([c.hex() for c in cases])
    # reference: what the Python parser extracts from each line, printed in the contract format
    expected = []
    for c in cases:
        frames = FrameParser().feed(c)
        expected += [f"OK {f.type:02x} {f.seq:02x} {len(f.payload)} {f.payload.hex() or '-'}" for f in frames] or ["ERR"]
    assert out == expected
