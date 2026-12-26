.. _rakwireless_rak12025:

RAK12025 WisBlock Gyroscope Module
##################################

Overview
********

RAK12025 is a WisBlock module carrying an ST I3G4250D 3-axis gyroscope. It mounts on a
WisBlock Sensor Slot and communicates over I2C at address 0x68, the SA0 pin being pulled
low on the module. Both I3G4250D interrupt outputs reach the Sensor Slot connector.

The sensor runs from the switched 3V3_S rail of the Sensor Slot, and so do the CS
pull-up that selects I2C and the SA0 pull-down that sets the address. The shield enables
that rail, so the base board shield must declare it. The I2C pull-ups are left to the
base board.

More information about the module can be found at `RAK12025 WisBlock Gyroscope Module`_.

Requirements
************

RAK12025 requires a WisBlock Base Board and a WisBlock Core module. The base board
supplies the Sensor Slot nodes this shield attaches to, so its shield must be listed
first.

One shield is provided per Sensor Slot. Which slots exist depends on the base board.

.. list-table::
   :header-rows: 1

   * - Shield
     - Sensor Slot
   * - ``rakwireless_rak12025_sensor_a``
     - A
   * - ``rakwireless_rak12025_sensor_b``
     - B
   * - ``rakwireless_rak12025_sensor_c``
     - C
   * - ``rakwireless_rak12025_sensor_d``
     - D
   * - ``rakwireless_rak12025_sensor_e``
     - E
   * - ``rakwireless_rak12025_sensor_f``
     - F

Pin Assignments
***************

The I3G4250D interrupt outputs reach the base board through the Sensor Slot GPIO pins,
which resolve to a different WisBlock IO line on each slot.

+--------+-------------+-------+-------+-----+-----+-----+-----+
| Signal | Sensor Slot | A     | B     | C   | D   | E   | F   |
|        | pin         |       |       |     |     |     |     |
+========+=============+=======+=======+=====+=====+=====+=====+
| INT1   | 10 (GPIO1)  | (IO2) | IO1   | IO4 | IO6 | IO3 | IO5 |
+--------+-------------+-------+-------+-----+-----+-----+-----+
| INT2   | 12 (GPIO2)  | IO1   | (IO2) | IO3 | IO5 | IO4 | IO6 |
+--------+-------------+-------+-------+-----+-----+-----+-----+

Only INT2 is put in ``drdy-gpios``: the data ready signal can only be routed to the
INT2/DRDY pin of the sensor, and INT1 carries the angular rate threshold interrupt, which
the driver does not implement. A parenthesized line is wired but is not claimed, because
WisBlock IO2 drives the switched 3V3_S rail. Sensor Slot B is therefore read by polling.

Programming
***********

List the base board shield before this one so the Sensor Slot nodes exist:

.. zephyr-app-commands::
   :zephyr-app: samples/sensor/i3g4250d
   :board: rak4631/nrf52840
   :shield: rakwireless_rak19007,rakwireless_rak12025_sensor_a
   :goals: build flash

References
**********

.. target-notes::

.. _RAK12025 WisBlock Gyroscope Module:
   https://docs.rakwireless.com/product-categories/wisblock/rak12025
