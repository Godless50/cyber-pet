"""Command line interface: python -m cpctl --port COM5 <command>."""

from __future__ import annotations

import argparse
import json
import os
import signal
import sys
import time
from datetime import datetime
from typing import Any

from . import __version__
from .analysis import ANALYZERS, STAGE1_CRITERIA, TEST_NAMES, device_info, header
from .link import DEFAULT_BAUD, Link, LinkError, RequestTimeout
from .protocol import (
    EventId,
    Event,
    Fault,
    Flag,
    Info,
    Log,
    MotionCmd,
    Service,
    ServiceOp,
    State,
    Stop,
    StopReason,
    Telemetry,
    enum_name,
    flag_names,
)
from .recorder import read_records
from .scenarios import RUNNERS, TestAbort, ensure_ready, parse_volts, run_calibration, wait_telemetry
from .session import SIM_PORT, open_session

MOTION_TESTS = ("hb-loss", "steer-accuracy", "steer-cycles", "soak")
ARMING_TARGET = 20

SAFETY_TEXT = """\
SAFETY: this test moves the motor and/or the steering.
  - the car must stand on a stand with ALL WHEELS IN THE AIR;
  - keep hands, cables and the camera ribbon away from the wheels and the steering linkage;
  - be ready to switch off the drive battery (Ctrl+C also sends STOP).
"""


def _print(msg: str = "") -> None:
    print(msg, flush=True)


def _err(msg: str) -> None:
    print(msg, file=sys.stderr, flush=True)


# ------------------------------------------------------------------- formatting

def format_telemetry(t: Telemetry, host_s: float) -> str:
    pos = f"{t.steer_pos_permille:+d}" if t.steer_pos_known else "n/a"
    flags = ",".join(n.lower() for n in flag_names(Flag, t.flags)) or "-"
    faults = ",".join(n.lower() for n in flag_names(Fault, t.fault_flags)) or "-"
    return (f"[{host_s:9.3f}] TEL up={t.uptime_ms / 1000:9.3f}s {enum_name(State, t.state):<6} "
            f"thr {t.throttle_target_permille:+5d}->{t.throttle_applied_permille:+5d} esc={t.esc_pulse_us}us "
            f"steer tgt={t.steer_target_permille:+5d} pos={pos:>5} drv={t.steer_drive_permille:+5d} adc={t.steer_adc_raw} "
            f"vd={t.vbat_drive_mv / 1000:.2f}V vl={t.vbat_logic_mv / 1000:.2f}V v={t.speed_mm_s}mm/s "
            f"flags[{flags}] faults[{faults}]")


def format_info(i: Info) -> str:
    return (f"INFO proto={i.proto_version} fw={i.fw_version} git={i.git_sha} throttle_limit={i.throttle_limit_permille} "
            f"permille reset_reason={i.reset_reason} board_role={i.board_role}")


def format_event(e: Event, host_s: float) -> str:
    return f"[{host_s:9.3f}] EVENT {enum_name(EventId, e.event_id)} arg={e.arg} (device up={e.uptime_ms / 1000:.3f}s)"


# -------------------------------------------------------------------- arguments

def _ranged(lo: int, hi: int):
    def conv(text: str) -> int:
        try:
            v = int(text)
        except ValueError:
            raise argparse.ArgumentTypeError(f"not an integer: {text!r}") from None
        if not lo <= v <= hi:
            raise argparse.ArgumentTypeError(f"{v} outside {lo}..{hi}")
        return v
    return conv


def _int_list(text: str) -> list[int]:
    try:
        vals = [int(x) for x in text.split(",") if x.strip()]
    except ValueError:
        raise argparse.ArgumentTypeError("expected comma separated integers, e.g. 0,300,-300") from None
    if not vals or any(not -1000 <= v <= 1000 for v in vals):
        raise argparse.ArgumentTypeError("targets must be within -1000..1000")
    return vals


