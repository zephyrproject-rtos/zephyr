.. zephyr:board:: qemu_hexagon

Overview
********

This board configuration uses QEMU to emulate a Qualcomm Hexagon DSP virtual
platform.

The Hexagon DSP is a VLIW digital signal processor designed by Qualcomm and
found in Snapdragon SoCs. This board configuration provides a QEMU-based
environment for developing and testing Zephyr applications targeting the
Hexagon architecture.

Zephyr on Hexagon runs as a guest under the Hexagon VM hypervisor.
The ``zephyr.elf`` binary cannot be booted directly; it must be loaded via
the HVM ``loadlinux`` boot loader.

This configuration provides support for the following devices:

* HVM PIC interrupt controller
* HVM timer
* PL011 UART (console)

Hardware
********

Supported Features
==================

.. zephyr:board-supported-hw::

Devices
=======

System Clock
------------

This board configuration uses a system clock frequency of 1 MHz.

SMP
---

The ``qemu_hexagon/qemu_hexagon_virt/smp`` variant enables :kconfig:option:`CONFIG_SMP`
with two CPUs. Each CPU is an HVM virtual processor started with ``vmstart``, and QEMU is
run with ``-smp cpus=2``. HVM allows up to four CPUs. To use more than two, set
:kconfig:option:`CONFIG_MP_MAX_NUM_CPUS` and add ``cpu`` nodes to the devicetree.

The variant has the following restrictions:

* :kconfig:option:`CONFIG_MEM_DOMAIN_ISOLATED_STACKS` is not supported, so a user thread can
  access the stacks of the other user threads in its memory domain.
* QEMU instruction counting is disabled, so timing is not deterministic.
* HVM can let an idle VCPU take the interrupt meant for another one. Under host load
  this delays timer interrupts, and timing tests can fail. HVM builds that keep idle
  VCPUs to their own interrupts do not have this problem.

Known Problems or Limitations
=============================

The following known issues apply:

