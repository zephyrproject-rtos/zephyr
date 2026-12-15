.. zephyr:board:: omnimo_nrf52840

Overview
********

The Omnimo nRF52840 is a compact (68 x 25.4 mm) development board built
around the Nordic Semiconductor nRF52840 multiprotocol SoC, designed and produced by `eAFAQ`_ and sold on
`Crowd Supply`_ , `Elecrow`_ and `Powertech`_. It combines four expansion systems on one board: an
Adafruit-Feather-compatible GPIO header, a mikroBUS socket, a Pmod
socket and a Qwiic/Stemma QT connector, making it easy to prototype
with Feather-compatible sensors, click boards, Pmod modules and I2C sensors. It is ideal for projects centered around mobile 
applications and a wide range of electronic and IoT projects. 

.. figure:: img/omnimo_nrf52840.jpg
     :width: 500px
     :align: center
     :alt: Omnimo nRF52840

     Omnimo nRF52840 (Credit: eAFAQ)

Hardware
********

- nRF52840 SoC on a Raytac MDBT50Q-1MV2 module: ARM Cortex-M4F @ 64 MHz,
  1 MB flash, 256 KB RAM
- 2.4 GHz multiprotocol radio: Bluetooth LE, Bluetooth Mesh, Thread,
  Zigbee, ANT, NFC-A, and 2.4 GHz proprietary protocols
- 32.768 kHz crystal (LFXO)
- 2 MB QSPI flash (GigaDevice GD25Q16E) for code/data storage
- Native USB 2.0 full-speed device through a USB Type-C connector
- 2 user LEDs (LED1 red = P1.10, LED2 blue = P1.15, both active high)
- 1 WS2812 (NeoPixel) RGB LED on P0.16, powered from VOUT
- 2 user buttons (BTN1 = P1.02, BTN2 = P1.07, active low) and a side
  RESET button
- Side ON/OFF power switch, Li-Po battery connector (3.7-4.2 V) with
  on-board charging (MCP73831) and battery voltage monitoring
  (VBAT/2 on P0.29, SAADC AIN5)
- Switchable 3.3 V output (VOUT, up to 600 mA) controlled by VOUT_EN on
  P1.04, feeding the mikroBUS socket, the Pmod socket and the NeoPixel
- mikroBUS socket (AN, RST, CS, SCK, MISO, MOSI, PWM, INT, RX, TX,
  SDA, SCL)
- Pmod socket (8 GPIOs, also usable as a type 2A SPI port)
- Qwiic/Stemma QT I2C connector (separate I2C bus)
- 26 GPIOs on an Adafruit-Feather-compatible header
- 2x5, 1.27 mm SWD debug header (SWDIO, SWCLK, SWO, RESET)
- NFC antenna pins on P0.09 (NFC1) / P0.10 (NFC2)
- USB VID/PID: ``0x1209:0xCECE`` (pid.codes registered)
- Omnimo hardware repository `(schematics, pinout)`_

.. figure:: img/omnimo_nrf52840_pinout.jpg
     :width: 700px
     :align: center
     :alt: Omnimo nRF52840 pinout

     Official Omnimo nRF52840 pinout (Credit: eAFAQ)



Supported Features
==================

.. zephyr:board-supported-hw::

Connections and IOs
===================

On-board peripherals
--------------------

* LED1 (red)         = P1.10, active high
* LED2 (blue)        = P1.15, active high
* Adressable LED (NeoPixel) = P0.16 (WS2812B-2020, GRB, single LED, powered from VOUT)
* BTN1               = P1.02, active low (internal pull-up)
* BTN2               = P1.07, active low (internal pull-up)
* RESET              = P0.18
* VBAT monitor       = P0.29 (AIN5, VBAT/2, R14 = R15 = 100k)
* VOUT_EN            = P1.04 

Feather header
--------------

* TX = P0.25, RX = P0.24 (uart0, default console)
* SDA = P0.12, SCL = P0.11 (i2c0, shared with mikroBUS)
* SCK = P0.14, MOSI = P0.13, MISO = P0.15 (spi1, shares the SPIM1
  instance with the Qwiic bus)


mikroBUS socket
---------------

* AN = P0.31, RST = P0.13, CS = P0.15, SCK = P0.24, MISO = P0.25,
  MOSI = P1.09 (spi2)
* PWM = P0.27 (pwm0), INT = P0.26
* RX = P0.07, TX = P1.08 (uart1)
* SDA = P0.12, SCL = P0.11


Pmod socket
-----------

* PMOD1 = P0.28, PMOD2 = P0.30, PMOD3 = P0.05, PMOD4 = P0.04
* PMOD5 = P1.11, PMOD6 = P1.01, PMOD7 = P1.03, PMOD8 = P1.05

Qwiic/Stemma QT connector
-------------------------

* SDA = P0.08, SCL = P0.06 (i2c1)


Programming and Debugging
*************************

.. zephyr:board-supported-runners::

The Omnimo nRF52840 does not include an on-board debug probe. There
are three ways to program it:

1. **SWD header (recommended for development)**: connect an external
   debug probe (SEGGER J-Link, or any CMSIS-DAP probe with pyOCD) to
   the 2x5, 1.27 mm SWD header (SWDIO, SWCLK, GND, VDD, SWO, RESET).
   Then build and flash as usual:

   .. code-block:: console

      west build -b omnimo_nrf52840/nrf52840 samples/basic/blinky
      west flash

   Debugging is available with ``west debug``.

2. **UF2 bootloader**: the board ships with the Adafruit-style
   nRF52 UF2 bootloader preloaded. Double-press the RESET button to
   mount the ``OMNIMO`` USB drive, then drag and drop a ``.uf2`` file.
   To produce a compatible image, build with the bootloader layout
   (S140 v6, application at 0x26000):

   .. code-block:: console

      west build -b omnimo_nrf52840/nrf52840 samples/basic/blinky -- \
        -DCONFIG_FLASH_LOAD_OFFSET=0x26000 \
        -DCONFIG_FLASH_LOAD_SIZE=0xC6000 \
        -DCONFIG_BUILD_OUTPUT_UF2=y \
        -DCONFIG_BUILD_OUTPUT_UF2_FAMILY_ID=0xADA52840


Testing
=======

Some sample tests that exercise the on-board hardware:

.. code-block:: console

   # Blinky on LED1
   west build -b omnimo_nrf52840/nrf52840 samples/basic/blinky

   # Buttons
   west build -b omnimo_nrf52840/nrf52840 samples/basic/button

   # NeoPixel
   west build -b omnimo_nrf52840/nrf52840 samples/drivers/led_ws2812

   # QSPI flash (littlefs or flash shell)
   west build -b omnimo_nrf52840/nrf52840 samples/drivers/flash_shell

Bluetooth, Thread and Zigbee applications run out of the box thanks to
the nRF52840 radio (``ieee802154`` enabled, ``zephyr,ieee802154``
chosen).



References
**********
.. target-notes::
.. _eAFAQ:
   https://eafaq.com/

.. _Crowd Supply:
   https://www.crowdsupply.com/eafaq/omnimo-nrf52840

.. _elecrow: 
   https://www.elecrow.com/omnimo-nrf52840.html

.. _Powertech:
   https://powertech-dz.org/product/sans-titre/

.. _`(schematics, pinout)`:
    https://github.com/eAFAQ/omnimo-nRF52840/tree/main