def _volts(text: str) -> float:
    try:
        v = parse_volts(text)
    except ValueError as exc:
        raise argparse.ArgumentTypeError(str(exc)) from None
    if v is None:
        raise argparse.ArgumentTypeError("empty value")
    return v


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(prog="cpctl", description="CyberPet PC upper-level tool (protocol v1)")
    p.add_argument("--port", help="serial port (COM5, /dev/ttyUSB0) or 'sim' for the built-in simulator")
    p.add_argument("--baud", type=int, default=DEFAULT_BAUD, help=f"baud rate (default {DEFAULT_BAUD})")
    p.add_argument("--version", action="version", version=f"cpctl {__version__}")
    sub = p.add_subparsers(dest="command", required=True, metavar="command")

    sub.add_parser("ports", help="list serial ports")

    m = sub.add_parser("monitor", help="live telemetry, events and LOG lines")
    m.add_argument("--log", metavar="FILE.jsonl", help="record everything to a JSONL file")
    m.add_argument("--rate", type=float, default=5.0, help="telemetry lines per second on screen (default 5; 0 = all)")
    m.add_argument("--seconds", type=float, help="stop after this many seconds")
    m.add_argument("--no-heartbeat", action="store_true", help="do not send heartbeat (the car will go to ESTOP)")

    sub.add_parser("info", help="print firmware INFO")
    sub.add_parser("stop", help="send STOP")

    d = sub.add_parser("drive", help="drive for a time (MOTION_CMD re-sent while longer than 2000 ms)")
    d.add_argument("--throttle", type=_ranged(-1000, 1000), required=True, metavar="PERMILLE")
    d.add_argument("--steer", type=_ranged(-1000, 1000), default=0, metavar="PERMILLE")
    d.add_argument("--ms", type=_ranged(1, 3_600_000), required=True, help="total duration in ms")
    d.add_argument("--log", metavar="FILE.jsonl", help="record everything to a JSONL file")

    s = sub.add_parser("steer", help="move the steering to a position and wait for it")
    s.add_argument("--pos", type=_ranged(-1000, 1000), required=True, metavar="PERMILLE")
    s.add_argument("--timeout-s", type=float, default=5.0)

    sub.add_parser("calibrate-steering", help="run steering auto-calibration")
    sub.add_parser("clear-fault", help="clear latched faults")
    sl = sub.add_parser("set-limit", help="set the throttle limit")
    sl.add_argument("permille", type=_ranged(0, 1000))

    t = sub.add_parser("test", help="stage-1 acceptance tests (numeric verdict from the log)")
    tsub = t.add_subparsers(dest="test_name", required=True, metavar="name")

    def common(tp: argparse.ArgumentParser, motion: bool) -> None:
        tp.add_argument("--out-dir", default="cpctl-logs", help="where the JSONL log and summary JSON go")
        if motion:
            tp.add_argument("--wheels-in-air", action="store_true", help="REQUIRED: confirm the car is on a stand")
            tp.add_argument("--yes", action="store_true", help="do not wait for Enter after the safety prompt")

    tp = tsub.add_parser("hb-loss", help=STAGE1_CRITERIA["hb-loss"])
    common(tp, True)
    tp.add_argument("--trials", type=int, default=20)
    tp.add_argument("--throttle", type=_ranged(1, 1000), default=100, metavar="PERMILLE")
    tp.add_argument("--threshold-ms", type=float, default=300.0)
    tp.add_argument("--telemetry-period-ms", type=_ranged(20, 1000), default=20)
    tp.add_argument("--neutral-us", type=int, default=1500)
    tp.add_argument("--motion-ms", type=_ranged(300, 2000), default=1000)
    tp.add_argument("--gap-s", type=float, default=1.0)

    tp = tsub.add_parser("arming", help=STAGE1_CRITERIA["arming"])
    common(tp, False)
    tp.add_argument("--wait-boot-s", type=float, default=90.0)
    tp.add_argument("--arm-timeout-s", type=float, default=20.0)
    tp.add_argument("--max-arming-s", type=float, default=20.0)
    tp.add_argument("--tally", help="tally file (default <out-dir>/arming_tally.json)")

    tp = tsub.add_parser("steer-accuracy", help=STAGE1_CRITERIA["steer-accuracy"])
    common(tp, True)
    tp.add_argument("--targets", type=_int_list, help="comma separated permille targets, default 0,300,-300,600,-600,900,-900,0")
    tp.add_argument("--repeats", type=int, default=2)
    tp.add_argument("--dwell-s", type=float, default=3.0)
    tp.add_argument("--max-error-pct", type=float, default=3.0)
    tp.add_argument("--max-oscillations", type=int, default=1)
    tp.add_argument("--settle-band-permille", type=float, default=60.0)

    tp = tsub.add_parser("steer-cycles", help=STAGE1_CRITERIA["steer-cycles"])
    common(tp, True)
    tp.add_argument("--cycles", type=int, default=50)
    tp.add_argument("--move-timeout-s", type=float, default=4.0)

    tp = tsub.add_parser("battery", help=STAGE1_CRITERIA["battery"])
    common(tp, False)
    tp.add_argument("--battery", choices=("both", "drive", "logic"), default="both")
    tp.add_argument("--points", type=int, default=1, help="readings per battery (use 2+ at different voltages for an offset fit)")
    tp.add_argument("--tolerance-v", type=float, default=0.1)
    tp.add_argument("--drive-v", type=_volts, nargs="+", help="non-interactive multimeter reading(s) of the drive battery")
    tp.add_argument("--logic-v", type=_volts, nargs="+", help="non-interactive multimeter reading(s) of the logic battery")

    tp = tsub.add_parser("soak", help=STAGE1_CRITERIA["soak"])
    common(tp, True)
    tp.add_argument("--minutes", type=float, default=30.0)
    tp.add_argument("--amplitude", type=_ranged(0, 1000), default=300, metavar="PERMILLE")
    tp.add_argument("--max-crc-errors", type=int)
    tp.add_argument("--max-seq-gaps", type=int)

    a = sub.add_parser("analyze", help="re-compute a test verdict from an existing JSONL log")
    a.add_argument("name", choices=TEST_NAMES)
    a.add_argument("log", metavar="FILE.jsonl")
    return p


