.. SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
.. SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
..
.. SPDX-License-Identifier: Apache-2.0

Infineon SVGS driver test
#########################

Overview
********

Tests the sensor driver for the Supply Voltage Glitch Sensor (SVGS), an on-chip
peripheral of the PSC3M6 SoC that detects glitches on the core supply.

A real supply glitch cannot be produced on demand, so the test triggers
hardware interrupts from software by writing ``SVGS_INTR_SET`` directly in the
test suite. This bypasses the analog comparators and exercises the sensor API,
deferred recovery, and event accumulation paths:

* the SVGS sensor device is ready,
* empty fetches and invalid channels, triggers, or arguments behave as expected,
* a registered sensor trigger handler runs via the system workqueue in thread
  context (coalescing glitches that arrive before a pending callback runs) and
  ``sensor_sample_fetch()`` / ``sensor_channel_get()`` returns the expected
  bitmask on ``SENSOR_CHAN_INFINEON_SVGS_EVENTS``,
* consecutive events observed across distinct trigger cycles without fetching
  between them are accumulated and preserved across repeated
  ``sensor_channel_get()`` calls until the next fetch,
* polling ``sensor_sample_fetch()`` before a pending worker runs does not
  suppress the owed trigger callback,
* unregistering the trigger stops callbacks, synchronizes with in-flight
  callbacks (including self-unregistration), and retains pending events until
  re-registration or fetch,
* with ``CONFIG_PM_DEVICE``, suspend masks interrupts, a glitch injected while
  suspended stays latched and is delivered on resume, and detection keeps
  working after a system PM suspend-to-idle cycle, and
* a suspend issued while recovery work is still queued is not undone by the
  worker (``SVGS_INTR_MASK`` stays 0 until resume).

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
