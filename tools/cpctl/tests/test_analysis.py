import pytest

from cpctl.analysis import (
    analyze_arming, analyze_battery, analyze_hb_loss, analyze_soak, analyze_steer_accuracy, analyze_steer_cycles,
)
from synth import NS, SynthLog, battery_log, cycles_log, hb_loss_log, soak_log, steer_log


# ---------------------------------------------------------------- hb-loss
def test_hb_loss_pass_with_exact_statistics():
    lats = [150 + 5 * i for i in range(20)]  # 150..245
    r = analyze_hb_loss(hb_loss_log(lats))
    assert r["pass"] and r["trials_measured"] == 20
    s = r["stop_ms"]
    assert s["n"] == 20 and s["min"] == 150.0 and s["max"] == 245.0 and s["median"] == 197.5
    assert 240.0 < s["p95"] <= 245.0 and s["p99"] <= 245.0
    assert r["margin_ms"] == 55.0
    assert r["estop_state_ms"]["max"] == 245.0
    assert abs(r["observed_telemetry_period_ms"]["median"] - 20.0) < 0.01
    assert "quantisation" in r["measurement_uncertainty"] and "serial_and_host_latency" in r["measurement_uncertainty"]


def test_hb_loss_boundary_300_passes_301_fails():
    assert analyze_hb_loss(hb_loss_log([300.0] * 3))["pass"]
    r = analyze_hb_loss(hb_loss_log([301.0] * 3))
    assert not r["pass"] and r["marginal_failure"]


def test_hb_loss_single_slow_trial_fails_and_is_marginal_flagged():
    r = analyze_hb_loss(hb_loss_log([200.0] * 19 + [320.0]))
    assert not r["pass"] and r["stop_ms"]["max"] == 320.0 and r["marginal_failure"]
    r = analyze_hb_loss(hb_loss_log([200.0] * 19 + [600.0]))
    assert not r["pass"] and not r["marginal_failure"]


def test_hb_loss_never_neutral_fails_as_unmeasured():
    r = analyze_hb_loss(hb_loss_log([100.0] * 3, never_neutral=True))
    assert not r["pass"] and r["trials_unmeasured"] == [1, 2, 3] and r["stop_ms"]["n"] == 0


def test_hb_loss_invalid_trial_and_missing_trials_fail():
    assert not analyze_hb_loss(hb_loss_log([100.0] * 3, invalid_trial=2))["pass"]
    r = analyze_hb_loss(hb_loss_log([100.0] * 19, trials=20))
    assert not r["pass"] and r["trials_requested"] == 20


def test_hb_loss_override_threshold():
    assert not analyze_hb_loss(hb_loss_log([200.0] * 3), threshold_ms=150.0)["pass"]


def test_hb_loss_reference_is_last_heartbeat_not_first_neutral_in_log():
    # samples that are already neutral BEFORE the cut must not count
    log = SynthLog()
    log.mark(0, "test_params", trials=1)
    for j in range(50):
        log.tel(10 + 0.02 * j, esc_pulse_us=1500)
    log.mark(11.0, "hb_cut", trial=1, t_last_hb_tx_ns=int(11.0 * NS))
    for j in range(50):
        log.tel(11.0 + 0.4 + 0.02 * j, esc_pulse_us=1500, state=4)
    r = analyze_hb_loss(log.records)
    assert r["stop_ms"]["max"] == 400.0 and not r["pass"]


# ----------------------------------------------------------------- arming
def arming_log(armed_after=1.2, boots=1, armed=True, flag=True):
    log = SynthLog()
    log.mark(0, "test_params", max_arming_s=20.0)
    log.event(1.0, 1, 0, 1)
    for b in range(1, boots):
        log.event(1.5 + b, 1, 0, 1)
    if armed:
        log.event(1.0 + armed_after, 2, int(armed_after * 1000) + 3, 0)
        for k in range(10):
            log.tel(1.0 + armed_after + 0.05 * (k + 1), flags=0x83 if flag else 0x03)
    return log.records


def test_arming_pass_reports_times():
    r = analyze_arming(arming_log())
    assert r["pass"] and r["valid_attempt"] and r["arming_ms_device"] == 1203
    assert abs(r["arming_ms_host"] - 1200.0) < 0.01 and r["failure_reason"] is None


@pytest.mark.parametrize("kw,reason", [
    (dict(armed=False), "no EVENT ESC_ARMED"),
    (dict(boots=2), "boot loop"),
    (dict(armed_after=25.0), "longer than"),
    (dict(flag=False), "esc_armed flag"),
])
def test_arming_failures(kw, reason):
    r = analyze_arming(arming_log(**kw))
    assert not r["pass"] and r["valid_attempt"] and reason in r["failure_reason"]


