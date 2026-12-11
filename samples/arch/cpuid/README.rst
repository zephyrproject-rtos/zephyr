.. Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
.. SPDX-License-Identifier: Apache-2.0

.. zephyr:code-sample:: cpuid
   :name: Architectural CPU identification
   :relevant-api: arch_cpuid

   List CPUs and show decoded identities and raw registers through the shell.

Overview
********

The sample enables :kconfig:option:`CONFIG_ARCH_CPUID` and :kconfig:option:`CONFIG_SHELL`.

* ``cpuid list`` lists logical CPU indices, profiles, and models. Missing snapshots
  appear as ``not captured``.
* ``cpuid show [cpu]`` prints the common fields of :c:struct:`arch_cpuid_info`.
  On Arm64 it also prints ``arch.variant`` and ``arch.revision``.
  Unavailable names and physical address widths appear as ``unknown``.
* ``cpuid show raw [cpu]`` prints the raw register names, values, and count.

Both ``show`` commands accept a decimal CPU index. If omitted, the command selects
the CPU executing the query. The raw command uses that same index for every
register. Hexadecimal text conversion preserves 64-bit values with minimal formatters.

Building and Running
********************

Run on QEMU Cortex-A53 with one CPU.

.. zephyr-app-commands::
   :zephyr-app: samples/arch/cpuid
   :board: qemu_cortex_a53
   :build-dir: single
   :goals: run
   :compact:

Use the SMP variant to query two CPUs.

.. zephyr-app-commands::
   :zephyr-app: samples/arch/cpuid
   :board: qemu_cortex_a53//smp
   :build-dir: smp
   :goals: run
   :compact:

.. code-block:: console
   :caption: QEMU Cortex-A53 with two CPUs (register list abbreviated)

   CPU identification shell ready. Use 'cpuid list' or 'cpuid show [raw] [cpu]'.
   uart:~$ cpuid list
   CPU  Profile         Model
   0    Arm A-profile   Cortex-A53
   1    Arm A-profile   Cortex-A53
   uart:~$ cpuid show 0
   CPU index        : 0
   Hardware ID      : 0x0000000080000000
   Model ID         : 0x00000000410fd034
   Vendor           : Arm Limited
   Core             : Cortex-A53
   Profile          : Arm A-profile
   Variant          : 0
   Revision         : 4
   Physical address : 40 bits
   uart:~$ cpuid show 1
   CPU index        : 1
   Hardware ID      : 0x0000000080000001
   Model ID         : 0x00000000410fd034
   Vendor           : Arm Limited
   Core             : Cortex-A53
   Profile          : Arm A-profile
   Variant          : 0
   Revision         : 4
   Physical address : 40 bits
   uart:~$ cpuid show raw 1
   Register             Raw value
   MIDR_EL1             0x00000000410fd034
   MPIDR_EL1            0x0000000080000001
   REVIDR_EL1           0x0000000000000100
   ...
   Raw registers: 26

Both CPUs share a model ID and revision. Their hardware IDs distinguish the two cores.

For Arm64 FVP, use ``fvp_base_revc_2xaem/v9a`` for Cortex-A or
``fvp_baser_aemv8r/fvp_aemv8r_aarch64`` for Cortex-R.
