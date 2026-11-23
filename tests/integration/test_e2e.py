"""End-to-end: the REAL C logic (cp_control + cp_proto, via tests/integration/virtual_s3) driven by the REAL
Python tool (tools/cpctl: Link, session, scenarios and the CLI) over a pseudo-terminal.

Timing here is a host simulation (CLOCK_MONOTONIC, 200 Hz tick of a Linux process), not the ESP32.
Mismatches between cpctl's expectations and the C behaviour are kept visible as strict xfail tests with the
reason; see README.md. Run:  python -m pytest tests/integration -v
"""
from __future__ import annotations

import contextlib
import json
import os
import shutil
import signal
import statistics
import struct
import subprocess
import sys
import threading
import time
from pathlib import Path

import pytest

if os.name != "posix":
    pytest.skip("virtual_s3 needs POSIX pseudo-terminals (posix_openpt); run these tests on Linux/macOS/WSL",
                allow_module_level=True)

from conftest import REPORT  # noqa: E402

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
CPCTL_DIR = REPO / "tools" / "cpctl"
sys.path.insert(0, str(CPCTL_DIR))

pytest.importorskip("serial", reason="pyserial is required by cpctl (pip install pyserial)")

from cpctl.link import DEFAULT_BAUD, RequestTimeout  # noqa: E402
from cpctl.protocol import (  # noqa: E402
    STEER_POS_UNKNOWN, Ack, Event, EventId, Fault, Flag, Info, Log, MotionCmd, Nack, NackReason, Service,
    ServiceOp, State, Stop, StopReason,
)
from cpctl.recorder import read_records  # noqa: E402
from cpctl.scenarios import ensure_ready, wait_telemetry  # noqa: E402
from cpctl.session import open_session  # noqa: E402

BAUD = DEFAULT_BAUD  # 921600: accepted by the pty as is, no harness workaround needed


# =============================================================================================== build / process

@pytest.fixture(scope="session")
def virtual_s3_bin(tmp_path_factory):
    env = os.environ.get("VIRTUAL_S3")
    if env:
        if not os.access(env, os.X_OK):
            pytest.fail(f"VIRTUAL_S3={env} is not an executable")
        return env
    if not (shutil.which("cmake") and (shutil.which("gcc") or shutil.which("cc"))):
        pytest.skip("cmake and a host C compiler (gcc/cc) are required to build virtual_s3")
    build = HERE / "build"
    for cmd in (["cmake", "-S", str(HERE), "-B", str(build), "-DCMAKE_BUILD_TYPE=Debug"],
                ["cmake", "--build", str(build), "--target", "virtual_s3"]):
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            pytest.fail(f"building virtual_s3 failed:\n{r.stdout}\n{r.stderr}")
    return str(build / "virtual_s3")


class VirtualS3:
    def __init__(self, binary: str, args: tuple[str, ...], workdir: Path) -> None:
        workdir.mkdir(parents=True, exist_ok=True)
        self.trace_path = workdir / "trace.txt"
        self.err_path = workdir / "stderr.txt"
        self._err = open(self.err_path, "w")
        self.proc = subprocess.Popen([binary, *args, "--trace", str(self.trace_path)], stdin=subprocess.PIPE,
                                     stdout=subprocess.PIPE, stderr=self._err, text=True)
        self.port = self.proc.stdout.readline().strip()
        assert self.port.startswith("/dev/"), f"virtual_s3 did not print a pty path: {self.port!r}"
        self.stderr = ""
        self.stats: dict[str, int] = {}

    def cmd(self, line: str) -> None:
        self.proc.stdin.write(line + "\n")
        self.proc.stdin.flush()

    def trace(self) -> list[tuple[int, str, int]]:
        out = []
        for line in self.trace_path.read_text().splitlines():
            p = line.split()
            if len(p) == 3:
                out.append((int(p[0]), p[1], int(p[2])))
        return out

    def close(self) -> None:
        if self.proc.poll() is None:
            self.proc.send_signal(signal.SIGTERM)
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
        self._err.close()
        self.stderr = self.err_path.read_text()
        for line in self.stderr.splitlines():
            if line.startswith("virtual_s3 stats:"):
                self.stats = {k: int(v) for k, v in (kv.split("=") for kv in line.split()[2:])}


def _finish(vs: VirtualS3, name: str) -> None:
    vs.close()
    bad = vs.proc.returncode != 0 or "Sanitizer" in vs.stderr or "runtime error" in vs.stderr
    if vs.stats:
        REPORT.append(f"[{name}] host loop: max_period={vs.stats.get('max_period_us')} us, "
                      f">10ms={vs.stats.get('>10ms')}, >25ms={vs.stats.get('>25ms')}, "
                      f"overruns={vs.stats.get('overruns')}, crc={vs.stats.get('crc')}, "
                      f"idle_flushes={vs.stats.get('idle_flushes')}, rx_queue_drops={vs.stats.get('rx_queue_drops')}")
    assert not bad, f"virtual_s3 exited with {vs.proc.returncode}:\n{vs.stderr[-3000:]}"


@pytest.fixture
def s3_factory(virtual_s3_bin, request, tmp_path):
    made: list[tuple[VirtualS3, str]] = []

    def make(*args: str) -> VirtualS3:
        vs = VirtualS3(virtual_s3_bin, args, tmp_path / f"s3_{len(made)}")
        made.append((vs, f"{request.node.name} {' '.join(args)}".strip()))
        return vs

    yield make
    for vs, name in made:
        _finish(vs, name)


