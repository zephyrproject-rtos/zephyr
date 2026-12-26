.. SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
.. SPDX-License-Identifier: Apache-2.0

.. _bluetooth_classic_pbap_b2b:

Bluetooth Classic PBAP Board-to-Board Tests
###########################################

Overview
********

These suites test the Bluetooth Classic Phone Book Access Profile (PBAP) on two boards.
Each suite has its own build and :ref:`Twister <twister_script>` entry point. The suites share
the board configuration, Bluetooth shell firmware, and pytest fixtures. Twister reserves both
boards and flashes the selected suite's image on each.

If cleanup fails or a case leaves an unsent PBAP buffer, both boards are reflashed before the
next case.

Test Suites
***********

.. list-table::
   :header-rows: 1

   * - Application directory
     - Primary DUT
     - Twister scenario
     - Cases
   * - ``pbap_pce_b2b``
     - Client (PCE)
     - ``bluetooth.classic.pbap_pce_b2b``
     - 38
   * - ``pbap_pse_b2b``
     - Server (PSE)
     - ``bluetooth.classic.pbap_pse_b2b``
     - 37
   * - ``pbap_rfcomm_b2b``
     - Client (PCE)
     - ``bluetooth.classic.pbap_rfcomm_test``
     - 3

The PCE and PSE suites use L2CAP and cover OBEX connections and authentication, phone book
and vCard retrieval, SETPATH, abort, and single response mode. The RFCOMM suite covers
transport connection, rejection, and disconnection.

Hardware Setup
**************

Use two :zephyr:board:`mimxrt1170_evk@B/mimxrt1176/cm7` boards with NW61x Bluetooth
controllers, J-Link probes, and serial consoles. List them in one
:ref:`Twister hardware map <twister_multi_duts_testing>`, such as ``$HOME\dut.yaml``, and
give both entries the same ``b2b:<pair>`` fixture. Use a different pair name for each
additional pair. A single pair can use ``b2b`` on both entries. No host USB HCI controller is
required.

.. code-block:: yaml

   - id: "JLINK_PROBE_1"
     platform: mimxrt1170_evk@B/mimxrt1176/cm7
     product: "J-Link"
     runner: jlink
     serial: COM57
     serial_baud: 115200
     connected: true
     fixtures: [b2b:pair_1]
   - id: "JLINK_PROBE_2"
     platform: mimxrt1170_evk@B/mimxrt1176/cm7
     product: "J-Link"
     runner: jlink
     serial: COM61
     serial_baud: 115200
     connected: true
     fixtures: [b2b:pair_1]

Replace the example IDs and ports with the J-Link probe IDs and console ports for your boards.
Hardware runs require the NW61x UART HCI firmware (``nw61x/uartspi_n61x.bin.se`` in ``hal_nxp``).
If that file is missing, fetch it from the Zephyr repository root:

.. code-block:: powershell

   west blobs fetch hal_nxp --allow-regex '^nw61x/uartspi_n61x[.]bin[.]se$'

Twister uses ``CONFIG_TAINT_BLOBS`` to filter out hardware scenarios when no blobs are
present. Other installed blobs can satisfy that filter, so check that the NW61x firmware is
installed before running on hardware.

Building and Running
********************

From the Zephyr repository root, set ``$role`` to ``pce``, ``pse``, or ``rfcomm``. The same
application path works for ``west build`` and ``west twister -T``:

.. code-block:: powershell

   $role = 'pce'
   $board = 'mimxrt1170_evk@B/mimxrt1176/cm7'
   $root = '.\tests\bluetooth\classic\pbap_b2b'
   $app = Join-Path $root "pbap_${role}_b2b"

   west build -b $board $app

   west twister -v -p $board --device-testing -T $app -t b2b --west-flash `
     --pytest-args="-p no:embed_test_pytest" --hardware-map "$HOME\dut.yaml" `
     --no-detailed-test-id --short-build-path

Twister builds the image itself, so running ``west build`` first is optional. Use ``-T $root``
instead of ``-T $app`` to select all three hardware suites. If a hardware scenario is
filtered out, use ``--report-filtered`` to see the reason and check the board names, fixture
pairing, and firmware.

CI Build Coverage
*****************

Each scenario in the table has a ``.no_blobs`` build-only variant that sets
``CONFIG_BUILD_ONLY_NO_BLOBS=y``. These variants do not flash boards or run pytest.
Use ``-e b2b`` to exclude the hardware variants, even if blobs are installed locally:

.. code-block:: powershell

   west twister --integration --build-only -p mimxrt1170_evk@B/mimxrt1176/cm7 `
     -T .\tests\bluetooth\classic\pbap_b2b -e b2b --short-build-path
