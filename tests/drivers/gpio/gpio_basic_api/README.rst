.. SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
.. SPDX-License-Identifier: Apache-2.0

GPIO basic API test
###################

This test exercises the GPIO driver API on two pins of one GPIO controller
that are wired to each other: one pin is driven as an output, the other is
read as an input, with and without interrupts, pulls and inverted logic.

What the test needs from a board
********************************

The test knows nothing about boards. It reads its wiring from a devicetree
node with the ``test-gpio-basic-api`` compatible, defined by the binding in
:file:`dts/bindings/test-gpio-basic-api.yaml`:

* ``out-gpios`` and ``in-gpios``: the wired pin pair, on the same controller.
* ``settle-time-ms``: how long the input needs to follow the output, when
  longer than a register access.
* ``skip-pull-test``: set when the pair cannot verify the input pulls
  (external pull on the wire, pulls without effect on the pins, no model
  in a simulator).

The pair is the board's ``gpio_loopback`` fixture; a hardware map that lists
the fixture for a board states that the two pins are wired.

Enrolling a board
*****************

Add :file:`boards/<board>.overlay` (or :file:`socs/<soc>.overlay` when the
pair holds for every board of a SoC) with the node, for example:

.. code-block:: devicetree

   / {
           resources {
                   compatible = "test-gpio-basic-api";
                   out-gpios = <&gpio1 1 0>;
                   in-gpios = <&gpio1 2 0>;
           };
   };

A board with an Arduino R3 header and no file of its own needs nothing: it
is wired on the header, D2 to D3 (D9 to D10 on STM32 boards), and the
``arduino_d2d3`` and ``arduino_d9d10`` scenarios stack that pair on its
devicetree. A board with a file of its own is left out of them.

The overlay may also enable the controller or interrupt nodes the pair
depends on. It must not change what the test does, and nothing about a
board goes into :file:`tests.yaml`, a Kconfig fragment or the sources: a
board-specific limit that the binding does not express is a missing
property of the binding.

Without a node the build fails. With a node whose pins are not wired the
test fails at the first check, with an error like:

.. code-block:: none

   Check GPIO_0 output 2 connected to input 3
   FATAL output pin not wired to input pin? (out high => in low)

Scenarios
*********

``drivers.gpio.2pin`` runs on the board's own wiring. The other scenarios in
:file:`tests.yaml` are:

* the two Arduino header pairs, for boards with the header and no file of
  their own: the overlay stacks on the board's devicetree and the filter
  ``dt_compat_enabled_num("test-gpio-basic-api", 1)`` leaves out the boards
  whose own pair makes it a second node;
* driver configuration variants on the same wiring (``pm_runtime``, the
  Nordic ``nrf_sense_edge`` mode, the NXP ``wkpu`` interrupt path), whose
  overlays stack on the board's through ``EXTRA_DTC_OVERLAY_FILE``;
* other pin pairs of a board (FGPIO, HSGPIO, ULP GPIO, GPIOTE0, an I2C
  expander), each with its own fixture. Their overlays replace the board's,
  so each overlay needs a scenario of its own.

Simulated boards wire the pair in software: :file:`src/wiring_emul.c` with
the emulated GPIO driver and :file:`src/wiring_bsim.c` on the nRF BabbleSim
boards, which therefore run without a fixture.
