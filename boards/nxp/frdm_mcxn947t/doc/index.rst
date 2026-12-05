.. zephyr:board:: frdm_mcxn947t

Overview
********

The FRDM-MCXN947T is a prototyping platform for NXP's PQC-enabled MCX N T
microcontrollers. It combines dual Arm Cortex-M33 cores and on-chip accelerators
with flexible expansion through Arduino, FRDM, FlexIO/LCD, SmartDMA/Camera, and
mikroBUS headers. Standard serial interfaces and the onboard MCU-Link debugger
support application development and evaluation.

Hardware
********

- MCXN947T dual-core Arm Cortex-M33 microcontroller running at 150 MHz
- 2 MB dual-bank on-chip flash
- 512 KB RAM
- High-speed USB host/device with on-chip HS PHY and USB Type-C connectors
- 10 LP Flexcomm interfaces, each supporting SPI, I2C, and UART
- 2 FlexCAN interfaces with FD, 2 I3C interfaces, and 2 SAI interfaces
- Ethernet with QoS
- Onboard MCU-Link debugger with CMSIS-DAP
- Arduino, FlexIO/LCD, SmartDMA/Camera, and mikroBUS headers

For more information about the MCXN947T SoC and FRDM-MCXN947T board, see:

- `MCX-N947T SoC Website`_
- `MCX-N947T Datasheet`_
- `MCX-N947T Reference Manual`_
- `FRDM-MCXN947T Website`_
- `FRDM-MCXN947T User Guide`_
- `FRDM-MCXN947T Board User Manual`_
- `FRDM-MCXN947T Schematics`_

Supported Features
==================

.. zephyr:board-supported-hw::

Shields for Supported Features
==============================

Some features in the table above are tested with Zephyr shields. These shields
are tested on this board:

- :ref:`lcd_par_s035` - supports the display interface through the FlexIO
  peripheral.
- :ref:`dvp_20pin_ov7670` - supports the SmartDMA video interface.

Dual Core Samples
*****************

+-----------+----------------------+-------------------------------+
| Core      | Flash Region         | Comment                       |
+===========+======================+===============================+
| CPU0      | Full flash memory    | Primary core with bootloader  |
|           | (including partition | access and application in     |
|           | slot0_partition)     | slot0_partition               |
+-----------+----------------------+-------------------------------+
| CPU1      | slot1_partition only | Secondary core restricted to  |
|           |                      | its dedicated partition       |
+-----------+----------------------+-------------------------------+

+----------+------------------+-----------------------+
| Memory   | Region           | Comment               |
+==========+==================+=======================+
| srama    | RAM (320 KB)     | CPU0 RAM              |
+----------+------------------+-----------------------+
| sramg    | RAM (64 KB)      | CPU1 RAM              |
+----------+------------------+-----------------------+
| sramh    | RAM (32 KB)      | Shared memory         |
+----------+------------------+-----------------------+

.. note::

   The actual memory addresses are defined in the device tree and can be viewed
   in the generated map files after building. CPU0 accesses the full flash
   memory starting from its base address, while CPU1 is restricted to the
   ``slot1_partition`` region.

Targets Available
=================

The default configuration file
:zephyr_file:`boards/nxp/frdm_mcxn947t/frdm_mcxn947t_mcxn947t_cpu0_defconfig`
enables CPU0. CPU0 is the only target that can run standalone.

CPU1 does not run independently of CPU0. To enable CPU1, create a System Build
application and enable the second core with
:kconfig:option:`CONFIG_SECOND_CORE_MCUX`.

The ``ns`` CPU0 variant runs a Non-Secure application with Trusted Firmware-M.
Build and flash the :zephyr:code-sample:`hello_world` sample with:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: frdm_mcxn947t/mcxn947t/cpu0/ns
   :goals: flash

The following samples demonstrate multicore communication:

- :zephyr_file:`samples/subsys/ipc/ipc_service/static_vrings`
- :zephyr_file:`samples/subsys/ipc/openamp`
- :zephyr_file:`samples/drivers/mbox`
- :zephyr_file:`samples/drivers/mbox_data`

Connections and IOs
===================

The MCXN947T SoC has six GPIO controllers and pinmux registers that configure
the functionality of each pin.

+------------+-----------------+----------------------------+
| Name       | Function        | Usage                      |
+============+=================+============================+
| P0_PIO1_8  | UART            | UART RX CPU0               |
+------------+-----------------+----------------------------+
| P1_PIO1_9  | UART            | UART TX CPU0               |
+------------+-----------------+----------------------------+
| P4_PIO4_3  | UART            | UART RX CPU1               |
+------------+-----------------+----------------------------+
| P4_PIO4_2  | UART            | UART TX CPU1               |
+------------+-----------------+----------------------------+
| PIO0_16    | PDM             | Microphone clock           |
+------------+-----------------+----------------------------+
| PIO0_17    | PDM             | Microphone data 0          |
+------------+-----------------+----------------------------+

System Clock
============

