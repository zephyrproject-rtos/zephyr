.. zephyr:code-sample:: zvisor-lifecycle
   :name: ZVisor virtual machine lifecycle
   :relevant-api: zvisor

   Run two Zephyr guests on their own CPUs, and stop, reset and destroy one of them.

Overview
********

The host application runs at EL2 and reserves CPU 0 for host threads. It creates and starts two
:ref:`zvisor` virtual machines, each with one dedicated CPU (CPU 1 and CPU 2) and 2 MiB of RAM.
``vm0`` receives a passthrough physical UART as its console (``uart0`` on QEMU, where the host uses
the semihosting console; ``uart3`` on Radxa ROCK 5B, where the host keeps ``uart2``), while ``vm1``
has no console. The host then takes ``vm0`` through the other states while ``vm1`` continues to
run. Each guest counts the seconds since its start in memory that it shares with the host,
increments an atomic counter in a memory region shared by both virtual machines, and prints its
uptime on its console when a UART is assigned. Resetting a virtual machine clears its private RAM
while keeping the shared memory intact. The host prints the state and counters after every step.

The overlay of the host defines the virtual machines. :ref:`sysbuild` builds the guest application
in :zephyr_file:`samples/subsys/zvisor/lifecycle/guest` for the :zephyr:board:`zvisor_vm_arm64`
board once for each virtual machine, enabling the UART console automatically for ``vm0`` and
leaving it off for ``vm1``.

Building and Running
********************

.. zephyr-app-commands::
   :zephyr-app: samples/subsys/zvisor/lifecycle
   :board: qemu_cortex_a53/qemu_cortex_a53/smp_el2
   :goals: build run
   :west-args: --sysbuild
   :compact:

Sample Output
*************

On QEMU, the host semihosting console and the passthrough ``uart0`` of ``vm0`` share the terminal:

.. code-block:: console

   *** Booting Zephyr OS build ... ***
   guest: up 0 s
   guest: up 1 s
   Create and start both:
     vm0 is running, up 1 s
     vm1 is running, up 1 s
     shared counter: 4
   Stop vm0:
     vm0 is stopped
     vm1 is running, up 2 s
     shared counter: 6
   Reset vm0:
     vm0 is ready
     vm1 is running, up 4 s
     shared counter: 7
   *** Booting Zephyr OS build ... ***
   guest: up 0 s
   guest: up 1 s
   Start vm0:
     vm0 is running, up 1 s
     vm1 is running, up 6 s
     shared counter: 11
   Destroy vm0:
     vm0 is defined
     vm1 is running, up 7 s
     shared counter: 12
