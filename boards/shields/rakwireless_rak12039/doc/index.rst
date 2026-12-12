.. _rakwireless_rak12039:

RAK12039 WisBlock Particle Matter Sensor
########################################

Overview
********

RAK12039 is a WisBlock module built around the Plantower PMSA003I
particulate matter sensor. It mounts on the WisBlock IO slot and connects
to the WisBlock I2C1 bus at address ``0x12``. The sensor reports PM1.0,
PM2.5 and PM10 mass concentration and particle counts per 0.1 litre, down
to a 0.3 um particle diameter.

The sensor runs at 5 V, which an on-board SGM66051 boost converter makes
from the base 3V3_S rail. The converter enable is tied to that rail, so
the sensor comes up with it. The I2C lines stay at 3.3 V.

The module connector carries only I2C1, reset, sleep, the 3V3_S supply,
VBAT, and ground. Reset is on WisBlock IO5 and sleep is on WisBlock IO6,
both pulled up on the module, so the sensor runs when neither is driven.
The module also lays out unfitted resistors that would move reset to IO3
and sleep to IO4, and one that would feed the boost from VBAT instead of
3V3_S. This shield describes the module as it ships.

.. figure:: img/rakwireless_rak12039.webp
   :align: center
   :alt: RAK12039 WisBlock Particle Matter Sensor (Credit: RAKwireless)

   RAK12039 WisBlock Particle Matter Sensor (Credit: RAKwireless)

More information about the module can be found at
`RAK12039 WisBlock Particle Matter Sensor`_.

Requirements
************

This shield requires a WisBlock core that provides the ``wisblock_i2c1``
node label and the ``wisblock_io`` connector, for example
``rak4631/nrf52840``. The core is mounted on a WisBlock base board such as
the RAK19007. RAK12039 uses the base IO slot.

The module is powered from the base 3V3_S rail. WisBlock IO2 switches that
rail. The base board leaves ``wisblock_3v3_s`` disabled, and this shield
enables it so the rail is up before the PMSA003I driver probes.

``rak3372`` and ``rak11722`` do not bring IO6 out to the connector. On
``rak3372`` the SoM pin behind it carries I2C2_SCL instead. The shield
leaves the sleep pin out on both, so the sensor runs on its own pull-up
and cannot be put to sleep there.

Programming
***********

List the base board shield before this one:

.. zephyr-app-commands::
   :zephyr-app: samples/sensor/sensor_shell
   :board: rak4631/nrf52840
   :shield: rakwireless_rak19007,rakwireless_rak12039
   :goals: build

See :dtcompatible:`plantower,pmsa003i` for the sensor properties.

.. _RAK12039 WisBlock Particle Matter Sensor:
   https://docs.rakwireless.com/product-categories/wisblock/rak12039
