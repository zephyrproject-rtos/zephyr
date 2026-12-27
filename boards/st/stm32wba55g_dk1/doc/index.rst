.. zephyr:board:: stm32wba55g_dk1

Overview
********

The STM32WBA55G-DK1 Discovery kit is a development board for the STM32WBA55CG wireless
microcontroller. It targets low-power wireless applications such as Bluetooth LE Audio, Matter
border routers and Zigbee. ARDUINO Uno V3 and STMod+ connectors make it easy to add expansion
boards.

The kit consists of the MB1802 mezzanine board and the MB1803 MCU RF board. It provides:

- STM32WBA55CGU7 microcontroller with an Arm Cortex-M33 core (TrustZone, MPU, DSP and FPU),
  1 Mbyte of flash memory and 128 Kbytes of SRAM, in a UFQFPN48 package
- 2.4 GHz Bluetooth LE radio with LE Audio support and an integrated PCB antenna
- OLED display
- Digital microphone
- One user LED
- Joystick with four directions and a select button
- Reset push-button
- Connectors:

  - ARDUINO Uno V3
  - STMod+
  - Grove
  - USB Type-C
  - Battery
  - Two 3.5 mm stereo jacks for audio input and output, with microphone
  - MIPI10
  - Tag-Connect 10-pin footprint

- Power from the ST-LINK USB connector or from an external source
- On-board STLINK-V3EC debugger and programmer, which also provides mass storage and a Virtual
  COM port over USB

Board details are in the `STM32WBA55G-DK1 data brief`_.

Hardware
********

The STM32WBA55CG pairs a 2.4 GHz radio for Bluetooth LE and IEEE 802.15.4 with an Arm Cortex-M33
core running at up to 100 MHz. Its main features are:

- Radio:

  - Bluetooth LE and IEEE 802.15.4-2015 PHY and MAC, used by Thread, Matter and Zigbee
  - Receive sensitivity of -96 dBm for Bluetooth LE at 1 Mbps and -97.5 dBm for
    IEEE 802.15.4 at 250 kbps
  - Output power up to +10 dBm, adjustable in 1 dB steps
  - Support for an external power amplifier (PA)
  - Isochronous channels (Auracast and unicast), AoA/AoD and long range
  - Packet traffic arbitration (PTA)
  - Integrated balun, so fewer external components are needed
  - Runs from a single crystal
  - Designed for compliance with ETSI EN 300 328, EN 300 440, FCC CFR47 Part 15 and
    ARIB STD-T66

- Bluetooth LE:

  - Bluetooth Core Specification 6.0
  - LE 2M and LE Coded PHYs
  - Direction finding and LE power control
  - Isochronous channels, LE Audio and mesh networking
  - Extended and periodic advertising
  - LE Secure Connections

- Power:

  - 1.71 V to 3.6 V supply
  - Temperature range of -40 to 85 C or -40 to 105 C
  - Standby mode: 160 nA with 16 wake-up pins, or 0.9 uA keeping 64 Kbytes of SRAM
  - Stop mode: 6.5 uA keeping 64 Kbytes of SRAM
  - Run mode: 23 uA/MHz at 3.3 V
  - Radio: 4.4 mA when receiving, 5.2 mA when transmitting at 0 dBm
  - Peripherals keep working with DMA down to Stop 1 mode
  - LDO regulator and SMPS step-down converter, switchable on the fly, with voltage scaling

- Core and memory:

  - Arm Cortex-M33 with TrustZone, MPU, DSP and FPU, 410 CoreMark (4.10 CoreMark/MHz)
  - 8-Kbyte instruction cache (ART Accelerator) for zero-wait-state execution from flash
    memory at up to 100 MHz
  - 1 Mbyte of flash memory with ECC, of which 256 Kbytes are rated for 100k cycles
  - 128 Kbytes of SRAM, 64 Kbytes of it with parity check
  - 512 bytes (32 rows) of OTP

