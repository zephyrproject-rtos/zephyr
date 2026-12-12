.. SPDX-License-Identifier: Apache-2.0

.. zephyr:board:: glaz_big

Overview
********

Glaz Big is a 29.5 x 44 mm wireless module designed by A Blue Thing In
The Cloud (ABTC), Valencia, Spain. It integrates the Nordic Semiconductor
nRF54L15 SoC, the nRF7002 dual-band Wi-Fi 6 companion IC and the Qorvo
DW3110 HRP-UWB transceiver for ranging and positioning applications.

This board definition targets the solder-down module,
not a particular carrier board. The module requires a suitable carrier,
a regulated power supply and an external SWD debug probe. Development
kits, the datasheet and hardware integration resources are available
from the `Glaz Big product page`_.

Hardware
********

* Nordic nRF54L15 Arm Cortex-M33 application processor, up to 128 MHz
* 1.5 MB RRAM and 256 KB RAM (SoC capacities)
* Integrated Bluetooth Low Energy radio
* Nordic nRF7002, 2.4 GHz and 5 GHz Wi-Fi 6, connected over SPI
* Qorvo DW3110 HRP-UWB transceiver, channels 5 and 9, connected over SPI
* 34 castellated pads, including dedicated UWB GPIO connections
* External SWD programming and debugging interface
* Internal low-frequency RC oscillator

Supported Features
==================

.. zephyr:board-supported-hw::

The board targets the application core. The bare module does not provide
user LEDs, buttons, an external flash device or a dedicated UART console.
Carrier-specific peripherals must be defined in an application overlay.
The default console is SEGGER RTT through an external SWD probe.

The two companion ICs use separate hardware SPI controllers. Wi-Fi uses
SPIM00 and UWB uses SPIM30. The board defines the UWB SPI pin
configuration independently of the transceiver driver. The application supplies the transceiver node.

Connections and IOs
===================

The table shows the sequential 1--34 pad numbering in top
view, looking at the component and shield side with the antenna end at
the top. Pad 1 is at the top left.

See the datasheet on the `Glaz Big product page`_ for the pinout diagram.

.. list-table:: External pad mapping
   :header-rows: 1

   * - Left pad
     - Signal
     - Right pad
     - Signal
   * - 1
     - P2.10
     - 34
     - VCC
   * - 2
     - P0.01 *
     - 33
     - P1.03
   * - 3
     - P2.07
     - 32
     - VBAT
   * - 4
     - P2.09 *
     - 31
     - P2.06
   * - 5
     - SWDIO
     - 30
     - P1.02
   * - 6
     - SWDCLK
     - 29
     - GND
   * - 7
     - nRESET
     - 28
     - P1.13
   * - 8
     - P0.02 *
     - 27
     - P0.03 *
   * - 9
     - GND
     - 26
     - UWB_IO0
   * - 10
     - P2.08
     - 25
     - UWB_IO1
   * - 11
     - GND
     - 24
     - UWB_IO2
   * - 12
     - P1.12
     - 23
     - UWB_IO3
   * - 13
     - P1.09
     - 22
     - UWB_IO4
   * - 14
     - P1.10
     - 21
     - UWB_IO5
   * - 15
     - P0.04 *
     - 20
     - UWB_IO6
   * - 16
     - P0.00 *
     - 19
     - UWB_IO7
   * - 17
     - VCC
     - 18
     - GND

An asterisk marks an nRF54L15 GPIO connected to the internal DW3110.
These pins must not be assigned to carrier peripherals when the UWB
transceiver is fitted. The UWB_IO0 through UWB_IO7 pads are transceiver
GPIOs, not nRF54L15 GPIOs. Leave UWB_IO5 and UWB_IO6 undriven at reset
for the default SPI mode 0.

Connect VCC pads 17 and 34 and all ground pads (9, 11, 18 and 29).
VBAT (pad 32) is the Wi-Fi supply interface and is connected to VCC in
the standard assembly. Use a regulated nominal 3.3 V
supply with adequate transient response. Follow the released module
footprint, antenna clearance and carrier design guidance.

Internal Wi-Fi interface
------------------------

