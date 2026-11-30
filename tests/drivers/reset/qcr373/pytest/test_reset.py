# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

import re

from twister_harness import DeviceAdapter

READY = "RESET PROBE READY"
CAUSE = re.compile(
    r"^RESET CAUSE raw=([0-9a-f]{8}) mapped=([0-9a-f]{8}) "
    r"supported=([0-9a-f]{8}) ret=0 support_ret=0$"
)
CPU_POR = 1 << 4
SYSTEM_RESET = 1 << 5
RESET_HARDWARE = 1 << 12


def wait_for_boot(dut: DeviceAdapter) -> tuple[int, int]:
    lines = dut.readlines_until(regex=rf"^(?:{READY}|RESET CASE . FAIL .*)$", timeout=10.0)
    assert lines[-1] == READY, lines[-1]
    for line in lines:
        if cause := CAUSE.fullmatch(line):
            raw, mapped, supported = (int(value, 16) for value in cause.groups())
            assert supported and mapped & ~supported == 0, line
            return raw, mapped
    output = "\n".join(lines)
    raise AssertionError(f"Missing successful reset-cause read after boot\n{output}")


def test_reset(dut: DeviceAdapter):
    wait_for_boot(dut)

    for command in "cxprn":
        dut.write(command.encode("ascii"))
        lines = dut.readlines_until(
            regex=rf"^RESET CASE {command} (?:PASS|FAIL) .*", timeout=5.0
        )
        assert lines[-1] == f"RESET CASE {command} PASS ret=0", lines[-1]

    reboot_causes = {
        "a": CPU_POR,
        "s": CPU_POR | SYSTEM_RESET,
        "h": 0,
        "w": CPU_POR,
        "d": CPU_POR | SYSTEM_RESET,
    }
    for command, expected in reboot_causes.items():
        dut.write(command.encode("ascii"))
        request = f"RESET REQUEST {command}"
        lines = dut.readlines_until(
            regex=rf"^(?:{request}|RESET CASE {command} FAIL .*)$", timeout=5.0
        )
        assert lines[-1] == request, lines[-1]
        raw, mapped = wait_for_boot(dut)
        # Software POR clears the recorder on the EVK.
        if expected:
            assert raw & expected == expected, f"Reset {command} recorded raw={raw:#x}"
            assert mapped & RESET_HARDWARE, f"Reset {command} reported mapped={mapped:#x}"
