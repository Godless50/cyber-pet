"""Acceptance-test analysis. Pure functions: JSONL records in (see recorder.py), numeric verdict dict out.

Every verdict is computed from the recorded frames and the mark records written by the test runner, never from
what the runner thought happened, so a log can be re-analysed later with `cpctl analyze`.
Parameters are resolved as: built-in defaults < "test_params" mark stored in the log < explicit overrides.
"""

from __future__ import annotations

from typing import Any

from .protocol import STEER_POS_UNKNOWN, EventId, Fault, Flag, State
from .stats import median, summarize

Records = list[dict[str, Any]]

TEST_NAMES = ("hb-loss", "arming", "steer-accuracy", "steer-cycles", "battery", "soak")

STAGE1_CRITERIA = {
    "hb-loss": "motor stops no later than 300 ms after heartbeat loss",
    "arming": "ESC arms in 20 of 20 power-ups",
    "steer-accuracy": "steering reaches target with error <= 3 % of travel, without oscillation",
    "steer-cycles": "50 lock-to-lock cycles without the stall protection tripping",
    "battery": "battery voltage matches multimeter within 0.1 V",
    "soak": "30 minutes of operation without reboots",
}


# ----------------------------------------------------------------- record access

def device_info(records: Records) -> dict | None:
    for r in records:
        if r.get("rec") == "header":
            return r.get("device_info")
    return None


def header(records: Records) -> dict:
    for r in records:
        if r.get("rec") == "header":
            return r
    return {}


def marks(records: Records, name: str | None = None) -> list[dict]:
    return [r for r in records if r.get("rec") == "mark" and (name is None or r.get("name") == name)]


def telemetry(records: Records, t_from: int | None = None, t_to: int | None = None) -> list[dict]:
    """Received TELEMETRY samples as flat dicts with t_ns, sorted by time."""
    out = []
    for r in records:
        if r.get("rec") == "frame" and r.get("dir") == "rx" and r.get("type_name") == "TELEMETRY" and r.get("fields"):
            t = r["t_ns"]
            if (t_from is None or t >= t_from) and (t_to is None or t < t_to):
                out.append({"t_ns": t, **r["fields"]})
    return out


def events(records: Records, t_from: int | None = None, t_to: int | None = None) -> list[dict]:
    out = []
    for r in records:
        if r.get("rec") == "frame" and r.get("dir") == "rx" and r.get("type_name") == "EVENT" and r.get("fields"):
            t = r["t_ns"]
            if (t_from is None or t >= t_from) and (t_to is None or t < t_to):
                out.append({"t_ns": t, **r["fields"]})
    return out


def rx_errors(records: Records, kind: str, t_from: int | None = None, t_to: int | None = None) -> list[dict]:
    return [r for r in records if r.get("rec") == "rx_error" and r.get("kind") == kind
            and (t_from is None or r["t_ns"] >= t_from) and (t_to is None or r["t_ns"] < t_to)]


def resolve_params(records: Records, defaults: dict, overrides: dict | None = None) -> dict:
    p = dict(defaults)
    stored = marks(records, "test_params")
    if stored:
        for k, v in stored[0].items():
            if k in defaults and v is not None:
                p[k] = v
    for k, v in (overrides or {}).items():
        if v is not None:
            p[k] = v
    return p


def intervals_ms(times_ns: list[int]) -> list[float]:
    return [(b - a) / 1e6 for a, b in zip(times_ns, times_ns[1:])]


def _sign_changes(values: list[float], eps: float = 0.0) -> int:
    changes = 0
    prev = 0
    for v in values:
        if abs(v) <= eps:
            continue
        s = 1 if v > 0 else -1
        if prev and s != prev:
            changes += 1
        prev = s
    return changes


def _verdict(test: str, passed: bool, criterion: dict, **rest: Any) -> dict:
    return {"test": test, "pass": bool(passed), "stage1_criterion": STAGE1_CRITERIA[test],
            "criterion": criterion, **rest}


# ----------------------------------------------------------------------- hb-loss

