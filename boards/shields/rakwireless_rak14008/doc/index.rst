.. _rakwireless_rak14008:

RAK14008 WisBlock Gesture Sensor
################################

Overview
********

RAK14008 is a WisBlock module built around the PixArt Imaging PAJ7620U2
gesture sensor. It mounts on the WisBlock IO slot and connects to the
WisBlock I2C1 bus at address ``0x73``. The sensor recognizes nine hand
gestures and reports proximity. An on-board MP20051 regulator makes the
3.02 V the sensor LED needs from the base VBAT rail.

The module connector carries only I2C1, the sensor interrupt, the 3V3_S
supply, VBAT, and ground. The interrupt is on WisBlock IO6 and is active
low, pulled up on the module to the sensor supply. Connector pin 37 is
labelled LDO_EN, but nothing on the module drives the regulator from it:
the regulator enable is tied to a divider off 3V3_S, so the LED supply
follows the sensor supply.

.. figure:: img/rakwireless_rak14008.webp
   :align: center
   :alt: RAK14008 WisBlock Gesture Sensor (Credit: RAKwireless)

   RAK14008 WisBlock Gesture Sensor (Credit: RAKwireless)

More information about the module can be found at
`RAK14008 WisBlock Gesture Sensor`_.

Requirements
************

This shield requires a WisBlock core that provides the ``wisblock_i2c1``
node label and the ``wisblock_io`` connector, for example
``rak4631/nrf52840``. The core is mounted on a WisBlock base board such as
the RAK19007. RAK14008 uses the base IO slot.

The sensor is powered from the base 3V3_S rail. WisBlock IO2 switches that
rail. The base board leaves ``wisblock_3v3_s`` disabled, and this shield
enables it so the rail is up before the PAJ7620 driver probes.

Programming
***********

List the base board shield before this one:

.. zephyr-app-commands::
   :zephyr-app: samples/sensor/paj7620_gesture
   :board: rak4631/nrf52840
   :shield: rakwireless_rak19007,rakwireless_rak14008
   :goals: build

The shield wires the interrupt, so the driver defaults to
``CONFIG_PAJ7620_TRIGGER_GLOBAL_THREAD``. Set
``CONFIG_PAJ7620_TRIGGER_NONE=y`` to poll the sensor instead.

See :dtcompatible:`pixart,paj7620` for the sensor properties.

.. _RAK14008 WisBlock Gesture Sensor:
   https://docs.rakwireless.com/product-categories/wisblock/rak14008