# --------------------------------------------------------------------- commands

def _need_port(args: argparse.Namespace) -> str:
    if not args.port:
        _err("error: --port is required (run `python -m cpctl ports` to list ports)")
        raise SystemExit(2)
    return args.port


def cmd_ports(args: argparse.Namespace) -> int:
    try:
        from serial.tools import list_ports
    except ImportError:
        _err("pyserial is not installed: pip install pyserial")
        return 2
    ports = sorted(list_ports.comports(), key=lambda p: p.device)
    if not ports:
        _print("no serial ports found")
        return 1
    for p in ports:
        vidpid = f"{p.vid:04X}:{p.pid:04X}" if p.vid is not None and p.pid is not None else "-"
        _print(f"{p.device}\t{p.description}\tVID:PID={vidpid}\t{p.hwid}")
    return 0


def cmd_monitor(args: argparse.Namespace) -> int:
    port = _need_port(args)
    with open_session(port, args.baud, log_path=args.log, heartbeat=not args.no_heartbeat) as link:
        if link.info:
            _print(format_info(link.info))
        if args.log:
            _print(f"recording to {args.log}")
        _print("monitoring, Ctrl+C to stop (STOP is sent on exit)")
        t0 = time.monotonic()
        last_tel = 0.0
        min_dt = 1.0 / args.rate if args.rate > 0 else 0.0
        with link.subscribe(replay=True) as sub:
            while args.seconds is None or time.monotonic() - t0 < args.seconds:
                ev = sub.get(0.2)
                link.check()
                if ev is None:
                    continue
                host_s = (ev.t_ns - link.started_ns) / 1e9
                msg = ev.msg
                if isinstance(msg, Telemetry):
                    if host_s - last_tel >= min_dt:
                        last_tel = host_s
                        _print(format_telemetry(msg, host_s))
                elif isinstance(msg, Event):
                    _print(format_event(msg, host_s))
                elif isinstance(msg, Log):
                    _print(f"[{host_s:9.3f}] LOG {msg.text}")
                elif isinstance(msg, Info):
                    _print(f"[{host_s:9.3f}] {format_info(msg)}")
                elif ev.decode_error:
                    _print(f"[{host_s:9.3f}] undecodable frame type=0x{ev.frame.type:02x}: {ev.decode_error}")
        s = link.stats
        _print(f"rx frames={s.frames_rx} crc_errors={s.crc_errors} seq_missing={s.seq_missing_frames} boots={s.boot_events}")
    return 0


