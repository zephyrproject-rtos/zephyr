.. SPDX-FileCopyrightText: Copyright 2026 NXP
.. SPDX-License-Identifier: Apache-2.0

Bluetooth Classic L2CAP Board-to-Board Tests
############################################

Overview
********

These :ref:`Twister <twister_script>` scenarios use two Zephyr boards to test Bluetooth Classic
L2CAP client and server behavior, segmentation and reassembly, and operation with Enhanced
Retransmission Mode (ERTM) disabled.

Twister builds the same test application for both boards. Most scenarios use one firmware image.
The retransmission option and PSM reconnect scenarios each build a separate peer image. The
retransmission option peer uses different timeout and window settings. The PSM reconnect server
has one channel slot and the client has two. The test verifies that the server refuses a
connection while its slot is occupied and accepts another connection to the same PSM after the
first channel is disconnected.

Hardware Setup
**************

Use two :zephyr:board:`mimxrt1170_evk@B/mimxrt1176/cm7` boards with J-Link probes and serial
consoles. List both boards in the same :ref:`Twister hardware map <twister_multi_duts_testing>`.
Mark the board that acts as the server with the ``b2b`` fixture. If the fixture has a parameter
such as ``b2b:pair1``, use the same value on both boards. No host USB HCI controller is used.
Hardware runs require the NW61x UART HCI firmware. Their builds are filtered on
``CONFIG_TAINT_BLOBS``. The ``.no_blobs`` variants provide integration build coverage without
the controller firmware, including the separate peer images. They do not run the tests.

.. code-block:: yaml

   - id: "1068735430"
     platform: mimxrt1170_evk@B/mimxrt1176/cm7
     runner: jlink
     serial: COM57
     connected: true
     fixtures: [b2b]
   - id: "1068746321"
     platform: mimxrt1170_evk@B/mimxrt1176/cm7
     runner: jlink
     serial: COM61
     connected: true

Building and Running
********************

Each scenario subdirectory has its own build entry point, ``prj.conf``, Twister manifest, and
``pytest`` directory. The applications share the firmware source. Each local ``Kconfig`` includes
the shared definitions so Twister can evaluate filters without processing the application CMake
entry point. ``board_config.cmake`` adds the shared board configuration and overlay for the
supported board.
Each scenario's ``pytest/conftest.py`` imports the client and server fixtures from the shared
``l2cap_b2b_fixtures.py`` module.

Build the image directly from the scenario subdirectory, for example:

.. code-block:: console

   west build -b mimxrt1170_evk@B/mimxrt1176/cm7 \
     tests/bluetooth/classic/l2cap_b2b/l2cap_default_assemble

Use the same scenario subdirectory with Twister to test that scenario on both boards:

.. code-block:: console

   west twister -T tests/bluetooth/classic/l2cap_b2b/l2cap_default_assemble \
     -p mimxrt1170_evk@B/mimxrt1176/cm7 --device-testing --hardware-map boards.yaml

To run all board-to-board L2CAP scenarios, pass ``-T tests/bluetooth/classic/l2cap_b2b`` instead.
If Twister filters a hardware scenario, use ``--report-filtered`` to see the reason in the
report. Check the hardware map's ``b2b`` pairing and the NW61x firmware.