.. list-table:: nRF7002 interface (SPIM00)
   :header-rows: 1

   * - Signal
     - nRF54L15 GPIO
   * - SPI SCK
     - P2.01
   * - SPI MOSI
     - P2.02
   * - SPI MISO
     - P2.04
   * - SPI CS
     - P2.05
   * - IOVDD enable
     - P1.08
   * - BUCKEN
     - P1.06
   * - HOST IRQ
     - P1.14
   * - COEX REQ
     - P1.05
   * - COEX STATUS0
     - P1.07
   * - COEX GRANT
     - P1.04
   * - COEX STATUS1
     - P1.15

The SPI bus operates at 8 MHz. These connections are internal to the
module. No external Wi-Fi shield is required. The coexistence node
records the physical connections; coexistence operation is application
and driver dependent. The board retains the transmit-power settings of the Glaz Big
reference firmware. These are development settings, not measured
module RF limits or regulatory certification.

Internal UWB interface
-----------------------

.. list-table:: DW3110 interface (SPIM30)
   :header-rows: 1

   * - Signal
     - nRF54L15 GPIO
     - External pad
   * - SPI SCK
     - P0.00
     - 16
   * - SPI MOSI
     - P0.01
     - 2
   * - SPI MISO
     - P0.04
     - 15
   * - SPI CS (active low)
     - P0.02
     - 8
   * - RSTn (active low)
     - P2.09
     - 4
   * - IRQ (active high)
     - P0.03
     - 27

The module uses P0.04 for UWB MISO. P2.06 (pad 31)
is available to carrier applications. The SPI controller operates at
up to 8 MHz; the DW3110 driver starts at a lower rate during
initialization. RSTn is asserted using open drain and released to
high impedance; it must not be driven high. The IRQ is active high.
SPIM30 shares a hardware instance with other serial peripherals;
do not enable a competing peripheral instance.

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

Connect an external J-Link probe to SWDIO (pad 5), SWDCLK (pad 6),
target voltage reference, ground and, if available, nRESET (pad 7).
Power the module from its carrier. No USB-to-UART adapter is required
for the default RTT console.

Flashing
========

Build and flash the :zephyr:code-sample:`hello_world` sample using the
application-core target:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: glaz_big/nrf54l15/cpuapp
   :goals: build flash
   :flash-args: --runner jlink

Open a J-Link RTT terminal to view console output.

Debugging
=========

.. code-block:: console

   west debug -r jlink

Wi-Fi
=====

The onboard nRF7002 uses the upstream nRF70 driver. Fetch the required
firmware blobs as described in the Zephyr nRF7002 documentation. For
interactive testing, use the :zephyr:code-sample:`wifi-shell` sample
with an RTT shell backend. An application configuration fragment can
select ``CONFIG_SHELL_BACKEND_RTT=y`` and
``CONFIG_SHELL_BACKEND_SERIAL=n``. Enable ``CONFIG_GPIO=y`` and
``CONFIG_SPI=y`` in applications using the internal radio bus. Set the regulatory domain appropriate
for the actual location.

UWB
===

The `Glaz wireless modules repository`_ provides the DW3110 driver,
its Devicetree binding and NCS 3.3.0 hardware-tested initiator and
responder examples for double-sided two-way ranging, as well as an
integrated Bluetooth LE, Wi-Fi and UWB device-identification example.
The upstream board defines the physical SPI wiring independently of a
particular UWB driver. An application using an external driver must add
its corresponding transceiver node under ``&spi30``, with chip select
0, reset P2.09, interrupt P0.03 and maximum SPI frequency 8 MHz.
Enable GPIO and SPI in the application and use installation-specific
antenna delays and RF configuration.

References
**********

* `Glaz Big product page`_ (datasheet and hardware integration downloads)
* `Glaz Big hardware integration guide`_
* `Glaz wireless modules repository`_
* `Nordic nRF54L15 product information`_
* `Nordic nRF7002 product information`_
* `Qorvo DW3110 product information`_

.. _Glaz Big product page:
   https://abluethinginthecloud.com/modules/glaz-big/
.. _Glaz Big hardware integration guide:
   https://github.com/abluethinginthecloud/glaz-modules/tree/main/fw/boards/Glaz-Big
.. _Glaz wireless modules repository:
   https://github.com/abluethinginthecloud/glaz-modules
.. _Nordic nRF54L15 product information:
   https://www.nordicsemi.com/Products/nRF54L15
.. _Nordic nRF7002 product information:
   https://www.nordicsemi.com/Products/nRF7002
.. _Qorvo DW3110 product information:
   https://www.qorvo.com/products/p/DW3110
