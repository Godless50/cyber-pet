"""Builders for synthetic JSONL records (the same shape recorder.py writes)."""

from __future__ import annotations

import math

NS = 1_000_000_000


class SynthLog:
    def __init__(self, info=True):
        self.records = [{"rec": "header", "tool": "cpctl", "tool_version": "t",
                         "device_info": {"git_sha": "abc12345", "fw_version": "0.1.0"} if info else None}]

    def tel(self, t_s, **kw):
        f = dict(uptime_ms=int(t_s * 1000), vbat_drive_mv=7800, vbat_logic_mv=5000, throttle_target_permille=0,
                 throttle_applied_permille=0, esc_pulse_us=1500, steer_target_permille=0, steer_pos_permille=0,
                 steer_adc_raw=2000, steer_drive_permille=0, speed_mm_s=0, state=2, flags=0x83, fault_flags=0)
        f.update(kw)
        self.records.append({"rec": "frame", "dir": "rx", "t_ns": int(t_s * NS), "type": 0x10,
                             "type_name": "TELEMETRY", "seq": 0, "len": 28, "fields": f, "raw": ""})

    def event(self, t_s, event_id, uptime_ms=0, arg=0):
        self.records.append({"rec": "frame", "dir": "rx", "t_ns": int(t_s * NS), "type": 0x12, "type_name": "EVENT",
                             "seq": 0, "len": 9, "fields": {"uptime_ms": uptime_ms, "event_id": event_id, "arg": arg},
                             "raw": ""})

    def tx_hb(self, t_s):
        self.records.append({"rec": "frame", "dir": "tx", "t_ns": int(t_s * NS), "type": 1, "type_name": "HEARTBEAT",
                             "seq": 0, "len": 4, "fields": {}, "raw": ""})

    def mark(self, t_s, name, **kw):
        self.records.append({"rec": "mark", "name": name, "t_ns": int(t_s * NS), **kw})

    def err(self, t_s, kind, **kw):
        self.records.append({"rec": "rx_error", "kind": kind, "t_ns": int(t_s * NS), **kw})


def hb_loss_log(latencies_ms, trials=None, never_neutral=False, invalid_trial=None, period=0.02):
    log = SynthLog()
    log.mark(0.0, "test_params", trials=trials if trials is not None else len(latencies_ms),
             threshold_ms=300.0, neutral_us=1500, telemetry_period_ms=20)
    for i, lat in enumerate(latencies_ms, start=1):
        t0 = 10.0 * i
        log.mark(t0 - 1.0, "trial_start", trial=i)
        if invalid_trial == i:
            log.mark(t0 - 0.5, "trial_invalid", trial=i, reason="never spun")
        log.mark(t0, "hb_cut", trial=i, t_last_hb_tx_ns=int(t0 * NS))
        for j in range(-10, 40):
            t = t0 + lat / 1000.0 + period * j
            neutral = j >= 0 and not never_neutral
            log.tel(t, esc_pulse_us=1500 if neutral else 1560, state=4 if neutral else 3,
                    throttle_applied_permille=0 if neutral else 30)
        log.mark(t0 + 2.0, "hb_resume", trial=i)
    return log.records


def steer_log(targets, dwell=3.0, offset=0.0, tau=0.1, oscillate=False, stuck=None, period=0.02, dev_tel=None):
    """Telemetry for a list of steering steps; first-order response, optional steady-state offset/oscillation."""
    log = SynthLog()
    log.mark(0.0, "test_params")
    pos = 0.0
    t = 1.0
    for k in range(5):
        log.tel(0.5 + 0.02 * k, steer_pos_permille=0)  # samples before the first step define the start position
    for idx, target in enumerate(targets):
        t_step = t
        log.mark(t_step, "steer_step", index=idx, target=target)
        n = int(dwell / period)
        for k in range(n):
            tt = t_step + k * period
            goal = target + offset
            if stuck is not None:
                goal = stuck
            pos = goal + (pos - goal) * math.exp(-period / tau)
            drive = int(max(-1000, min(1000, (goal - pos) * 2)))
            if oscillate and k * period > 1.0:
                drive = 40 if k % 2 else -40
            log.tel(tt, steer_pos_permille=int(round(pos)), steer_target_permille=target, steer_drive_permille=drive)
        t = t_step + dwell
    log.mark(t, "steer_end")
    return log.records


def cycles_log(cycles=50, stall_at=None, skip_arrival=None, fault_sample_at=None, leg_s=1.0, period=0.02):
    log = SynthLog()
    log.mark(0.0, "test_params", cycles=50)
    t = 1.0
    pos = 0.0
    for c in range(1, cycles + 1):
        for leg, target in ((0, -1000), (1, 1000)):
            log.mark(t, "cycle_leg", cycle=c, leg=leg, target=target)
            for k in range(int(leg_s / period)):
                tt = t + k * period
                if skip_arrival == (c, leg):
                    p = pos
                else:
                    p = pos + (target - pos) * min(1.0, k * period / 0.4)
                fault = 1 if fault_sample_at == (c, leg) and k == 5 else 0
                log.tel(tt, steer_pos_permille=int(round(p)), fault_flags=fault)
            if skip_arrival != (c, leg):
                pos = target
            if stall_at == (c, leg):
                log.event(t + 0.5, 5, 0, 3500)
            t += leg_s
    log.mark(t, "cycles_end")
    return log.records


def battery_log(readings, vd_mv=7800, vl_mv=5000):
    """readings: list of (battery, meter_v, drive_mv, logic_mv) taken at successive times."""
    log = SynthLog()
    log.mark(0.0, "test_params", tolerance_v=0.1)
    t = 1.0
    for i, (bat, meter, vd, vl) in enumerate(readings, start=1):
        log.mark(t, "battery_reading", battery=bat, point=i, meter_v=meter, window_ms=1500)
        for k in range(100):
            log.tel(t + k * 0.02, vbat_drive_mv=vd, vbat_logic_mv=vl)
        t += 5.0
    return log.records


def soak_log(seconds=10.0, period=0.05, boot_at=None, crc=0, gaps=0, regress_at=None, jitter=0.002, early_boot=True):
    log = SynthLog()
    log.mark(0.0, "test_params", minutes=seconds / 60.0)
    if early_boot:
        log.event(0.1, 1, 0, 1)  # boot before the window must not count
    log.mark(1.0, "soak_start")
    n = int(seconds / period)
    for k in range(n + 1):
        t = 1.0 + k * period + (jitter if k % 2 else 0.0)
        up = int(k * period * 1000)
        if regress_at is not None and k >= regress_at:
            up = int((k - regress_at) * period * 1000)
        log.tel(t, uptime_ms=up)
        log.tx_hb(1.0 + k * period * 2)
    if boot_at is not None:
        log.event(1.0 + boot_at, 1, 0, 1)
    for i in range(crc):
        log.err(2.0 + i * 0.1, "crc", count=1, total=i + 1)
    for i in range(gaps):
        log.err(3.0 + i * 0.1, "seq_gap", expected=1, got=3, missing=2)
    log.mark(1.0 + seconds, "soak_end")
    return log.records
