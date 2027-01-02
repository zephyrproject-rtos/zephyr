.. zephyr:board:: tang_nano_4k

Overview
********

The `Sipeed Tang Nano 4K`_ is a small FPGA development board based on the Gowin
GW1NSR-LV4C device.

The GW1NSR-4C has a Cortex-M3 Hard IP integrated with the FPGA called EMCU.
It provides the Arm core, NVIC and SysTick over AHB.

Everything else from a SoC point of view needs to be built into
the FPGA fabric and for that we use the `LiteX`_. ecosystem and target
the ``litex_gw1ns4c_emcu`` SoC.

Hardware
********

- Gowin GW1NSR-LV4CQN48PC6/I5 FPGA

  - 4608 LUT4 and 3456 flip-flops
  - 180 Kbit block SRAM
  - 2 PLLs
  - 64 Mbit PSRAM in package
  - Arm Cortex-M3 hard core

    - 32 KB internal flash
    - Up to 16 KB SRAM, taken from the FPGA block SRAM

- 32 Mbit SPI NOR flash
- 27 MHz crystal oscillator
- Onboard USB-JTAG programmer (BL702)
- HDMI connector
- DVP camera connector
- 1 user LED
- 2 push buttons

Supported Features
==================

.. zephyr:board-supported-hw::

Connections and IOs
===================

The pin assignments below are those of the LiteX ``sipeed_tang_nano_4k`` platform.

.. list-table::
   :header-rows: 1

   * - Function
     - FPGA pin
   * - 27 MHz clock
     - 45
   * - User LED
     - 10
   * - Button, resets the SoC (active low)
     - 14
   * - Button (active low)
     - 15
   * - UART RX
     - 44
   * - UART TX
     - 46

System Requirements
*******************

OpenSource Tools
================

LiteX stack installed including litex-boards along with the Apicula toolchain and openFPGAloader.

- `LiteX Installation`_
- `Apicula Installation`_
- `openFPGAloader`_

Building The FPGA Bitstream and Firmware
****************************************

.. code-block:: bash

    python3 -m litex_boards.targets.sipeed_tang_nano_4k --cpu-type=gowin_emcu --toolchain=apicula --build

.. zephyr-app-commands::
   :zephyr-app: samples/basic/blinky
   :board: tang_nano_4k
   :goals: build

Flash the FPGA Bitstream and Zephyr Firmware
********************************************

.. code-block:: bash

    openFPGALoader --board tangnano4k --write-flash --bitstream <litex_build_root>/sipeed_tang_nano_4k/gateware/sipeed_tang_nano_4k.fs --mcufw <zephyr_build_root>/zephyr/zephyr.bin --verbose

You should now see a Blinking RED LED and the Serial port come alive.

References
**********

.. target-notes::

.. _Sipeed Tang Nano 4K: https://wiki.sipeed.com/hardware/en/tang/Tang-Nano-4K/Nano-4K.html
.. _LiteX: https://github.com/enjoy-digital/litex
.. _`LiteX Installation`: https://github.com/enjoy-digital/litex/wiki/Installation
.. _`Apicula Installation`: https://github.com/yosyshq/apicula
.. _`openFPGAloader`: https://github.com/trabucayre/openFPGALoader