@pytest.fixture(scope="module")
def shared(virtual_s3_bin, tmp_path_factory):
    vs = VirtualS3(virtual_s3_bin, (), tmp_path_factory.mktemp("shared"))
    yield vs
    _finish(vs, "shared instance")


# ====================================================================================================== helpers

@contextlib.contextmanager
def session(port: str, heartbeat: bool = True, info: bool = False, log: str | None = None):
    with open_session(port, BAUD, log_path=log, request_info=info, heartbeat=heartbeat) as link:
        yield link


def cli(port: str, *args: str, cwd: Path, timeout: float = 120.0) -> subprocess.CompletedProcess:
    env = dict(os.environ, PYTHONPATH=str(CPCTL_DIR), PYTHONUNBUFFERED="1")
    return subprocess.run([sys.executable, "-m", "cpctl", "--port", port, *args], capture_output=True, text=True,
                          timeout=timeout, env=env, cwd=cwd)


def ready(link) -> None:
    ensure_ready(link, lambda _m: None, timeout_s=15.0)


def wait_tel(link, pred, timeout: float = 3.0, since_ns: int | None = None):
    t = wait_telemetry(link, pred, timeout, since_ns)
    if t is None:
        lt = link.last_telemetry
        pytest.fail(f"telemetry condition not reached within {timeout} s; last telemetry: {lt[1] if lt else None}")
    return t


def last_tel(link):
    lt = link.last_telemetry
    assert lt is not None, "no telemetry"
    return lt[1]


def event(link, event_id, timeout: float = 3.0, since_ns: int = 0) -> Event:
    r = link.wait_event(event_id, timeout, since_ns)
    assert r is not None, f"EVENT {EventId(event_id).name} not seen within {timeout} s"
    return r[1]


def raw_request(link, type_: int, payload: bytes, timeout: float = 0.5):
    """Send an arbitrary frame (bypassing cpctl's message validation) and return ('ack'|'nack'|None, reason)."""
    with link.subscribe() as sub:
        seq, _ = link.send_frame(type_, payload)

        def mine(e) -> bool:
            m = e.msg
            return (isinstance(m, Ack) and (m.acked_type, m.acked_seq) == (type_, seq)) or \
                   (isinstance(m, Nack) and (m.nacked_type, m.nacked_seq) == (type_, seq))

        ev = sub.wait_for(mine, timeout)
    if ev is None:
        return None, None
    return ("ack", None) if isinstance(ev.msg, Ack) else ("nack", ev.msg.reason)


def motion(th: int, st: int, ms: int) -> bytes:
    return struct.pack("<hhH", th, st, ms)


def service(op: int, arg: int = 0) -> bytes:
    return struct.pack("<Bi", op, arg)


def nack_name(r) -> str:
    return NackReason(r[1]).name if r[0] == "nack" else str(r[0])


def stats_line(vals: list[float]) -> str:
    v = sorted(vals)
    p95 = v[min(len(v) - 1, int(round(0.95 * (len(v) - 1))))]
    return (f"n={len(v)} min={v[0]:.1f} median={statistics.median(v):.1f} mean={statistics.fmean(v):.1f} "
            f"p95={p95:.1f} max={v[-1]:.1f} ms")


# ================================================================================================= link / info

def test_info_cli_and_boot_sequence(s3_factory, tmp_path):
    """INFO on request through the CLI; BOOT event + INFO unprompted at start-up, with consistent SEQ."""
    s3 = s3_factory("--boot-delay-ms", "1500", "--reset-reason", "3")
    with session(s3.port) as link:  # connected before the 'power-up'
        sub = link.subscribe(replay=True)
        boot = link.wait_event(EventId.BOOT, 5.0)
        assert boot is not None, "no EVENT BOOT after power-up"
        assert boot[1].arg == 3, "BOOT arg must be the reset reason"
        info = sub.wait_for(lambda e: isinstance(e.msg, Info), 2.0)
        assert info is not None, "no unprompted INFO at start-up (docs/protocol.md section 3)"
        assert info.msg.proto_version == 1 and info.msg.board_role == 1 and info.msg.reset_reason == 3
        assert info.msg.throttle_limit_permille == 200
        logs = []
        end = time.monotonic() + 0.5
        while time.monotonic() < end:
            e = sub.get(0.1)
            if e is not None and isinstance(e.msg, Log):
                logs.append(e.msg.text)
        assert any("throttle limit" in t for t in logs), f"firmware LOG lines not received: {logs}"
        assert link.stats.crc_errors == 0 and link.stats.decode_errors == 0
    r = cli(s3.port, "info", cwd=tmp_path)
    assert r.returncode == 0, r.stderr
    assert "proto=1" in r.stdout and "fw=0.1.0" in r.stdout and "throttle_limit=200" in r.stdout, r.stdout
    sha = [w for w in r.stdout.split() if w.startswith("git=")][0][4:]
    assert len(sha) == 8 and int(sha, 16) >= 0  # %08x rendering of the u32


