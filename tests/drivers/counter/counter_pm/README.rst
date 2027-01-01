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
  different device, as for the LPIT module and its channels.

Add the board to a matching scenario in ``tests.yaml``. ``drivers.counter.pm.device``
uses explicit suspend and resume with system PM disabled. The consumer-managed
Runtime PM variant instead takes and releases a reference on
``counter-pm-counter``. The owner alias is not used for Runtime PM. Use this
variant only when the consumer is expected to hold the reference. FRDM-RW612
runs both shared variants with CTIMER and no LPIT-specific test code.
Unsupported actions in a selected scenario fail the test.

MCUX LPIT
*********

The shared tests exercise a single Counter. The LPIT shared-module tests use
``lpit-peer`` to select a second channel of the same module. They check busy
suspend rejection, blocked starts while suspended, and restoration of both
hardware periods and callbacks. They read ``TVAL`` directly because
``counter_get_top_value()`` returns the driver's cached top value even if
the programmed hardware period was lost.

The Runtime PM-only scenario verifies that a running channel cannot release
its reference. Releasing one idle channel's reference must leave its peer
running. The suspended channel cannot start or deliver callbacks while its
peer holds the module active. The module must suspend after the last reference
is released. The scenario also checks the initial channel state and, when
the clock controller reports its status, the LPIT clock gate.

The explicit LPIT test runs idle suspend and resume with interrupts locked.
On i.MX95, a second cycle also runs TURN_OFF and TURN_ON without cycling
physical power. Both cycles check that the LPIT module is disabled while
suspended or off and that the shared SCMI bus clock stays on when its status can
be read.

The FRDM-MCXW70 system scenarios check policy locks separately from forced
Sleep and Deep Sleep. They verify that both channels work after wake without
reconfiguration, including with Runtime PM enabled and the module either
suspended or held by idle channels on entry to Deep Sleep.
The policy-only scenario verifies that running LPIT channels still lock Deep
Sleep when Device PM is disabled.

The tests use the board's normal serial console and require no external wiring.
