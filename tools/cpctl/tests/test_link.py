import json
import time

import pytest

from cpctl.link import Link, MAX_MOTION_RETRIES, MemoryTransport, RequestTimeout
from cpctl.protocol import (
    Ack, Event, EventId, Frame, Info, Log, MotionCmd, MsgType, Nack, NackReason, Service, ServiceOp, Stop, Telemetry,
    encode_frame,
)
from cpctl.recorder import Recorder, read_records
from cpctl.sim import SimConfig, make_sim
from fakes import ScriptedDevice, wait_until


def make_link(on_frame=None, heartbeat=False, recorder=None):
    host, dev_t = MemoryTransport.pair()
    dev = ScriptedDevice(dev_t, on_frame)
    link = Link(host, recorder=recorder)
    link.start(heartbeat=heartbeat)
    return link, dev


def ack_for(d, f, nack=None):
    if nack is None:
        d.send(MsgType.ACK, Ack(f.type, f.seq).encode())
    else:
        d.send(MsgType.NACK, Nack(f.type, f.seq, nack).encode())


def test_request_acked_matches_type_and_seq():
    link, dev = make_link(lambda d, f: ack_for(d, f) if f.type == MsgType.STOP else None)
    r = link.request(Stop(0), timeout_s=0.5)
    assert r.ok and r.attempts == 1 and r.rtt_ms >= 0
    link.close(send_stop=False)
    dev.stop()


def test_ack_with_wrong_seq_or_type_is_ignored():
    def reply(d, f):
        d.send(MsgType.ACK, Ack(f.type, (f.seq + 1) & 0xFF).encode())
        d.send(MsgType.ACK, Ack(MsgType.MOTION_CMD, f.seq).encode())
    link, dev = make_link(reply)
    with pytest.raises(RequestTimeout):
        link.request(Stop(0), timeout_s=0.05, retries=0)
    link.close(send_stop=False)
    dev.stop()


def test_nack_is_returned_and_never_retried():
    link, dev = make_link(lambda d, f: ack_for(d, f, NackReason.BAD_VALUE))
    r = link.request(Service(ServiceOp.CLEAR_FAULT, 0), timeout_s=0.3)
    assert not r.ok and r.nack_reason == NackReason.BAD_VALUE and r.attempts == 1
    assert r.describe() == "NACK(BAD_VALUE)"
    assert len(dev.of_type(MsgType.SERVICE)) == 1
    link.close(send_stop=False)
    dev.stop()


def test_default_retry_policy_by_type():
    link, dev = make_link()
    with pytest.raises(RequestTimeout):
        link.request(Stop(0), timeout_s=0.03)
    assert len(dev.of_type(MsgType.STOP)) == 4          # 1 + 3 retries
    with pytest.raises(RequestTimeout):
        link.request(Service(ServiceOp.CLEAR_FAULT, 0), timeout_s=0.03)
    assert len(dev.of_type(MsgType.SERVICE)) == 3        # 1 + 2 retries
    with pytest.raises(RequestTimeout):
        link.request(Service(ServiceOp.STEER_CALIBRATE, 0), timeout_s=0.03)
    assert len(dev.of_type(MsgType.SERVICE)) == 4        # calibrate: no retry
    with pytest.raises(RequestTimeout):
        link.request(MotionCmd(100, 0, 1000), timeout_s=0.03)
    assert len(dev.of_type(MsgType.MOTION_CMD)) == 1     # motion: no retry by default
    assert link.stats.request_timeouts == 4
    link.close(send_stop=False)
    dev.stop()


def test_motion_retry_is_capped_and_shrinks_duration():
    link, dev = make_link()
    with pytest.raises(ValueError):
        link.request(MotionCmd(100, 0, 1000), retries=MAX_MOTION_RETRIES + 1)
    with pytest.raises(RequestTimeout):
        link.request(MotionCmd(100, 5, 1000), timeout_s=0.1, retries=1)
    frames = dev.of_type(MsgType.MOTION_CMD)
    assert len(frames) == 2
    d0 = MotionCmd.decode(frames[0].payload)
    d1 = MotionCmd.decode(frames[1].payload)
    assert d0.duration_ms == 1000 and 1 <= d1.duration_ms <= 900
    assert (d1.throttle_permille, d1.steer_permille) == (100, 5)
    link.close(send_stop=False)
    dev.stop()


