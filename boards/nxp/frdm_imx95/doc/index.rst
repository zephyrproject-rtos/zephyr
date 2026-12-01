.. SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
.. SPDX-License-Identifier: Apache-2.0

.. zephyr:board:: frdm_imx95

Overview
********

The FRDM-i.MX95 is an NXP development board with a 15 x 15 mm i.MX9596,
8 GB of LPDDR4X and 32 GB of eMMC. Zephyr runs on the Cortex-M7. The
Cortex-M33 runs NXP System Manager (SM), and the Cortex-A55 cluster can boot
Linux through the NXP BSP. See the `FRDM-i.MX95 Quick Start Guide`_ for board
hardware and connector locations.

.. list-table:: Cortex-M7 targets
   :header-rows: 1

   * - Target
     - Code and data memory
   * - ``frdm_imx95/mimx9596/m7``
     - Code in ITCM at ``0x00000000`` and data in DTCM from
       ``0x20004000`` through ``0x2001dfff``
   * - ``frdm_imx95/mimx9596/m7/ddr``
     - Code and data in DDR from ``0x80000000`` through ``0x80059fff``

Hardware
********

Supported features
==================

.. zephyr:board-supported-hw::

Console and System Manager
==========================

LPUART3 is the default console and shell UART. GPIO_IO14 is TX and GPIO_IO15
is RX. Use the Cortex-M7 channel on the J1 USB serial bridge at 115200 baud,
8 data bits, no parity and one stop bit.

The board sets the LPUART3 clock to 24 MHz through SCMI. Use an SM
configuration that grants the M7 access to LPUART3, its clock, its pads and
input daisies, MU5 and LPTMR1. This port uses the CRC32 SMT channel format of
the ``mx95evk`` SM configuration. Its SCMI transport uses MU5 doorbell 0 and
the 128-byte shared channel at ``0x44611000``.

Programming and debugging
*************************

.. zephyr:board-supported-runners::

Building
========

With a configured west workspace and Zephyr SDK, run from the Zephyr repository:

.. code-block:: console

   west build -p always -b frdm_imx95/mimx9596/m7 \
     samples/hello_world -d build/frdm_imx95_m7_tcm
   west build -p always -b frdm_imx95/mimx9596/m7/ddr \
     samples/hello_world -d build/frdm_imx95_m7_ddr

Each build produces a raw Cortex-M7 image at ``zephyr/zephyr.bin`` in its
build directory. Neither SPSDK nor external NXP BSP firmware is required
to build Zephyr.

SPSDK is the default flash runner for both targets. Assemble the AHAB boot
container separately as described below. When invoking ``west flash``,
supply the FRDM BSP bootloader with ``--bootloader`` and the assembled
``flash.bin`` with ``--flashbin``.

.. _frdm_imx95_boot_container:

Assembling the boot container
=============================

The FRDM boot container combines the Zephyr raw binary with an NXP BSP set
for the ``imx95-15x15-lpddr4x-frdm`` machine. Use its matching DDR training
firmware, OEI, AHAB firmware, System Manager and U-Boot/SPL. The appended
container supplies TF-A, U-Boot and optional OP-TEE for the Cortex-A55 boot
chain. The Linux 6.18.2 BSP uses imx-mkimage revision
``c0debd7c0b4a125bd3ca66bc68f1915882b2bb62`` and SM revision
``c450f53974ea1df826970ad399cb338625b5638d``. See `iMX95/soc.mak`_ for the
container recipes and `AN14748`_ for the i.MX95 boot image format.

The ``flash_all`` recipe selects the M7 TCM entry at ``0x00000000`` and its
system-view load address at ``0x303c0000``. The ``flash_all_ddr`` recipe uses
``0x80000000`` for both addresses. Linux and the Cortex-A55 bootloader must
exclude the Zephyr DDR region from their allocations when they run alongside
a DDR build.

DDR memory ownership
====================

On the tested FRDM Linux 6.18.2 eMMC configuration, U-Boot reports its first
DRAM bank and allocatable LMB memory starting at ``0x90000000``. U-Boot
relocates to ``0xffeb3000`` and loads the kernel at ``0x90400000``. The
active Linux device tree's ``/memory@80000000`` node has a ``reg`` property
starting at ``0x90000000``. Linux reports the same start in ``/proc/iomem``.
The RPMsg buffers start at ``0x88000000``, OP-TEE at ``0x8c000000``, and
the dynamically allocated CMA pool at ``0xc3000000``. The active AHAB
container places the M7 payload at ``0x80000000``, with the other payloads
outside the M7 window of ``0x80000000`` through ``0x80059fff``.

