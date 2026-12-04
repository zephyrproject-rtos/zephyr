.. SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
.. SPDX-License-Identifier: Apache-2.0

GPIO single-pin API test
########################

This test exercises the GPIO driver API on one pin configured as an output
and an input at the same time: it drives the pin, reads it back, and
triggers level and edge interrupts on it.

What the test needs from a board
********************************

One GPIO pin whose output can be read back as an input and whose undriven
level is defined. The test knows nothing about boards and finds the pin in
the devicetree, in this order:

* a ``test-gpio-external-pulldown`` node, defined by the binding in
  :file:`dts/bindings/test-gpio-external-pulldown.yaml`: a dedicated pin held
  low by an external pull-down resistor, which is the board's
  ``gpio_external_pull_down`` fixture;
* otherwise the pin of the board's ``led0`` alias (``gpio-leds``), with the
  LED as the load. No fixture is needed; most boards are enrolled this way
  without a file in this test.

Enrolling a board
*****************

A board with a ``led0`` that can be read back needs nothing. When the pin
depends on more than its controller (an interrupt controller, a pin mux), the
board enables it in :file:`boards/<board>.overlay`:

.. code-block:: devicetree

   &tint1 {
           status = "okay";
   };

   &gpio13 {
           irqs = <&tint1 1>;
           status = "okay";
   };

A board whose ``led0`` cannot be used (no interrupt on that pin, the LED is
not on a GPIO) points the alias at another ``gpio-leds`` node in its overlay,
or names a dedicated pin:

.. code-block:: devicetree

   / {
           resources {
                   compatible = "test-gpio-external-pulldown";
                   gpios = <&pico_header 15 GPIO_ACTIVE_HIGH>;
           };
   };

A board whose GPIO block cannot read back an output at all states so by
removing the alias in its overlay (or in :file:`socs/<soc>_<qualifiers>.overlay`
when it holds for every board of a SoC), so the test is not built for it:

.. code-block:: devicetree

   / {
           aliases {
                   /delete-property/ led0;
           };
   };

Nothing about a board goes into :file:`tests.yaml`, a Kconfig fragment or
the sources. A :file:`boards/<board>.conf` is only for an option the board
needs to build the test at all.

Scenarios
*********

``drivers.gpio.1pin`` runs on the LED pin and ``drivers.gpio.1pin.external_pull_down``
on the dedicated pin, each selected by what the board's devicetree declares.
``drivers.gpio.1pin.aw9523b`` replaces the LED with a pin of an AW9523B
expander on the Arduino header; its overlay at the test root replaces the
board's.
