..
   SPDX-FileCopyrightText: Copyright 2026 NXP
   SPDX-License-Identifier: Apache-2.0

NXP LPSPI RTIO loopback
#######################

On ``frdm_mcxw70/mcxw70ac``, the test uses SDO as both data input and output.
It needs no external loopback wiring and does not access the board's SPI NOR.

Both scenarios run with Device PM disabled. The IRQ scenario exercises a
64-word transfer with RTIO DMA disabled. The DMA scenario uses the same
length, above the DMA threshold, to check both LPSPI2 (no DMA channels,
IRQ) and LPSPI1 (TX and RX DMA channels, DMA). The tests check the selected
path, successful RTIO completion, and the full received payload.
