.. zephyr:board:: de0_nano_soc

Overview
********

The Terasic DE0-Nano-SoC (also sold as the Atlas-SoC kit) is a development
board built around an Intel (Altera) Cyclone V SE 5CSEMA4U23C6N SoC FPGA.
Zephyr runs on one Cortex-A9 core of the Hard Processor System (HPS).

Hardware
********

- Cyclone V SE SoC: dual-core ARM Cortex-A9 MPCore at 925 MHz, 40K logic
  elements FPGA
- 1 GiB DDR3 SDRAM on the HPS side
- Micro SD card socket (boot medium)
- USB-UART (FTDI FT232R) on the HPS UART0, mini-USB connector
- On-board USB-Blaster II JTAG
- ADXL345 3-axis accelerometer (G-sensor) on HPS I2C0
- Gigabit Ethernet, USB 2.0 OTG, LTC connector, user LED and push button
  on the HPS; LEDs, switches, buttons, ADC and two 40-pin headers on the FPGA

Supported Features
==================

.. zephyr:board-supported-hw::

.. note::

   The table lists both Cortex-A9 cores, but Zephyr currently runs on
   core 0 only. SMP is not supported.

Connections and IOs
===================

The console is on HPS UART0, available as a USB serial port on the mini-USB
connector (115200 baud, 8N1).

The ADXL345 accelerometer is connected to HPS I2C0 at 7-bit address ``0x53``
(``0xA6``/``0xA7`` in the board manual). It is available through the
``accel0`` devicetree alias. Its INT1 output (HPS GPIO61) is not used.

The user LED (HPS GPIO53) and the user push button (HPS GPIO54) are connected
to pins 24 and 25 of the ``gpio1`` controller. They are available through the
``led0`` and ``sw0`` devicetree aliases.

Memory map
----------

Zephyr is linked to run from DDR3 at address ``0x01000000``. The first 16 MiB
of the SDRAM are left to the bootloader.

U-Boot leaves the PL310 L2 cache enabled. Zephyr does not support it yet on
this board, so the board initialization code cleans and disables it at boot.

Programming and Debugging
*************************

The board boots U-Boot from the micro SD card (the ``socfpga_de0_nano_soc``
U-Boot configuration). Zephyr is started from the U-Boot prompt, either from
the SD card or over JTAG.

.. note::

   U-Boot v2026.07 and v2026.10 need commit ``82a682fa1367`` ("arm: socfpga:
   fix dead guard on board_spl_mmc_get_uboot_raw_sector()"). Without it, the
   SPL hangs before loading U-Boot from the SD card.

Here is an example for the :zephyr:code-sample:`hello_world` application.

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: de0_nano_soc
   :goals: build

Running from the SD card
========================

Copy :file:`build/zephyr/zephyr.bin` to the FAT partition of the SD card, then
at the U-Boot prompt run:

.. code-block:: console

   => fatload mmc 0:1 0x01000000 zephyr.bin
   => dcache flush
   => dcache off
   => icache off
   => go <entry point>

The entry point is given by ``readelf -h build/zephyr/zephyr.elf``.

The U-Boot caches must be turned off before jumping to Zephyr, which sets up
its own MMU and caches.

Running over JTAG
=================

The on-board USB-Blaster II JTAG chain has the FPGA first, then the HPS debug
access port. First turn off the caches at the U-Boot prompt:

.. code-block:: console

   => dcache flush
   => dcache off
   => icache off

OpenOCD has no configuration file for this board, and its Cyclone V target
file expects the HPS debug access port first in the chain. Save the following
as :file:`de0_nano_soc.cfg`, setting the path to the USB-Blaster II firmware
shipped with Quartus:

.. code-block:: tcl

   source [find interface/altera-usb-blaster2.cfg]
   usb_blaster firmware /path/to/quartus/linux64/blaster_6810.hex

   adapter speed 1000

   jtag newtap fpgasoc fpga -irlen 10 -expected-id 0x02d010dd
   jtag newtap fpgasoc cpu -irlen 4 -expected-id 0x4ba00477

   dap create fpgasoc.dap -chain-position fpgasoc.cpu
   target create fpgasoc.cpu.0 cortex_a -dap fpgasoc.dap -coreid 0 -dbgbase 0x80110000

Start OpenOCD, then connect to its prompt from another terminal:

.. code-block:: console

   openocd -f de0_nano_soc.cfg
   telnet localhost 4444

Then load and start :file:`zephyr.elf` from the OpenOCD prompt:

.. code-block:: console

   > halt
   > load_image build/zephyr/zephyr.elf
   > reg cpsr 0x1d3
   > resume <entry point>

You should see the following message on the console:

.. code-block:: console

   Hello World! de0_nano_soc/cyclonev

References
**********

- `Terasic DE0-Nano-SoC`_
- `Cyclone V Hard Processor System Technical Reference Manual`_

.. _Terasic DE0-Nano-SoC:
   https://www.terasic.com.tw/cgi-bin/page/archive.pl?Language=English&No=941

.. _Cyclone V Hard Processor System Technical Reference Manual:
   https://www.intel.com/content/www/us/en/docs/programmable/683126/
