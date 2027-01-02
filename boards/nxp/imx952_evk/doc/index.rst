.. zephyr:board:: imx952_evk

Overview
********

The i.MX952 EVK board is a platform designed to show the
most commonly used features of the i.MX 952 automotive applications processor.
It is an entry-level development board, which helps developers to get familiar
with the processor before investing a large amount of resources in more
specific designs. The i.MX952 device on the board comes in a compact
19 x 19 mm/15 x 15 mm package.

Hardware
********

- i.MX 952 automotive applications processor

  - The processor integrates up to four Arm Cortex-A55 cores, and supports
    functional safety with built-in Arm Cortex-M33 and -M7 cores

- DRAM memory: 128-Gbit LPDDR5 DRAM
- eMMC: 64 GB Micron eMMC
- SPI NOR flash memory: 1 Gbit octal flash memory
- USB interface: Two USB ports: Type-A and Type-C
- Audio codec interface

  - One audio codec WM8962BECSN/R with one TX and RX lane
  - One 3.5 mm 4-pole CTIA standard audio jack
  - One 4-pin connector to connect speaker

- Ethernet interface

  - ENET2 controller

    - Connects to a 60-pin Ethernet connector
    - Supports Ethernet PHY daughter cards that can be configured to operate
      at 100 Mbit/s or 1000 Mbit/s

  - ENET1 controller

    - Supports 100 Mbit/s or 1000 Mbit/s RGMII Ethernet with one RJ45
      connector connected with an external PHY, RTL8211

  - 10 Gbit Ethernet controller

    - Supports XFI and USXGMII interfaces with one 10 Gbit RJ45 ICM connected
      with an external PHY, Marvell AQR113C

- M.2 interface: One Wi-Fi/Bluetooth Murata Type-2EL module based on NXP AW693
  chip supporting 2x2 Wi-Fi 6 and Bluetooth 5.2

- MIPI CSI interface: Connects to one 36-pin miniSAS connector using x4 lane
  configuration
- MIPI CSIDSI interface: Connects to one 36-pin miniSAS connector using x4 lane
  configuration
- LVDS interface: two mini-SAS connectors each with x4-lane configuration
- CAN interface: Two 4-pin CAN headers for external connection
- SD card interface: one 4-bit SD3.0 microSD card
- I2C interface: I2C1 to I2C7 controllers
- FT4232H I2C interface: PCT2075 temperature sensor and current monitoring devices
- DMIC interface: two digital microphones (DMIC) providing a single-bit PDM output
- ADC interface: two 4-channel ADC header
- Audio board interface

  - Supports PCIe x4 slot for Quantum board connection
  - Supports PCIe x8 slot for Audio I/O board connection

- Debug interface

  - One USB-to-UART/MPSSE device, FT4232H
  - One USB 2.0 Type-C connector (J31) for FT4232H provides quad serial ports

Supported Features
==================

.. zephyr:board-supported-hw::

System Clock
------------

This board configuration uses a system clock frequency of 24 MHz for Cortex-A55.
Cortex-A55 Core runs up to 1.7 GHz.
Cortex-M7 Core runs up to 800MHz in which SYSTICK runs on same frequency.

Serial Port
-----------

This board configuration uses a single serial communication channel with the
CPU's UART1 for Cortex-A55, UART3 for Cortex-M7.

Audio (Cortex-M7)
-----------------

Both Cortex-M7 variants use SAI3 for I2S and LPI2C4 to control the onboard
WM8962 codec. Run :zephyr:code-sample:`i2s_codec` for analog playback through the
codec. The sample enables the speaker output using the ``AUD_PWREN`` signal
on the LPI2C4 GPIO expander. :zephyr:code-sample:`i2s-output` transmits a 48 kHz
I2S stream without configuring the codec.

The M7 requests AUDMIX bypass over SCMI for direct SAI3 playback to the
codec. The System Manager firmware must allow the M7 to set this control.

Programming and Debugging (A55)
*******************************

