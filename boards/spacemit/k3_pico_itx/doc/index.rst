.. SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
.. SPDX-FileCopyrightText: Copyright (c) 2026 Xukai Wang
.. SPDX-License-Identifier: Apache-2.0

.. zephyr:board:: k3_pico_itx

Overview
********

The SpacemiT K3 Pico-ITX board is based on the K3 SoC with eight RV64 X100
harts. Zephyr runs in supervisor mode under external SBI firmware.
The UART0 console, APLIC/IMSIC interrupts, SBI timer and eight-hart SMP have
been validated in QEMU.

Supported Features
******************

.. zephyr:board-supported-hw::

The interrupt controller routes wired interrupts to hart 0, using a
one-to-one mapping from interrupt sources 1 through 511 to IMSIC EIIDs.
MSI priorities follow EIID ordering. Masking an APLIC source leaves any
pending MSI in the IMSIC. CPU startup and IPIs use SBI.

Programming and Debugging
*************************

Firmware requirements
=====================

The firmware must initialize the platform, provide SBI TIME, IPI and HSM,
set up supervisor interrupt delegation and APLIC MSI addressing, and enter
Zephyr on hart 0 at ``0x102000000``. The default board configuration assumes
8 GiB of DDR starting at ``0x100000000``. The S-mode payload starts 32 MiB
above the DDR base. The Zephyr RAM region spans 8160 MiB, from ``0x102000000``
to ``0x300000000`` (exclusive). Firmware must make this region available for
exclusive use by Zephyr. Adjust the board memory configuration to account for
the installed DDR capacity and any additional firmware or reserved memory regions.

The QEMU support overlay reserves the top 2 MiB of DDR for the firmware
DTB during direct boot, leaving 8158 MiB for Zephyr.

UART0 requires firmware-provided clock, reset and pin configuration. If
``clock-frequency`` is absent, firmware must also configure the baud divisor
for 115200 baud before entering Zephyr. Zephyr configures the UART for 8N1.

QEMU validation
===============

The tested environment uses the ``k3-pico-itx-ddr`` machine variant
with 8 GiB of contiguous DDR and bundled OpenSBI v1.8.1.
The machine variant is available in the ``devel`` branch of
`processmission/qemu <https://github.com/processmission/qemu/tree/devel>`_.

OpenSBI uses the firmware DTB supplied through ``-dtb`` to discover the
platform and configure interrupt delegation and MSI addressing. Zephyr uses
its build-time devicetree to configure the kernel and drivers.

Preparing QEMU and OpenSBI
--------------------------

Start in the Zephyr source directory of an initialized workspace with its
Python environment and SDK available. Install the QEMU build dependencies,
a host C compiler, Git, Ninja and the devicetree compiler (``dtc``).
Clone the QEMU repository and build QEMU for RV64 in a separate
working directory:

.. code-block:: console

   export ZEPHYR_SRC="$PWD"
   export K3_WORK="$HOME/k3-qemu-work"
   mkdir -p "$K3_WORK"

   git clone -b devel https://github.com/processmission/qemu.git "$K3_WORK/qemu"
   export QEMU_SRC="$K3_WORK/qemu"

   mkdir -p "$K3_WORK/build-k3"
   cd "$K3_WORK/build-k3"
   "$QEMU_SRC/configure" --target-list=riscv64-softmmu
   ninja
   export QEMU="$K3_WORK/build-k3/qemu-system-riscv64"
   export QEMU_BIOS_DIR="$QEMU_SRC/pc-bios"

The ``-bios default`` option selects the bundled OpenSBI firmware.

Preparing the firmware devicetree
---------------------------------

Use the Linux K3 devicetree sources at commit
``97d73c8251226cf27cc6656b4c542869bb8c69fa``. Compile the firmware DTB
using a wrapper and the Linux include directory for devicetree binding
headers.

.. code-block:: console

   git clone --filter=blob:none --no-checkout https://github.com/torvalds/linux.git "$K3_WORK/linux"
   git -C "$K3_WORK/linux" checkout --detach 97d73c8251226cf27cc6656b4c542869bb8c69fa
   export LINUX_SRC="$K3_WORK/linux"
   export LINUX_DTS="$LINUX_SRC/arch/riscv/boot/dts/spacemit"
   mkdir -p "$K3_WORK/firmware"

