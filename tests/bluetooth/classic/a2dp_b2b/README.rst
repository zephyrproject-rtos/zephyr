Bluetooth Classic A2DP board-to-board tests
###########################################

These :ref:`Twister <twister_script>` scenarios run the same firmware on two boards. The primary
board takes the role of the selected scenario, and the peer takes the opposite role. Pytest
drives both devices through their shells.

Directory layout
****************

Select one of the two application directories under ``a2dp_b2b`` to build or test:

* ``a2dp_sink_b2b``: ``bluetooth.classic.a2dp_sink_b2b``, with the primary device acting as the
  sink.
* ``a2dp_source_b2b``: ``bluetooth.classic.a2dp_source_b2b``, with the primary device acting as the
  source.

.. code-block:: text

   a2dp_b2b/
   |-- a2dp_sink_b2b/
   |   |-- CMakeLists.txt
   |   |-- prj.conf
   |   |-- tests.yaml
   |   `-- pytest/
   |-- a2dp_source_b2b/
   |   |-- CMakeLists.txt
   |   |-- prj.conf
   |   |-- tests.yaml
   |   `-- pytest/
   |-- board_config.cmake
   |-- boards/
   |-- src/test_a2dp_b2b.c
   `-- a2dp_b2b_fixtures.py

Use the role directory, not the parent, as the build target. Each role's ``CMakeLists.txt``
loads its local ``prj.conf`` through the standard Zephyr build. It also includes
``board_config.cmake``, which adds the shared RT1170 Kconfig fragment and Devicetree overlay
using ``EXTRA_CONF_FILE`` and ``EXTRA_DTC_OVERLAY_FILE``.

Both project configurations enable the sink and source profiles because Twister flashes the
same image onto both boards for a given scenario. Each role's ``pytest/conftest.py`` supplies
``primary_role`` to the shared fixtures, which use Twister's ``duts`` and ``shells`` fixtures
to assign the selected role to the primary board and the opposite role to its peer.

Hardware setup
**************

Use two ``mimxrt1170_evk@B/mimxrt1176/cm7`` boards, each with a J-Link probe and a serial console.
The Bluetooth controller uses UART HCI. These tests do not require a USB HCI adapter or a
``usb_hci`` fixture.

To run on hardware, install the NW61x UART HCI firmware from the ``hal_nxp`` module:

.. code-block:: console

   west blobs fetch hal_nxp --allow-regex '^nw61x/uartspi_n61x[.]bin[.]se$'

Twister uses ``CONFIG_TAINT_BLOBS`` to skip the hardware scenarios in blob-free CI builds. The
RT1170 integration targets are set only on the ``.no_blobs`` scenarios, which use
``CONFIG_BUILD_ONLY_NO_BLOBS=y`` to compile without flashing or running pytest. The filter
does not check for the specific NW61x firmware file: other installed blobs can make a hardware
scenario eligible even when that file is missing.

List both boards in the same hardware map, for example ``~/dut.yaml``. Each entry must list
the ``b2b`` fixture, which other board-to-board suites can also use. For a single pair,
``b2b`` alone is enough on both entries. For multiple pairs, use the same suffix on both
boards in each pair and a different suffix for each pair. For example, in ``b2b:pair_1``,
``b2b`` is the fixture name and ``pair_1`` is a user-chosen pair name.

If you have an older separate ``~/<dut-id>.yaml`` peer map, copy its device entry into
``dut.yaml``. Twister does not load the separate file. Keep any fixtures used by other tests.

.. code-block:: yaml

   - id: "<probe-serial-1>"
     platform: mimxrt1170_evk@B/mimxrt1176/cm7
     product: "J-Link"
     runner: jlink
     serial: /dev/ttyACM0
     connected: true
     fixtures:
       - b2b:pair_1
   - id: "<probe-serial-2>"
     platform: mimxrt1170_evk@B/mimxrt1176/cm7
     product: "J-Link"
     runner: jlink
     serial: /dev/ttyACM1
     connected: true
     fixtures:
       - b2b:pair_1

Use your own J-Link serial numbers and device paths. On Windows, use COM ports instead of
``/dev/ttyACM*``.

Building a role
***************

From the Zephyr repository root, build either role directly. No additional CMake arguments
are needed.

.. code-block:: powershell

   west build -b mimxrt1170_evk@B/mimxrt1176/cm7 `
     .\tests\bluetooth\classic\a2dp_b2b\a2dp_source_b2b\ -p always
   west build -b mimxrt1170_evk@B/mimxrt1176/cm7 `
     .\tests\bluetooth\classic\a2dp_b2b\a2dp_sink_b2b\ -p always

Running a role
**************

Pass the role's application directory to ``-T``. Twister builds the application and flashes
both devices; a separate ``west build`` is not required. To run the source scenario from
PowerShell:

.. code-block:: powershell

   west twister -v -p mimxrt1170_evk@B/mimxrt1176/cm7 --device-testing `
     -T .\tests\bluetooth\classic\a2dp_b2b\a2dp_source_b2b\ `
     --west-flash --west-runner=jlink --pytest-args="-p no:embed_test_pytest" `
     --hardware-map "$HOME\dut.yaml" --no-detailed-test-id --short-build-path

For the sink scenario, change only ``-T`` to ``.\tests\bluetooth\classic\a2dp_b2b\a2dp_sink_b2b\``.
Twister selects the boards using the ``b2b`` entries in the hardware map; no ``-X`` option is
needed. These scenarios already allow the RT1170 board, so ``--force-platform`` is not required.
If Twister reports ``Not runnable on device``, check that the hardware map contains two connected
RT1170 B CM7 entries with serial ports and matching ``b2b`` fixtures.

The start tests verify delivery of intact and fragmented SBC media. Separate tests shrink the
AVDTP signaling MTU to exercise signaling fragmentation.
