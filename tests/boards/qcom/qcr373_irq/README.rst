.. SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
.. SPDX-License-Identifier: Apache-2.0

QCR373 AP interrupt tests
########################

The suite uses the two Bouffalo timer channels wired to AP ECLIC interrupts 55 and 56.
The overlay assigns levels 2 and 1, respectively, with the default two level bits.
The priority-only scenario sets the number of level bits to zero. Both routes must
deliver to the AP hart. Masking an interrupt holds its delivery until it is enabled.

With nesting enabled, QCR373 AP sets the machine timer to the highest level after
the system clock driver initializes. Assign peripheral IRQs to lower levels if
the system timer must be able to preempt them. The default uses two level bits,
so use levels 0 through 2 for peripherals. The EVK supports up to three level
bits. With one level bit, use level 0 for peripherals. The suite verifies that
the system timer preempts a peripheral at the highest level below the timer and
that the two ISRs execute in sequence when the level bit count is zero.

When both interrupts are pending, the controller must service the higher priority first.
An interrupt at a higher level must preempt an ISR at a lower level. Equal levels
and the priority-only configuration must serialize interrupt handling.

Start the board's 115200 baud console capture before resetting the flashed image.
Replace ``<port>`` with the serial port used for flashing.

.. code-block:: console

   west build -b qcr373_evk/qcr373/ap tests/boards/qcom/qcr373_irq -d build/qcr373-irq
   west flash -d build/qcr373-irq --dev-id <port>

To build the priority-only scenario, add ``-- -DCONFIG_CLIC_PARAMETER_MNLBITS=0``
and use a separate build directory. Both scenarios are also listed in ``tests.yaml``
for Twister hardware runs.

The latency tests report 256 samples per scenario with the minimum, median, 99th
percentile and maximum in counter ticks. Each sample subtracts the programmed
absolute compare value from the counter value sampled in the timer ISR before the
alarm callback. The results include ECLIC dispatch, the Zephyr ISR wrapper and the
timer driver's work through the timestamp read. The timer clock is configured
for 40 MHz.

The scenarios measure a running AP, an AP in the lower level timer ISR and an AP
in ``WFI``. The idle test masks the system timer IRQ and requires IRQ 55 to arrive
before the backup alarm on IRQ 56. The board target describes a single AP hart.
The suite covers local routing and CPU idle wake. NP and MINI routing, interrupt
migration, and PDS and HBN wake require separate platform support and tests.
