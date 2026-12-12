.. zephyr:board:: gd32h75ey_eval

Overview
********

The GD32H75EY-EVAL board is a hardware platform for prototyping with the
GigaDevice GD32H75EYMJ6 Cortex-M7 MCU.

The GD32H75EYMJ6 features a single-core ARM Cortex-M7 MCU which can run up
to 600 MHz, with 3840 KiB of Flash, 1024 KiB of SRAM and 116 GPIOs in a
BGA240 package.

.. image:: img/gd32h75ey_eval.webp
   :align: center
   :alt: gd32h75ey_eval

Hardware
********

- GD32H75EYMJ6 MCU
- GD-Link on board programmer
- Reset, Boot, Wakeup, Tamper and User keys
- 3 User LEDs (LED3 on PC3, LED4 on PC4, LED5 on PC5)
- ADC and DAC
- CAN
- ETHC
- HPDF
- I2S
- I2C
- SPI
- TIMER
- OSPI
- USB
- USART to USB interface

For more information about the GD32H7 SoC and the GD32H75EY-EVAL board:

- `GigaDevice Cortex-M7 High Performance SoC Website`_

Supported Features
==================

.. zephyr:board-supported-hw::

Clock Configuration
===================

The 25 MHz HXTAL feeds PLL0, which generates a 600 MHz system clock (CK_SYS).
The AHB prescaler is 2 (HCLK 300 MHz), the APB1, APB3 and APB4 prescalers are 2
(150 MHz) and the APB2 prescaler is 1 (300 MHz).

CKOUT0 is routed to PA8 and outputs PLL0P divided by 12.

Serial Port
===========

The GD32H75EY-EVAL board has one serial communication port connected to the
USART to USB interface. The default port is USART2 with TX connected at PB10 and
RX at PB11. The default baud rate is 115200 bit/s.

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

``west flash`` and ``west debug`` use J-Link by default with the GD32H75EYM
device. Connect a J-Link probe to the JTAG/SWD header of the board.

The onboard GD-Link can be used through pyOCD as an alternative runner. The
GD32H73x_75x DFP pack is not included in the GigaDevice HAL module. Download
it from the GD32 MCU website (https://www.gd32mcu.com) and copy it to
:file:`modules/hal/gigadevice/gd32h73x_75x/support/`, which is where the board
runner configuration looks for it. Then install pyOCD and select the runner
explicitly:

.. code-block:: console

   west flash --runner pyocd
   west debug --runner pyocd

Build the Zephyr kernel and the :zephyr:code-sample:`hello_world` sample
application:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: gd32h75ey_eval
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
   :board: gd32h75ey_eval
   :goals: flash
   :compact:

You should see "Hello World! gd32h75ey_eval" in your terminal.

To debug an image:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: gd32h75ey_eval
   :goals: debug
   :compact:

.. _GigaDevice Cortex-M7 High Performance SoC Website:
   https://www.gigadevice.com.cn/product/mcu/high-performance-mcus/gd32h7xx-series
