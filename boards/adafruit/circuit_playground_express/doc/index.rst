.. zephyr:board:: adafruit_circuit_playground_express

Overview
********

The Adafruit Circuit Playground Express is a round ARM development board designed for learning and
prototyping. It has ten RGB NeoPixels, motion, temperature, light, and IR sensors, a speaker, and
a ring of alligator-clip friendly pads around its edge.

Hardware
********

- ATSAMD21G18A ARM Cortex-M0+ processor at 48 MHz
- 256 KiB flash memory and 32 KiB of RAM
- 2 MiB SPI flash
- Internal trimmed 8 MHz oscillator
- LIS3DH triple-axis accelerometer
- NTC thermistor temperature sensor
- ALS-PT19 ambient light sensor
- IR receiver and IR transmitter, also usable for IR proximity sensing
- PDM MEMS microphone
- Mini speaker with a class D amplifier
- Ten RGB NeoPixel LEDs
- Two push buttons and a slide switch
- Red LED
- 14 alligator-clip pads with 8 GPIO pins
- Native USB port
- JST-PH battery connector
- One reset button

Supported Features
==================

.. zephyr:board-supported-hw::

Connections and IOs
===================

The `Adafruit Circuit Playground Express Learn site`_ has detailed information about the board
including `pinouts`_ and the `schematic`_.

System Clock
============

The SAMD21 MCU is configured to use the 8 MHz internal oscillator with the on-chip PLL generating
the 48 MHz system clock.  The internal APB and GCLK unit are set up in the same way as the upstream
Arduino libraries.

Circuit Playground Pads
=======================

The eight GPIO pads are described by the ``circuit_playground_connector`` node
(:dtcompatible:`adafruit,circuit-playground-connector`), so shields and overlays can refer to them
by pad number. The ``circuit_playground_i2c``, ``circuit_playground_serial``,
``circuit_playground_adc``, and ``circuit_playground_dac`` labels point at the peripherals
available on the pads.

.. list-table::
   :header-rows: 1

   * - Pad
     - Pin
     - Functions

   * - A0
     - PA02
     - AIN0, DAC output (also drives the speaker amplifier)

   * - A1
     - PA05
     - AIN5

   * - A2
     - PA06
     - AIN6

   * - A3
     - PA07
     - AIN7

   * - A4
     - PB03
     - AIN11, I2C SCL (SERCOM5)

   * - A5
     - PB02
     - AIN10, I2C SDA (SERCOM5)

   * - A6
     - PB09
     - AIN3, UART RX (SERCOM4)

   * - A7
     - PB08
     - AIN2, UART TX (SERCOM4)

The remaining pads are ground, 3.3 V, and VOUT (USB or battery power).

Analog Inputs
=============

All ADC channels use VDDANA/2 as the reference with a 1/2 gain, giving a 0 to 3.3 V input range.
The pad channels and the A10 IR proximity channel are listed in ``zephyr,user`` for use with the
:zephyr:code-sample:`adc_dt` sample. The onboard sensors use the following internal channels:

.. list-table::
   :header-rows: 1

   * - Channel
     - Pin
     - Function

   * - A8 (AIN19)
     - PA11
     - Light sensor

   * - A9 (AIN17)
     - PA09
     - Temperature sensor

   * - A10 (AIN4)
     - PA04
     - IR proximity (IR receiver photodiode input)

USB Serial Port
===============

The USB CDC ACM serial port is used for console I/O. The SERCOM4 UART on pads A6 and A7 is enabled
at 115200 baud for application use.

I2C Ports
=========

SERCOM1 drives the internal I2C bus connected to the accelerometer. SERCOM5 drives the external I2C
bus on pads A4 and A5, and is available as ``zephyr_i2c``.

SPI Flash
=========

The 2 MiB SPI flash is connected to SERCOM3 and is described as a :dtcompatible:`jedec,spi-nor`
device. The whole chip is assigned to ``storage_partition`` for use by LittleFS, NVS, or other
storage subsystems. DMA is used for SPI transfers by default whenever SPI is enabled.

Sensors
=======

- The LIS3DH accelerometer is on the internal I2C bus at address 0x19 and is available as the
  ``accel0`` alias. Only its INT1 output is connected (PA13), and it is used for the any-motion
  (``SENSOR_TRIG_DELTA``) and tap (``SENSOR_TRIG_TAP``) triggers. To use them, enable a
  ``CONFIG_LIS2DH_TRIGGER_*`` mode and set ``SENSOR_ATTR_SLOPE_TH``. A data ready trigger is not
  available.