def test_seq_continuity_and_telemetry_period(shared):
    with session(shared.port) as link:
        ready(link)
        n0 = link.stats.frames_rx
        t0 = time.monotonic()
        time.sleep(2.0)
        dt = time.monotonic() - t0
        tel_rate = (link.stats.rx_by_type.get("TELEMETRY", 0))
        assert link.stats.seq_missing_frames == 0, "S3 SEQ must be gapless on a quiet link"
        assert link.stats.crc_errors == 0
        # default period 50 ms -> ~20 frames/s
        got = link.stats.frames_rx - n0
        assert 0.8 * 20 * dt <= got <= 1.3 * 20 * dt, f"{got} frames in {dt:.2f} s"
        assert tel_rate > 0
        r = link.request(Service(ServiceOp.SET_TELEMETRY_PERIOD, 100))
        assert r.ok
        n1 = link.stats.rx_by_type.get("TELEMETRY", 0)
        time.sleep(2.0)
        got = link.stats.rx_by_type.get("TELEMETRY", 0) - n1
        assert 15 <= got <= 25, f"telemetry period 100 ms -> expected ~20 frames in 2 s, got {got}"
        assert link.request(Service(ServiceOp.SET_TELEMETRY_PERIOD, 50)).ok


def test_set_limit_clamped_to_ceiling(shared, tmp_path):
    r = cli(shared.port, "set-limit", "800", cwd=tmp_path)
    assert r.returncode == 0, r.stderr
    assert "throttle_limit=300" in r.stdout, r.stdout  # compile-time ceiling 300
    r = cli(shared.port, "set-limit", "200", cwd=tmp_path)
    assert r.returncode == 0 and "throttle_limit=200" in r.stdout, r.stdout


# ======================================================================================================= arming

def test_arming_wait_and_not_ready(s3_factory, tmp_path):
    """3 s neutral hold: state ARMING, no ESC_ARMED flag, MOTION_CMD -> NACK(NOT_READY); then ESC_ARMED event."""
    s3 = s3_factory("--boot-delay-ms", "600")
    with session(s3.port) as link:
        boot = event(link, EventId.BOOT, 5.0)
        t = wait_tel(link, lambda t: t.state == State.ARMING)
        assert not t.flags & Flag.ESC_ARMED and t.esc_pulse_us == 1500
        resp = link.request(MotionCmd(100, 0, 500))
        assert (resp.kind, resp.nack_reason) == ("nack", NackReason.NOT_READY), resp.describe()
        armed = event(link, EventId.ESC_ARMED, 6.0)
        hold = armed.uptime_ms - boot.uptime_ms
        REPORT.append(f"[arming] ESC_ARMED {hold} ms after BOOT (device clock)")
        assert 3000 <= hold <= 3100, hold
        t = wait_tel(link, lambda t: t.state == State.IDLE)
        assert t.flags & Flag.ESC_ARMED and t.flags & Flag.HEARTBEAT_OK
        assert link.request(MotionCmd(100, 0, 300)).ok


def test_cli_drive_waits_for_arming(s3_factory, tmp_path):
    """`cpctl drive` right after power-up must wait for the ESC (README: up to 15 s) instead of failing."""
    s3 = s3_factory()
    t0 = time.monotonic()
    r = cli(s3.port, "drive", "--throttle", "100", "--ms", "600", cwd=tmp_path)
    took = time.monotonic() - t0
    assert r.returncode == 0, (r.stdout, r.stderr)
    assert "drive finished" in r.stdout
    assert took >= 2.5, f"drive returned after {took:.1f} s, before the 3 s arming hold could have ended"


def test_cli_test_arming_scenario(s3_factory, tmp_path):
    """`cpctl test arming` waits for BOOT: the harness power-cycles the virtual S3 (stdin 'reboot')."""
    s3 = s3_factory()
    out = tmp_path / "arming"
    threading.Timer(1.5, lambda: s3.cmd("reboot")).start()
    r = cli(s3.port, "test", "arming", "--wait-boot-s", "20", "--out-dir", str(out), cwd=tmp_path, timeout=60)
    assert r.returncode == 0, (r.stdout, r.stderr)
    summary = json.loads(next(out.glob("arming_*.summary.json")).read_text())
    assert summary["pass"] and summary["boot_seen"] and summary["armed_seen"], summary
    assert "ARMING TALLY" in r.stdout
    REPORT.append(f"[arming scenario] arming_ms_device={summary['arming_ms_device']} host={summary['arming_ms_host']}")


# ================================================================================ steering calibration (SERVICE)

def test_steer_calibration_through_service(s3_factory):
    s3 = s3_factory("--no-calibration")
    with session(s3.port) as link:
        ready(link)
        t = last_tel(link)
        assert not t.flags & Flag.STEER_CALIBRATED and t.steer_pos_permille == STEER_POS_UNKNOWN
        assert link.request(MotionCmd(0, 300, 500)).nack_reason == NackReason.NOT_READY
        assert link.request(MotionCmd(0, 0, 200)).ok, "steer 0 is not a steering request and must be accepted"
        since = link.clock.monotonic_ns()
        assert link.request(Service(ServiceOp.STEER_CALIBRATE, 0)).ok
        t = wait_tel(link, lambda t: t.flags & Flag.STEER_CALIBRATING)
        assert not t.flags & Flag.STEER_CALIBRATED
        r = link.request(MotionCmd(0, 0, 200))
        assert (r.kind, r.nack_reason) == ("nack", NackReason.BUSY), r.describe()
        r = link.request(Service(ServiceOp.STEER_CALIBRATE, 0))
        assert (r.kind, r.nack_reason) == ("nack", NackReason.BUSY), r.describe()
        t_start = time.monotonic()
        done = event(link, EventId.STEER_CALIB_DONE, 40.0, since)
        REPORT.append(f"[calibration] took {time.monotonic() - t_start:.1f} s, "
                      f"adc_min={(done.arg >> 16) & 0xFFFF} adc_max={done.arg & 0xFFFF} (plant stops 800/3200)")
        lo, hi = (done.arg >> 16) & 0xFFFF, done.arg & 0xFFFF
        assert 780 <= lo <= 900 and 3100 <= hi <= 3220, (lo, hi)
        assert link.wait_event(EventId.STEER_CALIB_FAILED, 0.0, since) is None
        t = wait_tel(link, lambda t: t.flags & Flag.STEER_CALIBRATED and not t.flags & Flag.STEER_CALIBRATING)
        assert t.steer_pos_permille != STEER_POS_UNKNOWN and abs(t.steer_pos_permille) <= 40
        assert t.fault_flags == 0
        adc_centre = t.steer_adc_raw
        assert link.request(MotionCmd(0, 500, 2000)).ok
        t = wait_tel(link, lambda t: abs(t.steer_pos_permille - 500) <= 30, 4.0)
        assert t.steer_adc_raw > adc_centre + 400, "right (+) must raise the pot reading (right_is_adc_high)"
        assert link.request(MotionCmd(0, 800, 500)).ok


