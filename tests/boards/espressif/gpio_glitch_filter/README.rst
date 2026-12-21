..
   SPDX-FileCopyrightText: Copyright (c) 2026 Espressif Systems (Shanghai) Co., Ltd.
   SPDX-License-Identifier: Apache-2.0

.. _esp32_gpio_glitch_filter_test:

Espressif GPIO Pin Glitch Filter Test
#####################################

Overview
********

This test suite validates the ESP32 ``IO_MUX`` pin glitch filter driver support
(``ESP32_GPIO_PIN_GLITCH_FILTER_EN``) on real hardware without external wiring.

The suite covers four test cases:

* ``test_glitch_filter_invalid_args``: verifies that configuring
  ``ESP32_GPIO_PIN_GLITCH_FILTER_EN`` without ``GPIO_INPUT`` or
  ``ESP32_GPIO_PIN_IN_EN`` returns ``-EINVAL`` on SoCs with pin glitch filter
  support (and ``-ENOTSUP`` on unsupported SoCs such as ESP32).
* ``test_glitch_filter_enable_disable``: verifies that the hardware ``IO_MUX``
  ``FILTER_EN`` bit is set and cleared for both ``GPIO_INPUT`` and
  ``GPIO_OUTPUT | ESP32_GPIO_PIN_IN_EN``.
* ``test_glitch_filter_dt_and_reconfig``: verifies devicetree flag application,
  idempotent reconfiguration, independent per-pin enable/disable across two
  pins, and automatic filter disable when switching a pin to output-only.
* ``test_glitch_filter_functional_loopback``: performs a single-pad internal
  loopback in three passes:

  1. Filter OFF + short glitch pulses: rising-edge interrupts must be detected
     (``edges_off > 0``).
  2. Filter ON + short glitch pulses: all glitches must be suppressed
     (``edges_on == 0``).
  3. Filter ON + valid (>= 1 us) pulses: valid edges must pass through
     (``edges_valid >= 4``).

  This test is skipped on SoCs without hardware pin glitch filter support.

Pulse Generation Modes
**********************

The functional loopback test selects one of two internal pulse generators at
compile time based on the board configuration:

* **Dedicated GPIO (default)**: used when ``pwms`` and ``CONFIG_PWM`` are not
  enabled. ``emit_short_glitch_pulse()`` (placed in IRAM) toggles the CPU
  dedicated GPIO output register back-to-back on ``aux-gpios``.
* **MCPWM (``CONFIG_PWM=y`` + ``pwms``)**: used on SoCs where dedicated GPIO
  CSR write latency is too long to stay reliably below the 1-cycle ``IO_MUX``
  filter guarantee (for example, ESP32-S31). The test queries
  ``pwm_get_cycles_per_sec()`` at runtime to derive a <= 10 ns glitch pulse
  (with a prime 101-tick period to sweep the sampling clock phase) and a 1.0 us
  valid pulse on ``loopback-gpios``.

Configuration
*************

``prj.conf``
============

Base configuration shared by all boards:

.. code-block:: cfg

   CONFIG_ZTEST=y
   CONFIG_GPIO=y

Board ``.overlay``
==================

Every board overlay defines two unused GPIO pads under ``/ { zephyr,user { ... }; };``:

* ``filter-gpios``: GPIO configured with ``ESP32_GPIO_PIN_GLITCH_FILTER_EN`` for
  devicetree flag and multi-pin enable/disable tests.
* ``aux-gpios``: GPIO used by the API tests (and reused for functional loopback
  when using the dedicated GPIO pulse generator).

Example (dedicated GPIO mode):

.. code-block:: devicetree

   #include <zephyr/dt-bindings/gpio/espressif-esp32-gpio.h>

   / {
       zephyr,user {
           filter-gpios = <&gpio0 4 (GPIO_ACTIVE_HIGH | ESP32_GPIO_PIN_GLITCH_FILTER_EN)>;
           aux-gpios = <&gpio0 5 GPIO_ACTIVE_HIGH>;
       };
   };

When using the MCPWM pulse generator, the board overlay additionally defines:

* ``loopback-gpios``: a separate pad for the functional loopback so API tests
  on ``aux-gpios`` do not overwrite the MCPWM pinmux.
* ``pwms``: the MCPWM channel routed to ``loopback-gpios``.
* ``&pinctrl``: routes ``MCPWM0_OUT0A_GPIO<N>`` with ``input-enable``.
* ``&mcpwm0``: enabled with ``prescale = <0>;`` and ``prescale-timer0 = <0>;``
  so the timer runs at full clock (>= 80 MHz).

Board ``.conf``
===============

Boards using the MCPWM pulse generator add ``boards/<board>.conf`` with:

.. code-block:: cfg

   CONFIG_PWM=y

Building and Running
********************

.. zephyr-app-commands::
   :zephyr-app: tests/boards/espressif/gpio_glitch_filter
   :board: esp32s3_devkitc/esp32s3/procpu
   :goals: build flash
   :compact:
