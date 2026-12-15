.. zephyr:board:: xenvm_x86_64

Overview
********

This board runs Zephyr as a 64-bit Xen PVH guest on x86-64. Xen starts the Zephyr ELF
image directly, without firmware or a bootloader in the guest.

The default configuration uses one virtual CPU and 16 MiB of RAM.
The guest has no IO-APIC. Xen delivers event channel notifications directly to a CPU
interrupt vector.

Hardware
********

Supported Features
==================

.. zephyr:board-supported-hw::

Building and Running
********************

Build the ELF image with the Xen PVH entry point:

.. zephyr-app-commands::
   :zephyr-app: samples/synchronization
   :board: xenvm_x86_64
   :goals: build

Copy ``build/zephyr/zephyr.elf`` to an x86 Xen Dom0. In the same directory, create
``zephyr.conf`` with the following guest settings:

.. code-block:: text

   type = "pvh"
   name = "zephyr"
   kernel = "zephyr.elf"
   vcpus = 1
   memory = 16

Run ``xl create -c zephyr.conf`` from that directory to start the guest and attach to
its paravirtual console.

References
**********

`x86/HVM direct boot ABI (PVH) <https://xenbits.xen.org/docs/unstable/misc/pvh.html>`_

`xl.cfg (guest configuration file) manual <https://xenbits.xen.org/docs/unstable/man/xl.cfg.5.html>`_
