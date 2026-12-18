.. zephyr:code-sample:: ship-mode
   :name: Ship Mode Sample
   :relevant-api: regulator_parent_interface

   Use the Regulator driver to enter Ship Mode.

Overview
********

This sample demonstrates how to enter Ship Mode using a regulator parent.

.. warning::

   A device can become impossible to recover if all of the following apply:

   * it disables its debug interface in Ship Mode,
   * its firmware can only be updated through the debug interface,
   * it enters Ship Mode immediately after reset.

   To prevent this, the sample sets :kconfig:option:`CONFIG_BOOT_DELAY` to ``2000`` in
   :file:`prj.conf`. After each reset, there are two seconds to start a debug session or flash
   another image before the device enters Ship Mode.


Building and Running
********************

The application will work correctly if the target supports Ship Mode.
Building for another board requires providing an overlay that defines
the ``regulator-parent`` alias pointing to the regulator parent node.
Build and flash as follows, replacing ``nrf54lv10dk/nrf54lv10a/cpuapp`` with your board:

.. zephyr-app-commands::
   :zephyr-app: samples/regulator/ship_mode
   :board: nrf54lv10dk/nrf54lv10a/cpuapp
   :goals: build flash
   :compact:


Sample Output
=============

.. code-block:: console

  ***** delaying boot 2000ms (per build configuration) *****
  *** Booting Zephyr OS build v4.5.0-2192-gf6468d80e69d (delayed boot 2000ms) ***
  [00:00:01.997,323] <inf> ship_mode: regulator@120000 entering ship mode