def test_arming_without_boot_is_not_a_valid_attempt():
    log = SynthLog()
    log.tel(1.0)
    r = analyze_arming(log.records)
    assert not r["pass"] and not r["valid_attempt"]


# ---------------------------------------------------------- steer-accuracy
TARGETS = [0, 300, -300, 600, -600, 900, -900, 0]


def test_steer_accuracy_pass():
    r = analyze_steer_accuracy(steer_log(TARGETS))
    assert r["pass"], [s["failure"] for s in r["steps"]]
    assert r["steps_measured"] == 8 and r["worst_error_pct"] < 0.5
    assert r["oscillations"]["max"] == 0
    assert 0 < r["settling_ms"]["max"] < 1000
    assert r["steps"][1]["overshoot_pct_of_step"] == 0.0
    assert r["ss_error_pct"]["n"] == 8


@pytest.mark.parametrize("offset,expect_pass", [(59, True), (61, False), (-80, False)])
def test_steer_accuracy_error_threshold_is_3_percent_of_2000(offset, expect_pass):
    r = analyze_steer_accuracy(steer_log([300, -300], offset=offset))
    assert r["pass"] is expect_pass
    assert abs(r["worst_error_pct"] - abs(offset) / 20.0) < 0.15


def test_steer_accuracy_oscillation_fails():
    r = analyze_steer_accuracy(steer_log([500, -500], oscillate=True))
    assert not r["pass"] and r["oscillations"]["max"] > 10
    assert all("oscillation" in s["failure"] for s in r["steps"])


def test_steer_accuracy_oscillation_threshold_override():
    r = analyze_steer_accuracy(steer_log([500], oscillate=True), max_oscillations=10_000)
    assert r["pass"]


def test_steer_accuracy_never_settles():
    r = analyze_steer_accuracy(steer_log([500], stuck=200))
    assert not r["pass"] and r["steps"][0]["settling_ms"] is None
    assert "never settled" in r["steps"][0]["failure"] and r["steps"][0]["ss_error_pct"] == 15.0


def test_steer_accuracy_uncalibrated_position_fails():
    recs = steer_log([300])
    for rec in recs:
        if rec.get("rec") == "frame":
            rec["fields"]["steer_pos_permille"] = -32768
    r = analyze_steer_accuracy(recs)
    assert not r["pass"] and r["steps"][0]["pass_step"] is False


def test_steer_accuracy_overshoot_is_measured():
    recs = steer_log([600], tau=0.05)
    # inject an overshoot peak of 90 permille above the target mid-step
    n = 0
    for rec in recs:
        if rec.get("rec") == "frame" and rec["t_ns"] > int(1.3 * NS) and n < 3:
            rec["fields"]["steer_pos_permille"] = 690
            n += 1
    r = analyze_steer_accuracy(recs)
    assert r["steps"][0]["overshoot_permille"] == 90.0 and r["steps"][0]["overshoot_pct_of_step"] == 15.0


def test_steer_accuracy_no_data_fails():
    assert not analyze_steer_accuracy(SynthLog().records)["pass"]


# ----------------------------------------------------------- steer-cycles
def test_steer_cycles_pass_50():
    r = analyze_steer_cycles(cycles_log(50))
    assert r["pass"] and r["cycles_completed"] == 50 and r["steer_stall_events"] == 0
    assert r["arrival_ms"]["n"] == 100 and r["arrival_ms"]["max"] < 600


def test_steer_cycles_fail_on_stall_event():
    r = analyze_steer_cycles(cycles_log(50, stall_at=(17, 1)))
    assert not r["pass"] and r["steer_stall_events"] == 1


def test_steer_cycles_fail_on_stall_fault_flag_only():
    r = analyze_steer_cycles(cycles_log(50, fault_sample_at=(3, 0)))
    assert not r["pass"] and r["steer_stall_fault_samples"] == 1


def test_steer_cycles_fail_when_fewer_cycles_or_leg_not_reached():
    assert not analyze_steer_cycles(cycles_log(49))["pass"]
    r = analyze_steer_cycles(cycles_log(50, skip_arrival=(5, 1)))
    assert not r["pass"] and r["legs_not_arrived"][0]["cycle"] == 5 and r["cycles_completed"] == 49


def test_steer_cycles_stall_before_window_is_ignored():
    recs = cycles_log(50)
    log = SynthLog()
    log.event(-5.0, 5, 0, 1)
    recs += log.records[1:]
    assert analyze_steer_cycles(recs)["pass"]


