.. zephyr:board:: xenvm_riscv64

.. SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
.. SPDX-License-Identifier: Apache-2.0

Overview
********

The ``xenvm_riscv64`` board runs Zephyr as a RISC-V guest (DomU) under Xen. On QEMU's
``virt`` machine, OpenSBI starts Xen, which boots Zephyr directly from the domain
description in the host devicetree. This dom0less setup requires no Linux control domain.

The guest has one RV64 virtual CPU, 128 MiB of RAM at ``0x80000000`` and a 10 MHz
timebase. It runs in virtual supervisor mode. Xen provides timer interrupts through the
SBI TIME extension and console output through the SBI Debug Console extension (DBCN)
or legacy console putchar. The guest needs no memory-mapped timer or UART.

Building and running
********************

Start in a :ref:`Zephyr workspace <getting_started>` with the Zephyr SDK RISC-V
toolchain and QEMU installed. Run the commands below from the workspace directory
containing ``zephyr/``.

Build Xen
=========

On Ubuntu 24.04, install the tools to cross-compile Xen and apply the host
devicetree overlay.

.. code-block:: shell

   sudo apt install build-essential gcc-riscv64-linux-gnu flex bison bc \
       libssl-dev libelf-dev device-tree-compiler libfdt-dev

RISC-V guest support in Xen is experimental. Use the tested revision below, which
includes both dom0less guest startup and the SBI TIME and DBCN extensions.

.. code-block:: shell

   git init xen
   git -C xen remote add origin https://gitlab.com/xen-project/people/olkur/xen.git
   git -C xen fetch --depth 1 origin 36e8edc84e60306ab30faaf3d019874da9c0458a
   git -C xen checkout --detach FETCH_HEAD
   make -C xen/xen XEN_TARGET_ARCH=riscv64 CROSS_COMPILE=riscv64-linux-gnu- riscv64_defconfig
   make -C xen/xen -j"$(nproc)" XEN_TARGET_ARCH=riscv64 CROSS_COMPILE=riscv64-linux-gnu-

Build and run Zephyr
====================

Set :envvar:`XEN_BINARY` to the absolute path of the hypervisor before building
the :zephyr:code-sample:`hello_world` sample.

.. code-block:: shell

   export XEN_BINARY="$PWD/xen/xen/xen"
   west build -b xenvm_riscv64 -d build-guest zephyr/samples/hello_world
   west build -d build-guest -t run

You can also pass ``-- -DXEN_BINARY="$PWD/xen/xen/xen"`` to ``west build``.
CMake caches the path in the build directory. To change it for an existing
build, pass the new path with ``-DXEN_BINARY`` or start a pristine build.

The ``run`` target uses QEMU's bundled OpenSBI firmware. It dumps QEMU's host
devicetree and applies an overlay describing the guest and its boot module under
``/chosen``. QEMU places the Zephyr image at host address ``0x90000000``. Xen
reads the RISC-V Image header and loads the image into guest RAM.

After the OpenSBI and Xen banners, look for the guest's domain ID and greeting.

.. code-block:: console

   (d1) Hello World! xenvm_riscv64/xenvm_riscv64

Press :kbd:`Ctrl+A` followed by :kbd:`X` to exit QEMU.

Use a custom OpenSBI build
==========================

To use a custom OpenSBI build, export :envvar:`OPENSBI_FIRMWARE` before the
first build or pass ``-DOPENSBI_FIRMWARE`` to CMake as shown below. Both take
the absolute path to ``fw_dynamic.bin``.

.. code-block:: shell

   git clone --depth 1 --branch v1.9 https://github.com/riscv-software-src/opensbi.git
   make -C opensbi -j"$(nproc)" PLATFORM=generic CROSS_COMPILE=riscv64-linux-gnu-
   west build -d build-guest -t run -- \
       -DOPENSBI_FIRMWARE="$PWD/opensbi/build/platform/generic/firmware/fw_dynamic.bin"
