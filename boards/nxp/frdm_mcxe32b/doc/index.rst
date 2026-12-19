.. zephyr:board:: frdm_mcxe32b

Overview
********
The FRDM-MCXE32B board is a design and evaluation platform based on the NXP
MCXE32B microcontroller (MCU). The NXP MCXE32B MCU is based on dual Arm
Cortex-M7 cores, running at speeds of up to 160 MHz with a 2.97 to 5.5V supply.

Hardware
********

- MCXE32B dual Arm Cortex-M7 microcontroller running up to 160 MHz
- 4MB dual-bank on chip Flash
- 320KB SRAM + 192KB TCM
- On-board MCU-Link debugger with CMSIS-DAP
- Arduino Header, mikroBUS

For more information about the MCXE32B SoC and FRDM-MCXE32B board, refer to the
NXP product documentation.

Supported Features
==================

.. zephyr:board-supported-hw::

Connections and IOs
===================

Each GPIO port is divided into two banks: low bank, from pin 0 to 15, and high
bank, from pin 16 to 31. For example, ``PTA2`` is the pin 2 of ``gpioa_l`` (low
bank), and ``PTA20`` is the pin 4 of ``gpioa_h`` (high bank).

The GPIO controller provides the option to route external input pad interrupts
to either the SIUL2 EIRQ or WKPU interrupt controllers, as supported by the SoC.
By default, GPIO interrupts are routed to SIUL2 EIRQ interrupt controller,
unless they are explicity configured to be directed to the WKPU interrupt
controller, as outlined in :zephyr_file:`dts/bindings/gpio/nxp,siul2-gpio.yaml`.

To find information about which GPIOs are compatible with each interrupt
controller, refer to the device reference manual.

+-------+-------------+---------------------------+
| Name  | Function    | Usage                     |
+=======+=============+===========================+
| PTC16 | GPIO        | Red LED                   |
+-------+-------------+---------------------------+
| PTB22 | GPIO        | Green LED                 |
+-------+-------------+---------------------------+
| PTC14 | GPIO        | Blue LED                  |
+-------+-------------+---------------------------+
| PTD5  | GPIO/EIRQ13 | User button (SW3)         |
+-------+-------------+---------------------------+
| PTE3  | LPUART5_RX  | UART Console              |
+-------+-------------+---------------------------+
| PTE14 | LPUART5_TX  | UART Console              |
+-------+-------------+---------------------------+
| PTB4  | EMAC        | Ethernet MDIO             |
+-------+-------------+---------------------------+
| PTB5  | EMAC        | Ethernet MDC              |
+-------+-------------+---------------------------+
| PTC0  | EMAC        | Ethernet RMII RXD1        |
+-------+-------------+---------------------------+
| PTC1  | EMAC        | Ethernet RMII RXD0        |
+-------+-------------+---------------------------+
| PTC2  | EMAC        | Ethernet RMII TXD0        |
+-------+-------------+---------------------------+
| PTC3  | GPIO        | Ethernet PHY reset        |
+-------+-------------+---------------------------+
| PTC17 | EMAC        | Ethernet RMII RX_DV       |
+-------+-------------+---------------------------+
| PTD7  | EMAC        | Ethernet RMII TXD1        |
+-------+-------------+---------------------------+
| PTD11 | EMAC        | Ethernet RMII REF_CLK     |
+-------+-------------+---------------------------+
| PTD12 | EMAC        | Ethernet RMII TX_EN       |
+-------+-------------+---------------------------+

Ethernet
========

The board carries a Microchip LAN8741 10/100 Mbit/s PHY on MDIO address 0,
connected to the MCXE32B EMAC over RMII. The EMAC is a Synopsys DesignWare
Ethernet QoS core and is driven by the generic
:zephyr_file:`drivers/ethernet/dwc_mac` driver. Ethernet is available on
CPU0 only.

The PHY sources the 50 MHz RMII reference clock, which the SoC takes in on
``PTD11`` and divides by two to clock the MAC's MII side. The PHY reset is
driven from ``PTC3``.

System Clock
============

The MCXE32B SoC is configured to use PLL running at 160MHz as a source for
the system clock.

Serial Port
===========

The MCXE32B LPUART5 is used for the console.

Power Management
================

