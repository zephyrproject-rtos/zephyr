.. SPDX-FileCopyrightText: Copyright (c) 2026 Espressif Systems (Shanghai) Co., Ltd.
.. SPDX-License-Identifier: Apache-2.0

I2C Power Management Test
#########################

This test exercises an I2C controller and an I2C target across transitions into
and out of each enabled CPU idle power state, using two I2C controllers joined
on a shared bus and the simulated EEPROM target driver
(``zephyr,i2c-target-eeprom``).

For each idle power state enabled in devicetree (excluding
``PM_STATE_SOFT_OFF``), other states are locked out and the test runs two
passes:

* Sleep for the state's residency with ``eeprom0`` detached and check via a PM
  notifier that the power state was entered.
* Register ``eeprom0`` on its bus, write and read back a 16-byte frame from the
  peer controller (``eeprom1``'s bus), verify the payload matches, and
  unregister ``eeprom0``.

Running two passes checks both controllers after an initial idle entry and
again after a completed transfer.

Hardware Setup
==============

* Board with two I2C controllers externally connected on a shared bus (``SDA``
  to ``SDA`` and ``SCL`` to ``SCL`` with pull-ups), matching the
  ``i2c_bus_short`` fixture.
* Devicetree nodes ``eeprom0`` and ``eeprom1`` (``zephyr,i2c-target-eeprom``)
  defined on the two controllers, plus at least one CPU idle power state and a
  wakeup source so ``k_msleep()`` returns from idle.