def test_cli_calibrate_and_steer_negative_polarity(s3_factory, tmp_path):
    s3 = s3_factory("--no-calibration", "--polarity", "-1")
    r = cli(s3.port, "calibrate-steering", cwd=tmp_path, timeout=90)
    assert r.returncode == 0, (r.stdout, r.stderr)
    assert "calibration done" in r.stdout
    r = cli(s3.port, "steer", "--pos", "-400", cwd=tmp_path)
    assert r.returncode == 0, (r.stdout, r.stderr)
    assert "steering at" in r.stdout
    with session(s3.port) as link:
        t = wait_tel(link, lambda t: bool(t.flags & Flag.STEER_CALIBRATED))
        assert t.fault_flags == 0


def test_calibration_with_jammed_steering_fails_and_clears(s3_factory, tmp_path):
    s3 = s3_factory("--no-calibration", "--jam")
    r = cli(s3.port, "calibrate-steering", cwd=tmp_path, timeout=90)
    assert r.returncode == 1, (r.stdout, r.stderr)
    assert "calibration failed" in r.stderr and "failure code" in r.stderr, r.stderr
    with session(s3.port) as link:
        t = wait_tel(link, lambda t: True)
        assert t.state == State.FAULT and t.fault_flags & Fault.STEER_CALIB_FAILED, t
        assert not t.flags & Flag.STEER_CALIBRATED and t.steer_pos_permille == STEER_POS_UNKNOWN
    r = cli(s3.port, "clear-fault", cwd=tmp_path)
    assert r.returncode == 0 and "CLEAR_FAULT: ACK" in r.stdout, (r.stdout, r.stderr)


# ===================================================================================== motion: drive, expiry, STOP

def test_motion_then_expiry(shared):
    with session(shared.port) as link:
        ready(link)
        with link.subscribe() as sub:
            assert link.request(MotionCmd(300, 100, 600)).ok
            t_cmd = time.monotonic()
            t = wait_tel(link, lambda t: t.state == State.MOVING and t.esc_pulse_us > 1500, 1.0)
            assert t.throttle_target_permille == 300 and t.steer_target_permille == 100
            ev = sub.wait_for(lambda e: isinstance(e.msg, Event) and e.msg.event_id == EventId.MOTION_EXPIRED, 2.0)
            assert ev is not None, "no MOTION_EXPIRED"
            assert 0.55 <= time.monotonic() - t_cmd <= 0.8
        t = wait_tel(link, lambda t: t.esc_pulse_us == 1500 and t.state == State.IDLE, 1.0)
        assert t.throttle_target_permille == 0 and t.throttle_applied_permille == 0
        assert t.steer_target_permille == 100, "steering holds its last target after expiry"
        assert link.request(MotionCmd(0, 0, 300)).ok


def test_cli_drive_log(shared, tmp_path):
    log = tmp_path / "drive.jsonl"
    r = cli(shared.port, "drive", "--throttle", "250", "--steer", "200", "--ms", "1500", "--log", str(log),
            cwd=tmp_path)
    assert r.returncode == 0, (r.stdout, r.stderr)
    recs = read_records(str(log))
    tel = [x for x in recs if x.get("rec") == "frame" and x.get("dir") == "rx" and x.get("type_name") == "TELEMETRY"]
    assert any(x["state"] == State.MOVING and x["esc_pulse_us"] > 1500 and x["steer_target_permille"] == 200
               for x in tel), "drive did not produce MOVING telemetry"
    assert recs[0]["rec"] == "header" and recs[0]["device_info"] is not None
    assert [x for x in recs if x.get("rec") == "rx_error"] == []


def test_stop_neutral_without_ramp_and_hold(shared, tmp_path):
    with session(shared.port) as link:
        ready(link)
        assert link.request(MotionCmd(0, 0, 500)).ok
        wait_tel(link, lambda t: abs(t.steer_pos_permille) < 40, 4.0)
        assert link.request(MotionCmd(500, 800, 2000)).ok
        wait_tel(link, lambda t: t.throttle_applied_permille >= 400 and t.steer_pos_permille > 200, 3.0)
        r = link.request(Stop(StopReason.TEST))
        assert r.ok
        t_ack = link.clock.monotonic_ns()
        t = wait_tel(link, lambda t: True, 1.0, since_ns=t_ack)
        assert t.esc_pulse_us == 1500 and t.throttle_applied_permille == 0 and t.throttle_target_permille == 0, \
            "STOP must go to neutral immediately, without the decel ramp"
        time.sleep(0.5)
        t = last_tel(link)
        assert abs(t.steer_target_permille - t.steer_pos_permille) <= 40 and t.steer_pos_permille < 790, \
            f"steering must hold where it was: {t}"
        assert t.state == State.IDLE
        assert link.request(MotionCmd(0, 0, 300)).ok
    r = cli(shared.port, "stop", cwd=tmp_path)
    assert r.returncode == 0 and "STOP: ACK" in r.stdout, (r.stdout, r.stderr)


