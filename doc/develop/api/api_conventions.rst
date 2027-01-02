.. _api_conventions:

C API Classification and Conventions
####################################

This page describes how C programming interfaces (function prototypes, structures, types, and
macros) in the main Zephyr repository are classified and how developers can identify the stability
guarantees that apply to a given symbol.

.. note::

   Only APIs defined in the main Zephyr tree are subject to :ref:`api_lifecycle`. External
   projects integrated as :ref:`modules` define their own API lifecycle rules. Vendor-specific
   hardware interfaces are further governed by :ref:`vendor_specific_api_policy`.

API Classes
***********

Zephyr classifies C symbols into three classes (see :ref:`glossary` for full definitions):

- :term:`Public API <public API>`
- :term:`Internal API <internal API>`
- :term:`Private API <private API>`

API classification can evolve over time. To propose promoting a private or internal API to a public
API, follow the :ref:`rfcs` process.

Identifying C API Classes
*************************

Because public header files occasionally declare inline functions or helper macros that reference
non-public symbols, header file location alone is not sufficient to identify every public symbol.
Zephyr's published Doxygen API documentation is the authoritative reference for C API visibility
(see :ref:`doxygen_style`). Where a symbol has a public declaration, that public classification
takes precedence over any hidden or internal backing definition.

Public
   Symbols documented in Zephyr's published Doxygen API documentation within a public Doxygen
   group (``@defgroup`` or ``@def_driverbackendgroup`` outside ``internal_api``; see
   :ref:`doxygen_groups`) and not hidden by ``@cond INTERNAL_HIDDEN`` or ``@internal``. Public
   headers typically reside under :zephyr_file:`include/zephyr/`.

Internal
   Symbols documented under the ``internal_api`` Doxygen group (see
   :zephyr_file:`doc/_doxygen/groups.dox`), or declared in internal headers such as
   :zephyr_file:`include/zephyr/internal/`, subsystem ``internal/`` subdirectories, or
   ``*_internal.h`` headers for cross-component use.

Private
   Symbols hidden from Doxygen using ``@cond INTERNAL_HIDDEN`` / ``@endcond`` (see
   :ref:`doxygen_internals`) or ``@internal``, symbols prefixed with ``z_`` (noting that for
   historical reasons some ``z_``-prefixed symbols remain public until migrated), or symbols
   declared in component-local or private headers (such as ``*_priv.h`` / ``*_private.h``) outside
   public include directories.

Reserved Kernel Prefixes
************************

In addition to subsystem prefixes described in :ref:`naming_conventions`, the following symbol
prefixes are reserved for core Zephyr public APIs:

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
     - Kernel service APIs (threads, synchronization, timers, memory allocation, etc.)
     - :c:func:`k_busy_wait`
   * - ``sys_``
     - System-wide utilities that do not fit other namespaces
     - :c:func:`sys_cache_data_disable`