def analyze_hb_loss(records: Records, **overrides: Any) -> dict:
    p = resolve_params(records, {"threshold_ms": 300.0, "neutral_us": 1500, "trials": None,
                                 "telemetry_period_ms": 20}, overrides)
    cuts = marks(records, "hb_cut")
    resumes = {m.get("trial"): m["t_ns"] for m in marks(records, "hb_resume")}
    invalid = [{"trial": m.get("trial"), "reason": m.get("reason")} for m in marks(records, "trial_invalid")]
    tel = telemetry(records)
    trials = []
    for cut in cuts:
        t0 = cut["t_last_hb_tx_ns"]
        t_end = resumes.get(cut.get("trial"))
        win = [s for s in tel if s["t_ns"] > t0 and (t_end is None or s["t_ns"] < t_end)]
        neutral = next((s for s in win if s["esc_pulse_us"] == p["neutral_us"]), None)
        estop = next((s for s in win if s["state"] == State.ESTOP), None)
        trials.append({
            "trial": cut.get("trial"),
            "stop_ms": round((neutral["t_ns"] - t0) / 1e6, 3) if neutral else None,
            "estop_state_ms": round((estop["t_ns"] - t0) / 1e6, 3) if estop else None,
        })
    stop = [t["stop_ms"] for t in trials if t["stop_ms"] is not None]
    unmeasured = [t["trial"] for t in trials if t["stop_ms"] is None]
    stats = summarize(stop)
    stats_estop = summarize(t["estop_state_ms"] for t in trials if t["estop_state_ms"] is not None)
    host_dt = intervals_ms([s["t_ns"] for s in win_all(tel, cuts)])
    period = p["telemetry_period_ms"]
    expected = p["trials"]
    complete = bool(trials) and (expected is None or len(trials) >= expected)
    passed = complete and not unmeasured and not invalid and stats["max"] is not None \
        and stats["max"] <= p["threshold_ms"]
    marginal = (not passed and stats["max"] is not None and not unmeasured
                and stats["max"] <= p["threshold_ms"] + period + 20)
    return _verdict(
        "hb-loss", passed,
        {"metric": "ms from last heartbeat sent to first telemetry frame with esc_pulse_us == neutral",
         "threshold_ms": p["threshold_ms"], "comparison": "max <= threshold", "neutral_us": p["neutral_us"]},
        trials_requested=expected, trials_measured=len(stop), trials_unmeasured=unmeasured,
        trials_invalid=invalid, stop_ms=stats, estop_state_ms=stats_estop, trials=trials,
        margin_ms=round(p["threshold_ms"] - stats["max"], 3) if stats["max"] is not None else None,
        marginal_failure=marginal,
        observed_telemetry_period_ms=summarize(host_dt),
        measurement_uncertainty={
            "telemetry_period_ms_configured": period,
            "quantisation": f"Telemetry is sampled every {period} ms, so the true stop instant lies up to one period "
                            f"(0..{period} ms) before the first frame that shows it; the reported value is biased high by that amount.",
            "serial_and_host_latency": "The reference t0 is the host clock just before the last HEARTBEAT write and the "
                                       "frame timestamp is the host clock when the read returned. USB-UART latency timers, "
                                       "OS buffering and Python scheduling add roughly 1..20 ms of unmeasured, "
                                       "both-way latency. The firmware timeout runs from heartbeat reception, so the "
                                       "reported value includes the host-to-device transport delay as well.",
            "net_effect": f"Reported values are conservative (upper-bound-like): the true stop time is expected to be "
                          f"between (reported - {period} - latency) and reported. A result within {period + 20} ms above the "
                          f"threshold is flagged marginal_failure and should be re-measured with a faster telemetry period "
                          f"or a logic analyser on the ESC signal.",
        },
    )


def win_all(tel: list[dict], cuts: list[dict]) -> list[dict]:
    if not cuts:
        return []
    t_from = cuts[0]["t_last_hb_tx_ns"] - 1_000_000_000
    return [s for s in tel if s["t_ns"] >= t_from]


# ------------------------------------------------------------------------ arming