def test_stop_acked_in_estop(shared):
    with session(shared.port) as link:
        ready(link)
        link.pause_heartbeat()
        wait_tel(link, lambda t: t.state == State.ESTOP, 1.0)
        for reason in (StopReason.USER, StopReason.UPPER_SAFETY if hasattr(StopReason, "UPPER_SAFETY") else 1):
            assert link.request(Stop(reason)).ok
        link.resume_heartbeat()
        wait_tel(link, lambda t: t.state == State.IDLE, 2.0)


# ============================================================================================= heartbeat watchdog

def test_heartbeat_restore_returns_to_idle_without_resuming_motion(shared):
    with session(shared.port) as link:
        ready(link)
        with link.subscribe() as sub:
            assert link.request(MotionCmd(300, 0, 2000)).ok
            t_cmd = time.monotonic()
            wait_tel(link, lambda t: t.state == State.MOVING and t.esc_pulse_us > 1500, 1.0)
            time.sleep(0.3)
            link.pause_heartbeat()
            ev = sub.wait_for(lambda e: isinstance(e.msg, Event) and e.msg.event_id == EventId.HEARTBEAT_LOST, 1.0)
            assert ev is not None, "no HEARTBEAT_LOST"
            assert 250 <= ev.msg.arg <= 270, f"HEARTBEAT_LOST arg (ms since last heartbeat) = {ev.msg.arg}"
            t = wait_tel(link, lambda t: t.state == State.ESTOP, 1.0)
            assert t.esc_pulse_us == 1500 and not t.flags & Flag.HEARTBEAT_OK
            r = link.request(MotionCmd(100, 0, 500))
            assert (r.kind, r.nack_reason) == ("nack", NackReason.INHIBITED), r.describe()
            # restore while the original 2000 ms command would still be running
            time.sleep(max(0.0, 0.9 - (time.monotonic() - t_cmd)))
            link.resume_heartbeat()
            ev = sub.wait_for(lambda e: isinstance(e.msg, Event) and e.msg.event_id == EventId.HEARTBEAT_RESTORED, 1.0)
            assert ev is not None, "no HEARTBEAT_RESTORED"
            t = wait_tel(link, lambda t: t.state == State.IDLE, 1.0)
            assert t.flags & Flag.HEARTBEAT_OK
        end = t_cmd + 2.4
        while time.monotonic() < end:  # past the original deadline: motion must never have resumed
            t = last_tel(link)
            assert t.esc_pulse_us == 1500 and t.state == State.IDLE and t.throttle_target_permille == 0, t
            time.sleep(0.05)


def test_motion_cmds_do_not_feed_the_watchdog(shared):
    """A stuck sender repeating MOTION_CMD (no heartbeat) must still trigger ESTOP (docs/protocol.md 2, 0x01)."""
    with session(shared.port) as link:
        ready(link)
        assert link.request(MotionCmd(200, 0, 2000)).ok
        link.pause_heartbeat()
        t_end = time.monotonic() + 0.6
        while time.monotonic() < t_end:
            link.send_message(MotionCmd(200, 0, 2000))
            time.sleep(0.04)
        t = wait_tel(link, lambda t: True, 1.0)
        assert t.state == State.ESTOP and t.esc_pulse_us == 1500, t
        link.resume_heartbeat()
        wait_tel(link, lambda t: t.state == State.IDLE, 2.0)


def test_parser_idle_flush_keeps_heartbeats_alive(shared):
    """False `AA 55 .. LEN=255` header followed by silence must not swallow the next heartbeats (idle flush)."""
    with session(shared.port) as link:
        ready(link)
        flushes_before = None
        t_end = time.monotonic() + 3.0
        n = 0
        while time.monotonic() < t_end:
            with link._tx_lock:  # keep the injected bytes contiguous with respect to our own heartbeat writes
                link.transport.write(b"ESP-ROM:esp32s3\r\n" if n % 3 == 0 else bytes([0xAA, 0x55, 0x02, 0x07, 0xFF, 1, 2, 3]))
            n += 1
            t = last_tel(link)
            assert t.state == State.IDLE and t.flags & Flag.HEARTBEAT_OK, f"false ESTOP after garbage #{n}: {t}"
            time.sleep(0.23)
        assert n >= 10 and link.stats.crc_errors == 0
        _ = flushes_before


# ============================================================================================= NACK matrix

