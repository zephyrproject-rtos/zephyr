.. SPDX-FileCopyrightText: Copyright 2026 NXP
.. SPDX-License-Identifier: Apache-2.0

SPI device power management
###########################

The device and runtime PM cases use the public SPI and device PM APIs.
The ``spi-pm-target`` devicetree alias selects a JEDEC SPI NOR device.
The fixture reads its ID before and after suspend/resume using the same
SPI configuration. It does not erase or write flash. FRDM-MCXW70 and
FRDM-MCXW71 use their on-board NOR and do not require external wiring.
