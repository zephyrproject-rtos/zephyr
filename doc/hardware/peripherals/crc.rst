.. _crc_api:

Cyclic Redundancy Check (CRC)
#############################

Overview
********

The Cyclic Redundancy Check (CRC) API provides functions for configuring and
computing CRC values on hardware.

Use :c:func:`crc_get_default_device` to get the CRC device of the system. It returns the device of
the ``zephyr,crc`` chosen node. If there is no such node and the CPU has CRC instructions, it returns
the device of the CPU instruction CRC driver (:kconfig:option:`CONFIG_CRC_ARCH`).

Applications that only need to compute a CRC should use the :ref:`CRC library <crc>`, which uses the
CRC instructions of the CPU directly.

Configuration Options
*********************

Related configuration options:

* :kconfig:option:`CONFIG_CRC_DRIVER`
* :kconfig:option:`CONFIG_CRC_DRIVER_INIT_PRIORITY`
* :kconfig:option:`CONFIG_CRC_ARCH`

API Reference
*************

.. doxygengroup:: crc_interface
