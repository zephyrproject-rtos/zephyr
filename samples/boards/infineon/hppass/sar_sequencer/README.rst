.. zephyr:code-sample:: hppass_sar_sequencer
   :name: HPPASS SAR ADC sequencer
   :relevant-api: adc_interface infineon_hppass_sar_interface

   Read hardware-triggered SAR sequencer groups and FIR filters through the result FIFO.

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

The two FIR filters show both ways of getting a filtered result:

* FIR0 is a 16-tap moving average of the potentiometer. On
  :zephyr:board:`kit_psc3m5_evk` it is read with ``adc_read()`` as channel 30.
  On :zephyr:board:`kit_psc3m6_eval` channel 30 is a real input, so the sample
  reads it with ``adc_ifx_hppass_sar_fir_read()`` instead. On the fourth pass
  the sample loads a 4-tap average with
  ``adc_ifx_hppass_sar_fir_set_coefficients()``, so the next readings settle
  faster.
* FIR1 is a 4-tap moving average of channel 0, routed to FIFO buffer 2 and
  polled. Its words are tagged 31 on :zephyr:board:`kit_psc3m5_evk` and 37 on
  :zephyr:board:`kit_psc3m6_eval`. ``infineon,wait-tap-init`` holds it back
  for the first 16 samples, so the buffer stays empty for the first passes.

The FIFO is split into four 8-word buffers; buffer 3 is unused.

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

   Pass 4
   FIFO[0] watermark: 4 words, channel 0: 21 20 21 20
   FIFO[1] polled: 3 words, channel 1: 19 20 19
   FIFO[2] FIR1: 4 words, channel 31: 20 20 20 20
   adc_read channel 12: 1843 = 1484 mV
   FIR0: 1841
