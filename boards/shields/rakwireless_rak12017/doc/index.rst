.. SPDX-FileCopyrightText: Copyright (c) 2026 RAKwireless Technology Limited
.. SPDX-License-Identifier: Apache-2.0

.. _rakwireless_rak12017:

RAK12017 WisBlock IR Detection Sensor
#####################################

Overview
********

The RAK12017 uses an Everlight ITR20001 optical switch to detect reflected
infrared light. It can detect nearby objects or distinguish light and dark
surfaces when following a line.

.. figure:: img/rakwireless_rak12017.webp
   :align: center
   :width: 300px
   :alt: RAK12017 WisBlock IR Detection Sensor

   RAK12017 WisBlock IR Detection Sensor (Credit: RAKwireless)

The digital output OUT (pin 32, IO4) goes low when the reflected light exceeds
the threshold set by the onboard potentiometer. The analog output on AIN1
(pin 22) varies with the strength of the reflection. See the
`RAK12017 datasheet`_ for the circuit and connector pinout.

Requirements
************

Mount the RAK12017 in the IO slot of a WisBlock base board such as the
:ref:`rakwireless_rak19007`. The WisBlock Core must provide the ``wisblock_io``
and ``wisblock_adc`` connectors and an ADC channel configuration for AIN1.
The RAK4631 uses ADC channel 7. The module and its infrared emitter share
the base board's ``3V3_S`` supply, switched by IO2.

On the RAK19007, sensor slot C shares IO4 with the IO slot. Avoid using a
module that drives IO4 in slot C.

Programming
***********

The shield defines the ``prox-sensor0`` alias for the
:dtcompatible:`reflective-optical-sensor` device. Enable
:kconfig:option:`CONFIG_SENSOR` to use the driver.

List the base board shield first. Build the
:zephyr:code-sample:`proximity_polling` sample and move an object toward
the sensor.

.. zephyr-app-commands::
   :zephyr-app: samples/sensor/proximity_polling
   :build-dir: proximity
   :board: rak4631/nrf52840
   :shield: rakwireless_rak19007,rakwireless_rak12017
   :goals: build flash

The sample prints ``1`` when OUT is low and ``0`` when OUT is high.
Adjust the potentiometer to change the detection threshold. Applications
can also register a :c:enumerator:`SENSOR_TRIG_NEAR_FAR` trigger on
:c:enumerator:`SENSOR_CHAN_PROX` to receive notifications on both edges.

To read the phototransistor current, build the :zephyr:code-sample:`sensor_shell` sample.

.. zephyr-app-commands::
   :zephyr-app: samples/sensor/sensor_shell
   :build-dir: sensor-shell
   :board: rak4631/nrf52840
   :shield: rakwireless_rak19007,rakwireless_rak12017
   :goals: build flash

In the Zephyr shell, use ``sensor get`` to read the current.

.. code-block:: console

   uart:~$ sensor get reflective-optical-sensor current

The driver calculates :c:enumerator:`SENSOR_CHAN_CURRENT` in amperes from the
voltage drop across the 10 kΩ pull-up resistor R8, assuming a 3.3 V supply.
The current depends on both target reflectivity and distance.

.. _RAK12017 datasheet:
   https://docs.rakwireless.com/product-categories/wisblock/rak12017/datasheet/