There are multiple methods to program and debug Zephyr on the A55 core:

Option 1. Boot Zephyr by Using JLink Runner
===========================================

The default runner for the board is JLink, connect the EVK board's JTAG connector to
the host computer using a J-Link debugger, set SW9[2]=On (set JTAG_UART5_SEL to high),
and  FTA_SEL to high level with bcu tool(e.g: "sudo bcu set_gpio ft_fta_sel 1
-board=imx952evk19 -id=1-1.4.1", change id by using "bcu lsftdi" to check the real id),
power up the board and stop the board at U-Boot command line.

Then use "west flash" or "west debug" command to load the zephyr.bin
image from the host computer and start the Zephyr application on A55 core0.

Flash and Run
-------------

Here is an example for the :zephyr:code-sample:`hello_world` application.

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :host-os: unix
   :board: imx952_evk/mimx9529/a55
   :goals: flash

Then the following log could be found on UART1 console:

.. code-block:: console

    *** Booting Zephyr OS build v4.4.0-4173-g6d6cc2de7574 ***
    Hello World! imx952_evk/mimx9529/a55

Debug
-----

Here is an example for the :zephyr:code-sample:`hello_world` application.

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :host-os: unix
   :board: imx952_evk/mimx9529/a55
   :goals: debug

Option 2. Boot Zephyr by Using U-Boot Command
=============================================

U-Boot "go" command can be used to start Zephyr on A55 core0 and U-Boot "cpu" command
is used to load and kick Zephyr to the other A55 secondary Cores. Currently "cpu" command
is supported in : `Real-Time Edge U-Boot`_ (use the branch "uboot_vxxxx.xx-y.y.y,
xxxx.xx is uboot version and y.y.y is Real-Time Edge Software version, for example
"uboot_v2023.04-2.9.0" branch is U-Boot v2023.04 used in Real-Time Edge Software release
v2.9.0), and pre-build images and user guide can be found at `Real-Time Edge Software`_.

.. _Real-Time Edge U-Boot:
   https://github.com/nxp-real-time-edge-sw/real-time-edge-uboot
.. _Real-Time Edge Software:
   https://www.nxp.com/rtedge

Step 1: Download Zephyr Image into DDR Memory
---------------------------------------------

Firstly need to download Zephyr binary image into DDR memory, it can use tftp:

.. code-block:: console

    tftp 0xd0000000 zephyr.bin

Or copy the Zephyr image ``zephyr.bin`` SD card and plug the card into the board, for example
if copy to the FAT partition of the SD card, use the following U-Boot command to load the image
into DDR memory (assuming the SD card is dev 1, fat partition ID is 1, they could be changed
based on actual setup):

.. code-block:: console

    fatload mmc 1:1 0xd0000000 zephyr.bin;

Step 2: Boot Zephyr
-------------------

Use this configuration to run basic Zephyr applications and kernel tests,
for example, with the :zephyr:code-sample:`synchronization` sample:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world/
   :host-os: unix
   :board: imx952_evk/mimx9529/a55
   :goals: build

This will build an image (zephyr.bin) with the synchronization sample app.

Then use the following command to boot Zephyr on the core0:

.. code-block:: console

    dcache off; icache flush; go 0xd0000000;

Or use "cpu" command to boot from secondary Core, for example Core1:

.. code-block:: console

    dcache flush; icache flush; cpu 1 release 0xd0000000

It will display the following console output:

.. code-block:: console

    *** Booting Zephyr OS build v4.4.0-4173-g6d6cc2de7574 ***
    Hello World! imx952_evk/mimx9529/a55

Option 3. Boot Zephyr by Using SPSDK Runner
===========================================

SPSDK runner leverages SPSDK tools (https://spsdk.readthedocs.io), it builds an
bootable flash image ``flash.bin`` which includes all necessary firmware components,
such as ELE+V2X firmware, System Manager, DDR OEI, TF-A images etc. Using west flash
command will download the boot image flash.bin to DDR memory, or burn the boot image
to SD card or eMMC flash. By using flash.bin, as no U-Boot image is available, so TF-A
will boot up Zephyr on the first Cortex-A55 Core directly.

In order to use SPSDK runner, it requires fetching binary blobs, which can be achieved
by running the following command:

.. code-block:: console

   west blobs fetch hal_nxp

.. note::

   It is recommended running the command above after :file:`west update`.

SPSDK runner is enabled by configure item :kconfig:option:`CONFIG_BOARD_NXP_SPSDK_IMAGE`, currently
it is not enabled by default for i.MX952 EVK board, so use this configuration to enable
it, for example, with the :zephyr:code-sample:`synchronization` sample:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :host-os: unix
   :board: imx952_evk/mimx9529/a55
   :goals: build
   :gen-args: -DCONFIG_BOARD_NXP_SPSDK_IMAGE=y

If :kconfig:option:`CONFIG_BOARD_NXP_SPSDK_IMAGE` is available and enabled for the board variant,
``flash.bin`` will be built automatically. The programming could be through below commands.
Before that, switch SW7[1:4] should be configured to 0bX001 for USB download mode
to boot, and USB1 and DBG ports should be connected to PC. There are 4 serial ports
enumerated (115200 8n1), and we use the third one for A55 Zephyr and the fourth for
M33 System Manager.

.. code-block:: none

   # load and run without programming. reset the board before each flashing
   $ west flash -r spsdk

   # program to SD card, then set SW7[1:4]=0bX011 and reboot the board from SD
   $ west flash -r spsdk --bootdevice sd

   # program to emmc card, then set SW7[1:4]=0bX010 and reboot the board from eMMC
   $ west flash -r spsdk --bootdevice=emmc

Then Zephyr log could be found in the third serial port's Console.

.. note::

   SPPSDK library is already installed via scripts/requirements.txt, and the latest version of
   SPSDK could be installed by:

   .. code-block:: console

      pip install -U git+https://github.com/nxp-mcuxpresso/spsdk.git

   On linux host, usb device permission should be configured per Installation Guide
   of https://spsdk.readthedocs.io

Programming and Debugging (M7)
******************************

The i.MX System Manager (SM) is used on i.MX952, which is an application that runs on
Cortex-M33 processor. The Cortex-M33 is the boot core, runs the boot ROM which loads
the SM (and other boot code), and then branches to the SM. The SM then configures some
aspects of the hardware such as isolation mechanisms and then starts other cores in the
system. After starting these cores, it enters a service mode where it provides access
to clocking, power, sensor, and pin control via a client RPC API based on ARM's
`System Control and Management Interface (SCMI)`_.

To program M7, an i.MX container image ``flash.bin`` must be made, which contains
multiple elements required, like ELE+V2X firmware, System Manager, TCM OEI, Cortex-M7
image and so on.

SPSDK runner is used to build ``flash.bin``, and it requires fetching binary blobs, which
can be achieved by running the following command:

.. code-block:: console

   west blobs fetch hal_nxp

.. note::

   It is recommended running the command above after :file:`west update`.

Two methods to build and program ``flash.bin``.

1. If :kconfig:option:`CONFIG_BOARD_NXP_SPSDK_IMAGE` is not available for the board variant,
the steps making flash.bin and programming should refer to ``Getting Started with
MCUXpresso SDK for IMX952LPD5EVK-19.pdf`` in i.MX952 `MCUX SDK release`_. Note that
for the DDR variant, one should use the Makefile targets containing the ``ddr`` keyword.
See ``4.2 Run an example application``, just rename ``zephyr.bin`` to ``m7_image.bin``
to make flash.bin and program to SD/eMMC.

2. If :kconfig:option:`CONFIG_BOARD_NXP_SPSDK_IMAGE` is available and enabled for the board variant,
``flash.bin`` will be built automatically. The programming could be through below commands.
Before that, switch SW7[1:4] should be configured to 0b1001 for usb download mode
to boot, and USB1 and DBG ports should be connected to PC. There are 4 serial ports
enumerated (115200 8n1), and we use the first for M7 and the fourth for M33 System Manager.
(The flasher is spsdk which already installed via scripts/requirements.txt.
On linux host, usb device permission should be configured per Installation Guide
of https://spsdk.readthedocs.io)

.. code-block:: none

   # load and run without programming. for next flashing, execute 'reset' in the
   # fourth serail port
   $ west flash

   # program to SD card, then set SW7[1:4]=0b1011 to reboot
   $ west flash --bootdevice sd

   # program to emmc card, then set SW7[1:4]=0b1010 to reboot
   $ west flash --bootdevice=emmc

Zephyr supports two M7-based i.MX952 boards: ``imx952_evk/mimx9529/m7`` and
``imx952_evk/mimx9529/m7/ddr``. The main difference between them is the memory
used. ``imx952_evk/mimx9529/m7`` uses TCM (ITCM for code and, generally, read-only
data and DTCM for R/W data), while ``imx952_evk/mimx9529/m7/ddr`` uses DDR.

The M7 core selects ``CONFIG_SOC_IMX9_MPU`` to use the shared Cortex-M7 table
in ``soc/nxp/imx/imx9/imx9_cm7_mpu_regions.c``. Application
code and RAM mappings come from devicetree, so the common table supports both
TCM and DDR targets without board-specific MPU source files.

The peripheral, system and shared DDR windows come from the ``reg`` properties
of the ``mpu_peripheral``, ``mpu_ppb`` and ``mpu_ddr`` devicetree nodes. These
apertures are separate from the application RAM node and do not add memory
attributes. Other i.MX9 SoCs can provide different windows without changing
the common C table.

The M7 MPU uses explicit SoC memory mappings instead of the privileged default
background map. A lowest-priority, strongly-ordered, no-access, Execute-Never
region covers the entire address space; higher-priority regions allow access
to the configured memory and peripherals. Unused address ranges therefore do
not inherit cacheable Normal memory attributes from the default memory map.
Execute-Never alone is not a substitute for these memory-type and access
restrictions.

Peripheral and system-control regions are Execute-Never and non-cacheable.
DDR is non-cacheable and Execute-Never by default, including memory shared with
other cores. Higher-priority regions provide the normal memory attributes for
the application code and RAM selected by devicetree, including executable,
cacheable RAM for the DDR variant. Instruction and data caches remain enabled.

1. Building the :zephyr:code-sample:`hello_world` application for the TCM-based board

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: imx952_evk/mimx9529/m7
   :goals: build

2. Building the :zephyr:code-sample:`hello_world` application for the DDR-based board

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: imx952_evk/mimx9529/m7/ddr
   :goals: build

After making flash.bin and program to SD/eMMC, open a serial terminal, and reset the
board. For the ``imx952_evk/mimx9529/m7`` board you should see something like:

.. code-block:: console

   *** Booting Zephyr OS build v3.6.0-4569-g483c01ca11a7 ***
   Hello World! imx952_evk/mimx9529/m7

while, for the ``imx952_evk/mimx9529/m7/ddr`` board, you should get the following output:

.. code-block:: console

   *** Booting Zephyr OS build v3.6.0-4569-g483c01ca11a7 ***
   Hello World! imx952_evk/mimx9529/m7/ddr

.. _System Control and Management Interface (SCMI):
   https://developer.arm.com/documentation/den0056/latest/

.. _i.MX Linux BSP release:
   https://www.nxp.com/design/design-center/software/embedded-software/i-mx-software/embedded-linux-for-i-mx-applications-processors:IMXLINUX

.. _MCUX SDK release:
   https://mcuxpresso.nxp.com/

.. include:: ../../common/board-footer.rst.inc

.. _NXP website:
   https://www.nxp.com/products/processors-and-microcontrollers/arm-processors/i-mx-applications-processors/i-mx-9-processors/i-mx-95-applications-processor-family-high-performance-safety-enabled-platform-with-eiq-neutron-npu:iMX95
