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


def test_network_ifindex_is_volatile_runtime_state():
    # Real hardware: Windows reassigns adapter ifIndex across a reboot while
    # name/GUID/MAC/IPv4 stay identical.
    before = {
        "utc": "2026-12-24T19:41:57Z",
        "network": {
            "status": "observed",
            "value": [
                {"name": "Wi-Fi 2", "ifIndex": 4, "mac": "AA:BB:CC:DD:EE:01"},
                {"name": "Ethernet 2", "ifIndex": 7, "mac": "AA:BB:CC:DD:EE:02"},
            ],
        },
    }
    after = json.loads(json.dumps(before))
    after["network"]["value"][0]["ifIndex"] = 7
    after["network"]["value"][1]["ifIndex"] = 10
    assert diff_baselines(before, after) == []
    volatile = {c["path"] for c in diff_baselines(before, after, include_volatile=True)}
    assert volatile == {"network.value[0].ifIndex", "network.value[1].ifIndex"}
    # The adapter's real identity fields are still compared.
    after["network"]["value"][0]["mac"] = "AA:BB:CC:DD:EE:99"
    assert {c["path"] for c in diff_baselines(before, after)} == {"network.value[0].mac"}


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


def test_phase2_identifier_paths_are_reported():
    before = {
        "schema": 1,
        "utc": "2026-12-24T17:00:00Z",
        "registry": {
            "status": "observed",
            "value": {
                "machineGuid": "f8728b65-4832-4808-87b6-ede8a42a633a",
                "hardwareProfileGuid": "{5f84983a-e939-11f1-b9ca-806e6f6e6963}",
                "telemetryMachineId": "{5989D760-78CF-4E30-8A49-64C9452BA1F0}",
            },
        },
        "volumes": {"status": "observed", "value": [{"deviceId": "C:", "serialNumber": "DAE64106"}]},
        "volumeBootSectors": {
            "status": "observed",
            "value": [{"deviceId": "C:", "oemId": "NTFS", "serial64": "ECDAE67ADAE64106"}],
        },
    }
    after = json.loads(json.dumps(before))
    after["registry"]["value"]["machineGuid"] = "6bd822b7-ccd8-48f1-b82d-d71dbb467134"
    after["registry"]["value"]["hardwareProfileGuid"] = "{e6186d33-f80e-41e6-8ec0-8756ccd2343b}"
    after["registry"]["value"]["telemetryMachineId"] = "{0308C86C-FC71-472A-A1CA-BA8801E7FD2B}"
    after["volumeBootSectors"]["value"][0]["serial64"] = "32F7D8C3526FE572"
    applied = sorted(c["path"] for c in diff_baselines(before, after))
    assert applied == [
        "registry.value.hardwareProfileGuid",
        "registry.value.machineGuid",
        "registry.value.telemetryMachineId",
        "volumeBootSectors.value[0].serial64",
    ]
    # The mounted volume serial (Win32) only refreshes after a reboot.
    after["volumes"]["value"][0]["serialNumber"] = "526FE572"
    rebooted = sorted(c["path"] for c in diff_baselines(before, after))
    assert rebooted == applied + ["volumes.value[0].serialNumber"]


def test_baseline_without_phase2_probes_reports_added_paths():
    old = {
        "schema": 1,
        "registry": {"status": "observed", "value": {"machineGuid": "g", "hardwareProfileGuid": "{p}"}},
    }
    new = json.loads(json.dumps(old))
    new["registry"]["value"]["telemetryMachineId"] = "{t}"
    new["volumeBootSectors"] = {"status": "observed", "value": [{"deviceId": "C:", "serial64": "00"}]}
    changes = {c["path"]: c["kind"] for c in diff_baselines(old, new)}
    assert changes == {
        "registry.value.telemetryMachineId": "added",
        "volumeBootSectors.status": "added",
        "volumeBootSectors.value[0].deviceId": "added",
        "volumeBootSectors.value[0].serial64": "added",
    }


def test_phase3_smbios_identifier_paths_are_reported():
    before = {
        "schema": 1,
        "computer": {
            "status": "observed",
            "value": {
                "systemUuid": "1A7FFF5A-7C8B-46F1-9293-B9F31CD9EFAD",
                "identifyingNumber": "",
                "skuNumber": None,
                "systemSkuNumber": None,
                "systemFamily": None,
                "biosSerial": None,
            },
        },
        "baseboard": {"status": "observed", "value": {"serialNumber": None}},
        "chassis": {"status": "observed", "value": {"serialNumber": "", "smbiosAssetTag": ""}},
        "memoryModules": {
            "status": "observed",
            "value": [{"deviceLocator": "DIMM 0", "partNumber": None, "serialNumber": None}],
        },
    }
    after = json.loads(json.dumps(before))
    after["computer"]["value"].update(
        {
            "systemUuid": "F8183664-5948-452C-A960-98402B9A18A6",
            "identifyingNumber": "KDEWZ5N8DNG9",
            "systemSkuNumber": "HLAB-ZH73EMK1",
            "systemFamily": "HLAB-FYPP3EVA",
            "biosSerial": "KDEWZ5N8DNG9",
            # skuNumber is a separate WMI property and stays null.
        }
    )
    after["chassis"]["value"]["serialNumber"] = "GBZNJM8C4X74"
    after["memoryModules"]["value"][0].update({"partNumber": "HLAB-G42N082X", "serialNumber": "FKHJMSX8PZ3Z"})
    changes = {c["path"]: c for c in diff_baselines(before, after)}
    assert sorted(changes) == [
        "chassis.value.serialNumber",
        "computer.value.biosSerial",
        "computer.value.identifyingNumber",
        "computer.value.systemFamily",
        "computer.value.systemSkuNumber",
        "computer.value.systemUuid",
        "memoryModules.value[0].partNumber",
        "memoryModules.value[0].serialNumber",
    ]
    assert all(c["kind"] == "changed" for c in changes.values())
    # Baseboard absence and the unrelated WMI SKU slot are not reported.
    assert "baseboard.value.serialNumber" not in changes
    assert "computer.value.skuNumber" not in changes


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
