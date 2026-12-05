.. SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
.. SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
..
.. SPDX-License-Identifier: Apache-2.0

Infineon SVGS driver test
#########################

Overview
********

Tests the driver for the Supply Voltage Glitch Sensor (SVGS), an on-chip
peripheral of the PSC3M6 SoC that detects glitches on the core supply.

A real supply glitch cannot be produced on demand, so the test raises glitch
events from software with ``svgs_infineon_inject_glitch()``. This bypasses the
analog comparators and checks the interrupt and callback path only:

* the SVGS device is ready,
* a registered callback receives the injected event,
* no callback runs after unregistering, and notifications resume after
  registering again.

Requirements
************

* KIT_PSC3M6_EVAL
* The test runs on an unprovisioned board. Detecting real glitches needs the
  SVGS comparators enabled and configured by the OEM policy at boot.

Building and Running
********************

.. code-block:: console

   west twister -p kit_psc3m6_eval/psc3m6ges3ahq1 --device-testing \
      --device-serial /dev/ttyACM0 -T tests/boards/infineon/svgs_infineon

Sample Output
*************

.. code-block:: console

   *** Booting Zephyr OS build v4.5.0 ***
   Running TESTSUITE svgs_infineon
   ===================================================================
   START - test_callback_on_injected_glitch
   W: Glitch detected, events 0x01
   Received SVGS UVC glitch (0x01)
   W: Glitch detected, events 0x02
   Received SVGS OVC glitch (0x02)
   W: Glitch detected, events 0x04
   Received SVGS UVFC glitch (0x04)
   W: Glitch detected, events 0x08
   Received SVGS NVC glitch (0x08)
   W: Glitch detected, events 0x10
   Received SVGS HVC glitch (0x10)
   W: Glitch detected, events 0x1f
   Received SVGS ALL glitch (0x1f)
    PASS - test_callback_on_injected_glitch in 0.035 seconds
   ===================================================================
   START - test_callback_unregister
   W: Glitch detected, events 0x02
   W: Glitch detected, events 0x02
    PASS - test_callback_unregister in 0.106 seconds
   ===================================================================
   START - test_device_ready
    PASS - test_device_ready in 0.001 seconds
   ===================================================================
   TESTSUITE svgs_infineon succeeded

   ------ TESTSUITE SUMMARY START ------

   SUITE PASS - 100.00% [svgs_infineon]: pass = 3, fail = 0, skip = 0, total = 3 duration = 0.142 seconds

   ------ TESTSUITE SUMMARY END ------

   ===================================================================
   PROJECT EXECUTION SUCCESSFUL