def cmd_info(args: argparse.Namespace) -> int:
    with open_session(_need_port(args), args.baud, request_info=False) as link:
        info = link.fetch_info(timeout_s=0.7, attempts=3)
        if info is None:
            _err("no INFO received (is the port right and the firmware running?)")
            return 1
        _print(format_info(info))
    return 0


def cmd_stop(args: argparse.Namespace) -> int:
    with open_session(_need_port(args), args.baud, request_info=False, heartbeat=False) as link:
        resp = link.request(Stop(StopReason.USER), timeout_s=0.3)
        _print(f"STOP: {resp.describe()} (attempts={resp.attempts}, rtt={resp.rtt_ms:.1f} ms)")
        return 0 if resp.ok else 1


def _ready(link: Link) -> bool:
    """Wait (up to 15 s) until the ESC is armed and the device accepts commands."""
    try:
        ensure_ready(link, _print)
        return True
    except TestAbort as exc:
        _err(f"error: {exc}")
        return False


def cmd_drive(args: argparse.Namespace) -> int:
    _err("warning: the car will move; wheels should be in the air unless you are test driving")
    with open_session(_need_port(args), args.baud, log_path=args.log, argv=sys.argv) as link:
        if not _ready(link):
            return 1
        t_end = time.monotonic() + args.ms / 1000.0
        failures = 0
        while time.monotonic() < t_end:
            remaining_ms = int((t_end - time.monotonic()) * 1000) + 1
            duration = max(1, min(2000, remaining_ms))
            try:
                resp = link.request(MotionCmd(args.throttle, args.steer, duration), timeout_s=0.3, retries=0)
                failures = 0
                if not resp.ok:
                    _err(f"MOTION_CMD rejected: {resp.describe()}")
                    return 1
            except RequestTimeout:
                failures += 1
                _err(f"no ACK for MOTION_CMD ({failures}/3)")
                if failures >= 3:
                    return 1
            time.sleep(max(0.0, min(1.0, t_end - time.monotonic())))
        _print("drive finished")
    return 0


def cmd_steer(args: argparse.Namespace) -> int:
    with open_session(_need_port(args), args.baud) as link:
        if not _ready(link):
            return 1
        resp = link.request(MotionCmd(0, args.pos, 2000), timeout_s=0.3)
        if not resp.ok:
            _err(f"steer rejected: {resp.describe()}")
            return 1
        t = wait_telemetry(link, lambda t: t.steer_pos_known and abs(t.steer_pos_permille - args.pos) <= 30, args.timeout_s)
        lt = link.last_telemetry
        if t is None:
            _err(f"steering did not reach {args.pos} within {args.timeout_s} s; last pos="
                 f"{lt[1].steer_pos_permille if lt else 'n/a'}")
            return 1
        _print(f"steering at {t.steer_pos_permille:+d} permille (target {args.pos:+d})")
    return 0


def cmd_calibrate(args: argparse.Namespace) -> int:
    with open_session(_need_port(args), args.baud) as link:
        if not _ready(link):
            return 1
        _print("calibrating steering (the wheels will turn lock to lock)...")
        try:
            lo, hi = run_calibration(link, _print)
        except TestAbort as exc:
            _err(f"calibration failed: {exc}")
            return 1
        _print(f"calibration done: adc_min={lo} adc_max={hi}")
    return 0


def cmd_clear_fault(args: argparse.Namespace) -> int:
    with open_session(_need_port(args), args.baud) as link:
        resp = link.request(Service(ServiceOp.CLEAR_FAULT, 0), timeout_s=0.3)
        _print(f"CLEAR_FAULT: {resp.describe()}")
        t = wait_telemetry(link, lambda t: True, 1.0)
        if t is not None:
            _print(f"state={enum_name(State, t.state)} fault_flags=0x{t.fault_flags:04x}")
        return 0 if resp.ok else 1


