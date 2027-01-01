.. SPDX-FileCopyrightText: Copyright 2026 NXP
.. SPDX-License-Identifier: Apache-2.0

SPI device power management
###########################

The device and runtime PM cases use the public SPI and device PM APIs.
The ``spi-pm-target`` devicetree alias selects a JEDEC SPI NOR device.
The fixture reads its ID before and after suspend/resume using the same
SPI configuration. It does not erase or write flash. FRDM-MCXW70 and
FRDM-MCXW71 use their on-board NOR and do not require external wiring.

The LPSPI cases additionally check that all four PM actions restore the
controller after simulated register loss, and that PM cannot suspend a
controller during a transfer or while chip select is held. Available
chip-select modes depend on the selected backend and test fixture.
On FRDM-MCXW70 the IRQ case also checks the Deep Sleep policy lock and
verifies that a timed-out transfer does not leave the controller busy.
The native RTIO IRQ case runs two chained requests with runtime PM enabled.
The native RTIO DMA case checks that a single transfer uses both DMA
channels and releases its runtime PM reference on completion.
The DMA and GPIO chip-select scenarios append test overlays with
``EXTRA_DTC_OVERLAY_FILE`` so the board overlay still supplies ``spi-pm-target``.
The standalone DMA and automatic runtime PM device cases disable the SPI NOR
driver and issue SPI commands directly.

The standalone DMA peripheral-completion case includes the driver in a
RAM-backed register model. It verifies that DMA byte completion does not
release the transfer or its runtime PM reference while external PCS keeps the
module busy, and that the LPSPI interrupt completes the transfer after PCS is
released.

The system cases on FRDM-MCXW70 verify the first NOR access after both
Sleep and Deep Sleep and check that the SPI controller is notified of power
loss at Deep Sleep entry. Without runtime PM, the test suspends and resumes
the NOR from the test thread because its PM callbacks make blocking SPI calls.
With automatic runtime PM, the NOR driver manages its own transitions. This
case also verifies that Deep Sleep is deferred while the SPI controller is
still suspending.