def test_nack_matrix_spot_checks(shared):
    M, S = 0x02, 0x06
    with session(shared.port) as link:
        ready(link)
        cases = [
            ("throttle 1001", M, motion(1001, 0, 100), "nack", NackReason.BAD_VALUE),
            ("throttle -1001", M, motion(-1001, 0, 100), "nack", NackReason.BAD_VALUE),
            ("steer 1001", M, motion(0, 1001, 100), "nack", NackReason.BAD_VALUE),
            ("duration 0", M, motion(0, 0, 0), "nack", NackReason.BAD_VALUE),
            ("duration 2001", M, motion(0, 0, 2001), "nack", NackReason.BAD_VALUE),
            ("MOTION len 5", M, b"\x00" * 5, "nack", NackReason.BAD_LENGTH),
            ("MOTION len 7", M, b"\x00" * 7, "nack", NackReason.BAD_LENGTH),
            ("HEARTBEAT len 3", 0x01, b"\x00" * 3, "nack", NackReason.BAD_LENGTH),
            ("STOP len 0", 0x04, b"", "nack", NackReason.BAD_LENGTH),
            ("SERVICE len 4", S, b"\x04\x00\x00\x00", "nack", NackReason.BAD_LENGTH),
            ("GESTURE len 4", 0x03, b"\x01\x00\x00\x00", "nack", NackReason.BAD_LENGTH),
            ("GESTURE steer_look", 0x03, struct.pack("<BhH", 1, 0, 500), "nack", NackReason.UNSUPPORTED),
            ("unknown type 0x55", 0x55, b"\x00", "nack", NackReason.UNKNOWN_TYPE),
            ("unknown type 0x05", 0x05, b"", "nack", NackReason.UNKNOWN_TYPE),
            ("CALIBRATE arg!=0", S, service(1, 5), "nack", NackReason.BAD_VALUE),
            ("CLEAR_FAULT arg!=0", S, service(2, 1), "nack", NackReason.BAD_VALUE),
            ("limit 1001", S, service(3, 1001), "nack", NackReason.BAD_VALUE),
            ("limit -1", S, service(3, -1), "nack", NackReason.BAD_VALUE),
            ("telemetry period 19", S, service(5, 19), "nack", NackReason.BAD_VALUE),
            ("telemetry period 1001", S, service(5, 1001), "nack", NackReason.BAD_VALUE),
            ("INFO arg!=0", S, service(4, 7), "nack", NackReason.BAD_VALUE),
            ("STOP reason 2", 0x04, b"\x02", "ack", None),
            ("valid steer-centre cmd", M, motion(0, 0, 100), "ack", None),
        ]
        bad = []
        for name, typ, payload, kind, reason in cases:
            got = raw_request(link, typ, payload)
            if got != (kind, reason if reason is None else int(reason)):
                bad.append(f"{name}: expected {kind} {reason}, got {nack_name(got)}")
        assert not bad, "\n".join(bad)
        # frames the S3 must ignore silently (no NACK ping-pong)
        for typ, payload in ((0x7E, b"\x01\x02"), (0x10, b"\x00" * 28), (0x13, b"\x00" * 12)):
            assert raw_request(link, typ, payload, timeout=0.3) == (None, None)
        # a NACKed command must not have executed
        assert link.request(MotionCmd(0, 0, 100)).ok
        assert last_tel(link).throttle_target_permille == 0


def test_nack_before_arming_and_in_estop(s3_factory):
    s3 = s3_factory()
    with session(s3.port) as link:
        r = link.request(MotionCmd(100, 0, 500))  # right after power-up
        assert (r.kind, r.nack_reason) == ("nack", NackReason.NOT_READY), r.describe()
        r = link.request(MotionCmd(0, 100, 500))
        assert (r.kind, r.nack_reason) == ("nack", NackReason.NOT_READY), "steering request while ARMING: " + r.describe()
        ready(link)
        assert link.request(MotionCmd(100, 0, 300)).ok
        link.pause_heartbeat()
        wait_tel(link, lambda t: t.state == State.ESTOP, 1.0)
        r = link.request(MotionCmd(100, 0, 500))
        assert (r.kind, r.nack_reason) == ("nack", NackReason.INHIBITED), r.describe()
    with session(s3.port, heartbeat=False) as link:  # armed, but no heartbeat ever from this host session
        r = link.request(MotionCmd(0, 0, 100))
        assert r.kind == "nack" and r.nack_reason in (NackReason.INHIBITED, NackReason.NOT_READY), r.describe()


# =============================================================================================== batteries

@pytest.mark.parametrize("which", ["drive", "logic"])
def test_battery_cutoff_inhibits_motion_but_not_steering(s3_factory, which):
    s3 = s3_factory(f"--{which}-mv", "6400")
    ev_cut = EventId.DRIVE_BATT_CUTOFF if which == "drive" else EventId.LOGIC_BATT_CUTOFF
    flag = Flag.DRIVE_BATT_CUTOFF if which == "drive" else Flag.LOGIC_BATT_CUTOFF
    key = "vbat_drive_mv" if which == "drive" else "vbat_logic_mv"
    with session(s3.port) as link:
        ready(link)
        cut = event(link, ev_cut, 10.0)
        assert 6300 <= cut.arg <= 6500, cut.arg
        t = wait_tel(link, lambda t: bool(t.flags & flag))
        assert 6300 <= getattr(t, key) <= 6500 and t.fault_flags == 0
        r = link.request(MotionCmd(300, 0, 500))
        assert (r.kind, r.nack_reason) == ("nack", NackReason.INHIBITED), r.describe()
        assert link.request(MotionCmd(0, 400, 2000)).ok, "steering must stay available during a battery cutoff"
        t = wait_tel(link, lambda t: abs(t.steer_pos_permille - 400) <= 30, 4.0)
        assert t.esc_pulse_us == 1500 and t.throttle_applied_permille == 0
        # battery recovers: cutoff is released only after the persistence time
        s3.cmd(f"{which}-mv 8000")
        wait_tel(link, lambda t: not t.flags & flag, 12.0)
        assert link.request(MotionCmd(300, 0, 500)).ok
        wait_tel(link, lambda t: t.esc_pulse_us > 1500, 1.5)


