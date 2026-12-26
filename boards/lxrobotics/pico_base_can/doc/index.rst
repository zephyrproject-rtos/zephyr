.. zephyr:board:: pico_base_can

Overview
********

The `LXRobotics PicoBase/CAN`_ board is based on the RP2040 microcontroller from Raspberry Pi Ltd.
The board has a CAN bus controller and an I2C connector for easy sensor usage.
It has a micro USB connector.

.. image:: img/CyphalPicoBase-CAN_rendering.png
   :align: center
   :alt: CyphalPicoBase/CAN (front)

.. image:: img/CyphalPicoBase-CAN_rendering_back.png
   :align: center
   :alt: CyphalPicoBase/CAN (bottom)


Hardware
********

- Microcontroller Raspberry Pi RP2040, with a max frequency of 200 MHz
- Dual ARM Cortex M0+ cores
- 264 kByte SRAM
- 2 Mbyte QSPI flash
- 64 kBit 24LC64 EEPROM for persistent storage of config
- 1 NeoPixel connector
- 4 Digital Input Pins
- 2 Digital Output Pins
- 2 Analog Input Pins
- 1 Battery Voltage Sensing
- I2C
- UART
- Micro USB connector
- Reset and boot buttons
- QWIIC I2C connector
- CAN bus controller MCP2515
- CAN bus transceiver SN65HVD232
- 2 CAN Ports


Default Zephyr Peripheral Mapping
=================================

+------------+--------+-----------------+
| Label      | Pin    | Default pin mux |
+============+========+=================+
| NEOPIXEL   | GPIO12 |                 |
+-------+--------+----------------------+


Main header (sorted according to schematic pin numbering):

+-------+-----------+-----------------+-------------------+
| Label | Pin       | Default pin mux | Also in connector |
+=======+===========+=================+===================+
| 1     | GPIO0     | UART0_TX        |   UART connector  |
+-------+-----------+-----------------+-------------------+
| 2     | GPIO1     | UART0_RX        |   UART connector  |
+-------+-----------+-----------------+-------------------+
| 3     | GND       | GND             |                   |
+-------+-----------+-----------------+-------------------+
| 4     | GPIO2     |                 |                   |
+-------+-----------+-----------------+-------------------+
| 5     | GPIO3     |                 |                   |
+-------+-----------+-----------------+-------------------+
| 6     | GPIO4     | I2C0 SDA        | I2C connector     |
+-------+-----------+-----------------+-------------------+
| 7     | GPIO5     | I2C0 SCL        | I2C connector     |
+-------+-----------+-----------------+-------------------+
| 8     | GND       | GND             |                   |
+-------+-----------+-----------------+-------------------+
| 9     | GPIO6     | DINPUT0         |                   |
+-------+-----------+-----------------+-------------------+
| 10    | GPIO7     | DINPUT1         |                   |
+-------+-----------+-----------------+-------------------+
| 11    | GPIO8     | DINPUT2         |                   |
+-------+-----------+-----------------+-------------------+
| 12    | GPIO9     | DINPUT3         |                   |
+-------+-----------+-----------------+-------------------+
| 13    | GND       | GND             |                   |
+-------+-----------+-----------------+-------------------+
| 14    | GPIO10    | DOUT0           |                   |
+-------+-----------+-----------------+-------------------+
| 15    | GPIO11    | DOUT1           |                   |
+-------+-----------+-----------------+-------------------+
| 16    | GPIO12    | RESERVED        | NEOPIXEL          |
+-------+-----------+-----------------+-------------------+
| 17    | GPIO13    | RESERVED        | Radiation Detect  |
+-------+-----------+-----------------+-------------------+
| 18    | GND       | GND             |                   |
+-------+-----------+-----------------+-------------------+
| 19    | GPIO14    | SERVO0          | servo 0           |
+-------+-----------+-----------------+-------------------+
| 20    | GPIO15    | SERVO1          | servo 1           |
+-------+-----------+-----------------+-------------------+
| 21    | GPIO16    | SPI_MISO        | SPI for MCP2515   |
+-------+-----------+-----------------+-------------------+
| 22    | GPIO17    | MCP2515_CS      | SPI for MCP2515   |
+-------+-----------+-----------------+-------------------+
| 23    | GND       | GND             |                   |
+-------+-----------+-----------------+-------------------+
| 24    | GPIO18    | SPI_CLK         | SPI for MCP2515   |
+-------+-----------+-----------------+-------------------+
| 25    | GPIO19    | SPI_MOSI        | SPI for MCP2515   |
+-------+-----------+-----------------+-------------------+
| 26    | GPIO20    | MCP2515_INT     | SPI for MCP2515   |
+-------+-----------+-----------------+-------------------+
| 27    | GPIO21    | STATUS_LED2     | internal status   |
+-------+-----------+-----------------+-------------------+
| 28    | GND       | GND             |                   |
+-------+-----------+-----------------+-------------------+
| 29    | GPIO22    | STATUS_LED3     | internal status   |
+-------+-----------+-----------------+-------------------+
| 30    | RUN       | RESET           | Reset for Board   |
+-------+-----------+-----------------+-------------------+
| 31    | GPIO26    | INPUT_VOLTAGE   | measure vin       |
+-------+-----------+-----------------+-------------------+
| 32    | GPIO27    | ANALOG_IN0      | analog input      |
+-------+-----------+-----------------+-------------------+
| 33    | GND       | GND             |                   |
+-------+-----------+-----------------+-------------------+
| 34    | GPIO28    | ANALOG_IN1      |                   |
+-------+-----------+-----------------+-------------------+
| 35    | ADC_VREF  |                 |                   |
+-------+-----------+-----------------+-------------------+
| 36    | 3V3(OUT)  | 3V3-rail        | supply voltage    |
+-------+-----------+-----------------+-------------------+
| 37    | 3V3_EN    |                 |                   |
+-------+-----------+-----------------+-------------------+
| 38    | GND       | GND             |                   |
+-------+-----------+-----------------+-------------------+
| 39    | VSYS      |                 |                   |
+-------+-----------+-----------------+-------------------+
| 40    | VBUS      | 5V-rail         | supply voltage    |
+-------+-----------+-----------------+-------------------+

