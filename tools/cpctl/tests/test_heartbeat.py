import random
import threading
import time

from cpctl.link import HeartbeatLoop, HeartbeatTicker, Link, MemoryTransport
from cpctl.protocol import FrameParser, Heartbeat, MsgType, Stop
from fakes import FakeClock, ScriptedDevice, wait_until

PERIOD = 100_000_000


def run_loop(clock, n):
    sends = []
    stop = threading.Event()
    ticker = HeartbeatTicker(PERIOD, clock.now)
    loop = HeartbeatLoop(clock, ticker, lambda: sends.append(clock.now), stop)
    for _ in range(n):
        assert loop.step()
    return sends, ticker


def test_ideal_clock_sends_exactly_on_grid():
    clock = FakeClock()
    t0 = clock.now
    sends, ticker = run_loop(clock, 1000)
    assert sends == [t0 + k * PERIOD for k in range(1000)]
    assert ticker.skipped == 0


def test_wake_jitter_does_not_accumulate_as_drift():
    rng = random.Random(7)
    clock = FakeClock(lateness=lambda: rng.randrange(0, 30_000_000))
    t0 = clock.now
    sends, ticker = run_loop(clock, 2000)
    offsets = [s - (t0 + k * PERIOD) for k, s in enumerate(sends)]
    assert min(offsets) >= 0 and max(offsets) < 30_000_000  # bounded by one wake-up lateness, no growth
    assert ticker.skipped == 0


def test_long_stall_skips_slots_instead_of_bursting_and_returns_to_grid():
    late = iter([0, 350_000_000] + [0] * 100)
    clock = FakeClock(lateness=lambda: next(late))
    t0 = clock.now
    sends, ticker = run_loop(clock, 30)
    assert ticker.skipped == 2
    after = sends[2:]
    assert all((s - t0) % PERIOD == 0 for s in after[2:])  # back on the original grid
    stalled = sends[1]
    assert stalled - t0 == 100_000_000 + 350_000_000  # the late beat itself


def test_stop_event_ends_loop():
    clock = FakeClock()
    stop = threading.Event()
    stop.set()
    loop = HeartbeatLoop(clock, HeartbeatTicker(PERIOD, clock.now), lambda: None, stop)
    assert loop.step() is False


def test_real_heartbeat_period_over_memory_transport():
    host, dev_t = MemoryTransport.pair()
    dev = ScriptedDevice(dev_t)
    link = Link(host)
    link.start()
    time.sleep(1.05)
    link.close(send_stop=False)
    hbs = [t for f, t in zip(dev.frames, dev.times) if f.type == MsgType.HEARTBEAT]
    dev.stop()
    assert 9 <= len(hbs) <= 12
    dts = [b - a for a, b in zip(hbs, hbs[1:])]
    assert all(0.05 < d < 0.2 for d in dts)
    assert abs(sum(dts) / len(dts) - 0.1) < 0.01


def test_heartbeat_uptime_field_is_monotonic_and_seq_increments():
    host, dev_t = MemoryTransport.pair()
    dev = ScriptedDevice(dev_t)
    link = Link(host, heartbeat_period_ms=20)
    link.start()
    time.sleep(0.4)
    link.close(send_stop=False)
    dev.stop()
    hbs = [Heartbeat.decode(f.payload).sender_uptime_ms for f in dev.frames if f.type == MsgType.HEARTBEAT]
    assert hbs == sorted(hbs) and len(hbs) >= 10
    seqs = [f.seq for f in dev.frames]
    assert seqs == [(seqs[0] + i) & 0xFF for i in range(len(seqs))]


def test_pause_returns_last_tx_time_and_stops_heartbeats():
    host, dev_t = MemoryTransport.pair()
    dev = ScriptedDevice(dev_t)
    link = Link(host, heartbeat_period_ms=20)
    assert link.pause_heartbeat() is None
    link.resume_heartbeat()
    link.start()
    assert wait_until(lambda: len(dev.of_type(MsgType.HEARTBEAT)) >= 3)
    t_last = link.pause_heartbeat()
    n = len(dev.of_type(MsgType.HEARTBEAT))
    time.sleep(0.15)
    assert len(dev.of_type(MsgType.HEARTBEAT)) in (n, n + 0)  # nothing more after pause returned (in-flight one counted)
    assert t_last is not None and t_last <= link.clock.monotonic_ns()
    link.resume_heartbeat()
    assert wait_until(lambda: len(dev.of_type(MsgType.HEARTBEAT)) > n)
    link.close(send_stop=False)
    dev.stop()


def test_close_sends_stop_last_and_no_heartbeat_after_it():
    host, dev_t = MemoryTransport.pair()

    def ack(d, f):
        if f.type == MsgType.STOP:
            from cpctl.protocol import Ack
            d.send(Ack.TYPE, Ack(f.type, f.seq).encode())

    dev = ScriptedDevice(dev_t, ack)
    link = Link(host, heartbeat_period_ms=10)
    link.start()
    time.sleep(0.1)
    link.close()
    time.sleep(0.05)
    dev.stop()
    assert dev.frames[-1].type == MsgType.STOP
    assert len(dev.of_type(MsgType.STOP)) == 1
    assert Stop.decode(dev.frames[-1].payload).reason == 0