The MCXN947T SoC uses PLL0 running at 150 MHz as the system clock source.

Serial Port
===========

The FRDM-MCXN947T has ten FLEXCOMM interfaces for serial communication.
Flexcomm 4 is configured as the console UART.

.. include:: ../../common/mcxa-mcxn-power-management.rst.inc

CPU1 does not support independent system power management.

The ``wakeup-button`` alias selects SW2 on P0_23, routed to WUU external pin 5
with a falling-edge interrupt.

Only SRAMA, the first 32 KB at ``0x20000000``, survives Deep Power Down through
the VBAT RAM LDO. The :zephyr_file:`samples/boards/nxp/mcxn_a/s2ram/mcxn.overlay`
limits ``zephyr,sram`` to the 24 KB at ``0x20002000`` to avoid the boot ROM's
scratch area. The default CPU0 RAM allocation is not a suspend-to-RAM layout;
check that the entire retained working set fits before enabling this state.

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

Build and flash applications as usual (see :ref:`build_an_application` and
:ref:`application_run` for more details).

Configuring a Debug Probe
=========================

The board is configured to use the onboard MCU-Link CMSIS-DAP debug probe.

Using LinkServer
----------------

LinkServer is the default runner and supports the factory-default MCU-Link
firmware. Follow :ref:`mcu-link-cmsis-onboard-debug-probe` to reprogram the
onboard debug circuit if its firmware was changed. To put the board in DFU
mode, short jumper J21.

Using J-Link
------------

The onboard debug circuit can be updated with Segger J-Link firmware by
following :ref:`mcu-link-jlink-onboard-debug-probe`. To enter DFU mode, short
jumper J21.

Alternatively, attach a :ref:`jlink-external-debug-probe` to the 10-pin SWD
connector J23 and short jumper J19. Use the ``-r jlink`` option with west:

.. code-block:: console

   west flash -r jlink

Configuring a Console
=====================

Connect a USB cable from the host to J17 and use a serial terminal with these
settings:

- Speed: 115200
- Data: 8 bits
- Parity: None
- Stop bits: 1

Flashing
========

Build and flash the :zephyr:code-sample:`hello_world` application:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: frdm_mcxn947t/mcxn947t/cpu0
   :goals: flash

Open a serial terminal and reset the board. The console displays:

.. code-block:: console

   *** Booting Zephyr OS build vX.Y.Z ***
   Hello World! frdm_mcxn947t/mcxn947t/cpu0

Building a Dual-Core Image
--------------------------

Dual-core samples use the ``frdm_mcxn947t/mcxn947t/cpu0`` target. Images built
for ``frdm_mcxn947t/mcxn947t/cpu1`` are loaded from flash and executed on the
second core when :kconfig:option:`CONFIG_SECOND_CORE_MCUX` is selected.

For an example of building for both cores with System Build, see
:zephyr_file:`samples/subsys/ipc/ipc_service/static_vrings`.

The :zephyr:code-sample:`mbox_data` sample can also be built with System Build:

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/mbox_data
   :board: frdm_mcxn947t/mcxn947t/cpu0
   :west-args: --sysbuild
   :goals: flash

Debugging
=========

Build and debug the :zephyr:code-sample:`hello_world` application:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: frdm_mcxn947t/mcxn947t/cpu0
   :goals: debug

Open a serial terminal and step through the application in the debugger. The
console displays:

.. code-block:: console

   *** Booting Zephyr OS build vX.Y.Z ***
   Hello World! frdm_mcxn947t/mcxn947t/cpu0

Debugging a Dual-Core Image
---------------------------

For dual-core builds, place the secondary core in a loop before attaching a
debugger. See `AN13264`_, section 4.2.3. The application note covers the
RT1170; a similar technique can be used here.

Troubleshooting
===============

.. include:: ../../common/segger-ecc-systemview.rst.inc

.. include:: ../../common/board-footer.rst.inc

.. _MCX-N947T SoC Website:
   https://www.nxp.com/products/MCX-N94T-N55T-N54T-N53T-N52T-N24T

.. _MCX-N947T Datasheet:
   https://www.nxp.com/docs/en/data-sheet/MCXNTP184M170F70.pdf

.. _MCX-N947T Reference Manual:
   https://www.nxp.com/webapp/Download?colCode=MCXNTP184M170F70RM

.. _FRDM-MCXN947T Website:
   https://www.nxp.com/design/design-center/development-boards-and-designs/FRDM-MCXN947T

.. _FRDM-MCXN947T User Guide:
   https://www.nxp.com/document/guide/getting-started-with-frdm-mcxn947t:GS-FRDM-MCXN947T

.. _FRDM-MCXN947T Board User Manual:
   https://www.nxp.com/webapp/Download?colCode=UM12018

.. _FRDM-MCXN947T Schematics:
   https://www.nxp.com/webapp/Download?colCode=SPF-97120

.. _AN13264:
   https://www.nxp.com/docs/en/application-note/AN13264.pdf
