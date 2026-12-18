.. SPDX-FileCopyrightText: Copyright 2026 NXP
.. SPDX-License-Identifier: Apache-2.0

Counter device power management
###############################

The shared tests start the Counter, verify progress, and stop it before
suspending its PM owner. After resuming, they verify progress again without
reconfiguring the Counter. They do not assume that a running Counter rejects
suspend, that the count is retained, or that alarms or a programmable top
value are available.

Adding a Counter
****************

Use a test overlay to enable the Counter and set these aliases:

* ``counter-pm-counter`` is the device used with the Counter API. It must
  support start, stop, and 32-bit reads. It must advance within the test's
  two-second observation window.
* ``counter-pm-owner`` is the device that owns suspend and resume. It may
  be the same device as the Counter, as for CTIMER on FRDM-RW612, or a
  different device if PM is handled by a shared module.

Add the board to a matching scenario in ``tests.yaml``. ``drivers.counter.pm.device``
uses explicit suspend and resume with system PM disabled. The consumer-managed
Runtime PM variant instead takes and releases a reference on
``counter-pm-counter``. The owner alias is not used for Runtime PM. Use this
variant only when the consumer is expected to hold the reference. FRDM-RW612
runs both shared variants with CTIMER and no LPIT-specific test code.
Unsupported actions in a selected scenario fail the test.

The tests use the board's normal serial console and require no external wiring.
