import json
import os

import pytest

from cpctl import cli
from cpctl.cli import main, update_arming_tally
from cpctl.recorder import read_records


def test_missing_port_is_an_error(capsys):
    with pytest.raises(SystemExit):
        main(["info"])
    assert "--port is required" in capsys.readouterr().err


@pytest.mark.parametrize("argv", [
    ["--port", "sim", "drive", "--throttle", "1001", "--ms", "100"],
    ["--port", "sim", "drive", "--throttle", "10", "--ms", "0"],
    ["--port", "sim", "drive", "--throttle", "10", "--steer", "-1001", "--ms", "10"],
    ["--port", "sim", "steer", "--pos", "5000"],
    ["--port", "sim", "set-limit", "1001"],
    ["--port", "sim", "test", "steer-accuracy", "--targets", "0,2000"],
    ["--port", "sim", "test", "nope"],
])
def test_argument_validation_rejects_out_of_range(argv):
    with pytest.raises(SystemExit) as e:
        main(argv)
    assert e.value.code == 2


@pytest.mark.parametrize("name", ["hb-loss", "steer-accuracy", "steer-cycles", "soak"])
def test_motion_tests_refuse_without_wheels_in_air(name, tmp_path, capsys):
    out = tmp_path / "logs"
    rc = main(["--port", "sim", "test", name, "--out-dir", str(out)])
    cap = capsys.readouterr()
    assert rc == 2 and "WHEELS IN THE AIR" in cap.out and "--wheels-in-air" in cap.err
    assert not out.exists()  # nothing was opened or written


def test_info_stop_steer_calibrate_clear_fault_set_limit(capsys):
    assert main(["--port", "sim", "info"]) == 0
    assert "git=a1b2c3d4" in capsys.readouterr().out
    assert main(["--port", "sim", "stop"]) == 0
    assert "STOP: ACK" in capsys.readouterr().out
    assert main(["--port", "sim", "steer", "--pos", "400"]) == 0
    assert "(target +400)" in capsys.readouterr().out
    assert main(["--port", "sim", "calibrate-steering"]) == 0
    assert "adc_min=500 adc_max=3500" in capsys.readouterr().out
    assert main(["--port", "sim", "clear-fault"]) == 0
    assert "CLEAR_FAULT: ACK" in capsys.readouterr().out
    assert main(["--port", "sim", "set-limit", "200"]) == 0
    out = capsys.readouterr().out
    assert "SET_THROTTLE_LIMIT 200: ACK" in out and "throttle_limit=200" in out


def test_monitor_prints_telemetry_events_and_writes_log(tmp_path, capsys):
    log = str(tmp_path / "m.jsonl")
    assert main(["--port", "sim", "monitor", "--seconds", "1.0", "--rate", "0", "--log", log]) == 0
    out = capsys.readouterr().out
    assert "TEL up=" in out and "EVENT BOOT" in out and "LOG boot: cp sim" in out and "INFO proto=1" in out
    records = read_records(log)
    assert records[0]["rec"] == "header" and records[0]["device_info"]["git_sha"] == "a1b2c3d4"


def test_drive_resends_motion_cmd_every_second_with_shrinking_duration_and_ends_with_stop(tmp_path):
    log = str(tmp_path / "d.jsonl")
    assert main(["--port", "sim", "drive", "--throttle", "100", "--steer", "50", "--ms", "2600", "--log", log]) == 0
    tx = [r for r in read_records(log) if r.get("rec") == "frame" and r["dir"] == "tx"]
    motion = [r for r in tx if r["type_name"] == "MOTION_CMD"]
    durations = [int.from_bytes(bytes.fromhex(r["raw"])[9:11], "little") for r in motion]
    assert len(motion) >= 3 and durations[0] == 2000 and all(1 <= d <= 2000 for d in durations)
    assert durations == sorted(durations, reverse=True) and durations[-1] <= 700
    assert tx[-1]["type_name"] == "STOP"                       # shutdown STOP is the last frame sent
    assert sum(1 for r in tx if r["type_name"] == "HEARTBEAT") >= 20   # heartbeat kept running throughout


def test_test_battery_writes_log_and_summary_with_device_info(tmp_path, capsys):
    out = tmp_path / "o"
    rc = main(["--port", "sim", "test", "battery", "--out-dir", str(out), "--drive-v", "7.8", "--logic-v", "7,6"])
    assert rc == 0
    files = sorted(os.listdir(out))
    assert any(f.endswith(".jsonl") for f in files) and any(f.endswith(".summary.json") for f in files)
    summ = json.load(open(out / [f for f in files if f.endswith(".summary.json")][0]))
    assert summ["pass"] and summ["test"] == "battery" and summ["device_info"]["git_sha"] == "a1b2c3d4"
    assert summ["tool_version"] and summ["stage1_criterion"]
    # analyze re-computes the same verdict from the log
    log = str(out / [f for f in files if f.endswith(".jsonl")][0])
    assert main(["analyze", "battery", log]) == 0
    assert "battery: PASS" in capsys.readouterr().out


def test_test_arming_keeps_a_persistent_tally(tmp_path, capsys):
    out = tmp_path / "o"
    tally = str(tmp_path / "tally.json")
    for n in (1, 2):
        assert main(["--port", "sim", "test", "arming", "--out-dir", str(out), "--tally", tally,
                     "--wait-boot-s", "3"]) == 0
        assert f"attempts {n}/20, successes {n}" in capsys.readouterr().out
    assert len(json.load(open(tally))["attempts"]) == 2


def test_test_arming_without_boot_is_not_counted(tmp_path, capsys):
    cfg_out = tmp_path / "o"
    # patch the simulator config through open_session defaults: no boot on start
    from cpctl import session
    from cpctl.sim import SimConfig
    orig = session.make_transport
    session.make_transport = lambda port, baud, sim_config=None: orig(port, baud, SimConfig(boot_on_start=False))
    try:
        rc = main(["--port", "sim", "test", "arming", "--out-dir", str(cfg_out), "--wait-boot-s", "0.3"])
    finally:
        session.make_transport = orig
    assert rc == 2 and not os.path.exists(cfg_out / "arming_tally.json")


def summary(ok, sha="aaaa0001"):
    return {"pass": ok, "device_info": {"git_sha": sha, "fw_version": "0.1.0"}, "arming_ms_device": 900,
            "failure_reason": None if ok else "x"}


def test_tally_criterion_20_of_20(tmp_path):
    path = str(tmp_path / "t.json")
    for i in range(19):
        rep = update_arming_tally(path, summary(True), "l")
        assert not rep["criterion_met"] and rep["attempts"] == i + 1
    rep = update_arming_tally(path, summary(True), "l")
    assert rep["criterion_met"] and rep["attempts"] == 20 and rep["successes"] == 20


def test_tally_failure_in_first_20_and_per_build_separation(tmp_path):
    path = str(tmp_path / "t.json")
    update_arming_tally(path, summary(True), "l")
    rep = update_arming_tally(path, summary(False), "l")
    assert rep["criterion_failed"] and rep["successes"] == 1
    rep = update_arming_tally(path, summary(True, sha="bbbb0002"), "l")
    assert rep["attempts"] == 1 and rep["other_builds_in_file"] == ["aaaa0001"] and not rep["criterion_failed"]


def test_ports_command_runs(capsys):
    assert main(["ports"]) in (0, 1)


def test_format_helpers():
    from cpctl.protocol import Telemetry
    line = cli.format_telemetry(Telemetry(state=2, flags=0x83, fault_flags=1), 1.5)
    assert "IDLE" in line and "esc_armed" in line and "steer_stall" in line and "pos=  n/a" in line
