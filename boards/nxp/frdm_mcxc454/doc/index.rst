.. SPDX-FileCopyrightText: Copyright 2026 NXP
.. SPDX-License-Identifier: Apache-2.0

.. _frdm_mcxc454:

NXP FRDM-MCXC454
################

Overview
********

The FRDM-MCXC454 features an NXP MCXC454 with an Arm Cortex-M23 core,
256 KiB of flash, and 32 KiB of SRAM.

The initial Zephyr board support provides the LPUART0 console on P0_2 (RX)
and P0_3 (TX) at 115200 baud, 8 data bits, no parity, and one stop bit.
The board devicetree selects the 72 MHz FIRC (FROHF) as the core clock and
enables the 12 MHz SIRC (FRO12M) for LPUART0. The SoC initializes these
oscillators before device drivers start.

Building
********

Build the :zephyr:code-sample:`hello_world` sample for this board:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: frdm_mcxc454
   :goals: build
