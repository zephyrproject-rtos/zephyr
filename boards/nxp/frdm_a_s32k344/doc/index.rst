.. zephyr:board:: frdm_a_s32k344

Overview
********

`NXP FRDM-A-S32K344`_ is a development board for general-purpose industrial and
automotive applications. It features an `NXP S32K344`_ general-purpose automotive
microcontroller based on an Arm Cortex-M7 core (Lock-Step).

Hardware
********

- NXP S32K344

  - Arm Cortex-M7 (Lock-Step), 160 MHz (Max.)
  - 4 MB of program flash
  - 512KB (incl. 192KB TCM)
  - Error-Correcting Code (ECC) on all memories
  - Ethernet 100 Mbps, CAN FD, FlexIO, QSPI
  - 12-bit 1 Msps ADC, 16-bit eMIOS timer

- `NXP FS26 Safety System Basis Chip`_

More information about the hardware and design resources can be found at
`NXP FRDM-A-S32K344`_ website.

Supported Features
==================

.. zephyr:board-supported-hw::

UART console output, Ethernet, and PTP clock operation have been verified on
hardware. Other peripheral configurations have not been validated on this board.

Connections and IOs
===================

Each GPIO port is divided into two banks: low bank, from pin 0 to 15, and high
bank, from pin 16 to 31. For example, ``PTA2`` is the pin 2 of ``gpioa_l`` (low
bank), and ``PTA20`` is the pin 4 of ``gpioa_h`` (high bank).

The GPIO controller provides the option to route external input pad interrupts
to either the SIUL2 EIRQ or WKPU interrupt controllers, as supported by the SoC.
By default, GPIO interrupts are routed to SIUL2 EIRQ interrupt controller,
unless they are explicitly configured to be directed to the WKPU interrupt
controller, as outlined in :zephyr_file:`dts/bindings/gpio/nxp,siul2-gpio.yaml`.

To find information about which GPIOs are compatible with each interrupt
controller, refer to the device reference manual.

.. note::

   It is important to highlight that the current board configuration lacks
   support for wake-up events and power-management features. WKPU functionality
   is restricted solely to serving as an interrupt controller.

LEDs
----

The FRDM-A-S32K344 board has one user RGB LED:

=======================  =====  =====  ===================================
Devicetree node          Color  Pin    Pin Functions
=======================  =====  =====  ===================================
led0 / user_led1_red     Red    PTA29  EMIOS1 CH12
led1 / user_led1_green   Green  PTA30  EMIOS1 CH13
led2 / user_led1_blue    Blue   PTA31  FXIO D0 / EMIOS1 CH14
=======================  =====  =====  ===================================

Buttons
-------

The FRDM-A-S32K344 board has two user buttons:

=======================  =====  =====  ==============
Devicetree node          Label  Pin    Pin Functions
=======================  =====  =====  ==============
sw0 / user_button_1      SW2    PTB26  WKUP41
sw1 / user_button_2      SW3    PTB19  WKUP38
=======================  =====  =====  ==============

System Clock
============

The Arm Cortex-M7 (Lock-Step) is configured to run at 160 MHz.

Serial Console
==============

By default, the serial console is provided through ``lpuart6`` on the on-board
OpenSDA debugger (K26 MCU) via the USB-C connector ``J11``.

=========  =====  ============
Connector  Pin    Pin Function
=========  =====  ============
J11        PTA16  LPUART6_TX
J11        PTA15  LPUART6_RX
=========  =====  ============

Console Output
--------------

.. note::

   The on-board OpenSDA debugger comes with `P&E Micro`_ firmware for flashing
   via `NXP S32 Design Studio`_ and provides a CDC serial console at 115200 8N1.

.. code-block:: console

   *** Booting Zephyr OS build ... ***
   Hello World! frdm_a_s32k344/s32k344

CAN
===

FRDM-A-S32K344 exposes ``flexcan0`` through an on-board `NXP TJA1043`_ High-Speed
CAN Transceiver with Standby mode, routed to connector ``J15``. CAN FD is
supported up to 5 Mbit/s.

===============  =======  ===============  ================
Devicetree node  Pin      Pin Function     Bus Connector
===============  =======  ===============  ================
flexcan0         | PTA6   | PTA6_CAN0_RX   | J15-1 (CANH)
                 | PTA7   | PTA7_CAN0_TX   | J15-2 (CANL)
===============  =======  ===============  ================

Additional TJA1043 control lines (see `UM12406`_ Table 11):

=========  ==========  ==========  ==============================
Signal     Pin         Default     Description
=========  ==========  ==========  ==============================
CAN0_ERRN  PTA11       routed      TJA1043 error output
CAN0_EN    PTC21       routed      TJA1043 mode-select EN
CAN0_STB   PTC20       routed      TJA1043 standby STB
CAN0_INH   FS26 WAKE1  not routed  CAN wake-up path to FS26 WAKE1
CAN0_WAKE  PTE25       not routed  TJA1043 local wake-up input
=========  ==========  ==========  ==============================

.. note::
   CAN signals are referenced to the VSUP voltage rail. By default, when
   using the FS26 VBOOST feature, these lines are referenced to 8 V.
   If power delivery is enabled, it is recommended to supply 9 V, 12 V,
   or 15 V. In such cases, VSUP will follow the input voltage level
   accordingly.

