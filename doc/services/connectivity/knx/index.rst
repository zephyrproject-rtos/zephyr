.. _knx:

KNX
###

`KNX <https://www.knx.org/>`_ (ISO/IEC 14543-3, also standardized as
EN 50090) is a field-bus protocol for home and building automation. This
subsystem implements a KNX device stack for Zephyr, covering:

* **TP1** (twisted pair, 9600 bit/s) as the bus medium.
* **S-Mode**, **System B** (mask version ``07B0h``): a device whose
  parameters and Group Object bindings are configured by the ETS
  (`Engineering Tool Software <https://www.knx.org/knx-en/for-professionals/software/>`_)
  through direct memory access, rather than compiled in.
* An **end device** role only - no line/backbone coupler, no IP or RF
  medium, no KNX Data Secure.

Source layout
**************

.. list-table::
   :header-rows: 1

   * - Location
     - Contents
   * - :zephyr_file:`subsys/knx`
     - The protocol stack.
   * - :zephyr_file:`drivers/knx`
     - Physical-layer (L1) drivers: the software loopback driver (:kconfig:option:`CONFIG_KNX_LOOPBACK`), for testing without a bus.
   * - :zephyr_file:`include/zephyr/knx`
     - Public headers: packet buffer (``knx_pkt.h``), core types
       (``knx_core.h``) and the L1 driver contract (``knx_l1.h``).
   * - :zephyr_file:`tests/subsys/knx`
     - Host-side ``ztest`` suites, built for ``native_sim``.

Architecture
************

A single ``struct knx_pkt`` (allocated from a ``k_mem_slab``,
:kconfig:option:`CONFIG_KNX_PKT_POOL_SIZE`) carries a frame through every
layer. Ownership is refcounted: **every function taking a**
``struct knx_pkt *`` **consumes it** - the callee either frees it
(``knx_pkt_unref()``) or hands it to the next layer. A caller that needs to
keep the pointer afterwards must ``knx_pkt_ref()`` it first.

.. list-table:: Components
   :header-rows: 1

   * - Component
     - File
     - Notes
   * - L1 Physical
     - :zephyr_file:`drivers/knx`
     - L1 drivers implement the ``knx_phy_driver_api`` of ``knx_l1.h``;
       the stack never calls a driver by name.

Configuration
*************

The subsystem is enabled with :kconfig:option:`CONFIG_KNX_STACK`. A
physical-layer driver is required alongside it.

Some of the more commonly-tuned options:

.. list-table::
   :header-rows: 1

   * - Option
     - Purpose
   * - :kconfig:option:`CONFIG_KNX_PKT_POOL_SIZE`
     - Number of ``knx_pkt`` slab slots (each ~300 bytes).

See :zephyr_file:`subsys/knx/Kconfig` for the full list.

Testing
*******

The host-side suites under :zephyr_file:`tests/subsys/knx` don't need any
hardware; they build for ``native_sim``:

.. code-block:: bash

   west build -p always -b native_sim tests/subsys/knx/loopback
   ./build/zephyr/zephyr.exe

API Reference
**************

.. doxygengroup:: knx_pkt

.. doxygengroup:: knx_core
