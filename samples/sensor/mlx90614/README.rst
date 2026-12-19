.. zephyr:code-sample:: mlx90614
   :name: MLX90614 infrared thermometer
   :relevant-api: sensor_interface

   Get die and object temperature from an MLX90614 sensor using the read and decode API.

Overview
********

This sample application periodically (every 2 seconds) reads the die
temperature and the object temperature of a Melexis MLX90614 non-contact
infrared thermometer and prints both to the console. On dual zone parts
it also prints the object temperature of the second zone.

It uses the sensor read and decode API: :c:func:`sensor_read` fills a
buffer with one sample of all channels, and the driver's decoder turns
it into fixed-point temperatures.

The MLX90614 is commonly found on GY-906 breakout boards. It talks an
SMBus-compatible two-wire protocol and protects every transfer with a
packet error code (PEC), which the driver verifies.

Channels
========

.. list-table::
   :header-rows: 1

   * - Channel
     - Reading
   * - ``SENSOR_CHAN_DIE_TEMP``
     - Sensor die temperature (Ta)
   * - ``SENSOR_CHAN_AMBIENT_TEMP``
     - Object temperature, zone 1
   * - ``SENSOR_CHAN_MLX90614_OBJECT_TEMP_2``
     - Object temperature, zone 2 (``dual-zone`` parts)

Requirements
************

A board with an I2C bus and an MLX90614 connected to it. The sensor only
supports SMBus clock rates between 10 kHz and 100 kHz, so the parent bus
must be configured for standard speed.

Wiring
******

Connect the breakout's **VIN** and **GND** to the board supply, and **SDA**
and **SCL** to the I2C bus described in the overlay. GY-906 boards already
carry the required bus pull-up resistors.

The supplied overlay for :zephyr:board:`nrf52840dk` uses the Arduino header
I2C pins, **P0.26** (SDA) and **P0.27** (SCL).

Building and Running
********************

.. zephyr-app-commands::
   :zephyr-app: samples/sensor/mlx90614
   :board: nrf52840dk/nrf52840
   :goals: build flash
   :compact:

Sample Output
=============

.. code-block:: console

   *** Booting Zephyr OS build v4.4.0 ***
   die: 19.47 C, object: 18.43 C
   die: 19.45 C, object: 18.53 C
   die: 19.47 C, object: 18.37 C

References
**********

- MLX90614 product page: https://www.melexis.com/en/product/MLX90614

Notes
*****

* Do not poll faster than the sensor's settling time (0.10 s to 1.33 s
  depending on the variant); constant bus traffic adds measurement error.
* 3 V parts are calibrated at 3.0 V and drift about 0.6 °C/V, so expect
  roughly +0.18 °C on a 3.3 V supply.
