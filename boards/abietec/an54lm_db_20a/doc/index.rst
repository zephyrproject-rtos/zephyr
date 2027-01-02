.. zephyr:board:: an54lm_db_20a

Overview
********
The abietec(A Raytac Group Company) AN54LM-DB-20A has its own board definition for the Nordic Semiconductor
nRF54LM20A Arm Cortex-M33 CPU and the abietec nRF54LM20A SoC module: AN54LM-20A.

.. figure:: img/an54lm_db_20a.webp
   :alt: abietec AN54LM-DB-20A development board
   :align: center
   :width: 100%

   abietec(A Raytac Group Company) AN54LM-DB-20A.

Board Targets
*************

* ``an54lm_db_20a/nrf54lm20a/cpuapp``
* ``an54lm_db_20a/nrf54lm20a/cpuapp/ns``
* ``an54lm_db_20a/nrf54lm20a/cpuflpr``

Hardware
********

Pin, clock, memory, peripheral and runner settings are inherited from the supplied
Nordic DK configuration. Verify these against the actual board schematic.

.. zephyr:board-supported-hw::

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

From the Zephyr repository, using the source SDK version:

.. code-block:: console

   west build -p always -d build_a -b an54lm_db_20a/nrf54lm20a/cpuapp samples/hello_world -- -DBOARD_ROOT=C:/work/an54lm_board_root
   west flash -d build_a

Set ``BOARD_ROOT`` to the directory containing ``boards/abietec/an54lm_db_20a``.
For example, ``C:/work/an54lm_board_root`` contains the ``boards`` directory.
Connect a supported debug probe and monitor the configured console to verify
Hello World output after flashing.

Non-Secure Application
======================

The Non-Secure target inherits TF-M settings from the source board definition.
Use a separate build directory:

.. code-block:: console

   west build -p always -d build_a_ns -b an54lm_db_20a/nrf54lm20a/cpuapp/ns samples/hello_world -- -DBOARD_ROOT=C:/work/an54lm_board_root
   west flash -d build_a_ns

FLPR Core
=========

The FLPR target requires sysbuild and the source SDK's application-core launcher
setup:

.. code-block:: console

   west build -p always --sysbuild -d build_a_flpr -b an54lm_db_20a/nrf54lm20a/cpuflpr samples/hello_world -- -DBOARD_ROOT=C:/work/an54lm_board_root
   west flash -d build_a_flpr

LED Test
========

After checking the ``led0`` GPIO mapping against the schematic, build and flash
``samples/basic/blinky`` using the application-core target.

Documentation Files
*******************

Place ``an54lm_db_20a.webp`` in the same ``doc`` directory as this document.
The board catalog figure uses the image named after the board.
This file and ``index_nordic_src.rst`` contain matching text. If your documentation
build includes both files, use one as the documentation entry and exclude the
other source copy to avoid duplicate board registration.

References
**********

.. target-notes:

.. _AN54LM-DB-20A DevKit User Guide: Raytac/abietec AN54LM-DB-20 User Guide | Nordic nRF54LM20A & nRF54LM20B
.. _AN54LM-20A module product website: Nordic nRF54LM20A Next-Gen BT 6.0 module(Chip Antenna) with 66 GPIO - AN54LM-20A
.. _AN54LM-20A module datasheet: https://www.raytac.com/download/index.php?index_id=99
.. _Nordic nRF54LM20A SoC website: nRF54LM20A ultra-low-power wireless SoC - nordicsemi.com
.. _Nordic nRF54L documentation: https://docs.nordicsemi.com/bundle/ncs-latest/page/nrf/app_dev/device_guides/nrf54l/index.html
