.. zephyr:board:: stm32mp135f_dk

Overview
********
The STM32MP135 Discovery kit (STM32MP135F-DK) leverages the capabilities of the
1 GHz STM32MP135 microprocessors to allow users to develop applications easily with Zephyr RTOS.

It includes an ST-LINK embedded debug tool, LEDs, push-buttons, two 10/100 Mbit/s Ethernet (RMII) connectors, one USB Type-C® connector, four USB Host Type-A connectors, and one microSD™ connector.

To expand the functionality of the STM32MP135 Discovery kit, one GPIO expansion connector is also available for third-party shields.

Additionally, the STM32MP135 Discovery kit features an LCD display with a touch panel, Wi‑Fi® and Bluetooth® Low Energy capability, and a 2-megapixel CMOS camera module.

It also provides secure boot and cryptography features.

Zephyr OS is ported to run on the Cortex®-A7 core.

- STM32MP135FAF7: Arm® Cortex®-A7 32-bit processor at 1 GHz, in a TFBGA320 package
- ST PMIC STPMIC1
- 4-Gbit DDR3L, 16 bits, 533 MHz
- 4.3" 480x272 pixels LCD display module with capacitive touch panel and RGB interface
- UXGA 2-megapixel CMOS camera module (included) with MIPI CSI-2® / SMIA CCP2 deserializer
- Wi-Fi® 802.11b/g/n
- Bluetooth® Low Energy 4.1
- Dual 10/100 Mbit/s Ethernet (RMII) compliant with IEEE-802.3u, one with Wake on LAN (WoL) support
- USB Host 4-port hub
- USB Type-C® DRP based on an STM32G0 device
- 4 user LEDs
- 4 push-buttons (2× user, tamper, and reset)
- 1 wake-up button
- Board connectors:

  - Dual-lane MIPI CSI-2® camera module expansion
  - 2x Ethernet RJ45
  - 4x USB Type-A
  - USB Micro-B
  - USB Type-C®
  - microSD™ card holder
  - GPIO expansion
  - 5 V / 3 A USB Type-C® power supply input (charger not provided)
  - VBAT for power backup

- On-board current measurement
- On-board STLINK-V3E debugger/programmer with USB re-enumeration capability:

  - mass storage
  - Virtual COM port
  - debug port

More information about the board can be found at the
`STM32P135 Discovery website`_.

Hardware
********

More information about the STM32MP135F_DK board hardware can be found here:

- `STM32MP135F_DK Hardware Description`_

More information about STM32P135F microprocessor can be found here:

- `STM32MP135F on www.st.com`_
- `STM32MP135F reference manual`_

Supported Features
==================

.. zephyr:board-supported-hw::

Connections and IOs
===================

STM32MP135F-DK Discovery Board schematic is available here:
`STM32MP135F Discovery board schematics`_.


Default Zephyr Peripheral Mapping:
----------------------------------

- USART_4 TX/RX : PD6/PD8 (UART console)

- USER_BUTTON : PA13
- LED_3 : PA14
- LED_4 : PA13

System Clock
------------

The Cortex®-A7 core is configured to run at a clock speed of up to 1GHz.

Memory mapping
--------------

+------------+-----------------------+----------------+
| Region     |        Address        |     Size       |
+============+=======================+================+
| SYSRAM     | 0x2FFE0000-0x2FFFFFFF | 128KB          |
+------------+-----------------------+----------------+
| SRAM 1     | 0x30000000-0x30003FFF |  16KB          |
+------------+-----------------------+----------------+
| SRAM 2     | 0x30004000-0x30005FFF |   8KB          |
+------------+-----------------------+----------------+
| SRAM 3     | 0x30006000-0x30007FFF |   8KB          |
+------------+-----------------------+----------------+
| DDR        | 0xC0000000-0xDFFFFFFF |   512 MB       |
+------------+-----------------------+----------------+

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

Prerequisite
============

Zephyr runs from the DDR, so the DDR controller has to be set up first. `TF-A`_ BL2 does that.
With :kconfig:option:`CONFIG_BUILD_WITH_TFA`, the build compiles BL2 for the board from the
``trusted-firmware-a`` module and packs the application into a FIP as BL32. BL2 starts the
application in secure state at its load address; there is no BL33. BL2 also opens the
``zephyr,flash`` and ``zephyr,sram`` regions of the DDR to the CPU and the other bus masters.

``west flash`` uses STM32CubeProgrammer, so :ref:`install it <stm32cubeprog-flash-host-tools>`
first.

Flashing
========

With :kconfig:option:`CONFIG_BUILD_WITH_TFA`, the build produces two images:

- TF-A BL2 in ``tfa/stm32mp1/release/tf-a-stm32mp135f-dk.stm32``
- the FIP, holding the application as BL32, in ``zephyr/fip.bin``

``west flash`` loads them in one of two ways.

Volatile: serial boot
---------------------

