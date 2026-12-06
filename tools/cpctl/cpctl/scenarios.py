"""Acceptance-test runners. They drive the device and write marker records into the log; the verdict is then
computed from the log by analysis.py (never from the runner's own bookkeeping)."""

from __future__ import annotations

import time
from typing import Any, Callable

from .link import Link, RequestTimeout
from .protocol import (
    STEER_POS_UNKNOWN,
    EventId,
    Fault,
    Flag,
    MotionCmd,
    Service,
    ServiceOp,
    State,
    Stop,
    StopReason,
    Telemetry,
)

Log = Callable[[str], None]


class TestAbort(Exception):
    """The scenario cannot continue (precondition failed, NACK, stall...). The log is still analysed."""

    __test__ = False  # not a pytest class


def wait_telemetry(link: Link, pred: Callable[[Telemetry], bool], timeout_s: float,
                   since_ns: int | None = None) -> Telemetry | None:
    """Wait for a telemetry frame, received after since_ns (default: now), that satisfies pred."""
    since = link.clock.monotonic_ns() if since_ns is None else since_ns
    deadline = time.monotonic() + timeout_s
    while True:
        lt = link.last_telemetry
        if lt is not None and lt[0] > since and pred(lt[1]):
            return lt[1]
        if time.monotonic() >= deadline:
            return None
        link.check()
        time.sleep(0.005)


def need_ack(link: Link, msg: Any, what: str, timeout_s: float = 0.5) -> None:
    try:
        resp = link.request(msg, timeout_s=timeout_s)
    except RequestTimeout as exc:
        raise TestAbort(f"{what}: {exc}") from exc
    if not resp.ok:
        raise TestAbort(f"{what}: device answered {resp.describe()}")


def ensure_ready(link: Link, log: Log, timeout_s: float = 15.0) -> None:
    """ESC armed and the device accepting commands."""
    def ready(t: Telemetry) -> bool:
        return bool(t.flags & Flag.ESC_ARMED) and t.state in (State.IDLE, State.MOVING)

    if wait_telemetry(link, ready, 1.0) is not None:
        return
    lt = link.last_telemetry
    if lt is not None and lt[1].state == State.FAULT:
        log("device is in FAULT, sending CLEAR_FAULT")
        need_ack(link, Service(ServiceOp.CLEAR_FAULT, 0), "CLEAR_FAULT")
    if wait_telemetry(link, ready, timeout_s) is None:
        lt = link.last_telemetry
        desc = f"state={State(lt[1].state).name} flags=0x{lt[1].flags:02x} faults=0x{lt[1].fault_flags:04x}" if lt else "no telemetry"
        raise TestAbort(f"device not ready (ESC armed + IDLE) within {timeout_s:.0f} s: {desc}")


def ensure_calibrated(link: Link, log: Log, timeout_s: float = 30.0) -> None:
    lt = link.last_telemetry
    if lt is not None and lt[1].flags & Flag.STEER_CALIBRATED and lt[1].steer_pos_known:
        return
    log("steering not calibrated: running STEER_CALIBRATE")
    run_calibration(link, log, timeout_s)


def run_calibration(link: Link, log: Log, timeout_s: float = 30.0) -> tuple[int, int]:
    """Run STEER_CALIBRATE and wait for the result. Returns (adc_min, adc_max)."""
    since = link.clock.monotonic_ns()
    need_ack(link, Service(ServiceOp.STEER_CALIBRATE, 0), "STEER_CALIBRATE")
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        done = link.wait_event(EventId.STEER_CALIB_DONE, 0.05, since)
        if done is not None:
            arg = done[1].arg & 0xFFFFFFFF
            return arg >> 16, arg & 0xFFFF
        failed = link.wait_event(EventId.STEER_CALIB_FAILED, 0.0, since)
        if failed is not None:
            raise TestAbort(f"steering calibration failed (failure code {failed[1].arg})")
    raise TestAbort(f"steering calibration did not finish within {timeout_s:.0f} s")


