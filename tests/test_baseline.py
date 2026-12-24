from __future__ import annotations

import json
from pathlib import Path

import pytest

from hwid_lab.baseline import (
    diff_baselines,
    flatten_baseline,
    format_value,
    load_baseline,
)


SAMPLE_BEFORE = {
    "schema": 1,
    "utc": "2026-12-24T06:00:00Z",
    "os": {"build": "26300", "lastBootUTC": "2026-12-24T05:00:00Z"},
    "registry": {"machineGuid": "11111111-1111-1111-1111-111111111111"},
    "volumes": {"status": "observed", "value": [{"deviceId": "C:", "serialNumber": "AAAA1111"}]},
    "network": {"status": "observed", "value": [{"mac": "52:54:00:00:00:01"}]},
    "arp": {"status": "observed", "value": []},
    "tpm": {"status": "unknown", "errorType": "Exception"},
}


def test_flatten_uses_dotted_paths_and_indices():
    flat = flatten_baseline(SAMPLE_BEFORE)
    assert flat["os.build"] == "26300"
    assert flat["registry.machineGuid"] == "11111111-1111-1111-1111-111111111111"
    assert flat["volumes.value[0].serialNumber"] == "AAAA1111"
    assert flat["network.value[0].mac"] == "52:54:00:00:00:01"
    assert flat["arp.value"] == []
    assert flat["tpm.status"] == "unknown"


def test_identical_baselines_have_no_changes():
    assert diff_baselines(SAMPLE_BEFORE, SAMPLE_BEFORE) == []


def test_volatile_fields_ignored_by_default_but_can_be_included():
    # Real capture shape: probes wrap values as {"status": "observed", "value": ...}.
    before = {
        "schema": 1,
        "utc": "2026-12-24T06:00:00Z",
        "os": {"status": "observed", "value": {"build": "26300", "lastBootUTC": "2026-12-24T05:00:00Z"}},
        "registry": {"status": "observed", "value": {"machineGuid": "11111111-1111-1111-1111-111111111111"}},
        "arp": {"status": "observed", "value": [{"ip": "192.168.64.1", "state": "Reachable"}]},
    }
    after = json.loads(json.dumps(before))
    after["utc"] = "2026-12-24T07:00:00Z"
    after["os"]["value"]["lastBootUTC"] = "2026-12-24T06:30:00Z"
    after["arp"]["value"] = [{"ip": "192.168.64.1", "state": "Stale"}, {"ip": "255.255.255.255", "state": "Permanent"}]
    assert diff_baselines(before, after) == []
    volatile = diff_baselines(before, after, include_volatile=True)
    assert {c["path"] for c in volatile} == {
        "utc",
        "os.value.lastBootUTC",
        "arp.value[0].state",
        "arp.value[1].ip",
        "arp.value[1].state",
    }
    assert all(c["kind"] in {"changed", "added"} for c in volatile)


def test_arp_cache_changes_do_not_hide_real_identifier_changes():
    before = {
        "utc": "2026-12-24T06:00:00Z",
        "registry": {"status": "observed", "value": {"machineGuid": "old"}},
        "arp": {"status": "observed", "value": [{"ip": "192.168.64.1", "state": "Reachable"}]},
    }
    after = {
        "utc": "2026-12-24T07:00:00Z",
        "registry": {"status": "observed", "value": {"machineGuid": "new"}},
        "arp": {"status": "observed", "value": []},
    }
    changes = diff_baselines(before, after)
    assert [c["path"] for c in changes] == ["registry.value.machineGuid"]


def test_changed_added_and_removed_paths():
    after = json.loads(json.dumps(SAMPLE_BEFORE))
    after["registry"]["machineGuid"] = "22222222-2222-2222-2222-222222222222"
    after["network"]["value"][0]["mac"] = "52:54:00:00:00:02"
    after["arp"]["value"] = [{"ip": "192.168.64.1"}]  # volatile cache: ignored by default
    after["monitors"] = {"status": "observed", "value": [{"serialNumber": "MON1"}]}
    after["os"]["newField"] = "fresh"
    del after["tpm"]["errorType"]

    changes = {c["path"]: c for c in diff_baselines(SAMPLE_BEFORE, after)}
    assert changes["registry.machineGuid"] == {
        "path": "registry.machineGuid",
        "kind": "changed",
        "before": "11111111-1111-1111-1111-111111111111",
        "after": "22222222-2222-2222-2222-222222222222",
    }
    assert changes["network.value[0].mac"]["kind"] == "changed"
    assert changes["monitors.value[0].serialNumber"]["kind"] == "added"
    assert not any(p.startswith("arp") for p in changes)
    assert changes["os.newField"]["kind"] == "added"
    assert changes["tpm.errorType"] == {
        "path": "tpm.errorType",
        "kind": "removed",
        "before": "Exception",
        "after": None,
    }
    # A 0/None difference or int/bool difference counts as changed.
    assert diff_baselines({"a": 0}, {"a": False})[0]["kind"] == "changed"


def test_probe_status_transition_is_reported():
    before = {"tpm": {"status": "unknown", "errorType": "TpmWmiException"}}
    after = {"tpm": {"status": "observed", "value": {"present": True}}}
    paths = {c["path"]: c["kind"] for c in diff_baselines(before, after)}
    assert paths["tpm.status"] == "changed"
    assert paths["tpm.errorType"] == "removed"
    assert paths["tpm.value.present"] == "added"


def test_load_baseline_accepts_bom_and_rejects_bad_files(tmp_path: Path):
    p = tmp_path / "b.json"
    p.write_text("\ufeff" + json.dumps(SAMPLE_BEFORE), encoding="utf-8")
    loaded = load_baseline(p)
    assert loaded["schema"] == 1
    with pytest.raises(ValueError):
        load_baseline(tmp_path / "missing.json")
    bad = tmp_path / "bad.json"
    bad.write_text("{not json", encoding="utf-8")
    with pytest.raises(ValueError):
        load_baseline(bad)
    arr = tmp_path / "arr.json"
    arr.write_text("[1, 2]", encoding="utf-8")
    with pytest.raises(ValueError):
        load_baseline(arr)


def test_format_value_truncates_compactly():
    assert format_value("abc") == "abc"
    assert format_value(123) == "123"
    assert format_value({"k": "v"}) == '{"k": "v"}'
    long = format_value("x" * 200, max_len=20)
    assert len(long) == 20 and long.endswith("…")