def cmd_set_limit(args: argparse.Namespace) -> int:
    with open_session(_need_port(args), args.baud, request_info=False) as link:
        resp = link.request(Service(ServiceOp.SET_THROTTLE_LIMIT, args.permille), timeout_s=0.3)
        _print(f"SET_THROTTLE_LIMIT {args.permille}: {resp.describe()}")
        info = link.fetch_info()
        if info:
            _print(f"firmware reports throttle_limit={info.throttle_limit_permille} permille "
                   "(the firmware clamps to its compile-time ceiling)")
        return 0 if resp.ok else 1


# ------------------------------------------------------------------------ tests

def _fmt_stats(name: str, s: dict, unit: str = "") -> str:
    if not s or not s.get("n"):
        return f"  {name}: no data"
    return (f"  {name}: n={s['n']} min={s['min']} median={s['median']} p95={s['p95']} p99={s['p99']} "
            f"max={s['max']}{unit}")


def print_summary(summary: dict) -> None:
    verdict = "PASS" if summary["pass"] else "FAIL"
    _print()
    _print(f"=== {summary['test']}: {verdict}  (criterion: {summary['stage1_criterion']})")
    t = summary["test"]
    if t == "hb-loss":
        _print(_fmt_stats("stop_ms (last heartbeat -> esc neutral)", summary["stop_ms"], " ms"))
        _print(f"  threshold {summary['criterion']['threshold_ms']} ms, measured {summary['trials_measured']}/"
               f"{summary['trials_requested']} trials, unmeasured={summary['trials_unmeasured']}, invalid={len(summary['trials_invalid'])}")
        _print(f"  uncertainty: telemetry period {summary['measurement_uncertainty']['telemetry_period_ms_configured']} ms "
               "quantisation + serial/host latency (see summary JSON)")
        if summary["marginal_failure"]:
            _print("  note: failure is within the measurement uncertainty of the threshold")
    elif t == "arming":
        _print(f"  boot_seen={summary['boot_seen']} armed_seen={summary['armed_seen']} "
               f"arming_ms_device={summary['arming_ms_device']} arming_ms_host={summary['arming_ms_host']}")
        if summary.get("failure_reason"):
            _print(f"  reason: {summary['failure_reason']}")
    elif t == "steer-accuracy":
        _print(f"  worst error {summary['worst_error_pct']} % of travel (limit {summary['criterion']['max_error_pct']} %)")
        _print(_fmt_stats("ss_error_pct", summary["ss_error_pct"]))
        _print(_fmt_stats("settling_ms", summary["settling_ms"]))
        _print(_fmt_stats("oscillations", summary["oscillations"]))
        for r in summary["steps"]:
            if not r["pass_step"]:
                _print(f"  step {r['index']} target {r['target']:+d}: {r['failure']}")
    elif t == "steer-cycles":
        _print(f"  cycles completed {summary['cycles_completed']}/{summary['criterion']['cycles_required']}, "
               f"stall events={summary['steer_stall_events']}, stall fault samples={summary['steer_stall_fault_samples']}, "
               f"legs not arrived={len(summary['legs_not_arrived'])}")
        _print(_fmt_stats("arrival_ms", summary["arrival_ms"], " ms"))
    elif t == "battery":
        for r in summary["readings"]:
            _print(f"  {r['battery']}: meter {r['meter_v']} V, telemetry {r['telemetry_v']} V, diff {r['diff_v']} V "
                   f"-> {'ok' if r['pass_point'] else 'OUT OF TOLERANCE'}")
        for bat, tr in summary["suggested_trim"].items():
            _print(f"  suggested {bat} gain trim: x{tr['gain_trim']} ({tr['gain_trim_percent']:+.2f} %)")
    elif t == "soak":
        _print(f"  duration {summary['duration_s']} s, reboots={summary['reboots_boot_events']}, "
               f"uptime regressions={summary['uptime_regressions']}, crc_errors={summary['crc_errors']}, "
               f"seq_missing={summary['seq_missing_frames']}")
        _print(_fmt_stats("telemetry jitter, host", summary["telemetry_jitter_host_ms"], " ms"))
        for r in summary["failure_reasons"]:
            _print(f"  reason: {r}")
    if summary.get("aborted"):
        _print(f"  ABORTED: {summary['aborted']}")
    di = summary.get("device_info")
    _print(f"  firmware: {di['fw_version']} git {di['git_sha']}" if di else "  firmware: INFO not available")
    _print(f"  log:     {summary['log_file']}")
    _print(f"  summary: {summary['summary_file']}")


