.. zephyr:code-sample:: ad463x
   :name: AD463x ADC
   :relevant-api: adc_interface ad463x_interface

   Read an AD4630-20 through the ADC API and as a block capture.

Overview
********

This sample reads an AD4630-20 dual-channel SAR ADC. It first captures a
block of 64 consecutive conversions with :c:func:`ad463x_read_buffer` and
prints the codes of both channels, then reads both channels once per second
with :c:func:`adc_read_dt` and prints the codes and millivolts.

Conversions are triggered by an AXI PWMGEN, read out by an AXI SPI Engine
offload and written to memory by an AXI DMAC::

   PWMGEN (CNV, trigger) -> SPI Engine (offload) -> DMAC -> memory

Requirements
************

The :zephyr:board:`zedboard` with a CB-AD4630-20-FMCZ card and the
AD4630 FMC reference HDL design. The PL bitstream must be loaded, for example
by U-Boot, before Zephyr starts. The overlay in
:file:`boards/zedboard.overlay` describes the AXI cores of that design.

Building and Running
********************

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/adc/ad463x
   :board: zedboard
   :goals: build
   :compact:

Sample Output
*************

.. code-block:: console

   block of 64 frames:
   -3 1
   0 -2
   ...
   channel 0: -1 (0 mV)
   channel 1: 2 (0 mV)
