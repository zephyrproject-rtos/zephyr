.. zephyr:board:: flipper_zero

Overview
********

The Flipper Zero is a portable multi-tool for hardware exploration, built
around an STM32WB55RG microcontroller with a 128x64 monochrome display, a
five-way D-pad with a back button, an RGB LED and a Sub-GHz, NFC, RFID,
infrared and Bluetooth LE radio set. See the `Flipper Zero documentation`_ for
more details.

Hardware
********

- `STM32WB55RG`_ dual-core microcontroller: Arm Cortex-M4 application core up
  to 64 MHz and Arm Cortex-M0+ radio core running ST's wireless stack
- 1 MiB flash (the upper part is reserved for the radio stack) and 256 KiB RAM
- 128x64 monochrome Sitronix ST7567 LCD on SPI2
- microSD card slot with card detect, sharing SPI2 with the display
- Six push buttons: Up, Down, Left, Right, OK and Back
- TI LP5562 LED driver on I2C1, driving the RGB LED and the display backlight
- Speaker driven by a PWM output
- TI BQ25896 battery charger on I2C1 for the 2100 mAh battery
- USART1 on pins 13 (TX) and 14 (RX) of the GPIO header
- 18-pin GPIO header
- USB 2.0 full-speed device port
- 32 MHz (HSE) and 32.768 kHz (LSE) crystals

Supported Features
==================

.. zephyr:board-supported-hw::

Connections and IOs
===================

.. list-table::
   :header-rows: 1

   * - Function
     - Pins
   * - SPI2 SCK, MOSI (display and SD card)
     - PD1, PB15
   * - Display CS
     - PC11
   * - Display D/C, reset
     - PB1, PB0
   * - Buttons Up, Down, Left, Right
     - PB10, PC6, PB11, PB12
   * - Buttons OK, Back
     - PH3, PC13
   * - USART1 TX, RX
     - PB6, PB7
   * - SD card MISO, CS, card detect
     - PC2, PC12, PC10
   * - I2C1 SCL, SDA
     - PA9, PA10
   * - USB D-, D+
     - PA11, PA12
   * - Speaker (TIM16 CH1)
     - PB8

GPIO Header
===========

The 18-pin GPIO header is described by the ``flipper_header`` connector node.
The parent pin index is the header pin number printed on the device, and the
power and ground pins are not mapped. See :dtcompatible:`flipper,gpio-header`
for the complete pin list.

The 5 V supply on pin 1 is driven by the USB OTG boost converter of the BQ25896
when no USB host is connected. It is described by the ``vbus_otg`` regulator
node, which is off at boot and can be enabled through the regulator API.

System Clock
============

The system clock is driven directly by the 32 MHz external crystal (HSE). The
32.768 kHz crystal (LSE) clocks the RTC and LPTIM1, which is used as the system
timer.

Serial Port
===========

The Zephyr console and shell are assigned to a USB CDC ACM virtual serial port
on the USB-C connector, so no serial adapter is needed. The port appears once
the application has started and the host has enumerated the device. Output
printed before the host opens the port can be lost.

USART1 (115200 8N1) is available on pins 13 (TX) and 14 (RX) of the GPIO
header and needs a 3.3 V USB to serial adapter. To use it as the console, set
:kconfig:option:`CONFIG_BOARD_SERIAL_BACKEND_CDC_ACM` to ``n`` and point the
``zephyr,console`` and ``zephyr,shell-uart`` chosen properties to ``&usart1``
in a devicetree overlay.

Bluetooth LE
============

The Bluetooth LE controller is a wireless stack that runs on the Cortex-M0+
core and is installed separately from the application. Zephyr runs the host on
the Cortex-M4 and needs one of the "HCI Only" stacks of the `STM32CubeWB`_
package, such as ``stm32wb5x_BLE_HCILayer_fw.bin``. The stock firmware installs
``stm32wb5x_BLE_Stack_light_fw.bin``, which the Zephyr driver rejects, so the
stack has to be replaced before Bluetooth can be used.

Wireless stacks are installed by ST's firmware upgrade service (FUS), which
also runs on the Cortex-M0+ core. The updater of the `Flipper Zero firmware`_
asks the FUS to install the stack bundled in an update package. The steps below
install the HCI Only stack from the same STM32CubeWB release as the stock stack
and leave the FUS untouched.

.. warning::

   The FUS has a no-rollback policy: it accepts only a FUS of a higher or equal
   version and rejects any downgrade (see `AN5185`_). Newer STM32CubeWB
   releases ask for a FUS upgrade before installing their stacks. Such an
   upgrade is permanent; do not perform it unless you accept that the device
   never returns to the FUS shipped with it.

   The FUS can also enable anti-rollback protection for wireless stacks. Once
   enabled, it cannot be disabled and any stack older than the installed one is
   rejected. Neither the stock updater nor the steps below enable it. Do not
   enable it, for example with the ``-antirollback`` command of
   STM32CubeProgrammer, if you want to be able to restore an older stock stack.

Installing the HCI Only stack
-----------------------------

The updater is part of the stock firmware, so the stock firmware has to run on
the device while the stack is installed.