def _check_stall(link: Link, since_ns: int) -> None:
    lt = link.last_telemetry
    stalled = lt is not None and (lt[1].fault_flags & Fault.STEER_STALL or lt[1].state == State.FAULT)
    if stalled or link.wait_event(EventId.STEER_STALL, 0.0, since_ns) is not None:
        link.mark("stall_abort")
        raise TestAbort("steering stall detected")


def _stop(link: Link) -> None:
    try:
        link.request(Stop(StopReason.TEST), timeout_s=0.2)
    except Exception:  # noqa: BLE001 - best effort cleanup
        pass


# ------------------------------------------------------------------------ hb-loss

HB_LOSS_DEFAULTS = dict(trials=20, throttle=100, motion_ms=1000, run_before_cut_s=0.3, spin_timeout_s=1.5,
                        detect_timeout_s=1.0, recover_timeout_s=5.0, gap_s=1.0, telemetry_period_ms=20,
                        neutral_us=1500, threshold_ms=300.0)


def run_hb_loss(link: Link, log: Log, **kw: Any) -> None:
    prm = {**HB_LOSS_DEFAULTS, **kw}
    ensure_ready(link, log)
    need_ack(link, Service(ServiceOp.SET_TELEMETRY_PERIOD, prm["telemetry_period_ms"]), "SET_TELEMETRY_PERIOD")
    link.mark("test_params", **prm)
    neutral = prm["neutral_us"]
    try:
        for trial in range(1, prm["trials"] + 1):
            link.mark("trial_start", trial=trial)
            need_ack(link, MotionCmd(prm["throttle"], 0, prm["motion_ms"]), "MOTION_CMD")
            t_cmd = time.monotonic()
            spun = wait_telemetry(link, lambda t: t.esc_pulse_us != neutral, prm["spin_timeout_s"])
            if spun is None:
                link.mark("trial_invalid", trial=trial, reason="esc_pulse_us never left neutral after MOTION_CMD")
                log(f"trial {trial}: INVALID (esc_pulse_us stayed {neutral}; throttle too small or motion inhibited)")
                _stop(link)
                time.sleep(prm["gap_s"])
                continue
            time.sleep(prm["run_before_cut_s"])
            t_last = link.pause_heartbeat()
            if t_last is None:
                link.resume_heartbeat()
                link.mark("trial_invalid", trial=trial, reason="no heartbeat had been sent")
                continue
            link.mark("hb_cut", trial=trial, t_last_hb_tx_ns=t_last)
            wait_telemetry(link, lambda t: t.esc_pulse_us == neutral and t.state == State.ESTOP,
                           prm["detect_timeout_s"], since_ns=t_last)
            # keep the heartbeat off until the commanded motion has expired, so it cannot resume afterwards
            rest = t_cmd + prm["motion_ms"] / 1000.0 + 0.15 - time.monotonic()
            if rest > 0:
                time.sleep(rest)
            link.resume_heartbeat()
            t_res = link.mark("hb_resume", trial=trial)
            ok = wait_telemetry(link, lambda t: t.state != State.ESTOP and bool(t.flags & Flag.HEARTBEAT_OK),
                                prm["recover_timeout_s"], since_ns=t_res)
            if ok is None:
                raise TestAbort("device stayed in ESTOP after the heartbeat was restored")
            _stop(link)
            log(f"trial {trial}/{prm['trials']} done")
            time.sleep(prm["gap_s"])
    finally:
        link.resume_heartbeat()
        try:
            link.request(Service(ServiceOp.SET_TELEMETRY_PERIOD, 50), timeout_s=0.3)
        except Exception:  # noqa: BLE001
            pass
        _stop(link)


# ------------------------------------------------------------------------- arming

ARMING_DEFAULTS = dict(wait_boot_s=90.0, arm_timeout_s=20.0, max_arming_s=20.0)


