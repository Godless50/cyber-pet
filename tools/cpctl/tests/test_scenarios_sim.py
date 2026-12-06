"""Each `test` subcommand's runner + analysis, end to end against the simulator (real time, short parameters),
including a failing case for every criterion."""

import pytest

from cpctl.analysis import ANALYZERS
from cpctl.protocol import EventId
from cpctl.recorder import read_records
from cpctl.scenarios import RUNNERS, TestAbort
from cpctl.session import open_session
from cpctl.sim import SimConfig

FAST = dict(steer_rate=8000.0)


def run(tmp_path, name, cfg=None, runner_kw=None, analysis_kw=None, request_info=None):
    path = str(tmp_path / f"{name}.jsonl")
    abort = None
    with open_session("sim", log_path=path, request_info=(name != "arming") if request_info is None else request_info,
                      sim_config=cfg or SimConfig(**FAST)) as link:
        try:
            RUNNERS[name](link, lambda m: None, **(runner_kw or {}))
        except TestAbort as exc:
            abort = str(exc)
    records = read_records(path)
    return ANALYZERS[name](records, **(analysis_kw or {})), abort, records


HB = dict(trials=2, gap_s=0.05, motion_ms=800, run_before_cut_s=0.2, spin_timeout_s=0.5, threshold_ms=500.0)


def test_hb_loss_sim_pass(tmp_path):
    r, abort, records = run(tmp_path, "hb-loss", runner_kw=HB)
    assert abort is None and r["pass"], r
    assert r["trials_measured"] == 2 and 240.0 <= r["stop_ms"]["min"] and r["stop_ms"]["max"] < 500.0
    assert 15 < r["observed_telemetry_period_ms"]["median"] < 30  # SERVICE set the period to 20 ms
    assert records[0]["device_info"]["git_sha"] == "a1b2c3d4"


def test_hb_loss_sim_slow_firmware_fails_threshold(tmp_path):
    r, abort, _ = run(tmp_path, "hb-loss", SimConfig(hb_timeout_ms=450.0, **FAST), {**HB, "threshold_ms": 300.0},
                      analysis_kw={})
    assert abort is None and not r["pass"]
    assert r["stop_ms"]["min"] >= 450.0 and r["margin_ms"] < 0


def test_hb_loss_sim_motion_never_started_is_invalid(tmp_path):
    r, abort, _ = run(tmp_path, "hb-loss", runner_kw={**HB, "throttle": 1, "spin_timeout_s": 0.2, "trials": 1})
    assert not r["pass"] and len(r["trials_invalid"]) == 1


def test_arming_sim_pass_and_fail(tmp_path):
    r, abort, _ = run(tmp_path, "arming", runner_kw=dict(wait_boot_s=2.0, arm_timeout_s=2.0))
    assert r["pass"] and 250 <= r["arming_ms_device"] < 1000 and r["valid_attempt"]
    r, _, records = run(tmp_path, "arming", SimConfig(never_arm=True), dict(wait_boot_s=2.0, arm_timeout_s=0.5))
    assert not r["pass"] and r["valid_attempt"] and "ESC_ARMED" in r["failure_reason"]
    assert records[0]["device_info"] is not None  # header written even though arming failed? INFO fetched at the end


def test_arming_sim_no_boot_is_not_counted(tmp_path):
    r, _, _ = run(tmp_path, "arming", SimConfig(boot_on_start=False), dict(wait_boot_s=0.3))
    assert not r["pass"] and not r["valid_attempt"]


STEER = dict(targets=[0, 500, -500], repeats=1, dwell_s=0.9, steady_s=0.3, center_s=0.3)


def test_steer_accuracy_sim_pass(tmp_path):
    r, abort, _ = run(tmp_path, "steer-accuracy", runner_kw=STEER)
    assert abort is None and r["pass"], [s["failure"] for s in r["steps"]]
    assert r["steps_measured"] == 3 and r["worst_error_pct"] <= 0.1


def test_steer_accuracy_sim_offset_fails(tmp_path):
    r, _, _ = run(tmp_path, "steer-accuracy", SimConfig(steer_offset=100, **FAST), STEER)
    assert not r["pass"] and r["worst_error_pct"] >= 4.9


def test_steer_accuracy_sim_chatter_fails(tmp_path):
    r, _, _ = run(tmp_path, "steer-accuracy", SimConfig(steer_chatter=True, **FAST), STEER)
    assert not r["pass"] and r["oscillations"]["max"] > 5 and r["worst_error_pct"] <= 3.0