When changing the BSP, boot container or boot configuration, inspect
``bdinfo`` at the U-Boot prompt and the active ``/proc/iomem`` and
``/sys/firmware/fdt`` in Linux. Compare the actual RAM banks, reserved
regions and boot addresses with the full M7 window. Use
``mkimage_imx8 -soc IMX9 -rev B0 -parse flash.bin`` for the AHAB payload
load addresses and sizes on B0. The Zephyr devicetree describes the M7
allocation, while the A55 boot chain supplies the Linux memory map.

Programming eMMC with west
==========================

The SPSDK runner uses ``nxpuuu`` to send the FRDM BSP bootloader over USB and
write the assembled AHAB image to the eMMC boot partition. Install SPSDK and
make sure ``nxpuuu`` is on the host's ``PATH``. Use BSP files for the same board
and silicon revision, including the BSP's ``imx-boot`` staging files and the
corresponding imx-mkimage checkout.

On Linux, install the USB access rules from NXP's Universal Update Utility
(``uuu -udev``), reload the udev rules, and reconnect J3.

For the FRDM Linux 6.18.2 BSP on B0 silicon, prepare a private copy of the
imx-mkimage checkout. Set ``bsp`` to the directory containing the BSP's
``imx-boot-tools`` and ``imx-boot-*-flash_all`` files, and set ``mkimage`` to
the checkout path. Run the following from the Zephyr repository after building
the DDR target:

.. code-block:: bash

   build="$PWD/build/frdm_imx95_m7_ddr"
   bsp_tools="$bsp/imx-boot-tools"
   machine=imx95-15x15-lpddr4x-frdm
   cp "$bsp_tools/mkimage_imx8" "$mkimage/"
   cp "$bsp_tools"/lpddr4x_*_v202409.bin "$mkimage/iMX95/"
   cp "$bsp_tools"/{mx95b0-ahab-container.img,oei-m33-ddr.bin,tee.bin} "$mkimage/iMX95/"
   cp "$bsp_tools/bl31-imx95.bin-optee" "$mkimage/iMX95/bl31.bin"
   cp "$bsp_tools/m33_image-mx95evk.bin" "$mkimage/iMX95/m33_image.bin"
   cp "$bsp_tools/u-boot-$machine.bin-sd" "$mkimage/iMX95/u-boot.bin"
   cp "$bsp_tools/u-boot-spl.bin-$machine-sd" "$mkimage/iMX95/u-boot-spl.bin"
   cp "$build/zephyr/zephyr.bin" "$mkimage/iMX95/m7_image.bin"
   make -C "$mkimage/iMX95" -f soc.mak REV=B0 OEI=YES LPDDR_TYPE=lpddr4x flash_all_ddr
   cp "$mkimage/iMX95/flash.bin" "$build/flash.bin"

For TCM, use the TCM build directory and the ``flash_all`` make target.
Reassemble ``flash.bin`` after each Zephyr build.

Shut down Linux before switching modes. Set SW1-1 to OFF and SW1-2 to ON,
connect J3 to the host with a USB data cable, and reset the board into Serial
Downloader mode. J1 provides the console. See the `FRDM-i.MX95 Quick Start Guide`_
for the connector locations and physical switch positions.

.. code-block:: bash

   west flash -d "$build" --no-rebuild --bootdevice=emmc \
     --bootloader "$bsp/imx-boot-$machine-sd.bin-flash_all" \
     --flashbin "$build/flash.bin"

After programming, set SW1-1 to ON and SW1-2 to OFF for eMMC boot and reset the
board. On J1, look for the Zephyr boot banner and the Hello World message on
the M7 console.

To load the image into RAM for one boot, use ``--bootdevice=spl`` in the same
command. Check the M7 console on J1 for the Zephyr banner and sample output.

For updated M7 firmware, perform a board reset or power cycle after shutting
down Linux. Rebooting the Cortex-A55 may leave the M7 running.

References
**********

* `FRDM-i.MX95 Quick Start Guide`_
* `AN14748`_
* `iMX95/soc.mak`_

.. _AN14748: https://www.nxp.com/docs/en/application-note/AN14748.pdf
.. _FRDM-i.MX95 Quick Start Guide: https://www.nxp.com/docs/en/quick-reference-guide/FRDMIMX95QSG.pdf
.. _iMX95/soc.mak: https://github.com/nxp-imx/imx-mkimage/blob/c0debd7c0b4a125bd3ca66bc68f1915882b2bb62/iMX95/soc.mak
