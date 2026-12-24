from __future__ import annotations

import os
import time

from hwid_lab.utm import parse_vm_list, run_argv


def test_parse_vm_list_handles_spaces_in_names():
    out = (
        "UUID                                 Status   Name\n"
        "49A3247E-A06F-4A61-83A8-D01B47FD96ED started  EyeLine Windows 11 QA\n"
        "AAAA1111-2222-3333-4444-555566667777 stopped  HWID Lab Base\n"
    )
    vms = parse_vm_list(out)
    assert [(v.uuid, v.status, v.name) for v in vms] == [
        ("49A3247E-A06F-4A61-83A8-D01B47FD96ED", "started", "EyeLine Windows 11 QA"),
        ("AAAA1111-2222-3333-4444-555566667777", "stopped", "HWID Lab Base"),
    ]


def test_parse_vm_list_empty():
    assert parse_vm_list("UUID Status Name\n") == []
    assert parse_vm_list("") == []


def test_run_argv_captures_stdout_stderr_and_exit_code():
    r = run_argv(["/bin/sh", "-c", "echo out; echo err >&2; exit 7"], timeout=10)
    assert r.timed_out is False
    assert r.returncode == 7
    assert r.stdout.strip() == "out"
    assert r.stderr.strip() == "err"
    assert not r.ok


def test_run_argv_input_bytes():
    r = run_argv(["/bin/cat"], input_bytes=b"hello\x00bytes", timeout=10)
    assert r.ok
    assert r.stdout == "hello\x00bytes"


def test_run_argv_timeout_kills_process_group(tmp_path):
    pidfile = tmp_path / "child.pid"
    script = f"sleep 30 & echo $! > {pidfile}; wait"
    started = time.monotonic()
    r = run_argv(["/bin/sh", "-c", script], timeout=0.8)
    elapsed = time.monotonic() - started
    assert r.timed_out is True
    assert r.returncode != 0
    assert elapsed < 5, "timeout should kill promptly, not wait for the 30s child"
    child = int(pidfile.read_text().strip())
    # The grandchild must have been killed as part of the process group.
    for _ in range(40):
        try:
            os.kill(child, 0)
        except ProcessLookupError:
            break
        time.sleep(0.05)
    else:
        raise AssertionError(f"child pid {child} survived the process-group kill")
