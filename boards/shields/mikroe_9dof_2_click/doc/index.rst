.. _mikroe_9dof_2_click_shield:

MikroElektronika 9DOF 2 Click
=============================

Overview
********

The `9DOF 2 Click`_ features the TDK InvenSense `ICM-20948`_ nine-axis IMU.

Requirements
************

The host board must provide a 3.3 V mikroBUS socket with the
``mikrobus_spi`` and ``mikrobus_header`` node labels. See :ref:`shields` for
details.

Programming
***********

Use the sensor shell to read all nine axes and the die temperature:

.. zephyr-app-commands::
   :zephyr-app: samples/sensor/sensor_shell
   :board: lpcxpresso55s69/lpc55s69/cpu0
   :shield: mikroe_9dof_2_click
   :goals: build flash

See :dtcompatible:`invensense,icm20948` for sensor configuration options.

References
**********

- `9DOF 2 Click`_
- `9DOF 2 Click schematic`_
- `ICM-20948`_ datasheet

.. _9DOF 2 Click:
   https://www.mikroe.com/9dof-2-click

.. _9DOF 2 Click schematic:
   https://download.mikroe.com/documents/add-on-boards/click/9dof-2-click/9DOF-2-click-schematic-v101.pdf

.. _ICM-20948:
   https://download.mikroe.com/documents/datasheets/ICM-20948-datasheet.pdf
