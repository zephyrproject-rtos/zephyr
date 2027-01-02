.. zephyr:board:: pico_plus2

Overview
********

The `Pimoroni Pico Plus 2`_ is a compact and versatile board featuring the Raspberry Pi RP2350B SoC.
It includes USB Type-C, Qwiic/STEMMA QT connectors, SP/CE connectors, a debug connector,
a reset button, and a BOOT button.

Hardware
********

- Dual Cortex-M33 or Hazard3 processors at up to 150MHz
- 520KB of SRAM, and 4MB of on-board flash memory
- 16MB of on-board QSPI flash (supports XiP)
- 8MB of PSRAM
- USB 1.1 with device and host support
- Low-power sleep and dormant modes
- Drag-and-drop programming using mass storage over USB
- 48 multi-function GPIO pins including 8 that can be used for ADC
- 2 SPI, 2 I2C, 2 UART, 3 12-bit 500ksps Analogue to Digital - Converter (ADC), 24 controllable PWM channels
- 2 Timer with 4 alarms, 1 AON Timer
- Temperature sensor
- 3 Programmable IO (PIO) blocks, 12 state machines total for custom peripheral support
- USB-C connector for power, programming, and data transfer
- Qwiic/STEMMA QT(Qw/ST) connector
- SP/CE connector
- 3-pin debug connector, this can use with `Raspberry Pi Debug Probe`_.
- Reset button and BOOT button (BOOT button also usable as a user switch)

Supported Features
==================

.. zephyr:board-supported-hw::

You can use peripherals that are made by using the PIO.
See :ref:`rpi_pico_pio_based_features`

PSRAM
=====

The PSRAM is mapped at address ``0x11000000`` when :kconfig:option:`CONFIG_MEMC` is enabled. With
:kconfig:option:`CONFIG_SHARED_MULTI_HEAP`, applications can allocate from it with
:c:func:`shared_multi_heap_alloc` and the :c:enumerator:`SMH_REG_ATTR_EXTERNAL` attribute.

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

The overall explanation regarding flashing and debugging is the same as or :zephyr:board:`rpi_pico`.
See :ref:`rpi_pico_programming_and_debugging` in :zephyr:board:`rpi_pico` documentation. N.b. OpenOCD support requires using Raspberry Pi's forked version of OpenOCD.

Below is an example of building and flashing the :zephyr:code-sample:`blinky` application.

.. zephyr-app-commands::
   :zephyr-app: samples/basic/blinky
   :board: pico_plus2/rp2350b/m33_0
   :goals: build flash
   :flash-args: --openocd /usr/local/bin/openocd

Using MCUboot
=============

The ``pico_plus2/rp2350b/m33_0/mcuboot`` and ``pico_plus2/rp2350b/hazard3_0/mcuboot``
board targets divide the flash for use with :ref:`MCUboot <mcuboot>`:

+---------------+------------+----------+
| Partition     | Offset     | Size     |
+===============+============+==========+
| MCUboot       | 0x000000   | 64 KB    |
+---------------+------------+----------+
| Image slot 0  | 0x010000   | 2 MB     |
+---------------+------------+----------+
| Image slot 1  | 0x210000   | 2 MB     |
+---------------+------------+----------+
| Storage       | 0x410000   | 11.94 MB |
+---------------+------------+----------+

Use :ref:`sysbuild` to build and flash the bootloader and a signed application
together:

.. zephyr-app-commands::
   :zephyr-app: samples/basic/blinky
   :board: pico_plus2/rp2350b/m33_0/mcuboot
   :west-args: --sysbuild
   :gen-args: -DSB_CONFIG_BOOTLOADER_MCUBOOT=y
   :goals: build flash
   :flash-args: --openocd /usr/local/bin/openocd

.. note::

   Do not use the ``uf2`` runner with these board targets. The UF2 file of the
   application is made from the unsigned image, which MCUboot does not boot.

.. target-notes::

.. _Pimoroni Pico Plus 2:
  https://shop.pimoroni.com/products/pimoroni-pico-plus-2

.. _Raspberry Pi Debug Probe:
   https://www.raspberrypi.com/documentation/microcontrollers/debug-probe.html