def _safety_gate(args: argparse.Namespace) -> bool:
    _print(SAFETY_TEXT)
    if not args.wheels_in_air:
        _err("refusing to run: pass --wheels-in-air to confirm the car is on a stand with the wheels in the air")
        return False
    if not args.yes:
        try:
            input("Press Enter to start the test (Ctrl+C to cancel)... ")
        except (EOFError, KeyboardInterrupt):
            _err("cancelled")
            return False
    return True


def _runner_kwargs(name: str, a: argparse.Namespace) -> dict[str, Any]:
    if name == "hb-loss":
        return dict(trials=a.trials, throttle=a.throttle, threshold_ms=a.threshold_ms,
                    telemetry_period_ms=a.telemetry_period_ms, neutral_us=a.neutral_us, motion_ms=a.motion_ms,
                    gap_s=a.gap_s)
    if name == "arming":
        return dict(wait_boot_s=a.wait_boot_s, arm_timeout_s=a.arm_timeout_s, max_arming_s=a.max_arming_s)
    if name == "steer-accuracy":
        kw = dict(repeats=a.repeats, dwell_s=a.dwell_s, max_error_pct=a.max_error_pct,
                  max_oscillations=a.max_oscillations, settle_band_permille=a.settle_band_permille)
        if a.targets:
            kw["targets"] = a.targets
        return kw
    if name == "steer-cycles":
        return dict(cycles=a.cycles, move_timeout_s=a.move_timeout_s)
    if name == "battery":
        return dict(which=a.battery, points=a.points, tolerance_v=a.tolerance_v,
                    preset={"drive": a.drive_v or [], "logic": a.logic_v or []})
    return dict(minutes=a.minutes, amplitude_permille=a.amplitude, max_crc_errors=a.max_crc_errors,
                max_seq_gaps=a.max_seq_gaps)


def update_arming_tally(path: str, summary: dict, log_file: str) -> dict:
    """Persistent tally of power-up attempts; counted per firmware build (git SHA). Returns the report."""
    data: dict[str, Any] = {"attempts": []}
    if os.path.exists(path):
        with open(path, encoding="utf-8") as fh:
            data = json.load(fh)
    di = summary.get("device_info") or {}
    sha = di.get("git_sha", "unknown")
    data["attempts"].append({
        "wall": datetime.now().astimezone().isoformat(timespec="seconds"), "git_sha": sha,
        "fw_version": di.get("fw_version"), "success": bool(summary["pass"]),
        "arming_ms_device": summary.get("arming_ms_device"), "failure_reason": summary.get("failure_reason"),
        "log_file": log_file})
    tmp = path + ".tmp"
    with open(tmp, "w", encoding="utf-8") as fh:
        json.dump(data, fh, indent=2)
    os.replace(tmp, path)
    same = [x for x in data["attempts"] if x["git_sha"] == sha]
    first = same[:ARMING_TARGET]
    return {"git_sha": sha, "attempts": len(same), "successes": sum(1 for x in same if x["success"]),
            "target": ARMING_TARGET,
            "criterion_met": len(first) == ARMING_TARGET and all(x["success"] for x in first),
            "criterion_failed": any(not x["success"] for x in first),
            "other_builds_in_file": sorted({x["git_sha"] for x in data["attempts"]} - {sha})}


