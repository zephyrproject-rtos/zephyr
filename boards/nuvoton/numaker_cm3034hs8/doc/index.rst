.. zephyr:board:: numaker_cm3034hs8

Overview
********

The NuMaker-CM3034HS8 is a development board from Nuvoton based on the
CM3034HS8AE microcontroller with an Arm Cortex-M33 core.

Hardware
********

- Arm Cortex-M33 processor running at 180 MHz
- 512 KiB Flash memory
- 320 KiB SRAM
- UART, SPI, QSPI and I2C interfaces
- GPIO, ADC and PWM peripherals
- CAN FD controller
- Peripheral DMA controller
- Timers and real-time clock
- Watchdog and window watchdog timers
- USB 2.0 High-Speed device controller

Supported Features
==================

.. zephyr:board-supported-hw::

This initial port supports the UART console and GPIO. Additional peripheral
support will be introduced separately.

Connections and IOs
===================

The default board configuration uses the following pins:

.. list-table::
   :header-rows: 1

   * - Function
     - Pin
   * - UART0 RX
     - PB12
   * - UART0 TX
     - PB13
   * - User LED (active low)
     - PC14

UART0 is used as the default console at 115200 baud,
8 data bits, no parity and one stop bit.

Programming and Debugging
*************************

Building
========

The following example builds the
:zephyr:code-sample:`hello_world` application.

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: numaker_cm3034hs8
   :goals: build

Flashing
========

The application binary is available at
:file:`build/zephyr/zephyr.bin`.

Use the Nuvoton NuMicro ICP Programming Tool with the Nu-Link
programmer to program the application binary into APROM.

After programming, reset the board and open a serial terminal
at 115200 baud to view the application output.

Automatic flashing and debugging through west runners are
not currently configured for this board.

References
**********

- `Nuvoton website <https://www.nuvoton.com/>`_
- `Nuvoton CM3031H-CM3031G BSP
  <https://github.com/OpenNuvoton/CM3031H-CM3031G-BSP>`_
