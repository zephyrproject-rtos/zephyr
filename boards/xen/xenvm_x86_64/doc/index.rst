.. SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
.. SPDX-License-Identifier: Apache-2.0

.. zephyr:board:: xenvm_x86_64

x86-64 PVH guest
################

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
