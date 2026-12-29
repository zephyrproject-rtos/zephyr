.. zephyr:code-sample:: ina226
   :name: INA226 Power Monitor
   :relevant-api: sensor_interface

   Read bus voltage, current, power and accumulated energy from an
   INA226 power monitor over I2C.

Overview
********

This sample reads the bus voltage, current and power from a TI
INA226 bidirectional current/power monitor using the sensor API,
integrates power over time to accumulate energy in milliwatt-hours,
and prints the values to the console every 2 seconds.

Wiring
******

Connect the INA226 to the board's I2C bus. The sample overlay for
the ``blackpill_f411ce`` board places the device at I2C address
``0x40`` on ``i2c1`` with a 100 mOhm shunt resistor; adjust the
overlay for your board, address and shunt value. The ``ti,ina226``
devicetree binding documents the ``shunt-resistor-ohms`` and
``current-lsb-microamps`` properties used to scale the current and
power readings.

Building and Running
********************

Build and flash the sample for a board with an INA226 on its I2C
bus, for example:

.. zephyr-app-commands::
   :zephyr-app: samples/sensor/ina226
   :board: blackpill_f411ce
   :goals: build flash
   :compact:

Sample Output
*************

.. code-block:: console

   Bus: 12.034000 [V] -- Power: 6.017000 [W] -- Current: 0.500000 [A] -- Energy: 3.342 [mWh]
