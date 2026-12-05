.. zephyr:board:: gd32f303r_start

Overview
********

The GD32F303R-START board is a hardware platform for prototyping with the
GigaDevice GD32F303RGT6 Cortex-M4F MCU.

The Zephyr board configuration enables the GD32F303RGT6 SoC, UART4 console,
GPIO, LEDs, and user key. The system clock is configured by the GigaDevice
HAL ``SystemInit()`` using an 8 MHz HXTAL and the on-chip PLL to generate a
120 MHz system clock.

Hardware
********

The following hardware is described by the current Zephyr board files:

- GD32F303RGT6 MCU in LQFP64 package, 1 MiB flash and 96 KiB SRAM
- 8 MHz HXTAL with PLL, 120 MHz system clock
- LED1 to LED4 connected to PA7, PA8, PA9 and PA10
- USER key on PA0
- UART4 console with TX on PC12 and RX on PD2

For more information about the GD32F303 SoC and GD32F303R-START board, refer
to the GigaDevice website and the GD32F30x datasheet and user manual.

Supported Features
==================

.. zephyr:board-supported-hw::

Clock Configuration
===================

The 8 MHz HXTAL feeds the PLL, which generates a 120 MHz system clock. The
clock tree is configured by the GigaDevice HAL ``SystemInit()`` during early
SoC initialization.

Default Zephyr Peripheral Mapping
=================================

- LED1 to LED4: PA7, PA8, PA9, PA10 (aliases ``led0`` to ``led3``)
- USER key: PA0 (alias ``sw0``)
- UART4 TX/RX: PC12/PD2

Serial Port
===========

The default serial console is UART4. The board pin control configuration
connects UART4 TX to PC12 and UART4 RX to PD2. The default baud rate is
115200 bit/s.

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

``west flash`` and ``west debug`` use J-Link by default with the GD32F303RG
device. Connect a J-Link probe to the SWD header of the board.

pyOCD can be used as an alternative runner. The GD32F303 DFP pack is not
included in the GigaDevice HAL module. Download
``GigaDevice.GD32F30x_DFP.2.6.0.pack`` from the GD32 MCU website
(https://www.gd32mcu.com) and copy it to
:file:`modules/hal/gigadevice/gd32f30x/support/`, which is where the board
runner configuration looks for it. Then install pyOCD, connect a CMSIS-DAP
probe, and select the runner explicitly:

.. code-block:: console

   west flash --runner pyocd
   west debug --runner pyocd

Build the Zephyr kernel and the :zephyr:code-sample:`hello_world` sample
application:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: gd32f303r_start
   :goals: build
   :compact:

Run your favorite terminal program to listen for output. On Linux the terminal
should be something like ``/dev/ttyUSB0``. For example:

.. code-block:: console

   minicom -D /dev/ttyUSB0 -o

The -o option tells minicom not to send the modem initialization string.
Connection should be configured as follows:

- Speed: 115200
- Data: 8 bits
- Parity: None
- Stop bits: 1

To flash an image:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: gd32f303r_start
   :goals: flash
   :compact:

You should see "Hello World! gd32f303r_start" in your terminal.

To debug an image:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: gd32f303r_start
   :goals: debug
   :compact:
