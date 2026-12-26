.. _pmbus_api:

Power Management Bus (PMBus)
############################

.. contents::
    :local:
    :depth: 2

Overview
********

PMBus (Power Management Bus) is a command protocol for power conversion and
power management devices. It is defined by the System Management Interface
Forum in the `PMBus Specifications`_ and uses SMBus as its transport.

Zephyr has three layers for PMBus:

* A PMBus controller runs the PMBus commands. Each command takes the address
  of the device and the page to select: unless it is
  :c:macro:`PMBUS_PAGE_NONE`, the controller sends the PAGE command before the
  command, with no other command in between. No page is cached. The
  :dtcompatible:`zephyr,pmbus` controller runs the commands on an SMBus
  controller. The API is available to user threads granted the controller.
* A :dtcompatible:`zephyr,pmbus-device` node on the controller gives the
  address and the number of pages of a device. It has no driver.
* What the device provides is described by child nodes of the device node,
  whose reg is the page they belong to. Their drivers use the controller API
  and the helpers:

  * :c:func:`pmbus_probe` logs the STATUS_WORD of each page that reports a
    fault, before any CLEAR_FAULTS drops the faults latched before, and checks
    CAPABILITY.
  * :c:func:`pmbus_cmd_supported` detects a supported command by a NACK or an
    invalid command reported in STATUS_CML.
  * :c:func:`pmbus_read_value` converts READ_VOUT with the ULINEAR16 exponent
    from VOUT_MODE and the other READ commands from LINEAR11 to integer values
    in milli units.

.. code-block:: devicetree

   / {
           pmbus0: pmbus0 {
                   compatible = "zephyr,pmbus";
                   smbus = <&smbus0>;
                   #address-cells = <1>;
                   #size-cells = <0>;

                   pmbus-device@40 {
                           compatible = "zephyr,pmbus-device";
                           reg = <0x40>;
                           pages = <2>;
                           #address-cells = <1>;
                           #size-cells = <0>;

                           sensor@0 {
                                   compatible = "zephyr,pmbus-sensor";
                                   reg = <0>;
                           };

                           sensor@1 {
                                   compatible = "zephyr,pmbus-sensor";
                                   reg = <1>;
                           };
                   };
           };
   };

Packet Error Checking is a setting of the SMBus controller and applies to all
devices on the bus. It is enabled with :c:func:`smbus_configure`. On a board
without an SMBus controller driver, the :dtcompatible:`zephyr,smbus-i2c`
controller provides SMBus on top of an I2C controller.

Generic sensor driver
*********************

Devices that follow the specification without device specific handling can
use the :dtcompatible:`zephyr,pmbus-sensor` driver. At initialization it
detects which of READ_VOUT, READ_IOUT, READ_POUT and READ_TEMPERATURE_1 its
page supports with :c:func:`pmbus_cmd_supported`, and exposes them as the
voltage, current, power and ambient temperature channels. See the
:zephyr:code-sample:`pmbus` sample.

Limitations
***********

* DIRECT, VID and IEEE 754 half precision formats are not supported.
* Block commands, SMBALERT#, Group Command, Zone and extended commands are not
  supported.

Configuration Options
*********************

* :kconfig:option:`CONFIG_PMBUS`
* :kconfig:option:`CONFIG_PMBUS_INIT_PRIORITY`
* :kconfig:option:`CONFIG_PMBUS_GENERIC`
* :kconfig:option:`CONFIG_SENSOR_PMBUS`

API Reference
*************

.. doxygengroup:: pmbus_interface

.. _PMBus Specifications:
   https://pmbus.org/specification-archives/
