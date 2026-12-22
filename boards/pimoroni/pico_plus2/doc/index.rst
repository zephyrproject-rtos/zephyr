.. zephyr:board:: pico_plus2

Overview
********

The `Pimoroni Pico Plus 2`_ is a compact and versatile board featuring the Raspberry Pi RP2350B SoC.
It includes USB Type-C, Qwiic/STEMMA QT connectors, SP/CE connectors, a debug connector,
a reset button, and a BOOT button.

The `Pimoroni Pico Plus 2 W`_ also has a Raspberry Pi Radio Module 2 (Infineon CYW43439) for Wi-Fi.
It is the ``w`` variant of the board: ``pico_plus2/rp2350b/m33_0/w`` for the Cortex-M33 cores and
``pico_plus2/rp2350b/hazard3_0/w`` for the Hazard3 cores. Its LED is connected to pin 0 of the radio
module (``&cyw43_gpio 0``) and works only when Wi-Fi is enabled, so the variant has no ``led0`` alias
and does not support :zephyr:code-sample:`blinky`.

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

On the Hazard3 cores, atomic instructions work only in the SRAM. An atomic operation on the PSRAM, such
as :c:func:`atomic_inc`, causes a Store/AMO access fault, so keep atomic variables in the SRAM.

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

Wi-Fi
=====

The CYW43439 of the Pico Plus 2 W needs firmware blobs. Fetch them once per workspace, before you
build an application that uses Wi-Fi:

.. code-block:: console

   west blobs fetch hal_infineon

.. zephyr-app-commands::
   :zephyr-app: samples/net/wifi/shell
   :board: pico_plus2/rp2350b/m33_0/w
   :goals: build flash
   :flash-args: --openocd /usr/local/bin/openocd

.. target-notes::

.. _Pimoroni Pico Plus 2:
  https://shop.pimoroni.com/products/pimoroni-pico-plus-2

.. _Pimoroni Pico Plus 2 W:
  https://shop.pimoroni.com/products/pimoroni-pico-plus-2-w

.. _Raspberry Pi Debug Probe:
   https://www.raspberrypi.com/documentation/microcontrollers/debug-probe.html
