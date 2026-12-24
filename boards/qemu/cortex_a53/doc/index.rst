.. zephyr:board:: qemu_cortex_a53

Overview
********

This board configuration will use QEMU to emulate a generic Cortex-A53 hardware
platform.

This configuration provides support for an ARM Cortex-A53 CPU and these
devices:

* GIC-400 interrupt controller
* ARM architected timer
* PL011 UART controller

Hardware
********
Supported Features
==================

.. zephyr:board-supported-hw::

Devices
========
System Clock
------------

This board configuration uses a system clock frequency of 62.5 MHz.

Serial Port
-----------

This board configuration uses a single serial communication channel with the
CPU's UART0.

Known Problems or Limitations
==============================

The following platform features are unsupported:

* Writing to the hardware's flash memory


Programming and Debugging
*************************

.. zephyr:board-supported-runners::

Use this configuration to run basic Zephyr applications and kernel tests in the QEMU
emulated environment, for example, with the :zephyr:code-sample:`synchronization` sample:

.. zephyr-app-commands::
   :zephyr-app: samples/synchronization
   :host-os: unix
   :board: qemu_cortex_a53
   :goals: run

This will build an image with the synchronization sample app, boot it using
QEMU, and display the following console output:

.. code-block:: console

        ***** Booting Zephyr OS build zephyr-v2.0.0-1657-g99d310da48e5 *****
        threadA: Hello World from qemu_cortex_a53!
        threadB: Hello World from qemu_cortex_a53!
        threadA: Hello World from qemu_cortex_a53!
        threadB: Hello World from qemu_cortex_a53!
        threadA: Hello World from qemu_cortex_a53!
        threadB: Hello World from qemu_cortex_a53!
        threadA: Hello World from qemu_cortex_a53!
        threadB: Hello World from qemu_cortex_a53!

Exit QEMU by pressing :kbd:`CTRL+A` :kbd:`x`.

Running the Kernel at EL2
=========================

The ``qemu_cortex_a53/qemu_cortex_a53/el2`` variant keeps the Zephyr kernel at Non-secure EL2
(:kconfig:option:`CONFIG_ARM64_KERNEL_EL2`). QEMU starts the image at EL2 with virtualization
enabled and without secure firmware, so PSCI is reached through SMC:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :host-os: unix
   :board: qemu_cortex_a53/qemu_cortex_a53/el2
   :goals: run

The ``qemu_cortex_a53/qemu_cortex_a53/smp_el2`` variant runs the same EL2 kernel on two CPUs and
starts the secondary CPU through PSCI.

Debugging
=========

Refer to the detailed overview about :ref:`application_debugging`.

Networking
==========

The board supports the QEMU built-in Ethernet adapter to connect to the host
system. See :ref:`networking_with_eth_qemu` for details.

It is also possible to use SLIP networking over an emulated serial port.
Although this board only supports a single UART, so subsystems like logging
and shell would need to be disabled, therefore this is not directly supported.

References
**********

.. target-notes::

1. (ID050815) ARM® Cortex®-A Series - Programmer’s Guide for ARMv8-A
2. (ID070919) Arm® Architecture Reference Manual - Armv8, for Armv8-A architecture profile
3. (ARM DAI 0527A) Application Note Bare-metal Boot Code for ARMv8-A Processors
4. AArch64 Exception and Interrupt Handling
5. Fundamentals of ARMv8-A
