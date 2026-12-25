.. SPDX-FileCopyrightText: Copyright 2026 NXP
.. SPDX-License-Identifier: Apache-2.0

NXP CRC device power management
###############################

The focused suite verifies that the ``nxp,crc`` driver owns Device PM and
Runtime PM protection for each calculation. Completed calculations are
checked against a fixed CRC-32/IEEE known answer.

The device variants cover PM-disabled operation, explicit suspend and power
cycle actions, and automatic Runtime PM. The Runtime PM tests also inject a
suspend failure during completion or abort. A completed checksum stays valid,
and the next calculation reuses and releases the retained reference. The tests
check that re-enabling Runtime PM clears stale ownership and that an unmanaged
calculation makes no Runtime PM put call.

A FRDM-MCXW70 Device PM variant covers building and operating with power-domain
support disabled.

The supported boards already select an enabled ``zephyr,crc`` device. No test
overlay or external wiring is required. Automatic Runtime PM is exercised
only on the FRDM-MCXW70 and FRDM-MCXE247 CRC instances.
