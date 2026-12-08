.. zephyr:code-sample:: hppass_sar_sequencer
   :name: HPPASS SAR ADC sequencer
   :relevant-api: adc_interface infineon_hppass_sar_interface

   Read hardware-triggered SAR sequencer groups through the result FIFO.

Overview
********

The HPPASS SAR ADC converts channels in sequencer groups, each fired by its own
trigger. ``adc_read()`` only uses group 0, so the results of the other groups
are collected through the SAR result FIFO with the Infineon vendor API.

The board overlays set up three groups:

* Group 0 holds the on-board potentiometer (channel 12) and is read with
  ``adc_read()``.
* Group 1 converts channel 0 into FIFO buffer 0, which has a watermark of four
  words. The watermark callback drains the buffer.
* Group 2 converts channel 1 into FIFO buffer 1, which has no watermark and is
  polled.

Groups 1 and 2 sit on firmware pulse triggers that the sample fires itself:
triggers 1 and 7 on :zephyr:board:`kit_psc3m5_evk`, and 9 and 15 on
:zephyr:board:`kit_psc3m6_eval`, whose HPPASS has the extra trigger inputs 8 to
15. ``fifo-chan-id`` tags every FIFO word with the channel that produced it.

Building and Running
********************

.. zephyr-app-commands::
   :zephyr-app: samples/boards/infineon/hppass/sar_sequencer
   :board: kit_psc3m5_evk/psc3m5fds2afq1
   :goals: build flash
   :compact:

.. zephyr-app-commands::
   :zephyr-app: samples/boards/infineon/hppass/sar_sequencer
   :board: kit_psc3m6_eval/psc3m6ges3ahq1
   :goals: build flash
   :compact:

Sample output
=============

You should get output similar to the following:

.. code-block:: console

   Pass 0
   FIFO[0] watermark: 4 words, channel 0: 21 20 21 20
   FIFO[1] polled: 3 words, channel 1: 19 20 19
   adc_read channel 12: 1843 = 1484 mV
