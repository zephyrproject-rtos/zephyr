.. zephyr:code-sample:: bluetooth_bap_broadcast_sink
   :name: Basic Audio Profile (BAP) Broadcast Audio Sink
   :relevant-api: bluetooth bt_audio bt_bap bt_conn bt_pacs

   Use BAP Broadcast Sink functionality.

Overview
********

Application demonstrating the BAP Broadcast Sink functionality.
Starts by scanning for BAP Broadcast Sources and then synchronizes to
the first found and listens to it until the source is (potentially) stopped.

Check the :zephyr:code-sample-category:`bluetooth` samples for general information.

Use :kconfig:option:`CONFIG_TARGET_BROADCAST_NAME` Kconfig to specify the name
(:kconfig:option:`CONFIG_BT_DEVICE_NAME`) of a broadcast source to listen to. With default value
(empty string), sink device will listen to all available broadcast sources.

Requirements
************

* BlueZ running on the host, or
* A board with Bluetooth Low Energy 5.2 support

Building and Running
********************

When building targeting an nrf52 series board with the Zephyr Bluetooth Controller,
use ``-DEXTRA_CONF_FILE=overlay-bt_ll_sw_split.conf`` to enable the required ISO
feature support.

Building for an nrf5340dk
-------------------------

You can build both the application core image and an appropriate controller image for the network
core with:

.. zephyr-app-commands::
   :zephyr-app: samples/bluetooth/audio/bap_broadcast_sink/
   :board: nrf5340dk/nrf5340/cpuapp
   :goals: build
   :west-args: --sysbuild

If you prefer to only build the application core image, you can do so by doing instead:

.. zephyr-app-commands::
   :zephyr-app: samples/bluetooth/audio/bap_broadcast_sink/
   :board: nrf5340dk/nrf5340/cpuapp
   :goals: build

In that case you can pair this application core image with the
:zephyr:code-sample:`bluetooth_hci_ipc` sample
:zephyr_file:`samples/bluetooth/hci_ipc/extra-iso-bt_ll_sw_split.conf` extra configuration.

RT1060 EVK Rev.C with Murata 2EL
--------------------------------

The board configuration enables SAI1 and WM8962 output and defaults to the
shared mpipe playback engine. Only the first started BIS is rendered. Mono LC3
is duplicated to both output channels.

From the Zephyr repository directory, build the default mpipe path:

.. code-block:: console

   west build -b mimxrt1060_evk@C/mimxrt1062/qspi \
     -d build/bap_broadcast_sink_rt1060evkc_2el_mpipe \
     samples/bluetooth/audio/bap_broadcast_sink -- \
     -DSHIELD=nxp_m2_2el_wifi_bt

For direct LC3 -> I2S -> codec playback, without mpipe, build separately:

.. code-block:: console

   west build -b mimxrt1060_evk@C/mimxrt1062/qspi \
     -d build/bap_broadcast_sink_rt1060evkc_2el_native \
     samples/bluetooth/audio/bap_broadcast_sink -- \
     -DSHIELD=nxp_m2_2el_wifi_bt -DEXTRA_CONF_FILE=overlay-native.conf

``prj.conf`` contains the common Bluetooth settings. The board ``.conf`` and
``.overlay`` configure the hardware, codec range and default engine.
``overlay-native.conf`` and ``overlay-mpipe.conf`` explicitly select mutually
exclusive playback engines; both reuse the shared LC3 decoder and I2S sink.
The controller firmware must support LE Audio ISO reception.

Build-only coverage
^^^^^^^^^^^^^^^^^^^

The ``playback.native`` and ``playback.mpipe`` scenarios compile both engines
against native_sim's emulated I2S and dummy codec:

.. code-block:: console

   ./scripts/twister -T samples/bluetooth/audio/bap_broadcast_sink \
     -p native_sim/native/64 --build-only \
     -s sample.bluetooth.audio.bap_broadcast_sink.playback.native \
     -s sample.bluetooth.audio.bap_broadcast_sink.playback.mpipe

The ``nxp_m2_2el_wifi_bt.native.no_blobs`` and
``nxp_m2_2el_wifi_bt.mpipe.no_blobs`` scenarios also compile the RT1060 hardware
paths. They omit controller firmware and must not be flashed. These tests check
compilation and linkage, not Bluetooth reception or analog playback.

Building for a simulated nrf5340bsim
------------------------------------

Similarly to how you would for real HW, you can do:

.. zephyr-app-commands::
   :zephyr-app: samples/bluetooth/audio/bap_broadcast_sink/
   :board: nrf5340bsim/nrf5340/cpuapp
   :goals: build
   :west-args: --sysbuild

Note this will produce a Linux executable in :file:`./build/zephyr/zephyr.exe`.
For more information, check :ref:`this board documentation <nrf5340bsim>`.

Building for a simulated nrf52_bsim
-----------------------------------

.. zephyr-app-commands::
   :zephyr-app: samples/bluetooth/audio/bap_broadcast_sink/
   :board: nrf52_bsim
   :goals: build
   :gen-args: -DEXTRA_CONF_FILE=overlay-bt_ll_sw_split.conf
