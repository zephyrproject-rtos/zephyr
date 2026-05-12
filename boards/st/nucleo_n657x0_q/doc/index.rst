.. zephyr:board:: nucleo_n657x0_q

Overview
********

The NUCLEO-N657X0-Q board provides an affordable and flexible way for users to try out
new concepts and build prototypes by choosing from the various combinations of performance
and power consumption features, provided by the STM32 microcontroller. For the compatible boards,
the internal or external SMPS significantly reduces power consumption in Run mode.

The ST Zio connector, which extends the ARDUINO® Uno V3 connectivity, and the ST morpho headers
provide an easy means of expanding the functionality of the Nucleo open development platform with
a wide choice of specialized shields.

The NUCLEO-N657X0-Q board does not require any separate probe as it integrates the ST-LINK
debugger/programmer.

The STM32 Nucleo-144 board comes with the STM32 comprehensive free software libraries and
examples available with the STM32Cube MCU Package.

Hardware
********

- Common features:

  - STM32 microcontroller in an LQFP144, TFBGA225, or VFBGA264 package
  - 3 user LEDs
  - 1 user push-button and 1 reset push-button
  - 32.768 kHz crystal oscillator
  - Board connectors:

    - SWD
    - ST morpho expansion connector

  - Flexible power-supply options: ST-LINK USB VBUS, USB connector, or external sources

- Features specific to some of the boards (refer to the ordering information section
  of the data brief for details);

  - External or internal SMPS to generate Vcore logic supply
  - Ethernet compliant with IEEE-802.3-2002
  - USB Device only, USB OTG full speed, or SNK/UFP (full-speed or high-speed mode)
  - Board connectors:

    - ARDUINO® Uno V3 connector or ST Zio expansion connector including ARDUINO® Uno V3
    - Camera module FPC
    - MIPI20 compatible connector with trace signals
    - USB with Micro-AB or USB Type-C®
    - Ethernet RJ45

  - On-board ST-LINK (STLINK/V2-1, STLINK-V3E, or STLINK-V3EC) debugger/programmer with
    USB re-enumeration capability: mass storage, Virtual COM port, and debug port

For more details, please refer to:

* `NUCLEO-N657X0-Q website`_
* `STM32N657X0 on www.st.com`_
* `STM32N657 reference manual`_

Supported Features
==================

.. zephyr:board-supported-hw::

External flash clock
====================

The 512 Mbit external NOR flash is connected to XSPI2 and powered from VDDIO3 at 1.8 V. The board
file runs it at 50 MHz (``ospi-max-frequency`` of ``&ospi_nor_flash``). Above 50 MHz the flash pins
need the ``HSLV_VDDIO3`` OTP fuse (word 124 ``HCONF1``, bit 15). This fuse is not programmed during
manufacturing. It cannot be reverted.

Without the fuse, the Zephyr iocell driver logs ``HSLV configuration for "vddio3" blocked by OTP
fuse``. Reads above 50 MHz then return wrong bytes, and MCUboot fails the image validation at random
places.

Ethernet
========

NUCLEO-N657X0-Q features an Ethernet interface connected to an external PHY via RMII.

An area of the on-chip OTP (One-Time Programmable) memory is dedicated to holding
Ethernet MAC addresses. This area is not programmed during manufacturing and reads
as all zeroes; it must be programmed in the field using `STM32CubeProgrammer`_.

To use the OTP MAC address ``MAC_ADDR1`` in your application, add the following overlay:

.. code-block:: dts

   &mac {
       nvmem-cells = <&mac_address0>;
       nvmem-cell-names = "mac-address";
   };

.. warning::

  Ethernet will not work with this overlay if the on-chip OTP has not been
  programmed, because the unprogrammed OTP value (all zeroes) would be read
  and used as MAC address, but 00:00:00:00:00:00 is not a valid MAC address.

However, to allow running Zephyr net related samples without programming
irreversibly your device, by default, the STM32 Ethernet driver creates a
locally administered MAC address from the device unique ID.

USB
===

The USB pin assignments on the STM32N657XX microcontroller are immutable. This means that the specific
pins designated for USB functionality are fixed and cannot be changed or reassigned to other functions,
ensuring consistent and reliable USB communication.

USB PIN (IOs)
=============

+------------------+--------------------------------------+
| Name             | Description                          |
+==================+======================================+
| OTG1_HSDM        | USB OTG1 High-Speed Data- (negative) |
+------------------+--------------------------------------+
| OTG1_HSDP        | USB OTG1 High-Speed Data+ (positive) |
+------------------+--------------------------------------+
| OTG1_ID          | USB OTG1 ID Pin                      |
+------------------+--------------------------------------+
| OTG1_TXRTUNE     | USB OTG1 Transmit Retune             |
+------------------+--------------------------------------+
| OTG2_HSDM        | USB OTG2 High-Speed Data- (negative) |
+------------------+--------------------------------------+
| OTG2_HSDP        | USB OTG2 High-Speed Data+ (positive) |
+------------------+--------------------------------------+
| OTG2_ID          | USB OTG2 ID Pin                      |
+------------------+--------------------------------------+
| OTG2_TXRTUNE     | USB OTG2 Transmit Retune             |
+------------------+--------------------------------------+