The only low-power mode is standby, exposed through :c:func:`sys_poweroff`
on CPU0 with :kconfig:option:`CONFIG_POWEROFF`. Wake-up causes a functional
reset, not a resume. Only the 32 KiB standby SRAM retains its contents.

Before power-off, applications must cooperatively stop CPU1 and gate its clock,
and stop peripheral and DMA activity. The power-off hook rejects an enabled
CPU1 rather than interrupting its work.

RTC timeout and WKPU-capable GPIO inputs can wake the device. Configure GPIO
interrupts through WKPU with ``NXP_SIUL2_GPIO_INT_WKPU`` and ``GPIO_INT_WAKEUP``.
This arms the wake-up request and retains the input pad configuration. PTD5
(SW3) is not a WKPU input. The
:zephyr:code-sample:`frdm-mcxe31b-system-off` sample demonstrates RTC and PTE0
(Arduino D12) wake-up, including a sysbuild dual-core shutdown handshake.

QSPI Flash
==========

The FRDM-MCXE32B board is populated with an on-board Winbond W25Q64
(64 Mbit) QSPI NOR flash. The QSPI data and clock signals are not connected
to the flash by default, so the ``w25q64`` node is disabled on the default
board target and enabled by the ``w25q64`` board revision. The QSPI pins are
shared with the Ethernet RMII interface and the PHY reset.

.. note::
   In order to use the on-board QSPI flash, populate resistors R121, R126,
   R128, R129, R130, R131 and R133, and remove resistors R153 and R154.

Once the rework is done, build for the ``frdm_mcxe32b@w25q64/mcxe32b/cpu0``
target to exercise the flash with the MSPI flash sample
(``samples/drivers/mspi/mspi_flash``):

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/mspi/mspi_flash
   :board: frdm_mcxe32b@w25q64/mcxe32b/cpu0
   :goals: flash

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

Build and flash applications as usual (see :ref:`build_an_application` and
:ref:`application_run` for more details).

Configuring a Debug Probe
=========================

A debug probe is used for both flashing and debugging the board. This board is
configured by default to use the MCU-Link CMSIS-DAP Onboard Debug Probe.

Using LinkServer
----------------

Linkserver is the default runner for this board, and supports the factory
default MCU-Link firmware. Follow the instructions in
:ref:`mcu-link-cmsis-onboard-debug-probe` to reprogram the default MCU-Link
firmware. This only needs to be done if the default onboard debug circuit
firmware was changed. To put the board in ``ISP mode`` to program the firmware,
short jumper JP3.

Using J-Link
------------

There are two options. The onboard debug circuit can be updated with Segger
J-Link firmware by following the instructions in
:ref:`mcu-link-jlink-onboard-debug-probe`.
To be able to program the firmware, you need to put the board in ``ISP mode``
by shorting the jumper JP3.
The second option is to attach a :ref:`jlink-external-debug-probe` to the
10-pin SWD connector (J14) of the board.
For both options use the ``-r jlink`` option with west to use the jlink runner.

.. code-block:: console

   west flash -r jlink

Configuring a Console
=====================

Connect a USB cable from your PC to J13, and use the serial terminal of your choice
(minicom, putty, etc.) with the following settings:

- Speed: 115200
- Data: 8 bits
- Parity: None
- Stop bits: 1

Flashing
========

Here is an example for the :zephyr:code-sample:`hello_world` application.

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: frdm_mcxe32b/mcxe32b/cpu0
   :goals: flash

Open a serial terminal, reset the board (press the RESET button), and you should
see the following message in the terminal:

.. code-block:: console

   *** Booting Zephyr OS build v4.4.0-xxxx-gxxxxxxxxxxxx ***
   Hello World! frdm_mcxe32b/mcxe32b/cpu0

Debugging
=========

Here is an example for the :zephyr:code-sample:`hello_world` application.

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: frdm_mcxe32b/mcxe32b/cpu0
   :goals: debug

Open a serial terminal, step through the application in your debugger, and you
should see the following message in the terminal:

.. code-block:: console

   *** Booting Zephyr OS build v4.4.0-xxxx-gxxxxxxxxxxxx ***
   Hello World! frdm_mcxe32b/mcxe32b/cpu0

Troubleshooting
===============

.. include:: ../../common/segger-ecc-systemview.rst.inc

.. include:: ../../common/board-footer.rst.inc
