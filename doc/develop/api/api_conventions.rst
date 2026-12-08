.. _api_conventions:

C API Classification and Conventions
####################################

This page describes how C programming interfaces (function prototypes,
structures, types, and macros) in the main Zephyr repository are classified
and how developers can identify the stability guarantees that apply to a given
symbol.

.. note::

   Only APIs defined in the main Zephyr tree are subject to
   :ref:`api_lifecycle`. External projects integrated as :ref:`modules` define
   their own API lifecycle rules. Vendor-specific hardware interfaces are
   further governed by :ref:`vendor_specific_api_policy`.

API Classes
***********

Zephyr classifies C symbols into three classes (see :ref:`glossary` for full
definitions):

- :term:`Public API <public API>`
- :term:`Internal API <internal API>`
- :term:`Private API <private API>`

API classification can evolve over time. To propose promoting a private or
internal API to a public API, follow the :ref:`rfcs` process.

Identifying C API Classes
*************************

Because header files under :zephyr_file:`include/zephyr/` occasionally declare
inline functions or helper macros that reference internal symbols, header path
alone is not sufficient to identify every public symbol. Doxygen documentation
is the authoritative reference for C API visibility (see :ref:`doxygen_style`).

Public
   Symbols declared in header files under :zephyr_file:`include/zephyr/`
   **and** documented in a public Doxygen group (``@defgroup`` or
   ``@def_driverbackendgroup``; see :ref:`doxygen_groups`), without being
   hidden by ``@cond INTERNAL_HIDDEN`` (see :ref:`doxygen_internals`).

Internal
   Symbols declared in headers under :zephyr_file:`include/zephyr/internal/`
   (or subsystem ``internal/`` subdirectories) or explicitly hidden from public
   API documentation using ``@cond INTERNAL_HIDDEN`` / ``@endcond`` (see
   :ref:`doxygen_internals`).

Private
   Symbols declared in header files outside :zephyr_file:`include/zephyr/`
   (such as component-local headers), or symbols prefixed with ``z_``. For
   historical reasons, some symbols prefixed with ``z_`` remain public until
   migrated.

Reserved Kernel Prefixes
************************

In addition to subsystem prefixes described in :ref:`naming_conventions`, the
following symbol prefixes are reserved for core Zephyr public APIs:

.. list-table:: Reserved Kernel Prefixes
   :header-rows: 1
   :widths: 15 50 35

   * - Prefix
     - Description
     - Example
   * - ``atomic_``
     - Atomic operations
     - :c:func:`atomic_test_and_set_bit_to`
   * - ``device_``
     - Device model and initialization APIs
     - :c:func:`device_get_binding`
   * - ``irq_``
     - Interrupt management operations
     - :c:macro:`irq_disable`
   * - ``k_``
     - Kernel-specific APIs
     - :c:func:`k_busy_wait`
   * - ``sys_``
     - System-wide utilities that do not fit other namespaces
     - :c:func:`sys_cache_data_disable`