def test_motion_retry_dropped_when_command_would_already_be_over():
    link, dev = make_link()
    with pytest.raises(RequestTimeout):
        link.request(MotionCmd(100, 0, 40), timeout_s=0.08, retries=1)
    assert len(dev.of_type(MsgType.MOTION_CMD)) == 1
    link.close(send_stop=False)
    dev.stop()


def test_late_ack_of_first_attempt_completes_the_request():
    state = {}

    def reply(d, f):
        if f.type != MsgType.STOP:
            return
        state.setdefault("first", f)
        if len(d.of_type(MsgType.STOP)) == 2:  # answer the FIRST attempt only after the retry arrived
            ack_for(d, state["first"])

    link, dev = make_link(reply)
    r = link.request(Stop(0), timeout_s=0.05)
    assert r.ok and r.attempts == 2
    link.close(send_stop=False)
    dev.stop()


def test_seq_counter_is_shared_by_all_sent_frames_and_wraps():
    link, dev = make_link(lambda d, f: None)
    for i in range(300):
        link.send_message(Stop(0))
    assert wait_until(lambda: len(dev.frames) == 300)
    assert [f.seq for f in dev.frames] == [i & 0xFF for i in range(300)]
    link.close(send_stop=False)
    dev.stop()


def test_send_is_thread_safe_seq_unique():
    import threading
    link, dev = make_link()
    def worker():
        for _ in range(50):
            link.send_message(Stop(0))
    ts = [threading.Thread(target=worker) for _ in range(4)]
    [t.start() for t in ts]
    [t.join() for t in ts]
    assert wait_until(lambda: len(dev.frames) == 200)
    seqs = [f.seq for f in dev.frames]
    assert seqs == [i & 0xFF for i in range(200)]
    link.close(send_stop=False)
    dev.stop()


def test_rx_seq_gap_crc_and_boot_reset_are_counted():
    link, dev = make_link()
    tel = lambda: Telemetry().encode()
    dev.send(MsgType.TELEMETRY, tel(), seq=10)
    dev.send(MsgType.TELEMETRY, tel(), seq=11)
    dev.send(MsgType.TELEMETRY, tel(), seq=14)       # 12, 13 lost
    bad = bytearray(encode_frame(MsgType.TELEMETRY, 15, tel()))
    bad[-1] ^= 0xFF
    dev.send_raw(b"ROM garbage\r\n" + bytes(bad))
    dev.send(MsgType.TELEMETRY, tel(), seq=16)       # 15 corrupt -> one missing
    dev.send(MsgType.EVENT, Event(0, EventId.BOOT, 1).encode(), seq=0)   # reboot: counter restarts
    dev.send(MsgType.TELEMETRY, tel(), seq=1)
    assert wait_until(lambda: link.stats.frames_rx == 6)
    s = link.stats
    assert s.seq_gap_events == 2 and s.seq_missing_frames == 3
    assert s.crc_errors == 1 and s.boot_events == 1
    link.close(send_stop=False)
    dev.stop()


def test_decode_error_is_recorded_not_fatal():
    link, dev = make_link()
    dev.send(MsgType.TELEMETRY, b"\x00" * 5)
    dev.send(MsgType.LOG, b"still alive")
    assert wait_until(lambda: link.stats.frames_rx == 2)
    assert link.stats.decode_errors == 1
    link.close(send_stop=False)
    dev.stop()


def test_wait_event_sees_history_and_subscription_gets_frames():
    link, dev = make_link()
    sub = link.subscribe()
    dev.send(MsgType.EVENT, Event(5, EventId.ESC_ARMED, 0).encode())
    assert sub.wait_for(lambda e: isinstance(e.msg, Event), 1.0) is not None
    got = link.wait_event(EventId.ESC_ARMED, 0.5)
    assert got is not None and got[1].uptime_ms == 5
    assert link.wait_event(EventId.BOOT, 0.05) is None
    link.close(send_stop=False)
    dev.stop()


