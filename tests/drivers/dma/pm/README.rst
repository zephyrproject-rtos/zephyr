.. SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
.. SPDX-License-Identifier: Apache-2.0

DMA power management
####################

This suite checks that a DMA controller holds a power-state constraint after
starting a transfer and releases it after ``dma_stop()``. It covers repeated
starts followed by stop, completion with a callback, and completion without a
callback. Both completion cases verify the copied data before stopping the
channel. This catches leaked locks while allowing drivers to keep resources
until stop.

Board setup
***********

The board overlay must include ``../app.overlay``, label the controller ``tst_dma0``,
and set ``zephyr,disabling-power-states`` to a state the driver protects.
The supplied ``dma_test_state`` is a synthetic state; boards may change its
power-state name to match their driver. It is not added to the CPU's idle states.
The custom PM policy returns ``NULL``; the suite checks locks, not CPU power-state entry.

The controller needs completion interrupts and ``dma_get_status()``. Select two
free memory-to-memory channels with ``zephyr,user.dma-channels`` (default: 0 and 1).
One channel is kept callback-free throughout the suite.
Buffers use ``dma-buf-addr-alignment`` or a 32-byte fallback, with cache maintenance.
The test excludes SMP because it uses ``irq_lock()`` to delay completion handling
between consecutive starts.

Build and run, for example:

.. code-block:: console

   west build -b lpcxpresso55s69/lpc55s69/cpu0 tests/drivers/dma/pm
   west flash

All three cases must pass on the board. A build alone does not verify DMA or
power-state lock behavior.
