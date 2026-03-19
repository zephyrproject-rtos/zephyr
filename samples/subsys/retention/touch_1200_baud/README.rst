.. zephyr:code-sample:: retention_touch_1200_baud
   :name: 1200-baud touch
   :relevant-api: boot_mode_interface uart_interface

   Reboot into the bootloader when the host sets the USB serial port to 1200 baud.

Overview
********

Setting the USB serial port of a board to 1200 baud is a common way to request its bootloader
without pressing a button, for example on Arduino boards.

This sample monitors the baud rate of its CDC ACM console. When the host sets 1200 baud, it uses
the :ref:`boot mode API <boot_mode_api>` to request the bootloader, then reboots.

Requirements
************

- A board with a USB device port, used for the CDC ACM console (:ref:`snippet-cdc-acm-console`).
- A boot mode retention area, and a bootloader or SoC code that checks it at boot.

On RP2040 and RP2350 boards, the :ref:`rp2-boot-mode-retention` snippet provides the retention area,
and the board enters the BOOTSEL mode of its ROM bootloader.

Building and Running
********************

.. zephyr-app-commands::
   :zephyr-app: samples/subsys/retention/touch_1200_baud
   :board: rpi_pico
   :snippets: cdc-acm-console,rp2-boot-mode-retention
   :goals: build flash

On Linux, request the bootloader with:

.. code-block:: console

   stty -F /dev/ttyACM0 1200

The ``touch_1200_baud.py`` script does the same, then checks that the board has left the USB bus:

.. code-block:: console

   # All the boards running this sample
   python3 samples/subsys/retention/touch_1200_baud/touch_1200_baud.py

   # Only the board connected to this port
   python3 samples/subsys/retention/touch_1200_baud/touch_1200_baud.py /dev/ttyACM0

On Windows, always give the port, because the script cannot read the name of the sample there.

The sample also enables :kconfig:option:`CONFIG_RETENTION_BOOT_MODE_SHELL`, so the shell can request
the bootloader too:

.. code-block:: console

   uart:~$ bootmode set bootloader
   uart:~$ kernel reboot warm
