.. Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
.. SPDX-License-Identifier: Apache-2.0

Arm64 CPU identification tests
##############################

The tests compare the model ID, ``arch.variant`` and ``arch.revision`` returned by
:c:func:`arch_cpuid_info_get` with the expected ``MIDR_EL1`` value for each CPU model.
EL1 may see a virtual ID after startup. The tests compare the other raw entries
with direct register reads. The SMP tests also check that starting a deferred
CPU preserves the primary CPU's snapshot.

The default A-profile and R-profile configurations use Cortex-A55 and Cortex-R82
IDs, respectively. Two additional A-profile scenarios use ``CPUID_TEST_MODEL``
to select the MIDR and expected names for each test.

* ``a320`` identifies a Cortex-A320 from ``Arm Limited``.
* ``unknown_part`` returns ``Arm Limited`` as the vendor and a ``NULL`` core name.

Two QEMU scenarios override ``MIDR_EL1`` on ``qemu_cortex_a53`` using
``CPUID_TEST_MIDR``. They keep the Cortex-A55 part number and vary only the
implementer to verify that part numbers are specific to each implementer.

* ``0x41`` returns ``Arm Limited`` and ``Cortex-A55``.
* ``0xff`` returns ``NULL`` for both names.

A third scenario runs QEMU's A64FX CPU model with its native MIDR and
expects ``Fujitsu Ltd.`` with a ``NULL`` core name.

On a two-CPU QEMU Cortex-A53 with SMP disabled, the test starts CPU 1 with
:c:func:`arch_cpu_start` and checks that local and remote queries report
the same CPU index and hardware ID.

Tests also cover raw inventory, caller-owned results, and invalid arguments.
Userspace tests verify that both queries return ``-EPERM`` before checking
arguments and leave the output unchanged. No shell is required.

Run the FVP and QEMU tests with :kconfig:option:`CONFIG_USERSPACE` enabled:

.. code-block:: shell

   west twister --integration -T tests/arch/arm64/cpuid

The :zephyr:code-sample:`cpuid` shell tests run on QEMU with userspace
disabled for both secure and non-secure boot.