@pytest.mark.xfail(strict=True, reason="MISMATCH cpctl vs firmware: cpctl/sim.py SimConfig.vbat_logic_mv=5000 and the README "
                   "(`test battery --logic-v 5.0`) treat 5.0 V as a healthy logic battery, but the spec (5.3, line 185: "
                   "2S LiPo) and the firmware defaults (Kconfig CP_VBAT_LOGIC_CUTOFF_MV=6600) cut motion off below 6.6 V")
def test_cpctl_example_logic_voltage_5v_is_healthy(s3_factory):
    s3 = s3_factory("--logic-mv", "5000")
    with session(s3.port) as link:
        ready(link)
        time.sleep(3.5)
        assert link.request(MotionCmd(100, 0, 300)).ok


def test_cli_battery_scenario(s3_factory, tmp_path):
    s3 = s3_factory("--drive-mv", "8400", "--logic-mv", "7600")
    out = tmp_path / "bat"
    r = cli(s3.port, "test", "battery", "--drive-v", "8.4", "--logic-v", "7.6", "--out-dir", str(out), cwd=tmp_path)
    assert r.returncode == 0, (r.stdout, r.stderr)
    summary = json.loads(next(out.glob("battery_*.summary.json")).read_text())
    assert summary["pass"] and summary["max_abs_diff_v"] <= 0.1
    REPORT.append(f"[battery scenario] max |telemetry - meter| = {summary['max_abs_diff_v']} V")


# ================================================================================================= faults

def test_jammed_steering_stall_fault_and_clear(s3_factory, tmp_path):
    s3 = s3_factory()
    with session(s3.port) as link:
        ready(link)
        s3.cmd("jam 1")
        since = link.clock.monotonic_ns()
        assert link.request(MotionCmd(0, 600, 2000)).ok
        stall = event(link, EventId.STEER_STALL, 3.0, since)
        assert 1500 <= stall.arg <= 2500, stall.arg
        t = wait_tel(link, lambda t: t.state == State.FAULT, 1.0)
        assert t.fault_flags & Fault.STEER_STALL and t.steer_drive_permille == 0 and t.esc_pulse_us == 1500
        for m in (MotionCmd(100, 0, 300), MotionCmd(0, 0, 300)):
            r = link.request(m)
            assert (r.kind, r.nack_reason) == ("nack", NackReason.INHIBITED), r.describe()
        assert link.request(Stop(StopReason.USER)).ok, "STOP is ACKed in FAULT"
        # clearing while the shaft is still jammed: the drive holds, nothing moves, the fault must not re-trip by itself
        assert link.request(Service(ServiceOp.CLEAR_FAULT, 0)).ok
        cleared = event(link, EventId.FAULT_CLEARED, 1.0, since)
        assert cleared.arg & Fault.STEER_STALL
        t = wait_tel(link, lambda t: t.state != State.FAULT, 1.0)
        assert t.fault_flags == 0
        # new steering request against the jam trips it again
        assert link.request(MotionCmd(0, -600, 2000)).ok
        wait_tel(link, lambda t: t.state == State.FAULT, 3.0)
        s3.cmd("jam 0")
    r = cli(s3.port, "clear-fault", cwd=tmp_path)
    assert r.returncode == 0 and "CLEAR_FAULT: ACK" in r.stdout, (r.stdout, r.stderr)
    with session(s3.port) as link:
        ready(link)
        assert link.request(MotionCmd(0, 600, 2000)).ok
        wait_tel(link, lambda t: abs(t.steer_pos_permille - 600) <= 30, 4.0)
        assert last_tel(link).fault_flags == 0


def test_broken_pot_wire_range_fault(s3_factory):
    s3 = s3_factory()
    with session(s3.port) as link:
        ready(link)
        s3.cmd("wire-broken 1")
        t = wait_tel(link, lambda t: t.fault_flags & Fault.STEER_ADC_RANGE, 2.0)
        assert t.state == State.FAULT and t.steer_drive_permille == 0
        s3.cmd("wire-broken 0")
        assert link.request(Service(ServiceOp.CLEAR_FAULT, 0)).ok
        wait_tel(link, lambda t: t.fault_flags == 0 and t.state != State.FAULT, 2.0)


def test_reboot_while_connected_keeps_seq_bookkeeping_clean(s3_factory):
    """After a power cycle the S3 restarts SEQ at 0; cpctl resets its expectation on EVENT BOOT.
    The firmware sends INFO (SEQ 0) BEFORE the BOOT event (SEQ 1), so cpctl sees a false SEQ gap."""
    s3 = s3_factory()
    with session(s3.port) as link:
        ready(link)
        gaps = link.stats.seq_gap_events
        s3.cmd("reboot")
        event(link, EventId.BOOT, 3.0, link.clock.monotonic_ns())
        time.sleep(0.5)
        assert link.stats.boot_events == 1
        assert link.stats.seq_gap_events == gaps, "cpctl counted a SEQ gap that is just the S3 restarting its counter"


# ================================================================================ cpctl `test <name>` scenarios

def _summary(out: Path, name: str) -> dict:
    return json.loads(next(out.glob(f"{name}_*.summary.json")).read_text())