def analyze_arming(records: Records, **overrides: Any) -> dict:
    p = resolve_params(records, {"max_arming_s": 20.0}, overrides)
    evs = events(records)
    boot = next((e for e in evs if e["event_id"] == EventId.BOOT), None)
    armed = None
    boots_before_armed = 0
    if boot is not None:
        boots_before_armed = 1
        for e in evs:
            if e["t_ns"] <= boot["t_ns"]:
                continue
            if e["event_id"] == EventId.BOOT:
                boots_before_armed += 1
            elif e["event_id"] == EventId.ESC_ARMED:
                armed = e
                break
    out: dict[str, Any] = {"boot_seen": boot is not None, "armed_seen": armed is not None,
                           "boot_events_before_armed": boots_before_armed, "arming_ms_device": None,
                           "arming_ms_host": None, "reset_reason": boot["arg"] if boot else None}
    reason = None
    if boot is None:
        reason = "no EVENT BOOT observed (power cycle did not happen while recording)"
    elif armed is None:
        reason = "EVENT BOOT seen but no EVENT ESC_ARMED"
    else:
        out["arming_ms_device"] = (armed["uptime_ms"] - boot["uptime_ms"]) & 0xFFFFFFFF
        out["arming_ms_host"] = round((armed["t_ns"] - boot["t_ns"]) / 1e6, 3)
        if boots_before_armed > 1:
            reason = "device rebooted again before arming (boot loop)"
        elif out["arming_ms_device"] > p["max_arming_s"] * 1000:
            reason = f"arming took longer than {p['max_arming_s']} s"
    after = telemetry(records, t_from=armed["t_ns"]) if armed else []
    out["telemetry_after_armed"] = len(after)
    out["esc_armed_flag_seen"] = any(s["flags"] & Flag.ESC_ARMED for s in after)
    out["fault_state_after_armed"] = any(s["state"] == State.FAULT for s in after)
    if reason is None and armed is not None:
        if after and not out["esc_armed_flag_seen"]:
            reason = "EVENT ESC_ARMED seen but telemetry never showed the esc_armed flag"
        elif out["fault_state_after_armed"]:
            reason = "device entered FAULT after arming"
    out["failure_reason"] = reason
    out["valid_attempt"] = boot is not None
    return _verdict("arming", reason is None, {"metric": "EVENT BOOT followed by EVENT ESC_ARMED",
                                               "max_arming_s": p["max_arming_s"]}, **out)


# ---------------------------------------------------------------- steer-accuracy

