import random

from cpctl.protocol import Frame, FrameParser, Heartbeat, MotionCmd, Stop, encode_frame


def hb(seq=0, up=1):
    return Heartbeat(up).to_frame(seq).encode()


def test_byte_by_byte_and_every_split_point():
    stream = hb(1) + MotionCmd(1, 2, 3).to_frame(2).encode() + Stop(0).to_frame(3).encode()
    p = FrameParser()
    got = []
    for b in stream:
        got += p.feed(bytes([b]))
    assert [f.seq for f in got] == [1, 2, 3]
    for cut in range(len(stream) + 1):
        p = FrameParser()
        got = p.feed(stream[:cut]) + p.feed(stream[cut:])
        assert [f.seq for f in got] == [1, 2, 3]
    assert p.crc_errors == 0 and p.dropped_bytes == 0


def test_boot_rom_text_is_skipped():
    garbage = b"ESP-ROM:esp32s3-20210327\r\nBuild:Mar 27 2021\r\nrst:0x1 (POWERON)\r\n"
    p = FrameParser()
    got = p.feed(garbage + hb(7) + garbage + hb(8))
    assert [f.seq for f in got] == [7, 8]
    assert p.dropped_bytes == 2 * len(garbage)
    assert p.crc_errors == 0


def test_trailing_sync_byte_is_kept_across_feeds():
    p = FrameParser()
    frame = hb(4)
    assert p.feed(b"\x00\x00" + frame[:1]) == []
    assert [f.seq for f in p.feed(frame[1:])] == [4]


def test_crc_failure_then_valid_frame():
    bad = bytearray(hb(1))
    bad[-1] ^= 0x01
    p = FrameParser()
    got = p.feed(bytes(bad) + hb(2))
    assert [f.seq for f in got] == [2]
    assert p.crc_errors == 1


def test_resync_finds_frame_beginning_inside_corrupt_frame():
    # A candidate header claiming LEN=8 swallows the next real frame as its payload; the CRC fails and the parser
    # must rescan from the byte after the candidate's first sync byte, not skip the whole candidate.
    inner = hb(9, 0xCAFE)
    stream = bytes([0xAA, 0x55, 0x01, 0x00, 0x08]) + inner
    p = FrameParser()
    got = p.feed(stream)
    assert [f.seq for f in got] == [9]
    assert p.crc_errors == 1


def test_resync_when_length_overshoots_following_frames():
    first, second, third = hb(1), hb(2), hb(3)
    stream = bytes([0xAA, 0x55, 0x7F, 0x00, 0xFF]) + first + second + third + bytes(300)
    p = FrameParser()
    got = p.feed(stream)
    assert [f.seq for f in got] == [1, 2, 3]


def test_aa_55_aa_55_run():
    p = FrameParser()
    # AA 55 AA 55 AA parses as a candidate with LEN=0xAA; it can only be rejected once 177 bytes are buffered
    got = p.feed(b"\xaa\x55" * 5 + hb(5))
    assert got == []
    got = p.feed(bytes(200))
    assert [f.seq for f in got] == [5]


def test_len_zero_and_len_255_frames():
    p = FrameParser()
    f0 = encode_frame(0x30, 1, b"")
    f255 = encode_frame(0x14, 2, bytes(range(255)))
    got = p.feed(f0 + f255)
    assert got == [Frame(0x30, 1, b""), Frame(0x14, 2, bytes(range(255)))]


def _fuzz_stream(rng):
    expected, out = [], bytearray()
    alphabet = [0xAA, 0x55, 0x00, 0xFF, 0x01, 0x04, 0x7E]
    for i in range(60):
        garbage = bytes(rng.choice(alphabet) if rng.random() < 0.7 else rng.randrange(256)
                        for _ in range(rng.randrange(0, 30)))
        out += garbage
        payload = bytes(rng.randrange(256) for _ in range(rng.randrange(0, 40)))
        frame = Frame(rng.randrange(256), i & 0xFF, payload)
        wire = bytearray(frame.encode())
        if rng.random() < 0.25:
            wire[rng.randrange(2, len(wire))] ^= 1 << rng.randrange(8)  # corrupt, may be undetectable -> skip below
            if FrameParser().feed(bytes(wire)):
                continue
            out += wire
            continue
        out += wire
        expected.append(frame)
    out += bytes(300)  # pushes any pending false long candidate to a decision
    return bytes(out), expected


def test_fuzz_fixed_seed_finds_every_valid_frame():
    for seed in (1, 2, 3, 4, 5):
        rng = random.Random(seed)
        stream, expected = _fuzz_stream(rng)
        p = FrameParser()
        got = p.feed(stream)
        assert got == expected, f"seed {seed}"
        # chunking must not change the result
        rng2 = random.Random(seed + 100)
        p2 = FrameParser()
        got2 = []
        i = 0
        while i < len(stream):
            n = rng2.randrange(1, 40)
            got2 += p2.feed(stream[i:i + n])
            i += n
        assert got2 == expected
        assert p2.crc_errors == p.crc_errors


def test_parser_never_raises_on_random_bytes():
    rng = random.Random(99)
    p = FrameParser()
    for _ in range(300):
        p.feed(bytes(rng.randrange(256) for _ in range(rng.randrange(1, 64))))
    assert p.pending <= 262
