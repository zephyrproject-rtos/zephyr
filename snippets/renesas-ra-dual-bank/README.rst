.. _snippet-renesas-ra-dual-bank:

Renesas RA dual bank snippet (renesas-ra-dual-bank)
###################################################

.. code-block:: console

   west build -S renesas-ra-dual-bank [...]

Overview
********

This snippet enables the code flash dual bank mode of the Renesas RA Flash-HP controller
(:kconfig:option:`CONFIG_FLASH_RENESAS_RA_HP_DUAL_BANK`) and changes the devicetree of the board,
which describes the code flash in linear mode with the ``boot_partition``, ``slot0_partition`` and
``slot1_partition`` partitions and ``zephyr,code-partition`` set to ``slot0_partition``:

* ``code_flash`` is reduced to the first bank (``0x00000000``, lower address window), with the
  ``boot_partition`` and ``slot0_partition`` set to the layout of the bank (64 KB boot, the rest
  for the image).
* ``code_flash_bank1`` is added at ``0x00200000`` (upper address window), with the
  ``boot_bank1_partition`` and ``slot1_partition`` partitions. ``slot1_partition`` is moved from
  ``code_flash`` to this node.

``zephyr,code-partition`` is not changed: the board selects ``slot0_partition`` and MCUboot
selects ``boot_partition``.

The snippet must be applied to the application and to the MCUboot image. When using sysbuild, it
is applied to all the images.

Supported boards
****************

.. list-table::
   :header-rows: 1

   * - Board
     - Code flash
     - Bank
     - Overlay
   * - ``ek_ra4l1``, ``ek_ra4c1``
     - 512 KB
     - 256 KB
     - :file:`bank-256k.overlay`
   * - ``ek_ra6m4``, ``fpb_ra6e1``
     - 1 MB
     - 512 KB
     - :file:`bank-512k.overlay`
   * - ``ek_ra6m5``
     - 2 MB
     - 1 MB
     - :file:`bank-1m.overlay`
   * - ``fpb_ra8e1``
     - 1 MB
     - 512 KB
     - :file:`bank-512k-ra8.overlay`
   * - ``ek_ra8m1``, ``ek_ra8d1``, ``aik_ra8d1``, ``cpkcor_ra8d1b``, ``mck_ra8t1``
     - 2016 KB
     - 992 KB
     - :file:`bank-992k-ra8.overlay`

On the RA8 boards with 2 MB code flash, the last 32 KB of each bank are not available in dual
bank mode, so a bank is 992 KB.

.. note::

   On some boards the first programming after a new MCU (linear mode) only switches the MCU to dual
   bank mode, and the image is not written to bank 0. Program the image a second time.
