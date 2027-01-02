.. Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
.. SPDX-License-Identifier: Apache-2.0

.. _arch_cpuid_guide:

Architectural CPU identification
################################

The CPU identification API lets applications query CPU information and raw
identification data without implementing architecture-specific register access
and decoding.

Applications can use this information for diagnostics or to enable software
features based on the CPU's hardware ID, model, or revision. For example,
during board bring-up or factory testing, an application can verify that each
CPU matches the expected hardware configuration.

To identify the CPU currently executing your code, you can also use
:c:func:`arch_proc_id`. It works independently of :kconfig:option:`CONFIG_ARCH_CPUID`.
Its return value can differ from the logical CPU index used by the CPUID API.

Common API
**********

Enable :kconfig:option:`CONFIG_ARCH_CPUID` and include
:zephyr_file:`include/zephyr/arch/cpuid.h`. The API requires no shell and adds
no implementation code or snapshot storage when disabled.

Pass a Zephyr logical CPU index or ``ARCH_CPUID_CPU_CURRENT`` for the current CPU.
Both queries read a snapshot captured at startup, so you can inspect another
CPU without running code on it.

* :c:func:`arch_cpuid_info_get` fills a :c:struct:`arch_cpuid_info` with
  the selected CPU's logical index, hardware ID, model ID, and decoded fields.
  Unknown names are ``NULL``. An unknown physical address width is reported as
  zero in ``pa_bits``.
* :c:func:`arch_cpuid_raw_get` fills a caller-owned :c:struct:`arch_cpuid_raw`
  with a NUL-terminated name and an undecoded 64-bit value. The application
  chooses how to format the result.

The optional ``arch`` member holds architecture-specific fields. Architectures
that provide it define ``struct arch_cpuid_info_ext`` in their CPUID header and
select :kconfig:option:`CONFIG_ARCH_HAS_CPUID_INFO_EXT`.

To enumerate raw entries, start at index zero and continue while the index is
below ``ARCH_CPUID_RAW_MAX_COUNT``. Stop early if the query returns ``-ENOENT``.
Entry order is stable for the lifetime of the image. Zero is a valid entry value.

Both queries require supervisor mode. They return ``-EPERM`` for userspace calls
before checking arguments, ``-EINVAL`` for invalid arguments, and ``-EAGAIN`` until
the selected CPU publishes its snapshot. Stored entries remain readable after
the CPU goes offline. The raw getter leaves its output unchanged on every error.

The :zephyr:code-sample:`cpuid` sample demonstrates identity queries,
raw enumeration, and shell output.

CPU selection on SMP systems
****************************

Each call resolves ``ARCH_CPUID_CPU_CURRENT`` independently. A thread may migrate
between calls. To read one CPU's entire snapshot, call :c:func:`arch_cpuid_info_get`
once with ``ARCH_CPUID_CPU_CURRENT`` and pass the returned ``cpu_index`` to each
:c:func:`arch_cpuid_raw_get` call. This works without pinning the thread.

If subsequent work must run on the identified CPU, enable
:kconfig:option:`CONFIG_SCHED_CPU_MASK` and pin a worker thread to that
``cpu_index`` with :c:func:`k_thread_cpu_pin` before starting it. A running
thread cannot pin itself.

Arm64 implementation
********************

Arm64 supports Cortex-A and Cortex-R in AArch64 state. The ``model_id`` and
``hardware_id`` fields hold the values of ``MIDR_EL1`` and ``MPIDR_EL1``, respectively.

Arm64 decodes ``arch.variant`` from ``MIDR_EL1[23:20]`` and ``arch.revision`` from
``MIDR_EL1[3:0]``. Zero is a valid value for either field.

The ``vendor_name`` field gives the full CPU implementer name for the code
in ``MIDR_EL1[31:24]``, as listed in the :ref:`Arm register manuals <arch_cpuid_sources>`.
The SoC manufacturer may differ. For example, the Cortex-A53 cores on an
AMD Zynq UltraScale+ device report ``Arm Limited``.

Zephyr recognizes the 13 implementer codes published in those manuals.
For the software-reserved code ``0x00`` and unlisted codes, Zephyr returns
``NULL`` for both ``vendor_name`` and ``core_name``. Part numbers are specific
to each implementer. Zephyr decodes ``core_name`` only for known Arm parts,
so a recognized vendor can have a ``NULL`` core name.

Snapshot capture
================

Each Arm64 CPU reads its identification registers at the exception level where
Zephyr receives control (EL3, EL2, or EL1). It publishes the snapshot after memory
initialization. The first snapshot remains valid across CPU restarts.

When Zephyr starts at EL2 or EL3, the captured values can differ from those later
visible at EL1. For example, EL1 may see ``VPIDR_EL2`` when reading ``MIDR_EL1``.
CPU identification leaves the EL2 identification traps and ``VPIDR_EL2`` unchanged.
Firmware or a hypervisor must permit or emulate identification register reads
and the data cache maintenance instructions used to preserve the startup snapshot.

Raw register indices
====================

Arm64 applications can select a register directly using the named indices in
:zephyr_file:`include/zephyr/arch/arm64/cpuid.h`.
This example reads ``ID_AA64PFR2_EL1`` from the snapshot of CPU 0.

.. code-block:: c

   struct arch_cpuid_raw entry;
   int err = arch_cpuid_raw_get(0U, ARM64_CPUID_PFR2, &entry);

Arm64 exports 22 entries for R-profile and 26 for A-profile. Only A-profile
exports ``ISAR3``, ``FPFR0``, ``ZFR0`` and ``SMFR0``. Use named indices because
numeric positions can differ between profiles. On Arm64, ``ARCH_CPUID_RAW_MAX_COUNT``
is an enum constant suitable for array bounds. The preprocessor cannot evaluate
its value in ``#if`` expressions.

.. _arch_cpuid_sources:

Arm references
==============

* `A-profile registers (DDI 0601, 2026-09)
  <https://developer.arm.com/documentation/ddi0601/2026-09>`_
* `R-profile register map (DDI 0628 A.b, D12.1)
  <https://developer.arm.com/documentation/ddi0628/ab>`_
* `Arm CPU part numbers
  <https://github.com/ARM-software/data/tree/0806afb1f3479432c30a9488872bd7040a1fe874/pmu>`_
* `Cortex-A320 MIDR in Trusted Firmware-A
  <https://github.com/TrustedFirmware-A/trusted-firmware-a/blob/98c6516520212393b3eef5321c9118fc7b1fc784/include/lib/cpus/aarch64/cortex_a320.h>`_

API reference
*************

.. doxygengroup:: arch_cpuid
