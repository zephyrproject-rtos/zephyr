.. zephyr:code-sample:: pwm-capture-multiple
   :name: PWM capture of multiple samples
   :relevant-api: pwm_interface

   Capture groups of PWM samples.

Overview
********

This sample demonstrates capturing multiple PWM samples using the PWM API
with :kconfig:option:`CONFIG_PWM_CAPTURE_MULTIPLE`. Instead of handling
individual edges, the timer capture register is streamed into a buffer.
In the STM32 implementation used by this sample, each buffer
is split into two equal halves. When one half is ready, a callback processes
those samples while DMA fills the other half.

The sample uses two PWM channels: one to generate a test signal, and another to capture it.

Requirements
************

This sample requires a board with DMA-capable PWM timers.


Sample Output
=============

.. code-block:: console

   captured 16 samples: avg period: <cycles> cycles, avg frequency: <frequency> Hz, avg duty cycle: <duty> %
   <repeats with triangular frequency sweep>
