"""Collects measurements made by test_e2e.py and prints them after the run (pytest -q shows no stdout)."""

REPORT: list[str] = []


def pytest_terminal_summary(terminalreporter):
    if REPORT:
        terminalreporter.section("virtual_s3 / cpctl end-to-end measurements (host simulation, not the ESP32)")
        for line in REPORT:
            terminalreporter.write_line(line)
