import re
from pathlib import Path


SOURCE = (Path(__file__).parents[1] / "main" / "main.c").read_text(encoding="utf-8")


def test_parameter_sweep_reuses_continuous_stress_runner():
    assert "run_stress(true, group, &rssi_stats);" in SOURCE
    assert 'cJSON_AddStringToObject(summary, "rateMode", "notify-response-limited");' in SOURCE


def test_deprecated_step_interval_fields_are_not_accepted_by_firmware():
    for field in ("start_interval_ms", "min_interval_ms", "step_every"):
        assert re.search(rf"\b{field}\b", SOURCE) is None
    for json_field in ("startIntervalMs", "minIntervalMs", "stepEvery"):
        assert json_field not in SOURCE


def test_esp32_s3_full_tx_power_range_is_not_artificially_truncated():
    assert "requested_tx_power_dbm < -24" in SOURCE
    assert "requested_tx_power_dbm > 20" in SOURCE
    assert "requested_tx_power_dbm < -12" not in SOURCE
    assert "requested_tx_power_dbm > 9" not in SOURCE