Connections and IOs
===================

NUCLEO-N657X0-Q Board has 12 GPIO controllers. These controllers are responsible
for pin muxing, input/output, pull-up, etc.

For more details please refer to `NUCLEO-N657X0-Q User Manual`_.

Default Zephyr Peripheral Mapping:
----------------------------------

- ADC1_INP10 : PA9
- ADC1_INP11 : PA10
- FDCAN1_TX : PH2
- FDCAN1_RX : PD0
- I2C1_SCL : PH9
- I2C1_SDA : PC1
- I2C4_SCL : PE13
- I2C4_SDA : PE14
- LD1 : PO1
- LD2 : PG10
- SPI5_SCK : PE15
- SPI5_MOSI : PG2
- SPI5_MISO : PG1
- SPI5_NSS : PA3
- USART_1_TX : PE5
- USART_1_RX : PE6
- USART_3_TX : PD8
- USART_3_RX : PD9
- XSPI2_NCS1 : PN1
- XSPI2_DQS0 : PN0
- XSPI2_CLK : PN6
- XSPI2_IO0 : PN2
- XSPI2_IO1 : PN3
- XSPI2_IO2 : PN4
- XSPI2_IO3 : PN5
- XSPI2_IO4 : PN8
- XSPI2_IO5 : PN9
- XSPI2_IO6 : PN10
- XSPI2_IO7 : PN11

System Clock
------------

NUCLEO-N657X0-Q System Clock could be driven by internal or external oscillator,
as well as main PLL clock. By default System clock is driven by PLL clock at
400MHz, driven by 64MHz high speed internal oscillator.

Serial Port
-----------

NUCLEO-N657X0-Q board has 10 U(S)ARTs. The Zephyr console output is assigned to
USART1. Default settings are 115200 8N1.

STM32 OEMuROT integration
=========================

STM32CubeN6 provides an external secure bootloader called STM32 OEMuROT
that takes advantage of the secure features of the STM32N657X0
microcontroller. Refer to the `OEMuRoT for STM32N6 wiki article`_ for details
on this bootloader.

Integration of this bootloader in the Zephyr build environment is available
in the external `STM32 OEMxROT module`_.

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

NUCLEO-N657X0-Q board includes an ST-LINK/V3 embedded debug tool interface.
This probe allows to flash and debug the board using various tools.



Flashing or loading
===================

The board is configured to be programmed using west `STM32CubeProgrammer`_ runner,
so its :ref:`installation <stm32cubeprog-flash-host-tools>` is needed.
Version 2.18.0 or later of `STM32CubeProgrammer`_ is required.

.. note::
   Firmware is run in secure mode of execution, which requires a signature.
   After build, the build system  will automatically generate a signed version of the
   binary using `STM32CubeProgrammer`_ utility ``STM32_SigningTool_CLI``.
   This utility is installed along with `STM32CubeProgrammer`_, but make sure it is
   available in your ``PATH`` variable.

To program the board, there are two options:

- Program the firmware in external flash. At boot, it will then be loaded on RAM
  and executed from there.
- Optionally, it can also be taken advantage from the serial boot interface provided
  by the boot ROM. In that case, firmware is directly loaded in RAM and executed from
  there. It is not retained in persistent memory.

Programming an application to NUCLEO-N657X0-Q
---------------------------------------------

Here is an example to build and run :zephyr:code-sample:`hello_world` application.