def test_cli_hb_loss_scenario_distribution(shared, tmp_path):
    out = tmp_path / "hb"
    shared_trace_start = len(shared.trace())
    r = cli(shared.port, "test", "hb-loss", "--wheels-in-air", "--yes", "--trials", "20", "--gap-s", "0.3",
            "--out-dir", str(out), cwd=tmp_path, timeout=240)
    assert "=== hb-loss: PASS" in r.stdout and r.returncode == 0, (r.stdout[-2500:], r.stderr[-1500:])
    s = _summary(out, "hb-loss")
    stops = [t["stop_ms"] for t in s["trials"]]
    estops = [t["estop_state_ms"] for t in s["trials"]]
    assert len(stops) == 20 and None not in stops and not s["trials_invalid"] and not s["trials_unmeasured"]
    assert max(stops) <= 300.0 and s["stop_ms"]["max"] <= 300.0 and s["pass"] and not s["marginal_failure"]
    # ground truth from the virtual S3: same CLOCK_MONOTONIC as cpctl's t_ns, pulse change on the ESC pin
    recs = read_records(s["log_file"])
    cuts = [m["t_last_hb_tx_ns"] for m in recs if m.get("rec") == "mark" and m.get("name") == "hb_cut"]
    esc = [t for t, k, v in shared.trace()[shared_trace_start:] if k == "esc" and v == 1500]
    truth = []
    for t0 in cuts:
        nxt = next((t for t in esc if t > t0), None)
        assert nxt is not None
        truth.append((nxt - t0) / 1e6)
    lost = [e for e in recs if e.get("rec") == "frame" and e.get("dir") == "rx" and e.get("type_name") == "EVENT"
            and e.get("event_id") == EventId.HEARTBEAT_LOST]
    assert len(lost) == 20, f"expected one HEARTBEAT_LOST per trial, got {len(lost)}"
    assert max(truth) <= 300.0
    line1 = stats_line(stops)
    line2 = stats_line(truth)
    line3 = stats_line(estops)
    REPORT.append(f"[hb-loss x20] cpctl-measured (last HB tx -> telemetry esc==1500): {line1}")
    REPORT.append(f"[hb-loss x20] first telemetry with state==ESTOP                 : {line3}")
    REPORT.append(f"[hb-loss x20] ground truth (last HB tx -> ESC pin neutral, device trace): {line2}")
    REPORT.append(f"[hb-loss x20] sorted cpctl values: {sorted(round(x, 1) for x in stops)}")


def test_cli_steer_accuracy_scenario(shared, tmp_path):
    out = tmp_path / "acc"
    r = cli(shared.port, "test", "steer-accuracy", "--wheels-in-air", "--yes", "--repeats", "1", "--dwell-s", "1.6",
            "--out-dir", str(out), cwd=tmp_path, timeout=120)
    s = _summary(out, "steer-accuracy")
    REPORT.append(f"[steer-accuracy] worst error {s['worst_error_pct']} % of travel, settling_ms={s['settling_ms']}, "
                  f"oscillations={s['oscillations']}")
    assert "=== steer-accuracy: PASS" in r.stdout and r.returncode == 0, (r.stdout[-2500:], r.stderr[-1500:])


def test_cli_steer_cycles_scenario(shared, tmp_path):
    out = tmp_path / "cyc"
    r = cli(shared.port, "test", "steer-cycles", "--wheels-in-air", "--yes", "--cycles", "5", "--out-dir", str(out),
            cwd=tmp_path, timeout=150)
    s = _summary(out, "steer-cycles")
    REPORT.append(f"[steer-cycles x5] completed={s['cycles_completed']} stalls={s['steer_stall_events']} "
                  f"arrival_ms={s['arrival_ms']}")
    assert "=== steer-cycles: PASS" in r.stdout and r.returncode == 0, (r.stdout[-2500:], r.stderr[-1500:])


def test_cli_soak_scenario_fraction_of_a_minute(shared, tmp_path):
    out = tmp_path / "soak"
    r = cli(shared.port, "test", "soak", "--wheels-in-air", "--yes", "--minutes", "0.4", "--out-dir", str(out),
            cwd=tmp_path, timeout=120)
    s = _summary(out, "soak")
    REPORT.append(f"[soak 24 s] boots={s['reboots_boot_events']} crc={s['crc_errors']} seq_missing={s['seq_missing_frames']} "
                  f"hb_lost={s['heartbeat_lost_events']} host telemetry jitter={s['telemetry_jitter_host_ms']}")
    assert "=== soak: PASS" in r.stdout and r.returncode == 0, (r.stdout[-2500:], r.stderr[-1500:])
    assert s["crc_errors"] == 0 and s["seq_missing_frames"] == 0 and s["heartbeat_lost_events"] == 0
    assert s["estop_telemetry_samples"] == 0 and s["fault_telemetry_samples"] == 0


def test_cli_monitor_log_is_clean(shared, tmp_path):
    log = tmp_path / "mon.jsonl"
    r = cli(shared.port, "monitor", "--seconds", "2", "--rate", "0", "--log", str(log), cwd=tmp_path)
    assert r.returncode == 0, (r.stdout, r.stderr)
    assert "crc_errors=0" in r.stdout and "seq_missing=0" in r.stdout, r.stdout[-300:]
    recs = read_records(str(log))
    assert sum(1 for x in recs if x.get("type_name") == "TELEMETRY") >= 30