def analyze_steer_accuracy(records: Records, **overrides: Any) -> dict:
    p = resolve_params(records, {
        "max_error_pct": 3.0, "travel_permille": 2000, "settle_band_permille": 60.0, "steady_s": 0.5,
        "max_oscillations": 1, "drive_eps": 0, "min_step_permille": 100}, overrides)
    steps = marks(records, "steer_step")
    end_marks = marks(records, "steer_end")
    tel = telemetry(records)
    t_last = tel[-1]["t_ns"] + 1 if tel else 0
    t_end = end_marks[-1]["t_ns"] if end_marks else t_last
    results = []
    faults_seen = 0
    for i, st in enumerate(steps):
        t0 = st["t_ns"]
        t1 = steps[i + 1]["t_ns"] if i + 1 < len(steps) else t_end
        target = st["target"]
        win = [s for s in tel if t0 <= s["t_ns"] < t1]
        known = [s for s in win if s["steer_pos_permille"] != STEER_POS_UNKNOWN]
        for s in win:
            faults_seen |= s["fault_flags"]
        before = [s for s in tel if s["t_ns"] < t0 and s["steer_pos_permille"] != STEER_POS_UNKNOWN]
        start = before[-1]["steer_pos_permille"] if before else None
        steady = [s for s in known if s["t_ns"] >= t1 - int(p["steady_s"] * 1e9)]
        r: dict[str, Any] = {"index": st.get("index", i), "target": target, "start_pos": start,
                             "samples": len(win), "uncalibrated_samples": len(win) - len(known)}
        if len(steady) < 3:
            r.update(ss_error_permille=None, ss_error_pct=None, settling_ms=None, overshoot_pct_of_step=None,
                     oscillations=None, pass_step=False, failure="insufficient steady-state samples")
            results.append(r)
            continue
        ss = median([s["steer_pos_permille"] for s in steady]) - target
        r["ss_error_permille"] = round(ss, 2)
        r["ss_error_pct"] = round(abs(ss) / p["travel_permille"] * 100.0, 3)
        r["steady_max_abs_dev_permille"] = max(abs(s["steer_pos_permille"] - target) for s in steady)
        out_of_band = [k for k, s in enumerate(known) if abs(s["steer_pos_permille"] - target) > p["settle_band_permille"]]
        if not out_of_band:
            settle_idx, r["settling_ms"] = 0, 0.0
        elif out_of_band[-1] == len(known) - 1:
            settle_idx, r["settling_ms"] = None, None
        else:
            settle_idx = out_of_band[-1] + 1
            r["settling_ms"] = round((known[settle_idx]["t_ns"] - t0) / 1e6, 3)
        step_size = (target - start) if start is not None else 0
        if abs(step_size) >= p["min_step_permille"]:
            sign = 1 if step_size > 0 else -1
            over = max(0.0, max((s["steer_pos_permille"] - target) * sign for s in known))
            r["overshoot_permille"] = over
            r["overshoot_pct_of_step"] = round(over / abs(step_size) * 100.0, 2)
        else:
            r["overshoot_permille"] = None
            r["overshoot_pct_of_step"] = None
        tail = known[settle_idx:] if settle_idx is not None else steady
        r["oscillations"] = _sign_changes([s["steer_drive_permille"] for s in tail], p["drive_eps"])
        failures = []
        if r["ss_error_pct"] > p["max_error_pct"]:
            failures.append("steady-state error above limit")
        if r["settling_ms"] is None:
            failures.append("never settled inside the band")
        if r["oscillations"] > p["max_oscillations"]:
            failures.append("oscillation")
        if r["uncalibrated_samples"]:
            failures.append("steer_pos unknown (not calibrated) during the step")
        r["pass_step"] = not failures
        r["failure"] = "; ".join(failures) or None
        results.append(r)
    ok = [r for r in results if r["ss_error_pct"] is not None]
    passed = bool(results) and all(r["pass_step"] for r in results) and not faults_seen
    worst = max((r["ss_error_pct"] for r in ok), default=None)
    return _verdict(
        "steer-accuracy", passed,
        {"metric": "steady-state |median(steer_pos) - target| as % of full travel", "max_error_pct": p["max_error_pct"],
         "travel_permille": p["travel_permille"], "max_oscillations": p["max_oscillations"],
         "oscillation_definition": "sign changes of steer_drive_permille after settling (zeros ignored)",
         "settle_band_permille": p["settle_band_permille"], "steady_window_s": p["steady_s"]},
        steps_measured=len(results), worst_error_pct=worst, fault_flags_seen=int(faults_seen),
        ss_error_pct=summarize(r["ss_error_pct"] for r in ok),
        settling_ms=summarize(r["settling_ms"] for r in ok if r["settling_ms"] is not None),
        overshoot_pct_of_step=summarize(r["overshoot_pct_of_step"] for r in ok if r.get("overshoot_pct_of_step") is not None),
        oscillations=summarize(r["oscillations"] for r in ok), steps=results)


# ----------------------------------------------------------------- steer-cycles

def analyze_steer_cycles(records: Records, **overrides: Any) -> dict:
    p = resolve_params(records, {"cycles": 50, "arrive_band_permille": 60.0}, overrides)
    legs = marks(records, "cycle_leg")
    end_marks = marks(records, "cycles_end")
    start_marks = marks(records, "test_params")
    tel = telemetry(records)
    t_start = start_marks[0]["t_ns"] if start_marks else (legs[0]["t_ns"] if legs else 0)
    t_end = end_marks[-1]["t_ns"] if end_marks else (tel[-1]["t_ns"] + 1 if tel else 0)
    arrival, failed_legs = [], []
    per_cycle: dict[int, int] = {}
    for i, leg in enumerate(legs):
        t0 = leg["t_ns"]
        t1 = legs[i + 1]["t_ns"] if i + 1 < len(legs) else t_end
        hit = next((s for s in tel if t0 <= s["t_ns"] < t1 and s["steer_pos_permille"] != STEER_POS_UNKNOWN
                    and abs(s["steer_pos_permille"] - leg["target"]) <= p["arrive_band_permille"]), None)
        if hit is None:
            failed_legs.append({"cycle": leg.get("cycle"), "leg": leg.get("leg"), "target": leg["target"]})
        else:
            ms = (hit["t_ns"] - t0) / 1e6
            arrival.append(ms)
            per_cycle[leg.get("cycle")] = per_cycle.get(leg.get("cycle"), 0) + 1
    completed = sum(1 for n in per_cycle.values() if n >= 2)
    stall_events = [e for e in events(records, t_from=t_start, t_to=t_end + 1)
                    if e["event_id"] == EventId.STEER_STALL]
    stall_samples = [s for s in tel if t_start <= s["t_ns"] <= t_end and s["fault_flags"] & Fault.STEER_STALL]
    fault_state = [s for s in tel if t_start <= s["t_ns"] <= t_end and s["state"] == State.FAULT]
    passed = (completed >= p["cycles"] and not stall_events and not stall_samples and not failed_legs
              and not fault_state)
    return _verdict(
        "steer-cycles", passed,
        {"metric": "completed lock-to-lock cycles with zero steer_stall event/fault", "cycles_required": p["cycles"],
         "cycle_definition": "move to -1000 (left lock) then to +1000 (right lock)",
         "arrive_band_permille": p["arrive_band_permille"]},
        cycles_completed=completed, legs_commanded=len(legs), legs_not_arrived=failed_legs,
        steer_stall_events=len(stall_events), steer_stall_fault_samples=len(stall_samples),
        fault_state_samples=len(fault_state), arrival_ms=summarize(arrival))