def run_arming(link: Link, log: Log, **kw: Any) -> None:
    prm = {**ARMING_DEFAULTS, **kw}
    link.mark("test_params", **prm)
    t0 = link.mark("arming_wait_start")
    log(f"waiting up to {prm['wait_boot_s']:.0f} s for EVENT BOOT (power-cycle the car now)...")
    boot = link.wait_event(EventId.BOOT, prm["wait_boot_s"], t0 - 5_000_000_000)
    if boot is None:
        link.mark("arming_no_boot")
        return
    log("BOOT seen, waiting for ESC_ARMED...")
    link.wait_event(EventId.ESC_ARMED, prm["arm_timeout_s"], boot[0])
    time.sleep(0.5)  # collect a few telemetry frames after arming for the esc_armed flag check
    link.mark("arming_end")
    link.attach_info_to_log()


# ---------------------------------------------------------------- steer-accuracy

STEER_ACC_DEFAULTS = dict(targets=[0, 300, -300, 600, -600, 900, -900, 0], repeats=2, dwell_s=3.0,
                          max_error_pct=3.0, travel_permille=2000, settle_band_permille=60.0, steady_s=0.5,
                          max_oscillations=1, drive_eps=0, center_s=1.5)


def run_steer_accuracy(link: Link, log: Log, **kw: Any) -> None:
    prm = {**STEER_ACC_DEFAULTS, **kw}
    ensure_ready(link, log)
    ensure_calibrated(link, log)
    need_ack(link, MotionCmd(0, 0, 2000), "MOTION_CMD (centre)")
    time.sleep(prm["center_s"])
    link.mark("test_params", **prm)
    since = link.clock.monotonic_ns()
    try:
        idx = 0
        for rep in range(prm["repeats"]):
            for target in prm["targets"]:
                link.mark("steer_step", index=idx, target=target, repeat=rep)
                need_ack(link, MotionCmd(0, target, 2000), "MOTION_CMD (steer)")
                end = time.monotonic() + prm["dwell_s"]
                while time.monotonic() < end:
                    time.sleep(0.05)
                    _check_stall(link, since)
                log(f"step {idx + 1}: target {target:+d} done")
                idx += 1
    finally:
        link.mark("steer_end")
        try:
            link.request(MotionCmd(0, 0, 500), timeout_s=0.3)
        except Exception:  # noqa: BLE001
            pass


# ------------------------------------------------------------------ steer-cycles

STEER_CYC_DEFAULTS = dict(cycles=50, arrive_band_permille=60.0, move_timeout_s=4.0, lock_dwell_s=0.2)


def run_steer_cycles(link: Link, log: Log, **kw: Any) -> None:
    prm = {**STEER_CYC_DEFAULTS, **kw}
    ensure_ready(link, log)
    ensure_calibrated(link, log)
    link.mark("test_params", **prm)
    since = link.clock.monotonic_ns()
    band = prm["arrive_band_permille"]
    try:
        for cycle in range(1, prm["cycles"] + 1):
            for leg, target in ((0, -1000), (1, 1000)):
                link.mark("cycle_leg", cycle=cycle, leg=leg, target=target)
                need_ack(link, MotionCmd(0, target, 2000), "MOTION_CMD (lock)")
                deadline = time.monotonic() + prm["move_timeout_s"]
                arrived = False
                while time.monotonic() < deadline:
                    _check_stall(link, since)
                    lt = link.last_telemetry
                    if lt and lt[1].steer_pos_known and abs(lt[1].steer_pos_permille - target) <= band:
                        arrived = True
                        break
                    time.sleep(0.01)
                if not arrived:
                    log(f"cycle {cycle} leg {leg}: lock not reached in {prm['move_timeout_s']} s")
                time.sleep(prm["lock_dwell_s"])
            if cycle % 5 == 0 or cycle == prm["cycles"]:
                log(f"cycle {cycle}/{prm['cycles']}")
    finally:
        link.mark("cycles_end")
        try:
            link.request(MotionCmd(0, 0, 500), timeout_s=0.3)
        except Exception:  # noqa: BLE001
            pass


