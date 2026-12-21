.. zephyr:board:: dabao

Overview
********

The Dabao is the evaluation board of the Baochip-1x, the bao1x SoC. It brings the pins of
the SoC out on two 16-pin headers, and is powered and flashed over USB-C.

The bao1x has a VexRiscv core, which runs Zephyr with its Sv32 MMU, and four BIO cores, small
RISC-V cores for I/O, which run images that the VexRiscv core loads. Zephyr calls the
VexRiscv core the ``vex`` CPU cluster. The BIO cores are independent of each other, each
with its own RAM, and are the ``bio0`` to ``bio3`` CPU clusters.

.. figure:: img/dabao-block-diagram.svg
   :align: center
   :alt: Block diagram of the Dabao

   Block diagram of the Dabao

Hardware
********

- bao1x SoC:

  - VexRiscv RV32IMAC core at 350 MHz, with an Sv32 MMU and S-mode
  - Four BIO cores, PicoRV32 RV32EC with a multiplier, at up to 700 MHz, and at 350 MHz as
    boot1 leaves the clocks, each with 4 KiB of RAM
  - 4 MiB of RRAM, from which code runs in place
  - 2 MiB of SRAM and 256 KiB of IFRAM, the RAM that the uDMA peripherals reach
  - uDMA peripherals: UARTs, SPI and I2C controllers, SD card and ADC
  - TickTimer, the system timer, and twenty banks of sixteen interrupts

- 48 MHz crystal
- USB-C connector, for power and for boot1, the bootloader in RRAM
- RESET button, and the PROG button on PC13, which boot1 reads
- Two 16-pin headers with 20 pins of the SoC

.. figure:: img/bao1x-block-diagram.webp
   :align: center
   :alt: Block diagram of the Baochip-1x

   Block diagram of the Baochip-1x (Credit: Baochip)

Supported Features
==================

.. zephyr:board-supported-hw::

The ``dabao/bao1x/bio0`` to ``dabao/bao1x/bio3`` targets are the images of the BIO cores,
which are alike. Such an image is built with :ref:`sysbuild` next to an image for
``dabao/bao1x/vex``, which loads it with the BIO driver, see
:zephyr:code-sample-category:`baochip`.

A BIO core reads the registers that the fields of an instruction name even where the
instruction has an immediate value in those bits, and its registers x16 to x31 are I/O
ports: such an instruction can wait for a quantum or take a word from a FIFO. The build of
an image for a BIO core replaces these instructions in :file:`zephyr.bin`, which is
what the vex core loads, with jumps to instructions that do the same without these bits.
:file:`zephyr.elf` keeps the instructions as the compiler made them.
:kconfig:option:`CONFIG_BAO1X_BIO_ERRATUM_PATCH_SIZE` is the room for the replacements.

Connections and IOs
===================

.. figure:: img/dabao-pinout.webp
   :align: center
   :alt: Pinout of the Dabao

   Pinout of the Dabao (Credit: Baochip)

The console is UART2, at 115200 baud. The pins are named on the silkscreen of the board:

======  ============
Pin     Function
======  ============
PB14    UART2 TX
PB13    UART2 RX
======  ============

I2C0 is on PB11 (SCL) and PB12 (SDA).

SPI2 is on PC0 (SCK), PC1 (SDO), PC2 (SDI) and PC3 (CS0). SPI1 has its pins set up, on PC11
(SCK), PC7 (SDO), PC8 (SDI) and PC12 (CS0), and is disabled.

The header has seven outputs of the PWM, which are channels of the one PWM device:

======  ========  ===========
Pin     Function  PWM channel
======  ========  ===========
PB1     PWM1[1]   5
PB2     PWM1[2]   6
PB3     PWM1[3]   7
PC0     PWM2[0]   8
PC1     PWM2[1]   9
PC2     PWM2[2]   10
PC3     PWM2[3]   11
======  ========  ===========

