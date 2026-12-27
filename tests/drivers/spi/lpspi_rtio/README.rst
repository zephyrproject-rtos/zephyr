..
   SPDX-FileCopyrightText: Copyright 2026 NXP
   SPDX-License-Identifier: Apache-2.0

NXP LPSPI RTIO loopback
#######################

On ``frdm_mcxw70/mcxw70ac``, LPSPI2 uses SDO as both data input and output,
so the test needs no external loopback wiring. The IRQ scenario submits a
64-word RTIO transfer with Device PM and RTIO DMA disabled, and checks
that it completes and receives the transmitted data.
