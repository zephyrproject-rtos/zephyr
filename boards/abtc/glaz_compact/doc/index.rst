.. SPDX-License-Identifier: Apache-2.0

.. zephyr:board:: glaz_compact

Overview
********

Glaz Compact is a 19.5 x 35.5 mm wireless module from A Blue Thing In The
Cloud (ABTC). It combines the Nordic Semiconductor nRF54L15 SoC and the
nRF7002 dual-band Wi-Fi 6 companion IC. This board definition targets
revision D of the solder-down module, not a particular carrier board.

The module requires a suitable carrier, a regulated power supply and an
external SWD debug probe. Development kits and the module documentation
are available from the `Glaz Compact product page`_.

Hardware
********

* Nordic nRF54L15 Arm Cortex-M33 application processor, up to 128 MHz
* 1.5 MB RRAM and 256 KB RAM (SoC capacities)
* Integrated Bluetooth Low Energy radio
* Nordic nRF7002, 2.4 GHz and 5 GHz Wi-Fi 6, connected over SPI
* 34 castellated pads, including 18 exposed application GPIOs
* External SWD programming and debugging interface
* Internal low-frequency RC oscillator

Supported Features
==================

.. zephyr:board-supported-hw::

The board targets the application core. The bare module does not provide
user LEDs, buttons, an external flash device or a dedicated UART console.
Carrier-specific peripherals must be defined in an application overlay.
The internal nRF7002 SPI instance and its GPIOs are reserved for Wi-Fi.
The default console is SEGGER RTT through an external SWD probe.

Connections and IOs
===================

The table lists the revision D pads in top view, looking at the component
and shield side with the antenna end at the top. L and R designate the
left and right pad banks respectively; they are numbered independently.
These are integration-guide identifiers, not sequential footprint numbers.

.. list-table:: Revision D external pad mapping
   :header-rows: 1

   * - Left pad
     - Signal
     - Right pad
     - Signal
   * - L17
     - VCC
     - R1
     - GND
   * - L16
     - VCC
     - R2
     - NC
   * - L15
     - P1.09
     - R3
     - NC
   * - L14
     - P1.12
     - R4
     - VBAT
   * - L13
     - GND
     - R5
     - VCC
   * - L12
     - P1.02
     - R6
     - P1.00
   * - L11
     - P2.07
     - R7
     - P1.03
   * - L10
     - VCC
     - R8
     - P1.01
   * - L9
     - P2.10
     - R9
     - GND
   * - L8
     - SWDCLK
     - R10
     - GND
   * - L7
     - SWDIO
     - R11
     - P2.06
   * - L6
     - nRESET
     - R12
     - P2.09
   * - L5
     - P0.01
     - R13
     - P2.08
   * - L4
     - P0.02
     - R14
     - VCC
   * - L3
     - P0.03
     - R15
     - P0.04
   * - L2
     - P0.00
     - R16
     - P1.13
   * - L1
     - GND
     - R17
     - P1.10

Connect the supply and ground pads according to the module documentation.
In the standard revision D assembly VBAT is connected to VCC. Leave the
NC pads unconnected. Use the manufacturer-approved carrier land pattern
and antenna clearance for the actual module revision.

Internal Wi-Fi interface
------------------------

.. list-table:: nRF7002 interface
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
module. No external nRF7002 shield is required. The coexistence node
records the physical connections; coexistence operation is application
and driver dependent. Wi-Fi transmit power limits in this board
configuration are conservative development settings, not measured module
RF performance or regulatory certification.

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

Connect an external J-Link probe to SWDIO (L7), SWDCLK (L8), target
voltage reference, ground and, if available, nRESET (L6). Power the module
from its carrier. No USB-to-UART adapter is required for the default RTT
console.

Flashing
========

Build and flash the :zephyr:code-sample:`hello_world` sample using the
application-core target:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: glaz_compact/nrf54l15/cpuapp
   :goals: build flash
   :flash-args: --runner jlink

Open a J-Link RTT terminal to view the console output. The revision can
also be selected explicitly as ``glaz_compact@D/nrf54l15/cpuapp``.

Debugging
=========

Start a debugging session with the J-Link runner:

.. code-block:: console

   west debug -r jlink

Wi-Fi
=====

The onboard nRF7002 uses the upstream nRF70 driver. Fetch the required
firmware blobs as described in the Zephyr nRF7002 documentation. For
interactive testing, use the :zephyr:code-sample:`wifi-shell` sample
with an RTT shell backend. An application configuration fragment can
select ``CONFIG_SHELL_BACKEND_RTT=y`` and
``CONFIG_SHELL_BACKEND_SERIAL=n``. Set the regulatory domain appropriate
for the actual location. An application may define its own UART console
on exposed GPIOs instead.

References
**********

* `Glaz Compact product page`_ (datasheet and hardware integration downloads)
* `Glaz Compact hardware integration guide`_
* `Nordic nRF54L15 product information`_
* `Nordic nRF7002 product information`_

.. _Glaz Compact product page:
   https://abluethinginthecloud.com/modules/glaz-compact/
.. _Glaz Compact hardware integration guide:
   https://github.com/abluethinginthecloud/glaz-modules/tree/main/fw/boards/Glaz-Compact
.. _Nordic nRF54L15 product information:
   https://www.nordicsemi.com/Products/nRF54L15
.. _Nordic nRF7002 product information:
   https://www.nordicsemi.com/Products/nRF7002