* QEMU without upstream commit f8cb32336e ("target/hexagon: bound packet lookahead to the
  current page") mishandles instruction packets that cross a page boundary. With
  :kconfig:option:`CONFIG_HEXAGON_MMU` tests can then time out. The
  ``hexagon-sysemu-22-may-2026`` branch does not have the fix.

Getting Started
***************

This section describes how to set up the required tools and dependencies to
build and run Zephyr on the QEMU Hexagon board.

Prerequisites
=============

The following tools are required:

* ``west`` build tool and Zephyr Python dependencies (see Step 5)
* LLVM/Clang cross-compiler for Hexagon (see below)
* QEMU with Hexagon support (see below)
* Hexagon hypervisor ``loadlinux`` boot loader (included in the toolchain)

Step 1: Install the Hexagon LLVM Toolchain
==========================================

Download the pre-built LLVM cross-compiler for Hexagon from the
`toolchain_for_hexagon releases page
<https://github.com/quic/toolchain_for_hexagon/releases>`_. Use LLVM 23 or
newer, see :ref:`toolchain_hexagon`.

The recommended asset for Ubuntu 22.04 and later x86_64 hosts is:

.. code-block:: console

   clang+llvm-23.1.6-cross-hexagon-unknown-linux-musl.tar.zst

Download and extract it to a directory of your choice, for example
``/opt/hexagon-toolchain``:

.. code-block:: console

   $ wget https://artifacts.codelinaro.org/artifactory/codelinaro-toolchain-for-hexagon/23.1.6/clang+llvm-23.1.6-cross-hexagon-unknown-linux-musl.tar.zst
   $ mkdir -p /opt/hexagon-toolchain
   $ tar -xf clang+llvm-23.1.6-cross-hexagon-unknown-linux-musl.tar.zst \
         -C /opt/hexagon-toolchain --strip-components=2

.. note::

   The tarball contains an ``x86_64-ubuntu-22.04/`` subdirectory at its top
   level.  ``--strip-components=2`` strips both the archive name prefix and
   that subdirectory so that ``bin/clang`` lands directly under the install
   directory.

Select the ``hexagon`` toolchain variant and point ``HEXAGON_TOOLCHAIN_PATH``
at the extracted directory:

.. code-block:: console

   $ export ZEPHYR_TOOLCHAIN_VARIANT=hexagon
   $ export HEXAGON_TOOLCHAIN_PATH=/opt/hexagon-toolchain

See :ref:`toolchain_hexagon` for details on the ``hexagon`` toolchain variant.

Step 2: QEMU with Hexagon Support
=================================

Standard QEMU releases do not include Hexagon system emulation. The toolchain
installed in Step 1 bundles ``qemu-system-hexagon`` in its ``bin`` directory,
and the build system looks there first, so no further setup is needed for
``west build -t run`` or Twister.

To use a different QEMU, build it from the Qualcomm fork:

.. code-block:: console

   $ git clone https://github.com/qualcomm/qemu.git -b hexagon-sysemu-22-may-2026 qemu-hexagon
   $ cd qemu-hexagon
   $ mkdir build && cd build
   $ ../configure --target-list=hexagon-softmmu --disable-werror
   $ make -j$(nproc)

The resulting binary is ``qemu-system-hexagon`` inside the ``build``
directory you are currently in. Point ``QEMU_BIN_PATH`` at that directory to
select it over the bundled one:

.. code-block:: console

   $ export QEMU_BIN_PATH="$PWD"

Step 3: Install the Hexagon SDK (Optional)
==========================================

The toolchain installed in Step 1 includes a ``loadlinux`` boot loader, and
the build system uses it by default. Steps 3 and 4 are only needed to build
your own.

Building ``loadlinux`` requires the Hexagon SDK, which provides
``hexagon-clang`` and related tools. Download and extract the SDK tarball:

.. code-block:: console

   $ curl -LO https://github.com/snapdragon-toolchain/hexagon-sdk/releases/download/v6.4.0.2/hexagon-sdk-v6.4.0.2-amd64-lnx.tar.xz
   $ tar -xf hexagon-sdk-v6.4.0.2-amd64-lnx.tar.xz -C /opt/hexagon-sdk
   $ export HEXAGON_SDK_ROOT=/opt/hexagon-sdk/6.4.0.2
   $ export HEXAGON_TOOLS_ROOT=$HEXAGON_SDK_ROOT/tools/HEXAGON_Tools/19.0.04
   $ export PATH=$HEXAGON_TOOLS_ROOT/Tools/bin:$PATH

Verify the SDK toolchain is accessible:

.. code-block:: console

   $ hexagon-clang --version

Step 4: Build the Hexagon Hypervisor Boot Loader (Optional)
===========================================================

Zephyr must run as a guest under the Hexagon VM (H2) hypervisor. The
``loadlinux`` binary from the hypervisor repository is used as the QEMU
``-bios`` argument; it then loads and boots the Zephyr ELF.

Clone the hypervisor repository and check out the required tag:

.. code-block:: console

   $ git clone https://github.com/androm3da/hexagon-hypervisor.git \
         $ZEPHYR_BASE/hexagon-hypervisor
   $ cd $ZEPHYR_BASE/hexagon-hypervisor
   $ git checkout h2-bcain-1-june-2026

Build the H2 hypervisor libraries first. ``NULL_ANGEL_TRAP=1`` disables the
angel semihosting handler, which would otherwise cause a silent hang on the
QEMU ``virt`` machine:

.. code-block:: console

   $ ARCHV=73
   $ make USE_PKW=0 ARCHV=$ARCHV TARGET=opt NULL_ANGEL_TRAP=1 -j$(nproc)

Then build ``loadlinux`` from the ``linux/`` subdirectory. The makefile
defaults its build paths to ``../install`` and ``../kernel``, but the
artifacts from the step above land in ``artifacts/v${ARCHV}/opt/``. Export
the correct paths before invoking make:

.. code-block:: console

   $ export INSTALLPATH=$(pwd)/artifacts/v${ARCHV}/opt/install
   $ export KERNELPATH=$(pwd)/artifacts/v${ARCHV}/opt/build/kernel
   $ make -C linux USE_PKW=0 ARCHV=$ARCHV NO_LOAD=1 \
         NULL_ANGEL_TRAP=1 LINUX_LINK_ADDR=0xa0000000 loadlinux

To use the resulting ``linux/loadlinux`` instead of the one from the
toolchain, set the ``HEXAGON_H2_LOADLINUX`` environment variable to its path
or pass ``-DHEXAGON_H2_LOADLINUX=<path>`` to CMake. Build it for v73, the CPU
the board emulates.

Set ``HEXAGON_H2_LOADLINUX`` to an empty string to run QEMU without ``-bios``,
for example when a custom QEMU loads its own firmware. QEMU in LLVM 23.1.6 does
not load any by default.

Step 5: Set Up the Zephyr Environment
======================================

Follow the standard :ref:`getting_started` guide to install Zephyr
dependencies and initialize the workspace.

Create a Python 3.12 virtual environment, install ``west`` and the Zephyr
Python requirements into it, then activate it:

.. code-block:: console

   $ python3.12 -m venv ~/zephyr-venv
   $ ~/zephyr-venv/bin/pip install west
   $ ~/zephyr-venv/bin/pip install -r $ZEPHYR_BASE/scripts/requirements.txt
   $ source ~/zephyr-venv/bin/activate

Source the Zephyr environment script:

.. code-block:: console

   $ source $ZEPHYR_BASE/zephyr-env.sh

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

Building
========

Build a Zephyr application for this board. The toolchain must be specified
explicitly because Hexagon is built with an LLVM cross-compiler rather than
the Zephyr SDK:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :host-os: unix
   :board: qemu_hexagon/qemu_hexagon_virt
   :goals: build
   :gen-args: -DZEPHYR_TOOLCHAIN_VARIANT=hexagon -DHEXAGON_TOOLCHAIN_PATH=/opt/hexagon-toolchain

.. note::

   Replace ``/opt/hexagon-toolchain`` with the actual value of
   ``$HEXAGON_TOOLCHAIN_PATH`` set in Step 1. Both arguments can be left out
   when the environment variables of Step 1 are exported.

The build produces ``zephyr.elf`` which is used for both debugging and
runtime loading by the hypervisor.

Running
=======

Run the application with:

.. code-block:: console

   $ west build -t run

To run manually, pass the CPU and the ``loadlinux`` boot loader explicitly:

.. code-block:: console

   $ qemu-system-hexagon \
       -machine virt -cpu v73 -nographic -m 4G \
       -bios hexagon_loadlinux_v73 \
       -device loader,file=build/zephyr/zephyr.elf

QEMU from the toolchain finds ``hexagon_loadlinux_v73`` by name. For a
different QEMU, pass the path to the file.

Exit QEMU by pressing :kbd:`CTRL+A` :kbd:`x`.

Expected output for ``samples/hello_world``:

.. code-block:: console

   *** Booting Zephyr OS build v4.x.x ***
   Hello World! qemu_hexagon/qemu_hexagon_virt

Debugging
=========

Refer to the detailed overview about :ref:`application_debugging`.

QEMU supports remote debugging via the GDB remote serial protocol. Start
QEMU with ``-s -S`` flags to pause execution and wait for a debugger
connection on port 1234:

.. code-block:: console

   $ qemu-system-hexagon \
       -machine virt -cpu v73 -nographic -m 4G \
       -bios hexagon_loadlinux_v73 \
       -device loader,file=build/zephyr/zephyr.elf \
       -s -S

Use LLDB to connect to the target. GDB does not support the Hexagon ISA:

.. code-block:: console

   $ lldb build/zephyr/zephyr.elf
   (lldb) gdb-remote 1234
   (lldb) b main
   (lldb) continue

Debugging with the GDB stub
---------------------------

QEMU's debug server sees the HVM monitor and the guest as one CPU. The Zephyr
:ref:`gdbstub` instead runs in the guest. The only UART then carries the remote
protocol, so the console must be disabled:

.. code-block:: cfg

   CONFIG_GDBSTUB=y
   CONFIG_GDBSTUB_LLDB=y
   CONFIG_GDBSTUB_SERIAL_BACKEND=y
   CONFIG_UART_CONSOLE=n
   CONFIG_EARLY_CONSOLE=n

with ``zephyr,gdbstub-uart = &uart0;`` in the ``chosen`` node.
:kconfig:option:`CONFIG_GDBSTUB_LLDB` gives LLDB the register layout. Serve the
UART on a TCP port and connect LLDB to it:

.. code-block:: console

   $ qemu-system-hexagon \
       -machine virt -m 4G -display none -monitor none \
       -bios path/to/hexagon-hypervisor/linux/loadlinux \
       -device loader,file=build/zephyr/zephyr.elf \
       -serial tcp::5678,server=on,wait=on
   $ lldb build/zephyr/zephyr.elf
   (lldb) settings set target.process.disable-memory-cache true
   (lldb) gdb-remote 5678

The stub supports breakpoints, stepping, watchpoints and register writes, and
stops on faults and fatal errors. It is not available with
:kconfig:option:`CONFIG_SMP`. Resuming with the signal, the default, takes
the fatal path. To go on, resume without it, e.g. after ``thread return``, with
``process handle -p false`` for the signal.

HVM gives guests no debug registers, which leads to these limits:

* Steps return with GSR.SS set
  (:kconfig:option:`CONFIG_HEXAGON_GDBSTUB_HW_STEP`). Packets that trap, and
  all packets with that option off, are stepped with temporary breakpoints
  after the packet. A breakpoint inside a packet stops at the packet start.
  Hardware breakpoints are software ones.
* Watchpoints need :kconfig:option:`CONFIG_HEXAGON_MMU` and are emulated with
  page protection, so other accesses to a watched 4KB page are slow. A hit
  stops with SIGTRAP before the access. Under a monitor that cleans the whole
  data cache for each ``vmcache`` call, such as minivm, a page that the timer
  interrupt uses stalls the target. Pages of stacks, threads, the kernel state,
  text and rodata cannot be watched, nor any page with
  :kconfig:option:`CONFIG_USERSPACE` or :kconfig:option:`CONFIG_DEMAND_PAGING`.
  A watched page stops being watched once a thread created later uses it.
  With the MMU, memory accesses fail on pages that do not allow them.
* The user SP of an event from user mode is read-only.
* ``thread return`` does not set the return value; write ``r0`` instead.

References
**********

* `Qualcomm Hexagon V67 Programmer's Reference Manual <https://docs.qualcomm.com/bundle/publicresource/80-N2040-59_AA_Qualcomm_Hexagon_V67_Programmers_Reference_Manual.pdf>`_
* `Hexagon toolchain releases (LLVM cross-compiler) <https://github.com/quic/toolchain_for_hexagon/releases>`_
* `QEMU Hexagon source (hexagon-sysemu-22-may-2026 branch) <https://github.com/qualcomm/qemu/tree/hexagon-sysemu-22-may-2026>`_
* `Hexagon Hypervisor <https://github.com/qualcomm/hexagon-hypervisor>`_