def cmd_test(args: argparse.Namespace) -> int:
    name = args.test_name
    port = _need_port(args)
    if name in MOTION_TESTS and not _safety_gate(args):
        return 2
    os.makedirs(args.out_dir, exist_ok=True)
    stamp = datetime.now().strftime("%Y%m%d-%H%M%S")
    log_file = os.path.join(args.out_dir, f"{name}_{stamp}.jsonl")
    summary_file = os.path.join(args.out_dir, f"{name}_{stamp}.summary.json")
    aborted: str | None = None
    interrupted = False
    kw = _runner_kwargs(name, args)
    with open_session(port, args.baud, log_path=log_file, request_info=(name != "arming"),
                      argv=sys.argv) as link:
        try:
            RUNNERS[name](link, _print, **kw)
        except TestAbort as exc:
            aborted = str(exc)
            _err(f"test aborted: {exc}")
        except KeyboardInterrupt:
            interrupted = True
            aborted = "interrupted by user"
            _err("interrupted, sending STOP")
        except LinkError as exc:
            aborted = f"link error: {exc}"
            _err(aborted)
    records = read_records(log_file)
    overrides: dict[str, Any] = {}
    if name == "battery":
        overrides = {"tolerance_v": args.tolerance_v}
    summary = ANALYZERS[name](records, **overrides)
    summary.update({
        "tool_version": __version__, "device_info": device_info(records), "port": port,
        "log_file": log_file, "summary_file": summary_file, "argv": sys.argv,
        "generated": datetime.now().astimezone().isoformat(timespec="seconds"),
        "log_header": {k: v for k, v in header(records).items() if k != "device_info"},
    })
    if aborted:
        summary["aborted"] = aborted
        summary["pass"] = False
    if name == "arming":
        if not summary["valid_attempt"]:
            summary["tally"] = None
        else:
            path = args.tally or os.path.join(args.out_dir, "arming_tally.json")
            summary["tally"] = update_arming_tally(path, summary, log_file)
            summary["tally"]["file"] = path
    with open(summary_file, "w", encoding="utf-8") as fh:
        json.dump(summary, fh, indent=2, allow_nan=False)
    print_summary(summary)
    if name == "arming":
        tally = summary["tally"]
        if tally is None:
            _err("no BOOT was observed, this attempt is not counted (power-cycle the car while the tool is waiting)")
            return 2
        _print(f"  ARMING TALLY (firmware git {tally['git_sha']}): attempts {tally['attempts']}/{tally['target']}, "
               f"successes {tally['successes']}  -> "
               + ("CRITERION MET (20 of 20)" if tally["criterion_met"] else
                  "CRITERION FAILED (a failure within the first 20)" if tally["criterion_failed"] else "in progress"))
        if tally["other_builds_in_file"]:
            _print(f"  note: tally file also holds attempts of other firmware builds {tally['other_builds_in_file']}; "
                   "they are counted separately")
    if interrupted:
        return 130
    return 0 if summary["pass"] else 1


def cmd_analyze(args: argparse.Namespace) -> int:
    records = read_records(args.log)
    summary = ANALYZERS[args.name](records)
    summary.update({"device_info": device_info(records), "log_file": args.log, "summary_file": "(not written)",
                    "tool_version": __version__})
    print_summary(summary)
    return 0 if summary["pass"] else 1


COMMANDS = {
    "ports": cmd_ports, "monitor": cmd_monitor, "info": cmd_info, "stop": cmd_stop, "drive": cmd_drive,
    "steer": cmd_steer, "calibrate-steering": cmd_calibrate, "clear-fault": cmd_clear_fault,
    "set-limit": cmd_set_limit, "test": cmd_test, "analyze": cmd_analyze,
}


def _sigterm(signum: int, frame: Any) -> None:
    raise KeyboardInterrupt


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    try:
        signal.signal(signal.SIGTERM, _sigterm)
    except (ValueError, OSError):
        pass
    try:
        return COMMANDS[args.command](args)
    except KeyboardInterrupt:
        _err("\ninterrupted (STOP was sent before exit)")
        return 130
    except LinkError as exc:
        _err(f"error: {exc}")
        return 1
    except SystemExit:
        raise
    except Exception as exc:  # noqa: BLE001
        name = type(exc).__name__
        if name == "SerialException" or isinstance(exc, OSError):
            _err(f"error: cannot open the serial port: {exc}\nrun `python -m cpctl ports` to list ports; "
                 "close any other program using the port (Arduino IDE, PuTTY, idf.py monitor)")
            return 2
        raise