# ---------------------------------------------------------------------- battery

def analyze_battery(records: Records, **overrides: Any) -> dict:
    p = resolve_params(records, {"tolerance_v": 0.1}, overrides)
    tel = telemetry(records)
    points = []
    for m in marks(records, "battery_reading"):
        key = "vbat_drive_mv" if m["battery"] == "drive" else "vbat_logic_mv"
        win = [s[key] for s in tel if m["t_ns"] <= s["t_ns"] <= m["t_ns"] + int(m.get("window_ms", 1500) * 1e6)]
        if not win:
            points.append({"battery": m["battery"], "meter_v": m["meter_v"], "telemetry_v": None,
                           "diff_v": None, "pass_point": False, "samples": 0})
            continue
        tv = median(win) / 1000.0
        diff = tv - m["meter_v"]
        points.append({"battery": m["battery"], "point": m.get("point"), "meter_v": m["meter_v"],
                       "telemetry_v": round(tv, 4), "diff_v": round(diff, 4), "samples": len(win),
                       "pass_point": abs(diff) <= p["tolerance_v"]})
    trims: dict[str, Any] = {}
    for bat in ("drive", "logic"):
        pts = [x for x in points if x["battery"] == bat and x["telemetry_v"]]
        if not pts:
            continue
        ratios = [x["meter_v"] / x["telemetry_v"] for x in pts]
        t: dict[str, Any] = {"gain_trim": round(median(ratios), 5),
                             "gain_trim_percent": round((median(ratios) - 1.0) * 100.0, 3),
                             "how_to_apply": "new_scale = old_scale * gain_trim (telemetry_v * gain_trim == meter_v); "
                                             "re-run the test afterwards"}
        xs = [x["telemetry_v"] for x in pts]
        if len(pts) >= 2 and max(xs) - min(xs) >= 0.5:
            n = len(pts)
            mx, my = sum(xs) / n, sum(x["meter_v"] for x in pts) / n
            sxx = sum((x - mx) ** 2 for x in xs)
            gain = sum((x - mx) * (x2["meter_v"] - my) for x, x2 in zip(xs, pts)) / sxx
            t["linear_fit"] = {"gain": round(gain, 5), "offset_v": round(my - gain * mx, 4),
                               "formula": "meter_v = gain * telemetry_v + offset_v"}
        trims[bat] = t
    measured = [x for x in points if x["diff_v"] is not None]
    passed = bool(points) and len(measured) == len(points) and all(x["pass_point"] for x in points)
    return _verdict(
        "battery", passed,
        {"metric": "|telemetry voltage - multimeter| per reading", "tolerance_v": p["tolerance_v"]},
        readings=points, max_abs_diff_v=max((abs(x["diff_v"]) for x in measured), default=None),
        suggested_trim=trims)


# -------------------------------------------------------------------------- soak