def test_steer_accuracy_sim_stall_aborts_and_fails(tmp_path):
    r, abort, _ = run(tmp_path, "steer-accuracy", SimConfig(stall_at_lock=True, **FAST),
                      {**STEER, "targets": [0, 1000]})
    assert abort and "stall" in abort and not r["pass"]


def test_steer_accuracy_sim_calibrates_when_needed(tmp_path):
    r, abort, records = run(tmp_path, "steer-accuracy", SimConfig(calibrated=False, **FAST), STEER)
    assert abort is None and r["pass"]
    assert any(x.get("fields", {}).get("event_name") == "STEER_CALIB_DONE" for x in records if x.get("rec") == "frame")


CYC = dict(cycles=2, lock_dwell_s=0.05, move_timeout_s=2.0)


def test_steer_cycles_sim_pass(tmp_path):
    r, abort, _ = run(tmp_path, "steer-cycles", runner_kw=CYC)
    assert abort is None and r["pass"] and r["cycles_completed"] == 2 and r["arrival_ms"]["n"] == 4


def test_steer_cycles_sim_stall_fails(tmp_path):
    r, abort, _ = run(tmp_path, "steer-cycles", SimConfig(stall_at_lock=True, **FAST), CYC)
    assert abort and not r["pass"] and r["steer_stall_events"] == 1


def test_steer_cycles_sim_slow_steering_fails_to_arrive(tmp_path):
    r, _, _ = run(tmp_path, "steer-cycles", SimConfig(steer_rate=200.0), {**CYC, "cycles": 1, "move_timeout_s": 0.3})
    assert not r["pass"] and r["legs_not_arrived"]


BAT = dict(window_ms=300)


def test_battery_sim_pass_and_gain_error_fails(tmp_path):
    kw = {**BAT, "preset": {"drive": [7.80], "logic": [7.60]}}
    r, _, _ = run(tmp_path, "battery", runner_kw=kw)
    assert r["pass"] and r["max_abs_diff_v"] == 0.0
    r, _, _ = run(tmp_path, "battery", SimConfig(vbat_drive_gain=1.03, **FAST), kw)
    assert not r["pass"] and abs(r["suggested_trim"]["drive"]["gain_trim"] - 1 / 1.03) < 0.001
    assert r["readings"][1]["pass_point"]  # logic battery still fine


def test_battery_sim_interactive_prompt_accepts_decimal_comma_and_retries_bad_input(tmp_path):
    answers = iter(["abc", "7,81", "", ])  # bad, drive reading, logic skipped
    r, _, _ = run(tmp_path, "battery", runner_kw={**BAT, "input_fn": lambda prompt: next(answers)})
    assert len(r["readings"]) == 1 and r["readings"][0]["meter_v"] == 7.81 and r["pass"]


SOAK = dict(minutes=0.05, step_s=0.4)


def test_soak_sim_pass_with_clean_link(tmp_path):
    r, abort, _ = run(tmp_path, "soak", runner_kw=SOAK)
    assert abort is None and r["pass"], r["failure_reasons"]
    assert r["reboots_boot_events"] == 0 and r["crc_errors"] == 0 and r["seq_missing_frames"] == 0
    assert r["telemetry_frames"] > 40 and abs(r["nominal_telemetry_period_ms"] - 50) <= 2


def test_soak_sim_reboot_fails_and_link_errors_are_counted(tmp_path):
    r, _, _ = run(tmp_path, "soak", SimConfig(reboot_after_s=1.5, **FAST), SOAK)
    assert not r["pass"] and r["reboots_boot_events"] == 1
    r, _, _ = run(tmp_path, "soak", SimConfig(corrupt_every=9, drop_every=13, **FAST), SOAK)
    assert r["crc_errors"] >= 3 and r["seq_missing_frames"] >= 2  # corrupt frames also leave a SEQ hole


def test_soak_sim_threshold_on_crc_errors(tmp_path):
    r, _, _ = run(tmp_path, "soak", SimConfig(corrupt_every=9, **FAST), SOAK, {"max_crc_errors": 0})
    assert not r["pass"]


def test_every_runner_has_an_analyzer():
    assert set(RUNNERS) == set(ANALYZERS)
    assert EventId.BOOT == 1