# ---------------------------------------------------------------- battery
def test_battery_pass_and_trim():
    r = analyze_battery(battery_log([("drive", 7.85, 7800, 5000), ("logic", 5.05, 7800, 5000)]))
    assert r["pass"] and r["max_abs_diff_v"] == 0.05
    assert r["readings"][0]["telemetry_v"] == 7.8 and r["readings"][0]["diff_v"] == -0.05
    assert r["suggested_trim"]["drive"]["gain_trim"] == round(7.85 / 7.8, 5)


@pytest.mark.parametrize("meter,ok", [(7.89, True), (7.70, True), (7.91, False), (7.69, False)])
def test_battery_tolerance_edges(meter, ok):
    r = analyze_battery(battery_log([("drive", meter, 7800, 5000)]))
    assert r["pass"] is ok


def test_battery_fail_reports_gain_correction():
    r = analyze_battery(battery_log([("drive", 7.5, 7800, 5000)]))
    t = r["suggested_trim"]["drive"]
    assert not r["pass"] and abs(t["gain_trim"] - 7.5 / 7.8) < 1e-4 and t["gain_trim_percent"] < 0
    assert "meter_v" in t["how_to_apply"]


def test_battery_two_point_fit_gives_offset():
    log = SynthLog()
    log.mark(0, "test_params")
    # telemetry = 1.02 * true - 0.1 (V)
    for i, true_v in enumerate((6.0, 8.0)):
        t = 1.0 + 5 * i
        log.mark(t, "battery_reading", battery="drive", point=i + 1, meter_v=true_v, window_ms=1500)
        for k in range(50):
            log.tel(t + 0.02 * k, vbat_drive_mv=int(round((1.02 * true_v - 0.1) * 1000)))
    fit = analyze_battery(log.records)["suggested_trim"]["drive"]["linear_fit"]
    assert abs(fit["gain"] - 1 / 1.02) < 1e-3 and abs(fit["offset_v"] - 0.1 / 1.02) < 1e-3


def test_battery_without_readings_or_telemetry_fails():
    assert not analyze_battery(SynthLog().records)["pass"]
    log = SynthLog()
    log.mark(1.0, "battery_reading", battery="drive", point=1, meter_v=7.8, window_ms=1500)
    r = analyze_battery(log.records)
    assert not r["pass"] and r["readings"][0]["telemetry_v"] is None


# ------------------------------------------------------------------- soak
def test_soak_pass_with_numeric_stats():
    r = analyze_soak(soak_log(10.0))
    assert r["pass"] and r["reboots_boot_events"] == 0 and r["uptime_regressions"] == 0
    assert r["telemetry_frames"] == 201 and r["duration_s"] == 10.0
    assert r["nominal_telemetry_period_ms"] == 50.0
    h = r["telemetry_jitter_host_ms"]
    assert h["n"] == 200 and h["max"] == pytest.approx(2.0, abs=0.01) and h["min"] == pytest.approx(2.0, abs=0.01)
    assert r["telemetry_period_host_ms"]["median"] == 50.0
    assert r["heartbeat_tx_interval_ms"]["median"] == 100.0


def test_soak_reboot_fails_but_boot_before_window_does_not():
    r = analyze_soak(soak_log(10.0, boot_at=5.0))
    assert not r["pass"] and r["reboots_boot_events"] == 1


def test_soak_uptime_regression_fails_even_without_boot_event():
    r = analyze_soak(soak_log(10.0, regress_at=100))
    assert not r["pass"] and r["uptime_regressions"] == 1


def test_soak_short_run_fails_duration():
    r = analyze_soak(soak_log(10.0), minutes=0.5)
    assert not r["pass"] and any("less than requested" in x for x in r["failure_reasons"])


def test_soak_crc_and_gap_counters_and_optional_thresholds():
    r = analyze_soak(soak_log(10.0, crc=3, gaps=2))
    assert r["pass"] and r["crc_errors"] == 3 and r["seq_gap_events"] == 2 and r["seq_missing_frames"] == 4
    assert not analyze_soak(soak_log(10.0, crc=3), max_crc_errors=2)["pass"]
    assert not analyze_soak(soak_log(10.0, gaps=2), max_seq_gaps=3)["pass"]


def test_soak_no_telemetry_fails():
    log = SynthLog()
    log.mark(0, "soak_start")
    log.mark(5, "soak_end")
    assert not analyze_soak(log.records, minutes=0.01)["pass"]
