.. zephyr:board:: b_g564e_dpow1

Overview
********

The B-G564E-DPOW1 Discovery kit is a digital power development board based on the
STM32G564REZ3. It leverages new HRTIM-oriented features, 112 Kbytes of embedded RAM,
math accelerator functions, and USB PD 3.0 offered by STM32G564REZ3.
The B-G564E-DPOW1 Discovery kit offers a user USB Type-C® port,
helping users to prototype digital power applications,
such as a buck-boost converter and RGB power LED lighting.

More information about the board can be found at the `B-G564E-DPOW1 website`_.

Hardware
********

- STM32G564REZ3 microcontroller based on the Arm® Cortex®-M33 core,
  featuring 512 Kbytes of flash memory and 112 Kbytes of SRAM, in a TQFP64-EP package.
- USB Type-C® with USB 2.0 FS interface, DRP and DRD,
  with TCPP03-M20 USB PD 3.1 companion chip, SPR and PPS
- RGB power LED for bright lighting
- Digital power buck-boost converter with internal or external input voltage,
  onboard resistor loads, and current-sensing amplifiers
- Four user LEDs
- Two push-buttons (reset, and boot mode)
- 4-direction joystick with a selection key
- Board connectors:
  - User USB Type-C® connector
  - STLINK-V3EC USB Type-C® connector
  - MIPI10 debug connector
  - Tag-Connect™ 10-pin footprint connector
  - 2x 33-pin header, 2.54 mm pitch, extension for breadboard connection
- Flexible power-supply options:
  - 5 V from STLINK-V3EC USB Type-C®
  - user USB Type-C®
  - 5 V external source
- On-board STLINK-V3EC debugger/programmer with USB re-enumeration capability:
  - mass storage (optional)
  - Virtual COM port
  - debug port

More information about STM32G564 devices is available at:

- `STM32G564RE on www.st.com`_
- `STM32G5 reference manual`_

Supported Features
==================

.. zephyr:board-supported-hw::

Connections and IOs
===================

Default Zephyr peripheral mapping:

- Console (USART2): PC15 (TX), PC14 (RX)
- Green LD3 (right): PA5 (``led0`` or ``pwm-led0``, TIM2 channel 1)
- Blue LD2 (down): PG2 (``led1``)
- Orange LD4 (left): PA6 (``led2``)
- Red LD5 (up): PC8 (``led3``)
- Joystick B1: PA0 (ADC1 channel 1)

Joystick
--------

B1 connects all five switches to a single resistor ladder. The ``adc-keys`` driver
reports the directions as arrow keys and the center press as ``INPUT_KEY_ENTER``.
Use the input subsystem instead of a GPIO ``sw0`` alias. To inspect press and
release events on the console, run:

.. zephyr-app-commands::
	:zephyr-app: samples/subsys/input/input_dump
	:board: b_g564e_dpow1
	:gen-args: -DCONFIG_ADC=y
	:goals: build flash

Power converters
----------------

.. warning::

	LD1 is a high-power RGB LED, not a GPIO LED. Keep its diffuser in place.
	Do not drive the converter switches with generic LED or PWM samples.
	See sheet 7 of the MB2072-G564RE-B01 schematic for the eye safety precautions.

The board configuration leaves the buck-boost and RGB converters inactive.
The RGB channels require current regulation. Their drive and current-sense pins
are PC6/PB12 (red), PD11/PA7 (green), and PB7/PB0 (blue).

System Clock
------------

The PLL uses the 64 MHz internal oscillator (HSI) with ``M=8``, ``N=40`` and
``R=2`` for a 160 MHz system clock.
The RTC uses the internal low-speed oscillator (LSI).

Serial Port
-----------

The Zephyr console is configured on USART2 at 115200 8N1 by default.

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

Flashing
========

Connect the STLINK-V3EC USB Type-C port to the host and install `STM32CubeProgrammer`_.
The following example blinks the green LED:

.. zephyr-app-commands::
   :zephyr-app: samples/basic/blinky
   :board: b_g564e_dpow1
   :goals: build flash

Debugging
=========

Use the :ref:`ST-LINK GDB Server <runner_stlink_gdbserver>` to debug the same sample:

.. zephyr-app-commands::
   :zephyr-app: samples/basic/blinky
   :board: b_g564e_dpow1
   :goals: debug

References
**********

.. target-notes::

.. _B-G564E-DPOW1 website:
	https://www.st.com/en/evaluation-tools/b-g564e-dpow1.html

.. _STM32G564RE on www.st.com:
	https://www.st.com/en/microcontrollers-microprocessors/stm32g564re.html

.. _STM32G5 reference manual:
	https://www.st.com/resource/en/reference_manual/rm0514-stm32g5-series-advanced-armbased-32bit-mcus-stmicroelectronics.pdf

.. _STM32CubeProgrammer:
	https://www.st.com/en/development-tools/stm32cubeprog.html