The channels of a timer of the PWM, PWM1 or PWM2 here, have one period. The PWM has the pins
of PWM1. The pins of PWM2 are also those of SPI2 and of the SD card, and the PWM takes them
with ``&pwm2_default`` added to its ``pinctrl-0``.

Pins PB0 to PB15 are pins 0 to 15 of the BIO, and PC0 to PC15 are pins 16 to 31. The
devicetree hands a pin to the BIO with the ``BAO1X_FUNC_BIO`` function of the pin
controller.

Input 0 of the ADC is PA4, which shares a pin of the header with PC9. The ADC converts
voltages up to its reference of 1.208 V, and is specified for 0.3 V to 1.0 V. Its inputs 1 to
3 are not on the header. Channel 4 of the ADC is the temperature sensor of the chip.

The SD host controller is disabled. Of its pins, the header has CLK (PC0), CMD (PC1) and DAT0
(PC2), so that a card works with one data line: wire a socket to them and enable the
``sdhc`` node and, for a disk, the ``sdmmc`` node below it.

The USB device controller is the ``zephyr_udc0`` node and runs at high speed. boot1 uses the
same USB port for flashing: an application that enables USB takes the port over, and a reset
into boot1 gives it back. Renode has no model of the controller.

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

Building
========

boot1 starts an image only after it has checked the signature at the start of the image.
The build signs the image with the key for development of boot1 when
``dabao-sign-and-uf2`` of the `Dabao SDK`_ tools is installed:

.. code-block:: console

   pip install git+https://github.com/ArmstrongSubero/dabao-sdk

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: dabao/bao1x/vex
   :goals: build

The signed image is :file:`build/zephyr/zephyr.signed.uf2`.

Flashing
========

boot1 takes images over its USB serial port, which it has after a reset for as long as its
``bootwait`` setting is enabled, as it is on a new board. ``west flash`` sends the signed
image with ``dabao-serial-flash`` of the Dabao SDK tools, and boot1 then starts the image:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: dabao/bao1x/vex
   :goals: flash

Press RESET first, so that boot1 runs and not an image. The port of boot1 is
:file:`/dev/ttyACM0` unless ``--port`` names another one.

A USB to serial adapter with a DTR output can press RESET: with DTR wired to the RUN pin and
the port of the adapter given as ``--dtr-port``, ``west flash`` resets the board into boot1
itself:

.. code-block:: console

   west flash --dtr-port /dev/ttyUSB0

The connections for flashing without a hand on the board, and for the console, are:

===========================  ==============================  ====================
Connection                   Pin of the header               Purpose
===========================  ==============================  ====================
USB-C to the host            ..                              Power, port of boot1
DTR of the adapter           RUN                             Reset
RX of the adapter            PB14 (UART2 TX)                 Console
TX of the adapter            PB13 (UART2 RX)                 Console
Ground of the adapter        GND                             Console
===========================  ==============================  ====================

The adapter must have 3.3 V signals. Opening the port of the adapter can pulse DTR, which
resets the board: a terminal for the console has to leave DTR alone or be open before the
image is started.

``bootwait`` is a one-way counter in the boot chain: each change between waiting in boot1
and starting the image at reset uses up a step of the counter for good. ``west flash``
never changes it. ``dabao-serial-flash --persistent`` disables it, so that the image starts
at reset and power-up and holding PROG during a reset returns to boot1.

Emulation
=========

Renode emulates the bao1x with its four BIO cores:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: dabao/bao1x/vex
   :goals: run

References
**********

- `Dabao on Crowd Supply <https://www.crowdsupply.com/baochip/dabao>`_
- `Baochip-1x <https://github.com/baochip/baochip-1x>`_
- `Dabao hardware <https://github.com/baochip/dabao>`_
- `Dabao SDK`_

.. _Dabao SDK: https://github.com/ArmstrongSubero/dabao-sdk
