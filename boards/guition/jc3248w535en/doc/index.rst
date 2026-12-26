.. zephyr:board:: jc3248w535en

Overview
********

The Guition JC3248W535EN is a self-contained development board built around
the ESP32-S3-WROOM-1-N16R8 module. The module provides a dual-core Xtensa LX7
SoC with Wi-Fi and Bluetooth LE, 16 MB of flash and 8 MB of octal PSRAM.

The board's main feature is a 3.5" 320x480 QSPI display panel driven by an
AXS15231B controller with a PWM-controlled backlight. The panel's integrated
capacitive touch controller is attached to the same I2C bus and is polled by
the :dtcompatible:`axs,axs15231b-touch` driver; the panel exposes no interrupt
or reset line for touch. A microSD card slot and a USB Serial/JTAG port for the
console, flashing and debugging complete the board.

Key Features
************

- ESP32-S3-WROOM-1-N16R8 module (dual-core Xtensa LX7, 8 MB octal PSRAM,
  16 MB flash, Wi-Fi and Bluetooth LE)
- 3.5" 320x480 QSPI display, AXS15231B controller
  (:dtcompatible:`axs,axs15231b`), RGB565
- Capacitive touch panel (AXS15231B touch controller, I2C address ``0x3b``,
  polled, single point)
- PWM backlight on LEDC channel 0
- microSD card slot (SPI mode)
- USB Serial/JTAG (console, flashing and debugging)
- UART, I2C, SPI, GPIO, PWM, watchdog, entropy source and GDMA

Hardware
********

The board is powered and programmed through its USB connector. The same USB
port exposes the ESP32-S3 USB Serial/JTAG controller, which is used as the
Zephyr console and shell and as the built-in JTAG interface for OpenOCD.

.. include:: ../../../espressif/common/soc-esp32s3-features.rst
   :start-after: espressif-soc-esp32s3-features

Supported Features
==================

.. zephyr:board-supported-hw::

Pin Mapping
===========

The board exposes the ESP32-S3 GPIOs through the module and the on-board
peripherals. The default Zephyr peripheral mapping is:

- UART0 TX/RX : GPIO43 / GPIO44
- I2C0 SDA/SCL : GPIO4 / GPIO8 (fast mode, clock stretching bounded to 5 ms)
- QSPI display (SPI3) SCLK/D0/D1/D2/D3 : GPIO47 / GPIO21 / GPIO48 / GPIO40 / GPIO39
- QSPI display chip select : GPIO45 (driven as a GPIO chip select)
- Backlight PWM (LEDC channel 0) : GPIO1
- microSD (SPI2) CLK/MOSI/MISO/CS : GPIO12 / GPIO11 / GPIO13 / GPIO10
- USB Serial/JTAG : GPIO19 / GPIO20 (internal to the SoC)

The display uses SPI3 in half-duplex quad mode at 40 MHz with GDMA. SPI2 is
reserved for the microSD socket and is clocked at 20 MHz. SPI3 is used instead
of SPI2 for the panel because the octal PSRAM occupies the SPI2 pin group.

Display and Touch
=================

The AXS15231B panel is a QSPI device with no row-address window: the driver
opens a column-address (CASET) window and writes RGB565 pixel data with the
high byte first. The panel chip select is driven as a GPIO so that the 32-bit
command word and the payload share one chip-select window, matching the
ESP-IDF reference driver.

Touch is handled by the touch controller embedded in the panel. It is polled
over I2C0 at address ``0x3b`` and reports a single touch point. Because there
is no interrupt or reset line, the driver polls at a configurable interval
(``poll-period-ms``, 50 ms by default). The touch and display are linked
through the ``display`` property of the touch node.

microSD
=======

The on-board microSD socket is wired to SPI2 in SPI mode. It has no card-detect
or power-switch pin, so the card must be inserted before the filesystem is
mounted. The card is exposed as a disk device named ``SD``.

System Clock
============

The board relies on the ESP32-S3 SoC clock defaults; the CPU can run at up to
240 MHz. The SoC is clocked from the module's crystal oscillator and the
internal PLLs. The SoC's default power-on configuration is used because the
board devicetree does not override the clock controller settings.

Serial Port (USB Serial/JTAG)
=============================

The Zephyr console and shell are assigned to the ESP32-S3 USB Serial/JTAG
controller (``zephyr,console`` and ``zephyr,shell-uart`` both point to
``usb_serial``). Default communication settings are 115200 8N1.

UART0 is also enabled at 115200 baud on GPIO43 (TX) and GPIO44 (RX) for
applications that need a physical UART.

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

.. include:: ../../../espressif/common/building-flashing.rst
   :start-after: espressif-building-flashing

Flashing
========

The default flasher is the ``esp32`` runner, which talks to the ESP32-S3 USB
Serial/JTAG controller with esptool. Build and flash the
:zephyr:code-sample:`hello_world` application as usual:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: jc3248w535en
   :goals: build flash

To open the USB Serial/JTAG console, run ``west espressif monitor`` from the
application build directory. It reads the console settings from the build
configuration and attaches to the board's serial port:

.. code-block:: console

   $ cd build
   $ west espressif monitor

Run it from the build directory (the one containing ``zephyr/runners.yaml``),
otherwise it fails with ``could not find build configuration``.

Debugging
=========

The board is debugged over the built-in USB JTAG interface using OpenOCD. The
provided ``support/openocd.cfg`` selects the ESP USB JTAG interface and the
ESP32-S3 target and enables Zephyr RTOS thread awareness. It is configured for
a single-core (PROCPU) application and sets the application image offset to
``0x0`` for both attach and reset.

.. include:: ../../../espressif/common/openocd-debugging.rst
   :start-after: espressif-openocd-debugging

Testing the Display and Touch
*****************************

The generic display sample can be used to verify the panel:

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/display
   :board: jc3248w535en
   :goals: build flash

The touch controller can be exercised with the touch events sample, which
draws on the :ref:`display <display_api>` using the reported touch coordinates:

.. zephyr-app-commands::
   :zephyr-app: samples/subsys/input/draw_touch_events
   :board: jc3248w535en
   :goals: build flash

Testing the microSD Card
************************

The filesystem sample can be used to mount and access a card inserted in the
microSD slot:

.. zephyr-app-commands::
   :zephyr-app: samples/subsys/fs/fs_sample
   :board: jc3248w535en
   :goals: build flash

The shell over USB Serial/JTAG can be tested with:

.. zephyr-app-commands::
   :zephyr-app: samples/subsys/shell/shell_module
   :board: jc3248w535en
   :goals: build flash

References
**********

.. target-notes::

- `ESP32-S3 product page`_
- `ESP32-S3 Technical Reference Manual`_
- `AXS15231B display controller`_

.. _ESP32-S3 product page:
   https://www.espressif.com/en/products/socs/esp32-s3

.. _ESP32-S3 Technical Reference Manual:
   https://www.espressif.com/sites/default/files/documentation/esp32-s3_technical_reference_manual_en.pdf

.. _AXS15231B display controller:
   https://www.axsemi.com/
