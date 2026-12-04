.. zephyr:code-sample:: counter-capture-multiple
   :name: Capture multiple counter timestamps
   :relevant-api: counter_interface pwm_interface

   Measure the period of a signal using multiple captured timestamps.

Overview
********

This sample configures a PWM generator and captures its rising edges on a timer
counter.

DMA transfers the captured timestamps into a buffer.
By default, the buffer holds 256 timestamps. The DMA callback reports
one half (128 timestamps) while DMA fills the other half. The total buffer size
is set by ``CAPTURE_BUFFER_SIZE`` in the sample source.
Period calculation and printing run in thread context.

Wiring
******

On the NUCLEO-C5A3ZG, connect the following pins:

* PB10 (D6, TIM2_CH3 generator) to PB4 (D5, TIM3_CH1 capture)

Building and Running
********************

Build the sample for the NUCLEO-C5A3ZG:

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/counter/capture_multiple
   :board: nucleo_c5a3zg
   :goals: build flash
   :compact:

The output reports the average period and frequency measured on the input
channel. The board overlay configures the timer and DMA routing.
