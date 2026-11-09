.. SPDX-FileCopyrightText: Copyright 2026 NXP
   SPDX-License-Identifier: Apache-2.0

.. zephyr:code-sample:: rw612_system_off
   :name: FRDM-RW612 PM4 system off
   :relevant-api: sys_poweroff counter_interface wuc_interface hwinfo_interface

   Enter PM4 and verify a fresh boot after RTC wakeup.

Overview
********

This sample enters PM4 through ``sys_poweroff()``. Main SRAM and the Zephyr
execution context are lost. An RTC alarm wakes the SoC through reset, and
the application checks ``RESET_LOW_POWER_WAKE`` through the hwinfo API.
The call to ``sys_poweroff()`` never resumes.

System off powers down both WLAN and BLE, terminating Wi-Fi and Bluetooth
LE connections. Applications must reinitialize these subsystems and
reestablish connections after wakeup.

The sample configures the RTC alarm through the counter API and its wakeup
route through WUC. WUC is enabled by default on FRDM-RW612. The overlay
selects the RTC seconds alarm; other peripherals do not need to be disabled
in devicetree for PM4. Both ``CONFIG_PM=n`` and ``CONFIG_PM=y`` are supported.

Building and running
********************

.. zephyr-app-commands::
   :zephyr-app: samples/boards/nxp/frdm_rw612/system_off
   :board: frdm_rw612
   :goals: build flash
   :compact:

Open the console at 115200 baud. The application waits ten seconds, then
arms an RTC alarm and enters PM4. The wakeup interval defaults to thirty
seconds and can be changed with
``CONFIG_SAMPLE_RW612_SYSTEM_OFF_WAKEUP_SECONDS``.

After wakeup, the application prints the following and returns from ``main()``::

   RW612 boot: reset cause 0x00000080
   PM4 wake reset: fresh boot; SYSTEM OFF TEST PASSED

Other reset-cause bits may also be set. Capture the entry and wakeup sequence
to verify a complete PM4 cycle; the success message alone is insufficient.

Current measurement
*******************

Measure current at JP9 with the debugger disconnected. Exclude startup,
entry and wakeup transients, and the current after the test completes.
External board components and AON pins can still consume current in PM4.
The console output verifies functionality, without checking current limits.
See `NXP AN14464: Low Power Checklist for RW61x Family
<https://www.nxp.com/docs/en/application-note/AN14464.pdf>`_ for board setup
and measurement details.
