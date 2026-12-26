# Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

"""Test the CI subprocess protocol, without simulating hardware validation."""

import importlib
import os
import sys
from pathlib import Path

import pytest


@pytest.fixture
def runner(monkeypatch):
    monkeypatch.syspath_prepend(str(Path(__file__).resolve().parents[2] / "ci"))
    return importlib.import_module("run_isr_table_armclang")


@pytest.mark.parametrize(
    "exit_code,failed_marker,skips,hang,accepted",
    [
        (0, False, 0, False, True),
        (1, False, 0, False, False),
        (0, True, 0, False, False),
        (0, False, 1, False, False),
        (0, False, 0, True, True),
    ],
)
def test_subprocess_status_contract(
    runner, tmp_path, exit_code, failed_marker, skips, hang, accepted
):
    output = f"pass = 3, fail = 0, skip = {skips}, total = 3\n"
    output += "PROJECT EXECUTION SUCCESSFUL\n"
    if failed_marker:
        output += "PROJECT EXECUTION FAILED\n"
    program = f"import time,sys; print({output!r},flush=True); "
    program += "time.sleep(60)" if hang else f"sys.exit({exit_code})"
    command = [sys.executable, "-c", program]
    if accepted:
        assert runner.run_qemu(command, tmp_path / "protocol.log", os.environ.copy()) == 3
    else:
        with pytest.raises(RuntimeError, match="failed or skipped"):
            runner.run_qemu(command, tmp_path / "protocol.log", os.environ.copy())


def test_no_success_marker_is_not_a_pass(runner, tmp_path):
    with pytest.raises(RuntimeError, match="failed or skipped"):
        runner.run_qemu(
            [sys.executable, "-c", "print('test started')"],
            tmp_path / "protocol.log",
            os.environ.copy(),
        )


def test_failed_command_reports_log_tail(runner, tmp_path, capsys):
    log = tmp_path / "build.log"
    program = (
        "import sys; "
        "print('start of build'); "
        f"print('progress\\n' * {runner.FAILURE_LOG_TAIL_LINES}, end=''); "
        "print('linker failed', file=sys.stderr); "
        "sys.exit(1)"
    )
    with pytest.raises(RuntimeError, match=r"Command failed \(1\)"):
        runner.command_log([sys.executable, "-u", "-c", program], log, os.environ.copy())

    assert "start of build" in log.read_text()
    displayed = capsys.readouterr().err
    assert "linker failed" in displayed
    assert "start of build" not in displayed


@pytest.mark.parametrize("invalid", ["qemu", "armclang", "armlink", "armar", "fromelf"])
@pytest.mark.parametrize("exists", [False, True])
def test_required_executables(runner, tmp_path, invalid, exists):
    toolchain = tmp_path / "arm"
    (toolchain / "bin").mkdir(parents=True)
    qemu = tmp_path / "qemu"
    executables = {"qemu": qemu} | {tool: toolchain / "bin" / tool for tool in runner.ARM_TOOLS}
    for executable in executables.values():
        executable.touch(mode=0o755)
    runner.validate_executables(toolchain, qemu)
    broken = executables[invalid]
    if exists:
        broken.chmod(0o644)
    else:
        broken.unlink()
    with pytest.raises(ValueError, match=str(broken)):
        runner.validate_executables(toolchain, qemu)