- The Murata NCP15XH103 thermistor is described as :dtcompatible:`murata,ncp15xh103` and is
  available as the ``ambient-temp0`` alias.
- The ALS-PT19 light sensor is described as :dtcompatible:`everlight,als-pt19` and is available as
  the ``light-sensor`` alias.

Buttons and Switch
==================

The buttons and slide switch are described as :dtcompatible:`gpio-keys` and report input events.

.. list-table::
   :header-rows: 1

   * - Input
     - Pin
     - Alias
     - Input code

   * - Button A
     - PA28
     - ``sw0``
     - ``INPUT_KEY_A``

   * - Button B
     - PA14
     - ``sw1``
     - ``INPUT_KEY_B``

   * - Slide switch
     - PA15
     - ``sw2``
     - ``INPUT_KEY_0``

LEDs
====

The red LED on PA17 is available as ``led0``, and as ``pwm-led0`` using TCC0.

Infrared
========

The IR receiver output on PA12 is described as :dtcompatible:`vishay,vs1838b`, which decodes
remote control codes and reports them as input events. The IR transmitter LED on PA23 can be driven
as a GPIO LED or as a PWM LED on TCC0 to generate a 38 kHz carrier.

ADC channel A10 reads the photodiode input of the IR receiver. The receiver cancels steady light, so
IR proximity sensing needs a modulated signal: drive the IR transmitter with the 38 kHz carrier and
measure the amplitude of the reflected signal on A10.

Speaker
=======

The speaker amplifier is fed from the DAC on pad A0. The DAC is listed in ``zephyr,user`` for use
with the :zephyr:code-sample:`dac` sample. The amplifier shutdown pin is shared with SWCLK on PA30
and has a pull-up, so the amplifier is enabled by default. Using pad A0 for other purposes may cause
noise on the speaker.

RGB NeoPixel LEDs
=================

The board has ten NeoPixel WS2812B RGB LEDs connected to pin PB23. The only SERCOM function on this
pin belongs to SERCOM5, which is already used by the external I2C pads. This means that the LEDs
need to be driven without a SERCOM peripheral. Unfortunately no Zephyr driver currently exists for
this configuration of MCU and pin.

Microphone
==========

The PDM microphone is connected to PA08 (data) and PA10 (clock). No Zephyr driver currently exists
for this configuration of MCU and pins.

USB Device Port
===============

The SAMD21 MCU has a USB device port that can be used to communicate with a host PC.  See the
:zephyr:code-sample-category:`usb` sample applications for more. The USB CDC ACM serial is enabled
by default for console I/O.

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

The Circuit Playground Express ships the BOSSA compatible UF2 bootloader. The bootloader can be
entered by quickly tapping the reset button twice.

The SWD pads (SWCLK, SWDIO, and RESET) on the back of the board can be used with a debug probe.

Flashing
========

#. Build the Zephyr kernel and the :zephyr:code-sample:`hello_world` sample application:

   .. zephyr-app-commands::
      :zephyr-app: samples/hello_world
      :board: adafruit_circuit_playground_express
      :goals: build
      :compact:

#. Connect the Circuit Playground Express to your host computer using USB

#. Run your favorite terminal program to listen for output. Under Linux the terminal should be
   :code:`/dev/ttyACM0`. For example:

   .. code-block:: console

      $ minicom -D /dev/ttyACM0 -o

   The -o option tells minicom not to send the modem initialization string. Connection should be
   configured as follows:

   - Speed: 115200
   - Data: 8 bits
   - Parity: None
   - Stop bits: 1

#. Tap the reset button twice quickly to enter bootloader mode

#. Flash the image:

   .. zephyr-app-commands::
      :zephyr-app: samples/hello_world
      :board: adafruit_circuit_playground_express
      :goals: flash
      :compact:

   You should see "Hello World! adafruit_circuit_playground_express/samd21g18a" in your terminal.

References
**********

.. target-notes::

.. _Adafruit Circuit Playground Express Learn site:
    https://learn.adafruit.com/adafruit-circuit-playground-express

.. _pinouts:
    https://github.com/adafruit/Adafruit-Circuit-Playground-Express-PCB/blob/master/CPX.pdf

.. _schematic:
    https://learn.adafruit.com/assets/49671