# ------------------------------------------------------------------------ battery

BATTERY_DEFAULTS = dict(tolerance_v=0.1, points=1, window_ms=1500)


def parse_volts(text: str) -> float | None:
    """Parse a multimeter reading typed by a human ('7,84' or '7.84'). Empty string -> None (skip)."""
    text = text.strip().replace(",", ".").lower().rstrip("v").strip()
    if not text:
        return None
    value = float(text)
    if not 0.5 <= value <= 30.0:
        raise ValueError(f"{value} V is not a plausible battery voltage")
    return value


def run_battery(link: Link, log: Log, input_fn: Callable[[str], str] = input, which: str = "both",
                preset: dict[str, list[float]] | None = None, **kw: Any) -> None:
    prm = {**BATTERY_DEFAULTS, **kw}
    link.mark("test_params", **prm)
    wait_telemetry(link, lambda t: True, 3.0)
    batteries = ["drive", "logic"] if which == "both" else [which]
    for bat in batteries:
        for point in range(1, prm["points"] + 1):
            value = None
            queued = (preset or {}).get(bat, [])
            if point <= len(queued):
                value = queued[point - 1]
            else:
                while True:
                    lt = link.last_telemetry
                    now = ""
                    if lt:
                        v = lt[1].vbat_drive_mv if bat == "drive" else lt[1].vbat_logic_mv
                        now = f" (telemetry now: {v / 1000:.3f} V)"
                    try:
                        value = parse_volts(input_fn(f"[{bat} battery, point {point}/{prm['points']}] measure with the "
                                                     f"multimeter and type volts, empty to skip{now}: "))
                        break
                    except ValueError as exc:
                        log(f"invalid input: {exc}")
            if value is None:
                continue
            link.mark("battery_reading", battery=bat, point=point, meter_v=value, window_ms=prm["window_ms"])
            time.sleep(prm["window_ms"] / 1000.0 + 0.1)


# --------------------------------------------------------------------------- soak

SOAK_DEFAULTS = dict(minutes=30.0, step_s=2.0, amplitude_permille=300, max_crc_errors=None, max_seq_gaps=None,
                     min_duration_fraction=0.99)


def soak_pattern(amplitude: int) -> list[int]:
    a = amplitude
    return [0, a // 2, a, a // 2, 0, -a // 2, -a, -a // 2]


def run_soak(link: Link, log: Log, **kw: Any) -> None:
    prm = {**SOAK_DEFAULTS, **kw}
    ensure_ready(link, log)
    ensure_calibrated(link, log)
    link.mark("test_params", **prm)
    link.mark("soak_start")
    end = time.monotonic() + prm["minutes"] * 60.0
    pattern = soak_pattern(prm["amplitude_permille"])
    i = 0
    next_report = time.monotonic() + 60.0
    try:
        while time.monotonic() < end:
            try:
                resp = link.request(MotionCmd(0, pattern[i % len(pattern)], 2000), timeout_s=0.5)
                if not resp.ok:
                    log(f"MOTION_CMD answered {resp.describe()}")
            except RequestTimeout:
                log("MOTION_CMD got no ACK")
            i += 1
            slice_end = min(end, time.monotonic() + prm["step_s"])
            while time.monotonic() < slice_end:
                link.check()
                time.sleep(0.05)
            if time.monotonic() >= next_report:
                next_report += 60.0
                s = link.stats
                log(f"{(end - time.monotonic()) / 60.0:.1f} min left: boots={s.boot_events} crc={s.crc_errors} "
                    f"seq_missing={s.seq_missing_frames}")
    finally:
        link.mark("soak_end")
        try:
            link.request(MotionCmd(0, 0, 500), timeout_s=0.3)
        except Exception:  # noqa: BLE001
            pass


RUNNERS = {
    "hb-loss": run_hb_loss, "arming": run_arming, "steer-accuracy": run_steer_accuracy,
    "steer-cycles": run_steer_cycles, "battery": run_battery, "soak": run_soak,
}