def test_recorder_header_first_with_device_info_and_complete_records(tmp_path):
    path = str(tmp_path / "x.jsonl")
    host, sim = make_sim(SimConfig(git_sha_short=0xDEADBEEF))
    rec = Recorder(path, port="sim", baud=921600, argv=["cpctl", "x"])
    link = Link(host, recorder=rec)
    link.start()
    assert wait_until(lambda: link.stats.frames_rx >= 3)   # frames arrive BEFORE the header is written
    info = link.attach_info_to_log()
    assert info is not None
    link.mark("hello", n=1)
    link.close()
    rec.close()
    sim.stop()
    records = read_records(path)
    h = records[0]
    assert h["rec"] == "header" and h["tool"] == "cpctl" and h["port"] == "sim" and h["baud"] == 921600
    assert h["tool_version"] and h["device_info"]["git_sha"] == "deadbeef" and h["device_info"]["fw_version"] == "0.1.0"
    rx = [r for r in records if r.get("rec") == "frame" and r["dir"] == "rx"]
    tx = [r for r in records if r.get("rec") == "frame" and r["dir"] == "tx"]
    assert rx and tx
    r0 = rx[0]
    assert r0["type_name"] == "EVENT" and r0["fields"]["event_name"] == "BOOT"
    assert isinstance(r0["t_ns"], int) and r0["wall"].endswith("+00:00") and r0["raw"].startswith("aa55")
    assert bytes.fromhex(r0["raw"])[2] == r0["type"] and r0["len"] == 9
    assert any(r["type_name"] == "STOP" for r in tx)       # shutdown STOP was recorded
    assert any(r.get("rec") == "mark" and r["name"] == "hello" for r in records)
    assert records[-1]["rec"] == "footer" and records[-1]["stats"]["frames_rx"] > 0
    ts = [r["t_ns"] for r in rx]
    assert ts == sorted(ts)
    for line in open(path):
        json.loads(line)


def test_recorder_without_info_still_writes_attributable_header(tmp_path):
    path = str(tmp_path / "y.jsonl")
    rec = Recorder(path, port="COM9", baud=921600)
    rec.mark("early", 1)
    rec.close()
    records = read_records(path)
    assert records[0]["rec"] == "header" and records[0]["device_info"] is None
    assert "not received" in records[0]["device_info_note"]
    assert records[1]["name"] == "early"


def test_fetch_info_against_sim():
    host, sim = make_sim()
    link = Link(host)
    link.start()
    info = link.fetch_info()
    assert isinstance(info, Info) and info.git_sha == "a1b2c3d4" and link.info == info
    link.close()
    sim.stop()


def test_sim_acks_after_dropped_ack_with_retry():
    host, sim = make_sim(SimConfig(drop_acks=1))
    link = Link(host)
    link.start()
    r = link.request(Service(ServiceOp.CLEAR_FAULT, 0), timeout_s=0.1)
    assert r.ok and r.attempts == 2
    link.close()
    sim.stop()


def test_sim_nacks_bad_value_length_and_unknown_type():
    host, sim = make_sim()
    link = Link(host)
    link.start()
    with link.subscribe() as sub:
        s1, _ = link.send_frame(MsgType.MOTION_CMD, MotionCmd(1500, 0, 100).encode(validate=False))
        s2, _ = link.send_frame(MsgType.STOP, b"\x00\x00")
        s3, _ = link.send_frame(0x55, b"")
        got = {}
        while len(got) < 3:
            ev = sub.wait_for(lambda e: isinstance(e.msg, Nack), 1.0)
            assert ev is not None
            got[ev.msg.nacked_seq] = ev.msg
    assert got[s1].reason == NackReason.BAD_VALUE and got[s1].nacked_type == MsgType.MOTION_CMD
    assert got[s2].reason == NackReason.BAD_LENGTH
    assert got[s3].reason == NackReason.UNKNOWN_TYPE and got[s3].nacked_type == 0x55
    link.close()
    sim.stop()


def test_transport_failure_is_reported():
    host, dev_t = MemoryTransport.pair()
    link = Link(host)
    link.start(heartbeat=False)
    dev_t.close()
    assert wait_until(lambda: link.error is not None)
    with pytest.raises(Exception):
        link.request(Stop(0), timeout_s=0.1)
    link.close(send_stop=False)
