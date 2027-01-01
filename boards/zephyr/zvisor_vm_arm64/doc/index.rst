.. SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
.. SPDX-License-Identifier: Apache-2.0

.. zephyr:board:: zvisor_vm_arm64

Overview
********

The ``zvisor_vm_arm64`` board is the arm64 virtual machine that the :ref:`zvisor` hypervisor
provides to a guest. It has no runner or emulator: a host application embeds the image and starts
it.

Hardware
********

When the guest is built together with its host, the devicetree describes the virtual machine that
the host defines, as explained in :ref:`zvisor`. Otherwise, it describes a virtual machine with the
hardware in :zephyr_file:`boards/zephyr/zvisor_vm_arm64/zvisor_vm_arm64.dts`.

Zephyr runs at Non-secure EL1 and reads the frequency of the timer when it starts.

The console is enabled if the virtual machine has a ``zephyr,console``, which is a UART that the
host assigns to it.

Supported Features
==================

.. zephyr:board-supported-hw::

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

:zephyr:code-sample:`zvisor-lifecycle` builds a host together with its guest via Sysbuild. A guest
can also be built independently against ``zvisor_vm_arm64`` with a devicetree overlay describing
the target VM's hardware and loaded at runtime through :c:func:`zvisor_vm_image_set`:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: zvisor_vm_arm64
   :goals: build

A guest with several CPUs also needs :kconfig:option:`CONFIG_SMP` and
:kconfig:option:`CONFIG_MP_MAX_NUM_CPUS`. A guest that uses interrupts above 63 also needs
:kconfig:option:`CONFIG_SOC_ZVISOR_ARM64_NUM_IRQS` set above the highest interrupt number it uses.