- Clocks:

  - 32 MHz and 32 kHz (LSE) crystal oscillators
  - Internal RC oscillators: 16 MHz factory trimmed (+/-1%), 32 kHz low power (+/-5%) and
    32 kHz low frequency (500 ppm/C)
  - PLL for the system, audio and ADC clocks
  - RTC with hardware calendar, alarms and calibration

- Analog, on an independent supply:

  - 12-bit ADC at 2.5 Msps, up to 16 bits with hardware oversampling
  - Two ultra-low-power comparators

- Communication:

  - One serial audio interface (SAI)
  - Three UARTs (ISO 7816, IrDA, modem)
  - Two SPIs
  - Two I2C Fm+ (1 Mbit/s) with SMBus/PMBus

- Timers and system:

  - One 16-bit advanced motor control timer, three 16-bit timers and one 32-bit timer
  - Two 16-bit low-power timers that keep running in Stop mode
  - Two SysTick timers and two watchdogs
  - 8-channel DMA controller that works in Stop mode
  - Touch sensing controller for up to 20 sensors (touch keys, linear and rotary sensors)

- Security:

  - Arm TrustZone with securable I/Os, memories and peripherals
  - Life cycle management with readout protection (RDP) and password-protected debug
  - Root of trust from a unique boot entry and a secure hide protection area (HDP)
  - Secure firmware installation (SFI) through the embedded root secure services (RSS)
  - Secure data storage with a root hardware unique key (RHUK)
  - Secure firmware update with TF-M
  - Two AES coprocessors, one of them DPA resistant
  - DPA-resistant public key accelerator
  - HASH accelerator
  - True random number generator, NIST SP800-90B compliant
  - 96-bit unique ID
  - Active tampers
  - CRC unit

- I/O and debug:

  - Up to 35 I/Os with interrupt capability, most of them 5 V tolerant
  - Serial wire debug (SWD) and JTAG

The full specification is in the `STM32WBA55CG datasheet`_. The rest of the family is listed on
the `STM32WBA Series on www.st.com`_ page.

Supported Features
==================

.. zephyr:board-supported-hw::

Bluetooth and IEEE 802.15.4 support
-----------------------------------

Bluetooth LE and IEEE 802.15.4 are enabled on this board. Their controllers are provided as
binary blobs, so fetch them once before building a sample that uses the radio:

.. code-block:: console

   west blobs fetch hal_stm32

Secure bootloader
=================

Default Zephyr bootloader
-------------------------

.. |st_board_name| replace:: STM32WBA55G-DK1
.. |st_board_target| replace:: stm32wba55g_dk1

.. include:: ../../common/doc/stm32_common_doc.rst.inc
  :start-after: stm32_default_zephyr_bootloader_start
  :end-before: stm32_default_zephyr_bootloader_end

.. include:: ../../common/doc/stm32_common_doc.rst.inc
  :start-after: stm32wba_default_zephyr_fota_start
  :end-before: stm32wba_default_zephyr_fota_end

Low Power
=========

.. |stm32wba_lp_board_name| replace:: STM32WBA55G-DK1
.. |stm32wba_lp_board_target| replace:: stm32wba55g_dk1

.. include:: ../../common/doc/stm32_common_doc.rst.inc
  :start-after: stm32wba_low_power_start
  :end-before: stm32wba_low_power_end

Connections and IOs
===================

The STM32WBA55CG has four GPIO ports. Each one handles pin muxing, input and output, and pull-up
or pull-down configuration for its pins.

Default Zephyr Peripheral Mapping:
----------------------------------

.. rst-class:: rst-columns

- USART_1 TX/RX : PB12/PA8 (console)
- USART_2 TX/RX : PB0/PA11 (arduino_serial)
- I2C_3_SCL : PA6 (arduino_i2c)
- I2C_3_SDA : PA7 (arduino_i2c)
- SPI_3_SCK : PA0 (arduino_spi)
- SPI_3_MOSI : PB8 (arduino_spi)
- SPI_3_CS0 : PA5 (arduino_spi D10)
- SPI_3_CS1 : PH3 (OLED)
- OLED_D/C : PB9
- OLED_RST : PA12
- LD3 : PB15
- JOYSTICK : PA1 (ADC4 channel 8)

