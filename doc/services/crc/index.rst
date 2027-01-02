.. _crc:

CRC
###

Overview
********

The CRC subsystem provides software implementations of various Cyclic Redundancy Check algorithms
for data integrity verification.
CRCs are commonly used to detect accidental changes to data in storage and communication systems.

The subsystem offers a comprehensive set of CRC algorithms including CRC-4, CRC-7, CRC-8, CRC-16,
CRC-24, and CRC-32 variants, and provides optional hardware acceleration support when available.

The same functions can be backed by three implementations. For each CRC algorithm, the first one in
this list that supports it is used:

#. A CRC peripheral, when the ``zephyr,crc`` chosen node is set.
#. CRC instructions of the CPU, when the architecture provides them (see :ref:`crc_cpu_instructions`).
#. The software implementation.

.. note::
   This library is distinct from the :ref:`CRC hardware driver API <crc_api>`, which provides an
   interface to hardware CRC acceleration peripherals.

   When a hardware CRC unit is available and the ``zephyr,crc`` property has been set in the
   ``/chosen`` node in Devicetree, the library functions will default to using hardware
   acceleration for improved performance (can be disabled by setting
   :kconfig:option:`CONFIG_CRC_HW_HANDLER` to ``n``).

Usage
=====

To compute a CRC, include the appropriate header and call the desired function:

.. code-block:: c

   #include <zephyr/sys/crc.h>

   uint8_t data[] = {0x01, 0x02, 0x03, 0x04};
   uint32_t checksum = crc32_ieee(data, sizeof(data));

For streaming data processed in chunks, use the "update" variants:

.. code-block:: c

   uint32_t crc = 0;
   crc = crc32_ieee_update(crc, chunk1, len1);
   crc = crc32_ieee_update(crc, chunk2, len2);
   /* Final CRC value is in 'crc' */

The generic :c:func:`crc_by_type` function provides a unified interface to select the CRC algorithm
at runtime.

.. _crc_cpu_instructions:

CPU Instructions
================

Some CPUs have instructions for specific CRC algorithms. They are used by the functions below
without any configuration by the application and without a CRC device. They can be called from user
mode threads and from ISRs.

* :c:func:`crc32_ieee` and :c:func:`crc32_ieee_update`, when
  :kconfig:option:`CONFIG_ARCH_HAS_CRC32_IEEE` is selected.
* :c:func:`crc32_c`, when :kconfig:option:`CONFIG_ARCH_HAS_CRC32_C` is selected.

On Armv8-A and Armv9-A, the SoC selects :kconfig:option:`CONFIG_ARMV8_A_CRC` (AArch64) or
:kconfig:option:`CONFIG_AARCH32_ARMV8_A_CRC` (AArch32) when its CPUs implement the CRC32
instructions.

On an SoC that also has a CRC peripheral, set :kconfig:option:`CONFIG_CRC_HW_HANDLER` to ``n`` to use
the CPU instructions instead of the peripheral.

Configuration
*************

Related configuration options:

* :kconfig:option:`CONFIG_CRC` - Enable CRC support
* :kconfig:option:`CONFIG_CRC_HW_HANDLER` - Enable hardware CRC acceleration
* :kconfig:option:`CONFIG_CRC_SHELL` - Enable CRC shell commands
* :kconfig:option-regex:`CONFIG_CRC[0-9].*` - Enable software implementations of specific CRC
  algorithms

API Reference
*************

.. doxygengroup:: crc