This is the default, :kconfig:option:`CONFIG_BOARD_STM32MP135F_DK_FLASH_USB_DFU`.
Set the BOOT pins on SW1 switch to 000 to select serial boot (DFU), then connect the host to the
USB Type-C DRP connector. ``west flash`` transfers TF-A BL2 and the FIP over USB and boots them.
These images are not written persistently to the SD card, so they are lost when the board is
reset.

Non-volatile: microSD card
--------------------------

Select :kconfig:option:`CONFIG_BOARD_STM32MP135F_DK_FLASH_SDCARD`. With the board in serial
boot as above, ``west flash`` writes BL2 and the FIP to the microSD card with ST's programmer
binaries. Fetch them once with:

.. code-block:: console

   west blobs fetch hal_stm32

After flashing, set the BOOT pins on SW1 switch to 101 and reset the board.

Example
-------

Build and flash the ``hello_world`` sample in serial boot:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: stm32mp135f_dk
   :gen-args: -DCONFIG_BUILD_WITH_TFA=y
   :goals: build flash

To write it to the microSD card instead:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: stm32mp135f_dk
   :gen-args: -DCONFIG_BUILD_WITH_TFA=y -DCONFIG_BOARD_STM32MP135F_DK_FLASH_SDCARD=y
   :goals: build flash

Debugging
=========

You can debug an application using OpenOCD and GDB. Zephyr runs in secure state, so the debugger
can only halt it when :kconfig:option:`CONFIG_SOC_SERIES_STM32MP13X_SECURE_DEBUG` is enabled.
Debug builds (:kconfig:option:`CONFIG_DEBUG`) enable it by default, and Zephyr prints a warning
at boot when it is on.

- Build and flash the sample:

  .. zephyr-app-commands::
     :zephyr-app: samples/hello_world
     :board: stm32mp135f_dk
     :gen-args: -DCONFIG_BUILD_WITH_TFA=y -DCONFIG_SOC_SERIES_STM32MP13X_SECURE_DEBUG=y
     :goals: build flash

- Attach to the target:

  .. code-block:: console

      west attach

``west debug`` relies on the DDR setup done by TF-A, so start the image with ``west flash``
first. ``west debug`` then halts it, turns off the MMU and the caches, reloads the image and stops
at its entry point.

.. note::
  The ``run`` command of GDB isn't supported at the moment for this board.

Running tests with twister
==========================

Twister runs tests in serial boot, :kconfig:option:`CONFIG_BOARD_STM32MP135F_DK_FLASH_USB_DFU`,
with the BOOT pins on SW1 set to 000 and the host connected to the USB Type-C DRP connector. The
board has to be back in serial boot before each flash, so the pre-script resets it from the
ST-LINK. Use Twister's hardware map feature with the following settings:

.. code-block:: yaml

   - platform: stm32mp135f_dk/stm32mp135fxx
     product: BOOT-SERIAL
     runner: stm32cubeprogrammer
     serial: /dev/ttyACM0
     pre_script: <path_to_zephyr>/boards/st/common/scripts/board_nrst_reset.sh

Then pass ``-x=CONFIG_BUILD_WITH_TFA=y`` to twister.

References
**********

.. target-notes::

.. _STM32P135 Discovery website:
   https://www.st.com/en/evaluation-tools/stm32mp135f-dk.html

.. _STM32MP135F Discovery board User Manual:
   https://www.st.com/resource/en/user_manual/dm00862450.pdf

.. _STM32MP135F Discovery board schematics:
   https://www.st.com/resource/en/schematic_pack/mb1635-mp135f-e02-schematic.pdf

.. _STM32MP135F on www.st.com:
   https://www.st.com/content/st_com/en/products/microcontrollers-microprocessors/stm32-arm-cortex-mpus/stm32mp1-series/stm32mp135/stm32mp135f.html

.. _STM32MP135F reference manual:
   https://www.st.com/resource/en/reference_manual/DM00670465-.pdf

.. _STM32MP135 STM32Cube software package:
   https://www.st.com/en/embedded-software/stm32cubemp13.html#get-software

.. _How to install STM32Cube software package on microSD card:
   https://wiki.st.com/stm32mpu/wiki/How_to_load_and_start_STM32CubeMP13_applications_via_microSD_card

.. _STM32MP135F boot architecture:
   https://wiki.st.com/stm32mpu/wiki/STM32CubeMP13_package_-_boot_architecture

.. _STM32MP135F baremetal distribution:
   https://wiki.st.com/stm32mpu/wiki/Category:Bare_metal_-_RTOS_embedded_software

.. _TF-A:
   https://trustedfirmware-a.readthedocs.io/en/latest/plat/st/stm32mp1.html

.. _STM32CubeMP13 package:
   https://github.com/STMicroelectronics/STM32CubeMP13

.. _STM32MP135F_DK Hardware Description:
   https://wiki.stmicroelectronics.cn/stm32mpu/wiki/STM32MP135x-DK_-_hardware_description