First, connect the NUCLEO-N657X0-Q to your host computer using the ST-Link USB port.

   .. tabs::

      .. group-tab:: Application Image

         Build and flash an application loaded by MCUBoot

         .. zephyr-app-commands::
            :zephyr-app: samples/hello_world
            :board: nucleo_n657x0_q
            :west-args: --sysbuild
            :goals: build flash

         .. note::
             By default, application runs in XIP mode. To use RAMLOAD mode, build
	     using the following command instead:

                      .. zephyr-app-commands::
                         :zephyr-app: samples/hello_world
                         :board: nucleo_n657x0_q
                         :west-args: --sysbuild -- -DCONFIG_XIP=n -DSB_CONFIG_MCUBOOT_MODE_RAM_LOAD=y
                         :goals: build flash

         .. note::
            For flashing, before powering the board, set the boot pins in the following configuration:

            * BOOT0: 0 (jumper JP1 in position 1, printed on PCB)
            * BOOT1: 1 (jumper JP2 in position 2, not-printed on PCB)

            After flashing, to run the application, set the boot pins in the following configuration:

            * BOOT0: 0 (jumper JP1 in position 1, printed on PCB)
            * BOOT1: 0 (jumper JP2 in position 1, printed on PCB)

            Power off and on the board again.

      .. group-tab:: Serial Boot Loader (USB)

         Additionally to the USB/ST-Link, connect the NUCLEO-N657X0-Q to your
         host computer using the USB port (USB/CN8).

         In this configuration, ST-Link (USB connector CN10) is used to power
         the board and for serial communication over the Virtual COM Port,
         while USB/CN8 is used to send the Zephyr image to Boot ROM for loading
         it in RAM and executing it.

         .. note::
            Before powering the board, set the boot pins in the following configuration:

            * BOOT0: 1 (jumper JP1 in position 2, not-printed on PCB)
            * BOOT1: 0 (jumper JP2 in position 1, printed on PCB)

         Build and load an application using ``nucleo_n657x0_q/stm32n657xx/sb`` target (you
         can also use the shortened form: ``nucleo_n657x0_q//sb``)

         .. zephyr-app-commands::
            :zephyr-app: samples/hello_world
            :board: nucleo_n657x0_q//sb
            :goals: build flash


Run a serial host program to connect to your board:

.. code-block:: console

   $ minicom -D /dev/ttyACM0

You should see the following message on the console:

.. code-block:: console

   Hello World! nucleo_n657x0_q/stm32n657xx


Debugging
=========

You can debug an application in the usual way using the :ref:`ST-LINK GDB Server <runner_stlink_gdbserver>`.

.. note::
   To enable debugging, before powering on the board, set the boot pins in the following configuration:

   * BOOT0: 0
   * BOOT1: 1

.. tabs::

      .. group-tab:: Application image

         To debug a multi-stage application (application loaded by a bootloader such as MCUboot), follow these steps:

         First, flash your application, it is required so that MCUboot can find it in external memory (see indications above).

         Then, launch debug session using the bootloader domain:

         .. code-block:: console

            west debug --domain mcuboot

         At this step, you're able to debug the bootloader. To debug the chainloaded application, now run the following gdb commands:

         .. code-block:: console

            (gdb) b do_boot
            (gdb) c
            # Once stopped in do_boot, add chainloaded application symbols
            (gdb) add-symbol-file ./build/hello_world/zephyr/zephyr.elf
            # Place breakpoint on 'main' in chainloaded application
            (gdb) b main
            (gdb) c

         Don't forget to systematically power reset the board before each debug session.
         This can be done using :zephyr_file:`the following script:<boards/st/common/scripts/board_power_reset.sh>`

         .. code-block:: console

            ./boards/st/common/scripts/board_power_reset.sh

      .. group-tab:: FSBL - ST-Link

         Here is an example for the :zephyr:code-sample:`hello_world` application.

         .. zephyr-app-commands::
            :zephyr-app: samples/hello_world
            :board: nucleo_n657x0_q/tm32n657xx/fsbl
            :maybe-skip-config:
            :goals: debug

      .. group-tab:: FSBL - Serial Boot Loader (USB)

         Here is an example for the :zephyr:code-sample:`hello_world` application.

         .. zephyr-app-commands::
            :zephyr-app: samples/hello_world
            :board: nucleo_n657x0_q/stm32n657xx/sb
            :maybe-skip-config:
            :goals: debug

Another solution for debugging is to use STM32CubeIDE:

* Go to :menuselection:`File --> Import` and select :menuselection:`C/C++ --> STM32 Cortex-M Executable`.
* In the :guilabel:`Executable` field, browse to your ``<ZEPHYR_PATH>/build/zephyr/zephyr.elf``.
* In :guilabel:`MCU` field, select ``STM32N657X0HxQ``.
* Click on :guilabel:`Finish`.
* Finally, click on :guilabel:`Debug` to start the debugging session.

Running tests with twister
==========================

Due to the BOOT switches manipulation required when flashing the board using ``nucleo_n657x0_q``
board target, it is only possible to run twister tests campaign on ``nucleo_n657x0_q/stm32n657xx/sb``
board target which doesn't require BOOT pins changes to load and execute binaries.
To do so, it is advised to use Twister's hardware map feature with the following settings:

.. code-block:: yaml

   - platform: nucleo_n657x0_q/stm32n657xx/sb
     product: BOOT-SERIAL
     pre_script: <path_to_zephyr>/boards/st/common/scripts/board_power_reset.sh
     runner: stm32cubeprogrammer

.. _NUCLEO-N657X0-Q website:
   https://www.st.com/en/evaluation-tools/nucleo-n657x0-q.html

.. _NUCLEO-N657X0-Q User Manual:
   https://www.st.com/resource/en/user_manual/um3417-stm32n6-nucleo144-board-mb1940-stmicroelectronics.pdf

.. _STM32N657X0 on www.st.com:
   https://www.st.com/en/microcontrollers-microprocessors/stm32n657x0.html

.. _STM32N657 reference manual:
   https://www.st.com/resource/en/reference_manual/rm0486-stm32n647657xx-armbased-32bit-mcus-stmicroelectronics.pdf

.. _STM32CubeProgrammer:
   https://www.st.com/en/development-tools/stm32cubeprog.html

.. _OEMuRoT for STM32N6 wiki article:
   https://wiki.st.com/stm32mcu/wiki/Security:OEMuRoT_for_STM32N6

.. _STM32 OEMxROT module:
   https://github.com/stm32-hotspot/zephyr-stm32-oemxrot