QWIIC connector (pins also available in the main header):

+-------+--------+-----------------+
| Label | Pin    | Default pin mux |
+=======+========+=================+
| SCL   | GPIO5  | I2C0 SCL        |
+-------+--------+-----------------+
| SDA   | GPIO4  | I2C0 SDA        |
+-------+--------+-----------------+
| 3V3   |        |                 |
+-------+--------+-----------------+
| GND   |        |                 |
+-------+--------+-----------------+


UART connector (pins also available in the main header):

+-------+--------+-----------------+
| Label | Pin    | Default pin mux |
+=======+========+=================+
| RX    | GPIO1  | UART0 RX        |
+-------+--------+-----------------+
| TX    | GPIO0  | UART0 TX        |
+-------+--------+-----------------+
| 3V3   |        |                 |
+-------+--------+-----------------+
| GND   |        |                 |
+-------+--------+-----------------+


SPI (internal):

+-------+--------+-----------------+
| Label | Pin    | Default pin mux |
+=======+========+=================+
| MISO  | GPIO16 | SPI0 MISO       |
+-------+--------+-----------------+
| SCK   | GPIO18 | SPI0 SCK        |
+-------+--------+-----------------+
| CS    | GPIO17 | SPI0 CS         |
+-------+--------+-----------------+
| GND   |        |                 |
+-------+--------+-----------------+
| MOSI  | GPIO19 | SPI0 MOSI       |
+-------+--------+-----------------+
| 3V3   |        |                 |
+-------+--------+-----------------+

The CAN controller is also connected to the SPI0 pins SCK, MOSI and MISO (see above).


Servo connector (0.1-inch pin header, standard RC servos can be directly plugged into it):

+--------+--------+-----------------+
| Label  | Pin    | Default pin mux |
+========+========+=================+
| SERVO0 | GPIO14 |                 |
+--------+--------+-----------------+
| SERVO1 | GPIO15 |                 |
+--------+--------+-----------------+
| +5V    |        |                 |
+--------+--------+-----------------+
| +5V    |        |                 |
+--------+--------+-----------------+
| GND    |        |                 |
+--------+--------+-----------------+
| GND    |        |                 |
+--------+--------+-----------------+

See also `pinout`_.


Supported Features
==================

.. zephyr:board-supported-hw::


Programming and Debugging
*************************

.. zephyr:board-supported-runners::

By default programming is done via the USB connector. Press and hold the BOOT button, and then
press the RST button, and the device will appear as a USB mass storage unit.
Building your application will result in a :file:`build/zephyr/zephyr.uf2` file.
Drag and drop the file to the USB mass storage unit, and the board will be reprogrammed.

It is also possible to program and debug the board via the SWDIO and SWCLK pins.
Then a separate programming hardware tool is required, and for example the :command:`openocd`
software is used. Typically the ``OPENOCD`` and ``OPENOCD_DEFAULT_PATH`` values should be set
when building, and the ``--runner openocd`` argument should be used when flashing.
For more details on programming RP2040-based boards, see :ref:`rpi_pico_programming_and_debugging`.


Flashing
========

To run the :zephyr:code-sample:`blinky` sample:

.. zephyr-app-commands::
   :zephyr-app: samples/basic/blinky/
   :board: pico_base_can
   :goals: build flash

Try also the :zephyr:code-sample:`hello_world`, :zephyr:code-sample:`adc_dt`
and :zephyr:code-sample:`can-counter` samples.

The use of the Grove/Qwiic/Stemma QT I2C connector is demonstrated using the
:zephyr:code-sample:`light_sensor_polling` sample and a separate shield:

.. zephyr-app-commands::
   :zephyr-app: samples/sensor/light_polling
   :board: pico_base_can
   :shield: adafruit_veml7700
   :goals: build flash


References
**********

.. target-notes::

.. _LXRobotics PicoBase/CAN:
   https://cyphal.store/products/lxrobotics-cyphalpicobase-can
.. _pinout:
   https://github.com/generationmake/CyphalPicoBase-CAN
