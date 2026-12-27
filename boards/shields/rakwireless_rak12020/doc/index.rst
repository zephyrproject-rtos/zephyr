.. _rakwireless_rak12020:

RAK12020 WisBlock Light Sensor
##############################

Overview
********

RAK12020 is a WisBlock module carrying an ams OSRAM TSL25911FN ambient light sensor. It
mounts on a WisBlock Sensor Slot and communicates over I2C at address 0x29. The sensor
interrupt output reaches the Sensor Slot connector.

The module runs from the always-on VDD rail of the Sensor Slot rather than the switched
3V3_S rail, the pads that would tie it to the switched rail being left unpopulated. The
I2C pull-ups are left to the base board, while the interrupt line carries a 10 kohm
pull-up on the module.

.. figure:: img/rakwireless_rak12020.webp
   :align: center
   :alt: RAK12020 WisBlock Light Sensor (Credit: RAKwireless)

   RAK12020 WisBlock Light Sensor (Credit: RAKwireless)

More information about the module can be found at `RAK12020 WisBlock Light Sensor`_.

Requirements
************

RAK12020 requires a WisBlock Base Board and a WisBlock Core module. The base board
supplies the Sensor Slot nodes this shield attaches to, so its shield must be listed
first.

One shield is provided per Sensor Slot. Which slots exist depends on the base board.

.. list-table::
   :header-rows: 1

   * - Shield
     - Sensor Slot
   * - ``rakwireless_rak12020_sensor_a``
     - A
   * - ``rakwireless_rak12020_sensor_c``
     - C
   * - ``rakwireless_rak12020_sensor_d``
     - D
   * - ``rakwireless_rak12020_sensor_e``
     - E
   * - ``rakwireless_rak12020_sensor_f``
     - F

Sensor Slot B is not offered, which is the list the datasheet gives. The interrupt
output lands on WisBlock IO2 there, and IO2 drives the switched 3V3_S rail that feeds
the other slots. The output is open drain, so every interrupt would pull that rail down.

Pin Assignments
***************

The interrupt output reaches the base board through the Sensor Slot GPIO2 pin, which
resolves to a different WisBlock IO line on each slot.

+--------+-------------+-----+-----+-----+-----+-----+
| Signal | Sensor Slot | A   | C   | D   | E   | F   |
|        | pin         |     |     |     |     |     |
+========+=============+=====+=====+=====+=====+=====+
| INT    | 12 (GPIO2)  | IO1 | IO3 | IO5 | IO4 | IO6 |
+--------+-------------+-----+-----+-----+-----+-----+

The driver reads the sensor by polling and uses the interrupt only for its threshold
trigger. Removing ``int-gpios`` from the node drops the trigger and leaves polling.

Programming
***********

List the base board shield before this one so the Sensor Slot nodes exist:

.. zephyr-app-commands::
   :zephyr-app: samples/sensor/light_polling
   :board: rak4631/nrf52840
   :shield: rakwireless_rak19007,rakwireless_rak12020_sensor_a
   :goals: build flash

References
**********

.. target-notes::

.. _RAK12020 WisBlock Light Sensor:
   https://docs.rakwireless.com/product-categories/wisblock/rak12020