Shared Arduino pins
-------------------

The Arduino connector shares its pins with the STMod+ connector; use one at a time.

Some Arduino connector pins are also used by on-board devices:

- D6 (PA10) and D9 (PA9): data (through SB3) and clock of the on-board digital microphone.
- D7 (PA12): not connected by default. Jumper JP7 on [1-2] connects PA12 to the OLED reset;
  set JP7 to [2-3] to connect it to D7 instead.
- D8 (PB15): LD3, through solder bridge SB2.
- D10 and A2 (PA5): SPI3 chip select 0.
- D12 and A3 (PB9): SPI3 MISO and the OLED D/C line.
- A1 (PA1): joystick.

.. warning::

   PB9 is the OLED D/C line, so SPI3 (``arduino_spi``) is configured without MISO. A shield that
   reads data over SPI builds but does not work. To use one, disable the OLED and add MISO to
   SPI3 in an overlay:

   .. code-block:: devicetree

      &oled {
          status = "disabled";
      };

      &spi3 {
          pinctrl-0 = <&spi3_sck_pa0 &spi3_mosi_pb8 &spi3_miso_pb9>;
      };

Joystick
--------

The joystick is read on ADC4 channel 8 and exposed as an ``adc-keys`` input device. Its four
directions report ``INPUT_KEY_UP``, ``INPUT_KEY_DOWN``, ``INPUT_KEY_LEFT`` and
``INPUT_KEY_RIGHT``, and pressing it reports ``INPUT_KEY_ENTER``.

OLED display
------------

The 128x64 OLED display, driven by an SSD1315 controller on SPI3, is set as the
``zephyr,display`` chosen node. Jumper JP7 must be on [1-2] to select the OLED reset on PA12.

System Clock
------------

The system clock can come from an internal or external oscillator, or from the PLL. By default it
runs from the 32 MHz external crystal (HSE).

Serial Port
-----------

The Zephyr console is on USART1, set to 115200 8N1.

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

The board can be flashed and debugged with OpenOCD or with the STM32Cube tools.

Flashing
========

The default runner is `STM32CubeProgrammer`_, so it must be
:ref:`installed <stm32cubeprog-flash-host-tools>` first.

To use OpenOCD instead, pass ``--runner openocd`` (or ``-r openocd``):

.. code-block:: console

   $ west flash --runner openocd

Flashing an application to STM32WBA55G-DK1
------------------------------------------

To build and flash the :zephyr:code-sample:`blinky` sample:

.. zephyr-app-commands::
   :zephyr-app: samples/basic/blinky
   :board: stm32wba55g_dk1
   :goals: build flash

LD3 then toggles every second.

Debugging
=========

Debugging using OpenOCD
-----------------------

OpenOCD gained STM32WBA5x support in September 2023 (`OpenOCD WBA5xx commit`_), after the v0.12.0
release. The OpenOCD shipped with the Zephyr SDK includes it.

With an OpenOCD that supports STM32WBA5x, debug as usual. For example, with the
:zephyr:code-sample:`blinky` sample:

.. zephyr-app-commands::
   :zephyr-app: samples/basic/blinky
   :board: stm32wba55g_dk1
   :maybe-skip-config:
   :goals: debug

.. _STM32WBA55G-DK1 data brief:
   https://www.st.com/resource/en/data_brief/stm32wba55g-dk1.pdf

.. _STM32WBA Series on www.st.com:
   https://www.st.com/en/microcontrollers-microprocessors/stm32wba-series.html

.. _STM32WBA55CG datasheet:
   https://www.st.com/resource/en/datasheet/stm32wba55cg.pdf

.. _STM32CubeProgrammer:
   https://www.st.com/en/development-tools/stm32cubeprog.html

.. _OpenOCD WBA5xx commit:
   https://github.com/openocd-org/openocd/commit/870769b0ba9f4dae6ada9d8b1a40d75bd83aaa06