#. Clone the `Flipper Zero firmware`_ with its submodules and build the stock
   update package. The first ``fbt`` run downloads the Flipper toolchain.

   .. code-block:: console

      git clone --recursive https://github.com/flipperdevices/flipperzero-firmware
      cd flipperzero-firmware
      ./fbt updater_package

   The package is written to ``dist/f7-DC/f7-update-local``. The bundled
   stacks are in ``lib/stm32wb_copro/firmware``, and ``COPRO_CUBE_VERSION`` in
   ``fbt_options.py`` is their STM32CubeWB release. The commands below are for
   release ``1.20.0``. For another release, take the install address of the
   stack on 1 MiB devices (STM32WB5xxG) from
   ``lib/stm32wb_copro/firmware/Release_Notes.html`` and check that the
   release does not ask for a FUS upgrade.

#. Generate an update package with the same firmware and the HCI Only stack.
   ``--I-understand-what-I-am-doing yes`` is needed because the stock firmware
   does not support this stack type. Do not pass ``--obdata scripts/ob.data``:
   these option bytes match the layout of the stock stack, and the update fails
   with the HCI Only stack.

   .. code-block:: console

      source scripts/toolchain/fbtenv.sh
      python3 scripts/update.py generate -d dist/ble-hci -v ble-hci -t f7 \
         --dfu dist/f7-DC/f7-update-local/firmware.dfu \
         --stage dist/f7-DC/f7-update-local/updater.bin \
         --radio lib/stm32wb_copro/firmware/stm32wb5x_BLE_HCILayer_fw.bin \
         --radioaddr 0x080E0000 --radiotype ble_hci --stackversion 1.20.0 \
         --I-understand-what-I-am-doing yes

#. If a Zephyr application is installed, enter the ROM DFU bootloader as
   described in `Flashing`_, flash the stock firmware built in the first step
   and reset the device by holding ``Left`` and ``Back``:

   .. code-block:: console

      dfu-util -a 0 -D dist/f7-DC/flipper-z-f7-full-local.dfu

#. Connect the device over USB with the stock firmware running, copy the
   package to ``/ext/update/ble-hci`` on the SD card and start the update:

   .. code-block:: console

      python3 scripts/selfupdate.py dist/ble-hci/update.fuf

   The device reboots into the updater, installs the stack and starts the stock
   firmware again after less than a minute. ``info device`` on the stock
   command line then reports ``radio.stack.type : 2`` for the HCI Only stack.
   The stock firmware cannot use Bluetooth with this stack.

#. Flash the Zephyr application as described in `Flashing`_.

At startup the driver checks the version of the stack against
:kconfig:option:`CONFIG_BT_FW_EXPECTED_VERSION_MAJOR`,
:kconfig:option:`CONFIG_BT_FW_EXPECTED_VERSION_MINOR` and
:kconfig:option:`CONFIG_BT_FW_EXPECTED_VERSION_SUB`, which default to the
release of the STM32CubeWB package Zephyr is built against. Set them to the
version of the installed stack, for example
``CONFIG_BT_FW_EXPECTED_VERSION_MINOR=20`` for the 1.20.0 stack.

Restoring the stock stack
-------------------------

Flash the stock firmware as in the third step of the installation, then
install the stock update package built in the first step. It contains the stock
stack and its option bytes:

.. code-block:: console

   python3 scripts/selfupdate.py dist/f7-DC/f7-update-local/update.fuf

The ROM DFU bootloader starts the Cortex-M0+ core before it starts the
application, and Bluetooth then fails to initialize. Reset the device by holding
``Left`` and ``Back`` after flashing an application that uses Bluetooth.

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

Flashing
========

Zephyr replaces the stock firmware, which occupies the whole flash starting at
``0x08000000`` and has no separate bootloader. The Zephyr image is written to
the same address.

The default runner is ``dfu-util``, which programs the board through the STM32
ROM DFU bootloader over USB:

#. Hold the ``Left``, ``Back`` and ``OK`` buttons for a couple of seconds, then
   release ``Left`` and ``Back`` while keeping ``OK`` pressed. The device
   enumerates as ``0483:df11`` and the display stays dark.
#. Build and flash an application, for example
   :zephyr:code-sample:`character-frame-buffer`:

   .. zephyr-app-commands::
      :zephyr-app: samples/subsys/display/cfb
      :board: flipper_zero
      :goals: build flash
      :compact:

The application starts after the flash completes. The ROM bootloader cannot be
overwritten, so the device can always be recovered through the same button
combination.

.. warning::

   The stock firmware is erased. It can be restored by flashing its ``.dfu``
   image with ``dfu-util``, or with the build system of the
   `Flipper Zero firmware`_.

Debugging
=========

The board has no on-board debug probe and no debug runner is configured. The
SWD signals are available on pins 10 (SWCLK) and 12 (SWDIO) of the GPIO header.

References
**********

.. target-notes::

.. _AN5185:
   https://www.st.com/resource/en/application_note/an5185-st-firmware-upgrade-services-for-stm32wb-series-stmicroelectronics.pdf

.. _Flipper Zero documentation:
   https://docs.flipper.net/zero

.. _Flipper Zero firmware:
   https://github.com/flipperdevices/flipperzero-firmware

.. _STM32CubeWB:
   https://github.com/STMicroelectronics/STM32CubeWB

.. _STM32WB55RG:
   https://www.st.com/en/microcontrollers-microprocessors/stm32wb55rg.html