Save the following wrapper as ``$K3_WORK/firmware/k3-pico-itx-qemu.dts``.
It includes the Linux ``k3-pico-itx.dts`` and its SoC and pinctrl definitions.
The wrapper selects the 8 GiB memory configuration and the emulated UART
clock. It supplies a compatible string for the OpenSBI MSWI driver, selects
hart 0 for cold boot, enables the machine APLIC and describes IMSIC address
geometry for the tested QEMU and OpenSBI configuration.

.. code-block:: dts

   #include "k3-pico-itx.dts"

   &{/memory@100000000} {
       reg = <0x1 0x00000000 0x2 0x00000000>;
   };

   &uart0 {
       clock-frequency = <1843200>;
   };

   &aclint_mswi {
       compatible = "spacemit,k3-aclint-mswi",
                    "riscv,aclint-mswi";
   };

   /* Match CONFIG_RV_BOOT_HART. */
   / {
       chosen {
           opensbi-config {
               compatible = "opensbi,config";
               cold-boot-harts = <&cpu_0>;
           };
       };
   };

   /*
    * Allow OpenSBI to initialize the machine interrupt domain
    * and delegate external interrupts to the supervisor domain.
    */
   &maplic {
       status = "okay";
   };

   &mimsic {
       riscv,guest-index-bits = <0>;
       riscv,hart-index-bits = <4>;
       /delete-property/ riscv,num-guest-ids;
   };

   &simsic {
       riscv,guest-index-bits = <6>;
       riscv,hart-index-bits = <4>;
       riscv,group-index-shift = <24>;
   };

Preprocess the wrapper with the host C preprocessor and compile it with
``dtc``. The resulting DTB is the firmware input for QEMU:

.. code-block:: console

   cpp -nostdinc -undef -D__DTS__ \
     -I "$LINUX_DTS" -I "$LINUX_SRC/include" \
     -x assembler-with-cpp "$K3_WORK/firmware/k3-pico-itx-qemu.dts" \
     > "$K3_WORK/firmware/k3-pico-itx-qemu.pp.dts"
   export K3_DTB="$K3_WORK/firmware/k3-pico-itx-qemu.dtb"
   dtc -I dts -O dtb -o "$K3_DTB" \
     "$K3_WORK/firmware/k3-pico-itx-qemu.pp.dts"

Building and booting Zephyr
---------------------------

From the Zephyr source directory, build the sample with the QEMU UART clock
and DTB memory exclusion specified by the board's support overlay:

.. code-block:: console

   cd "$ZEPHYR_SRC"
   export K3_OVERLAY="$ZEPHYR_SRC/boards/spacemit/k3_pico_itx/support/k3-qemu.overlay"
   west build -p always -b k3_pico_itx/spacemit_k3 \
     -d "$K3_WORK/build-hello" samples/hello_world -- \
     -DDTC_OVERLAY_FILE="$K3_OVERLAY"

Using the ``QEMU``, ``QEMU_BIOS_DIR`` and ``K3_DTB`` variables set above,
boot the ELF directly:

.. code-block:: console

   "$QEMU" -machine k3-pico-itx-ddr -m 8G -L "$QEMU_BIOS_DIR" -bios default \
     -kernel "$K3_WORK/build-hello/zephyr/zephyr.elf" \
     -dtb "$K3_DTB" -nographic -no-reboot

The expected output includes ``Hello World! k3_pico_itx/spacemit_k3``.
For the interactive shell, build and boot the shell sample in a separate
build directory:

.. code-block:: console

   west build -p always -b k3_pico_itx/spacemit_k3 \
     -d "$K3_WORK/build-shell" samples/subsys/shell/shell_module -- \
     -DDTC_OVERLAY_FILE="$K3_OVERLAY"
   "$QEMU" -machine k3-pico-itx-ddr -m 8G -L "$QEMU_BIOS_DIR" -bios default \
     -kernel "$K3_WORK/build-shell/zephyr/zephyr.elf" \
     -dtb "$K3_DTB" -nographic -no-reboot

The commands ``help``, ``version`` and ``kernel uptime`` can be used to
verify the console and timer. To exit QEMU, press Ctrl-a followed by x.

Use the manual boot procedure above for QEMU validation.
