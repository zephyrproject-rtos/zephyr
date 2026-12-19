.. SPDX-FileCopyrightText: Copyright 2026 NXP
.. SPDX-License-Identifier: Apache-2.0

.. zephyr:code-sample:: rt2660_dma_wakeup
   :name: RT2660 Deep Sleep DMA wakeup
   :relevant-api: dma_interface subsys_pm_sys wuc_interface

   Wake the Cortex-M85 from Deep Sleep when the WAKE eDMA finishes a timed copy.

Overview
********

The sample runs once after reset on the :zephyr:board:`mimxrt2660_evk`. It
waits 100 ms after printing the banner, then forces one Deep Sleep request.
The PM entry callback starts WAKE LPTMR0. Each compare requests a 64-byte
copy between two non-cacheable buffers in WAKE SRAM. Four requests complete
one 256-byte DMA block.

.. code-block:: text

   WAKE LPTMR0 -- request 31 (CMC2), mux 7 --> WAKE eDMA3 channel 0
   WAKE eDMA3  -- completion IRQ 208 (CMC0) --> Cortex-M85

The sample uses the Zephyr DMA and wakeup controller APIs. It uses the MCUX
HAL to select the 1 MHz timer clock, generate DMA requests and enable
asynchronous requests on the channel. WAKE LPTMR0 has no CPU interrupt
enabled. The separate VBAT LPTMR serves as the system timer companion and
provides a five-second timeout.

The WAKE SRAM controller needs its functional clock during the transfer.
The sample configures its low-power clock gate with
``kCLOCK_BusON_FuncON`` and enables the handshake with CMC2.
Without this clock the DMA can signal completion while the destination
buffer still contains its initial values.

WAKE SRAM (MEMCON S0 B0) holds the data buffers. WAKE eDMA3 stores its
transfer control descriptor (TCD) in a separate RAM block (MEMCON S1 B0).
The sample sets the sleep mode of S1 B0 to ``kMEMCON_PowerModeActive``
so the DMA can access the descriptor on each request during Deep Sleep.

The timer period is 500000 ticks of LP1M_WAKE. The four periods take about
1.96 seconds on the EVK when measured against the 32768 Hz VBAT clock.

Building and running
********************

.. zephyr-app-commands::
   :zephyr-app: samples/boards/nxp/mimxrt2660_evk/dma_wakeup
   :board: mimxrt2660_evk/mimxrt2663/cm85
   :goals: build flash
   :compact:

Observe the serial console at 115200 baud. Reset the board to repeat the test.

Sample output
*************

.. code-block:: console

   Deep Sleep: WAKE_LPTMR0 -> WAKE_EDMA3 CH0 -> IRQ 208, 4 x 500 ms
   Elapsed 1962 ms, DMA pending 1, timeout pending 0
   DMA wakeup complete, 256 bytes verified

The PM exit callback checks the pending bits before either interrupt
handler runs. A successful transfer must wake the CPU with the DMA
interrupt pending and the VBAT timeout clear. The raw VBAT counter
measures the interval between the PM callbacks. The sample accepts
1800 to 2200 ms to allow for clock variation while rejecting an early
completion. It also checks the callback status and verifies each word
in both buffers against the expected pattern.