``flexcan0`` is configured with ``number-of-mb = <96>`` in
``dts/arm/nxp/s32/nxp_s32k344_m7.dtsi``. Each 512-byte RAM region holds
32 classic CAN MBs or 7 CAN FD MBs, giving the following effective counts:

===============  ===========  ==========  ======  ======================
Devicetree node  Mode         MB size     MBs     Calculation
===============  ===========  ==========  ======  ======================
flexcan0         Classic CAN  8 bytes     96      3 regions × 32
flexcan0         CAN FD       64 bytes    21      96 × 7 / 32
===============  ===========  ==========  ======  ======================

Set the RX filter count per instance using the ``max-filters`` devicetree
property. When omitted, the driver falls back to
:kconfig:option:`CONFIG_CAN_MCUX_FLEXCAN_MAX_FILTERS` (default 13 for
classic CAN, 5 for CAN FD). ``max-filters`` must be smaller than the
effective MB count.

.. note::
   The `NXP FRDM-A-S32K344`_ board already includes an on-board 120 Ohm
   split termination network (two 60.4 Ohm resistors, R176 and R178) for
   the CAN interface (J15). Therefore, no external termination is required
   when this board is connected at the ends of a CAN bus.

I2C
===

I2C is provided through the LPI2C interface. On the FRDM-A-S32K344 board,
the I2C pins are routed by default to the on-board sensors and USB Power Delivery controllers.

=========  ====  ====================
Interface  Pin   Pin Function
=========  ====  ====================
LPI2C      PTC7  LPI2C_SCL
LPI2C      PTC6  LPI2C_SDA
=========  ====  ====================

The following on-board components are connected to this I2C bus:

* **NXP FXLS8964AF**: Automotive Accelerometer
* **NXP P3T1750**: Automotive Temperature Sensor
* **NXP PTN5110 & NX20P3483**: USB Power Delivery PHY and Power Switch

ADC
===

ADC is provided through 12-bit ADC SAR controller with 3 instances, each supporting up to
24 channels. ADC channels are divided into 3 groups (precision, standard and external).

.. note::
   All channels of an instance only run on 1 group channel at the same time.

FS26 SBC Watchdog
=================

On normal operation after the board is powered on, there is a window of 256 ms
on which the FS26 watchdog must be serviced with a good token refresh, otherwise
the watchdog will signal a reset to the MCU. This board configuration enables
the FS26 watchdog driver that handles this initialization.

External Flash
==============

The board has an external Winbond W25Q64J QSPI flash.
Applications run from internal flash by default.

Ethernet
========

This board features a single instance of Ethernet Media Access Controller (EMAC)
interfacing with a `KSZ8091RNDIA`_ 100BASE-T Ethernet PHY.

The Ethernet signals are routed directly to the on-board RJ45 connector (J7),
enabling robust network communication and evaluation for automotive and industrial applications.

Programming and Debugging
=========================

.. zephyr:board-supported-runners::

Applications for the ``frdm_a_s32k344`` board can be built in the usual way as
documented in :ref:`build_an_application`.

Use the `SEGGER J-Link`_ west runner to flash this board. See
:ref:`jlink-debug-host-tools` to set up the required host tools.

Flashing
========

Run the ``west flash`` command to flash the application using SEGGER J-Link.

Debugging
=========

The reset switch ``SW4`` allows a manual reset of the S32K344 MCU. While reset is
asserted, the reset indicator LED ``D17`` stays lit.

Debugging with ``west debug`` has not been verified on this board.

Configuring a Console
=====================

We will use the on-board OpenSDA interface as a USB-to-serial adapter for the
serial console, reached through the USB-C connector ``J11``.

Use the following settings with your serial terminal of choice (minicom, putty, etc.):

- Speed: 115200
- Data: 8 bits
- Parity: None
- Stop bits: 1

.. include:: ../../common/board-footer.rst.inc

References
**********

.. target-notes::

.. _NXP FRDM-A-S32K344:
   https://www.nxp.com/design/design-center/development-boards-and-designs/FRDM-A-S32K344

.. _NXP S32K344:
   https://www.nxp.com/products/processors-and-microcontrollers/s32-automotive-platform/s32k-auto-general-purpose-mcus/s32k3-microcontrollers-for-automotive-general-purpose:S32K3

.. _NXP FS26 Safety System Basis Chip:
   https://www.nxp.com/products/power-management/pmics-and-sbcs/safety-sbcs/safety-system-basis-chip-with-low-power-fit-for-asil-d:FS26

.. _NXP TJA1043:
   https://www.nxp.com/products/interfaces/can-transceivers/can-with-flexible-data-rate/high-speed-can-transceiver-with-standby-and-sleep-mode:TJA1043

.. _UM12406:
   https://docs.nxp.com/bundle/UM12406/page/topics/Overview.html

.. _KSZ8091RNDIA:
   https://www.microchip.com/en-us/product/ksz8091

.. _P&E Micro:
   https://www.pemicro.com/opensda/

.. _NXP S32 Design Studio:
   https://www.nxp.com/design/design-center/software/automotive-software-and-tools/s32-design-studio-ide:S32DS

.. _SEGGER J-Link:
   https://wiki.segger.com/NXP_S32K3xx
