.. SPDX-FileCopyrightText: Copyright 2026 NXP
.. SPDX-License-Identifier: Apache-2.0

NBU Debug Report
----------------

When the Narrow Band Unit (NBU) firmware hits a fault, an assert or raises a
warning, the host can report it on the console. Enable it with:

.. code-block:: cfg

   CONFIG_SOC_VENDOR_NXP_NBU_DEBUG=y

This option requires the NBU support (:kconfig:option:`CONFIG_NXP_NBU`, enabled
by Bluetooth or IEEE 802.15.4) and the ``shmem_nbu_dbg`` shared memory region
in the devicetree.

Before each low power entry (or before WFI when :kconfig:option:`CONFIG_PM` is
disabled), the idle thread reads the NBU status register. When an event is
reported, low power entry is skipped and a system workqueue item reads the NBU
debug structure from shared RAM and logs its analysis:

* On new warnings, the warning circular table is printed, the arrow marking
  the most recent entry.
* On a fault or an assert, the assert file and line, or the fault registers
  with a CFSR decoding, and the execution context are printed, followed by a
  raw dump of the BLE debug data framed by ``DBG_BLE_START`` and
  ``DBG_BLE_END`` markers so the console log can be parsed offline.

The log level is controlled by :kconfig:option:`CONFIG_NXP_NBU_LOG_LEVEL`.

.. note::

   A fault report is a burst of several tens of log messages. With the default
   deferred logging mode, some of them can be dropped when the log buffer
   overflows. Enable :kconfig:option:`CONFIG_LOG_MODE_IMMEDIATE` to print each
   message synchronously and get the complete report.

Below is an example of the report printed when the NBU crashes on a precise
bus fault (register values, addresses and dump content are illustrative):

.. code-block:: console

   <err> nxp_nbu: NBU Debug version: 0x0001
   <err> nxp_nbu: === NBU Fault/Assert Analysis ===
   <err> nxp_nbu: NBU Fault Detected
   <err> nxp_nbu: Exception Information:
   <err> nxp_nbu:   Exception ID: 0x00000005
   <err> nxp_nbu:   NBU SHA1    : 0x3f2a9c1d
   <err> nxp_nbu: Processor State:
   <err> nxp_nbu:   PC  (Program Counter) : 0x0000a3f4
   <err> nxp_nbu:   LR  (Link Register)   : 0x0000a3b9
   <err> nxp_nbu:   SP  (Stack Pointer)   : 0x48802f10
   <err> nxp_nbu:   PSR (Program Status)  : 0x61000000
   <err> nxp_nbu: General Purpose Registers:
   <err> nxp_nbu:   R0:  0xdeadbeef  R1:  0x00000000  R2:  0x00000010  R3:  0x48800400
   <err> nxp_nbu:   R4:  0x48801c20  R5:  0x00000001  R6:  0x00000000  R7:  0x48802f10
   <err> nxp_nbu:   R8:  0x00000000  R9:  0x00000000  R10: 0x00000000  R11: 0x00000000
   <err> nxp_nbu:   R12: 0x0000a001
   <err> nxp_nbu: Fault Status Analysis:
   <err> nxp_nbu:   CFSR (Configurable Fault Status): 0x00008200
   <err> nxp_nbu:   Bus Faults Detected:
   <err> nxp_nbu:     - Precise data bus error
   <err> nxp_nbu:       Cause: Bus fault on data access (address in BFAR is valid)
   <err> nxp_nbu:     Faulting Address (BFAR): 0xdeadbeef
   <err> nxp_nbu: Execution Context:
   <err> nxp_nbu:   Mode: Thread Mode
   <err> nxp_nbu:   Thread Address: 0x48801c20
   <err> nxp_nbu:   Thread Name: ll_task
   <err> nxp_nbu: === End of NBU Fault/Assert Analysis ===
   <err> nxp_nbu: BLE Debug Data (Raw - 64 bytes):
   <err> nxp_nbu: DBG_BLE_START
   <err> nxp_nbu: 0000: 01 00 00 00 A4 3F 00 00 00 00 00 00 10 00 00 00
   <err> nxp_nbu: 0010: 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
   <err> nxp_nbu: 0020: 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
   <err> nxp_nbu: 0030: 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
   <err> nxp_nbu: DBG_BLE_END

On an NBU assert, the fault registers are replaced by the assert location:

.. code-block:: console

   <err> nxp_nbu: === NBU Fault/Assert Analysis ===
   <err> nxp_nbu: NBU Assert Detected
   <err> nxp_nbu:   Line: 412
   <err> nxp_nbu:   File name: ll_sched.c

When the NBU only raises warnings, the report is limited to the warning
circular table:

.. code-block:: console

   <wrn> nxp_nbu: 1 new NBU warning(s)
   <err> nxp_nbu: NBU Debug version: 0x0001
   <wrn> nxp_nbu: === Warning Circular Table ===
   <wrn> nxp_nbu:   12
   <wrn> nxp_nbu: ->7
   <wrn> nxp_nbu:   0
   <wrn> nxp_nbu:   0