def analyze_soak(records: Records, **overrides: Any) -> dict:
    p = resolve_params(records, {"minutes": 30.0, "max_crc_errors": None, "max_seq_gaps": None,
                                 "min_duration_fraction": 0.99}, overrides)
    starts, ends = marks(records, "soak_start"), marks(records, "soak_end")
    tel_all = telemetry(records)
    t0 = starts[0]["t_ns"] if starts else (tel_all[0]["t_ns"] if tel_all else 0)
    t1 = ends[-1]["t_ns"] if ends else (tel_all[-1]["t_ns"] if tel_all else t0)
    duration_s = (t1 - t0) / 1e9
    tel = [s for s in tel_all if t0 <= s["t_ns"] <= t1]
    boots = [e for e in events(records, t0, t1 + 1) if e["event_id"] == EventId.BOOT]
    lost = [e for e in events(records, t0, t1 + 1) if e["event_id"] == EventId.HEARTBEAT_LOST]
    regress = sum(1 for a, b in zip(tel, tel[1:]) if b["uptime_ms"] < a["uptime_ms"])
    crc = sum(r.get("count", 1) for r in rx_errors(records, "crc", t0, t1 + 1))
    gaps = rx_errors(records, "seq_gap", t0, t1 + 1)
    missing = sum(r.get("missing", 0) for r in gaps)
    host_dt = intervals_ms([s["t_ns"] for s in tel])
    dev_dt = [b["uptime_ms"] - a["uptime_ms"] for a, b in zip(tel, tel[1:]) if b["uptime_ms"] >= a["uptime_ms"]]
    nominal = median(dev_dt) if dev_dt else None
    jitter_host = [abs(d - nominal) for d in host_dt] if nominal else []
    jitter_dev = [abs(d - nominal) for d in dev_dt] if nominal else []
    hb_tx = [r["t_ns"] for r in records if r.get("rec") == "frame" and r.get("dir") == "tx"
             and r.get("type_name") == "HEARTBEAT" and t0 <= r["t_ns"] <= t1]
    hb_dt = intervals_ms(hb_tx)
    fails = []
    if boots:
        fails.append(f"{len(boots)} reboot(s) (EVENT BOOT)")
    if regress:
        fails.append(f"{regress} uptime regression(s) in telemetry")
    if duration_s < p["minutes"] * 60.0 * p["min_duration_fraction"]:
        fails.append(f"ran {duration_s:.1f} s, less than requested {p['minutes'] * 60.0:.0f} s")
    if not tel:
        fails.append("no telemetry received")
    if p["max_crc_errors"] is not None and crc > p["max_crc_errors"]:
        fails.append(f"CRC errors {crc} > {p['max_crc_errors']}")
    if p["max_seq_gaps"] is not None and missing > p["max_seq_gaps"]:
        fails.append(f"missing frames {missing} > {p['max_seq_gaps']}")
    return _verdict(
        "soak", not fails,
        {"metric": "EVENT BOOT count and telemetry uptime regressions during the run (must be 0)",
         "minutes_required": p["minutes"], "max_crc_errors": p["max_crc_errors"], "max_seq_gaps": p["max_seq_gaps"]},
        failure_reasons=fails, duration_s=round(duration_s, 3), telemetry_frames=len(tel),
        reboots_boot_events=len(boots), uptime_regressions=regress, heartbeat_lost_events=len(lost),
        crc_errors=crc, seq_gap_events=len(gaps), seq_missing_frames=missing,
        estop_telemetry_samples=sum(1 for s in tel if s["state"] == State.ESTOP),
        fault_telemetry_samples=sum(1 for s in tel if s["state"] == State.FAULT),
        nominal_telemetry_period_ms=nominal,
        telemetry_period_host_ms=summarize(host_dt), telemetry_period_device_ms=summarize(dev_dt),
        telemetry_jitter_host_ms=summarize(jitter_host), telemetry_jitter_device_ms=summarize(jitter_dev),
        heartbeat_tx_interval_ms=summarize(hb_dt),
        jitter_note="jitter = |interval - median device interval|; host intervals include USB/OS batching, "
                    "device intervals are the firmware's own uptime_ms differences (1 ms resolution)")


ANALYZERS = {
    "hb-loss": analyze_hb_loss, "arming": analyze_arming, "steer-accuracy": analyze_steer_accuracy,
    "steer-cycles": analyze_steer_cycles, "battery": analyze_battery, "soak": analyze_soak,
}
