.. zephyr:code-sample:: ext_flash_loader_external_data
   :name: Data in external flash
   :relevant-api: flash_interface

   Program data into an external flash with west flash and check it at run time.

Overview
********

The application has a 4 KB table in the external flash, the rest of it is in
the internal flash. ``west flash`` writes both parts: the internal one with the
usual runner of the board, the external one with the external flash loader, a
small Zephyr application that runs from RAM.

At startup, the application reads the table with :c:func:`flash_read` and
compares it with the values it expects.

The size of the table is set with ``CONFIG_APP_EXT_DATA_WORDS``.

The loader is enabled with ``SB_CONFIG_EXT_FLASH_LOADER=y`` in
:file:`sysbuild.conf`, so the sample has to be built with sysbuild.

Requirements
************

* A :zephyr:board:`nucleo_c5a3zg` board
* A B-M2MEM-PACK1 memory card, variant 33BA

The ``ext-nor0`` devicetree alias selects the external flash.

Building and Running
********************

.. zephyr-app-commands::
   :zephyr-app: samples/subsys/ext_flash_loader/external_data
   :board: nucleo_c5a3zg
   :shield: b_m2mem_pack1_mb1927_33ba
   :west-args: --sysbuild
   :goals: build flash
   :compact:

Sample Output
=============

.. code-block:: console

   external data at 0x90000000, flash offset 0x0
   external data OK, 4096 bytes

If the external flash was not programmed, the application reports the first
word that differs:

.. code-block:: console

   external data MISMATCH at word 0: 0xffffffff, expected 0x9e3779b9
