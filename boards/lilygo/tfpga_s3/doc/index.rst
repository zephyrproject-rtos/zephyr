.. zephyr:board:: tfpga_s3

Overview
********

The T-FPGA is an M.2-format development module from LILYGO that combines an
Espressif ESP32-S3 microcontroller with a Gowin GW1NSR-LV4 FPGA on a single
carrier. The ESP32-S3 acts as the host processor: it runs Zephyr, manages
power sequencing for the FPGA through an onboard AXP2101 PMIC, and
communicates with the FPGA fabric over six dedicated lines. The
module ships together with a breakout carrier board that exposes four Pmod
connectors, a 20-pin expansion header, and an 18650 battery holder.

This board is intended for applications that pair a Wi-Fi/BLE-capable MCU
with reconfigurable logic, such as sensor front-ends, protocol bridges, or
FPGA-accelerated workloads.

See the `LILYGO T-FPGA product page`_ and the `LILYGO T-FPGA GitHub repository`_
for schematics and example designs.

Hardware
********

- Espressif ESP32-S3: dual-core Xtensa LX7 @ up to 240 MHz
- 512 KB SRAM, 8 MB PSRAM, 16 MB flash
- Gowin GW1NSR-LV4CQN48PC6/I5 FPGA: 4,608 4-input LUTs, integrated 64 Mb
  PSRAM and 64 Mb HyperRAM, 32 Mb NOR flash
- Cortex-M3 Embedded MCU, 16KB SRAM, 32KB Flash
- GWU2X USB-to-JTAG bridge for FPGA configuration and debug
- AXP2101 power management IC, used to sequence and switch the voltage of
  the FPGA's independent I/O bank supplies
- 2.4 GHz Wi-Fi and Bluetooth 5.0 LE
- 2x USB Type-C connectors:

    - ESP32-S3 serial, JTAG and OTG
    - GWU2X USB-JTAG bridge for the FPGA

- Six ESP32-S3 to FPGA lines (CS, SCK, D0-D3), set up as SPI by default
- M.2 Key-B edge connector
- Carrier board:

    - 4x Pmod headers
    - 20-pin I/O header
    - 18650 battery holder

Supported Features
==================

.. zephyr:board-supported-hw::

FPGA Power and IO Bank Reference Voltage
========================================

Before the FPGA can be programmed or communicate over USB, the ESP32-S3
must first power up and configure the AXP2101 PMIC so that the FPGA's I/O
banks are supplied with the correct voltages.

The board devicetree enables the 3.3 V VDD, supply at boot.
The ESP32-S3 must therefore be powered and running Zephyr before the FPGA
can be used.

All the FPGA I/O bank supplies are off by default. Enable them from the
application with the regulator API, or at boot with a devicetree overlay.


System Requirements
*******************

.. include:: ../../../espressif/common/system-requirements.rst
   :start-after: espressif-system-requirements

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

.. include:: ../../../espressif/common/building-flashing.rst
   :start-after: espressif-building-flashing

.. include:: ../../../espressif/common/board-variants.rst
   :start-after: espressif-board-variants

Debugging
=========

.. include:: ../../../espressif/common/openocd-debugging.rst
   :start-after: espressif-openocd-debugging

Gowin GW1NSR-4C Specifics
#########################

The GW1NSR-4C has a Cortex-M3 Hard IP integrated with the FPGA called EMCU.
It provides the Arm core, NVIC and SysTick with AHB.

Everything else from a SoC point of view needs to be built into
the FPGA fabric and for that we use the LiteX ecosystem and target
the litex_gw1ns4c_emcu SoC.

System Requirements
*******************

OpenSource Tools
================

LiteX stack installed including litex-boards along with the Apicula toolchain and openFPGAloader.

- `LiteX Installation`_
- `Apicula Installation`_
- `openFPGAloader`_

Closed Source Tools
===================

The openFPGAloader has issues interfacing with the GWU2X USB-JTAG bridge which seems to be generally broken.
The proprietary programmer is needed to erase the embFlash first before flashing the mcufw and bitstream with
openFPGALoader. However just flashing directly with the proprietary programmer doesn't seem to work. So we
are stuck with using both fo this particular USB-JTAG chip.

- `Gowin Programmer`_: Just downloading the Programmer with Education License should suffice.

Building The FPGA Bitstream and Firmware
****************************************

.. code-block:: bash

    python3 -m litex_boards.targets.lilygo_t_fpga --build

.. zephyr-app-commands::
   :zephyr-app: samples/boards/lilygo/tfpga_s3/fpga_regulator
   :board: tfpga_s3/litex_gw1ns4c_emcu
   :goals: build

Build and Flash the FPGA Regulator Sample
*****************************************

Build and Flash the FPGA regulator sample application on te ESP32-S3 procpu to start the correct power rails for the FPGA.

.. zephyr-app-commands::
   :zephyr-app: samples/boards/lilygo/tfpga_s3/fpga_regulator
   :board: tfpga_s3/esp32s3/procpu
   :goals: build flash

Flash the FPGA Bitstream and Zephyr Firmware
********************************************

.. code-block:: bash

    openFPGALoader --board lilygo-t-fpga --freq 500000 --write-flash --bitstream <litex_build_root>/lilygo_t_fpga/gateware/lilygo_t_fpga.fs --mcufw <zephyr_build_root>/zephyr/zephyr.bin --verbose

You should now see a Blinking RED LED and the Serial port on IOR17A and IOR17B come alive.

References
**********

.. target-notes::

.. _`LILYGO T-FPGA GitHub repository`: https://github.com/Xinyuan-LilyGO/T-FPGA
.. _`LILYGO T-FPGA product page`: https://www.lilygo.cc/products/t-fpga
.. _`LiteX Installation`: https://github.com/enjoy-digital/litex/wiki/Installation
.. _`Apicula Installation`: https://github.com/yosyshq/apicula
.. _`openFPGAloader`: https://github.com/trabucayre/openFPGALoader
.. _`Gowin Programmer`: https://www.gowinsemi.com/en/support/download_eda/
