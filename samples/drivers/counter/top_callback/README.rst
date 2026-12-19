.. SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
.. SPDX-License-Identifier: Apache-2.0

.. zephyr:code-sample:: counter_top_callback
   :name: Counter top callback
   :relevant-api: counter_interface

   Start a counter with a periodic top callback.

Overview
********

This sample configures a one-second top value and a callback using
:c:func:`counter_set_top_value`, then starts the counter using
:c:func:`counter_start`. The callback prints an incrementing count each time
the counter wraps. No channel alarms are used.

Requirements
************

The board must provide a counter that supports a configurable top value and
top callbacks. Select it with the ``counter`` devicetree alias.

The supplied :zephyr:board:`qemu_cortex_m0` overlay enables the emulated nRF51
TIMER1 with a prescaler of 9, giving a 31,250 Hz counter clock and a top value of
31,250 ticks, which fits its 16-bit range. TIMER0 is reserved for the system clock.

Building and Running
********************

With the workspace virtual environment activated, build and run in QEMU:

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/counter/top_callback
   :board: qemu_cortex_m0
   :goals: build run
   :compact:

Exit QEMU with :kbd:`Ctrl-a` followed by :kbd:`x`.

Sample Output
=============

.. code-block:: console

   Counter top callback sample
   Top set to 31250 ticks (1 second)
   Top callback: 1
   Top callback: 2
   Top callback: 3

The callback continues once per second.
