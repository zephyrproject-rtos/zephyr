.. _weact_st7735r_160x80:

WeAct Studio ST7735R 160x80 TFT LCD
###################################

Overview
********

This shield provides support for the ST7735R-based 160x80 TFT LCD
(RGB565 over 3-wire SPI) found on the WeAct Studio MiniSTM32H7xx core
boards. More information about the display controller can be found in
the `ST7735R datasheet`_.

Pin Assignments
===============

The display is connected to the WeAct Studio MiniSTM32H750 board via
the following pins:

+--------------+-----------+--------------------------------+
| Function     | Board Pin | Description                    |
+==============+===========+================================+
| SPI SCK      | PE12      | Serial Clock (SPI4)            |
+--------------+-----------+--------------------------------+
| SPI MOSI     | PE14      | Serial Data Input (SPI4)       |
+--------------+-----------+--------------------------------+
| SPI CS       | PE11      | Chip Select (active low)       |
+--------------+-----------+--------------------------------+
| DC           | PE13      | Data/Command select            |
+--------------+-----------+--------------------------------+
| Backlight    | PE10      | Backlight enable (active low)  |
+--------------+-----------+--------------------------------+

The backlight is enabled at boot through a GPIO hog.

Requirements
************

This shield can only be used with boards that provide a shield overlay
for it. Currently the following boards are supported:

- :zephyr:board:`mini_stm32h750`

Programming
***********

Set ``--shield weact_st7735r_160x80`` when you invoke ``west build``.
For example:

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/display
   :board: mini_stm32h750
   :shield: weact_st7735r_160x80
   :goals: build

References
**********

.. target-notes::

.. _ST7735R datasheet:
   https://www.crystalfontz.com/controllers/Sitronix/ST7735R/319/
