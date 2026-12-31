.. zephyr:board:: qemu_cortex_a7

Overview
********

This board configuration uses QEMU to emulate the generic ``virt`` machine with a single Arm
Cortex-A7 CPU. Zephyr runs in Non-Secure state and uses the AArch32 MMU.

The configuration provides support for these devices:

* Arm architected timer
* Arm GICv3 interrupt controller
* Arm PL011 UART controller

QEMU provides the PSCI firmware interface, which is called through ``HVC``.

Hardware
********

Supported Features
==================

.. zephyr:board-supported-hw::

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

Use this configuration to run basic Zephyr applications and kernel tests in the QEMU emulated
environment, for example, with the :zephyr:code-sample:`hello_world` sample:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :host-os: unix
   :board: qemu_cortex_a7
   :goals: run

Exit QEMU by pressing :kbd:`CTRL+A` :kbd:`x`.
