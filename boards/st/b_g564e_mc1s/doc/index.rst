.. zephyr:board:: b_g564e_mc1s

Overview
********

The B-G564E-MC1S Discovery kit is part of the motor control development platform
supporting ZeST and HSO algorithms. The B-G564E-MC1S is a control board with the
STM32G564QET3 microcontroller and works together with a power board such as STEVAL-LVLP01,
an optional adaptor board such as B-ZEST-ADAPT1, and an accessory package such as B-MOTOR-PMSMA1.
The B-G564E-MC1S Discovery kit integrates two terminal block connectors for easy evaluation
of the POSENC feature.

More information about the board can be found at the `B-G564E-MC1S Discovery kit website`_.

Hardware
********

This board uses the STM32G564xx SoC family.

- STM32G564QET3 microcontroller based on the Arm® Cortex®-M33 core,
  featuring 512 Kbytes of flash memory and 112 Kbytes of SRAM, in an LQFP128 package
- Three user LEDs
- Three push-buttons (user/tamper, reset, and boot mode)
- Potentiometer for ADC
- Board connectors:
  - STLINK-V3EC USB Type-C® connector
  - Motor control V2 connector
  - Position encoder interface with two POSENC terminal blocks for EnDat 3 and HIPERFACE DSL® protocols
  - STDC14 and USART debug port
  - ST morpho motor control
- Flexible power-supply options: 5 V from motor control V2 connector, STLINK-V3EC USB Type-C® VBUS, or 5 V external source from ST morpho connector
- On-board STLINK-V3EC debugger/programmer with USB re-enumeration capability: mass storage, Virtual COM port, and debug port

More information about STM32G564QE devices is available at:

- `STM32G564QE on www.st.com`_
- `STM32G5 reference manual`_

Supported Features
==================

.. zephyr:board-supported-hw::

Connections and IOs
===================

Default Zephyr peripheral mapping:

- Console (USART2): PC15 (TX), PC14 (RX)
- User LEDs: User LD1 (PA11), User LD2 (PG11), User LD3 (PH5)
- User button: PC13
- DAC1 output 1: PA4 (motor control current reference)

System Clock
------------

The default configuration uses a 24 MHz HSE clock and PLL settings
(``M=3, N=40, R=2``) to run the system at 160 MHz.

RTC is enabled and sourced from LSI (Low-Speed Internal) oscillator.

Serial Port
-----------

The Zephyr console is configured on USART2 at 115200 8N1 by default.

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

B-G564E-MC1S board includes an STLINK-V3EC embedded debug tool interface.

Applications for the ``b_g564e_mc1s`` board can be built and
flashed in the usual way (see :ref:`build_an_application` and
:ref:`application_run` for more details).

Flashing
========

The board is configured to be flashed using west `STM32CubeProgrammer`_ runner,
so its :ref:`installation <stm32cubeprog-flash-host-tools>` is required.

Flashing an application to B-G564E-MC1S
----------------------------------------

Here is an example for the :zephyr:code-sample:`blinky` application.

.. zephyr-app-commands::
   :zephyr-app: samples/basic/blinky
   :board: b_g564e_mc1s
   :goals: build flash

You will see the LED blinking every second.

Debugging
=========

You can debug an application in the usual way using the
:ref:`ST-LINK GDB Server <runner_stlink_gdbserver>`.
Here is an example for the :zephyr:code-sample:`blinky` application.

.. zephyr-app-commands::
   :zephyr-app: samples/basic/blinky
   :board: b_g564e_mc1s
   :goals: debug

References
**********

.. target-notes::

.. _B-G564E-MC1S Discovery kit website:
	https://www.st.com/en/evaluation-tools/b-g564e-mc1s.html

.. _STM32G564QE on www.st.com:
	https://www.st.com/en/microcontrollers-microprocessors/stm32g564qe.html

.. _STM32G5 reference manual:
	https://www.st.com/resource/en/reference_manual/rm0514-stm32g5-series-advanced-armbased-32bit-mcus-stmicroelectronics.pdf

.. _STM32CubeProgrammer:
	https://www.st.com/en/development-tools/stm32cubeprog.html
