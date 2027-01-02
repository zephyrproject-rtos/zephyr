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

RT1060 EVK Rev.C with Murata 2EL
--------------------------------

The board configuration enables ``CONFIG_SAMPLE_BT_AUDIO_PLAYBACK`` and the
I2S backend. Received LC3 SDUs are queued to the shared playback worker, decoded
to stereo S16 PCM and sent through SAI1 to WM8962. No mpipe pipeline is used.
The first started BIS owns playback until it stops; other BISes are received
but not rendered. Mono audio is duplicated to both output channels.

From the Zephyr repository directory:

.. code-block:: console

   west build -b mimxrt1060_evk@C/mimxrt1062/qspi \
     -d build/rt1060_native_bap_broadcast_sink \
     samples/bluetooth/audio/bap_broadcast_sink -- \
     -DSHIELD=nxp_m2_2el_wifi_bt

The board ``.conf`` selects the native worker, sets ISO RX buffer headroom
and the WM8962 volume range, and increases the system workqueue stack for
deferred codec setup. The board ``.overlay`` enables MCLK output; the board
already supplies the ``i2s-tx0`` alias and ``audio_codec`` node.
The board configuration also enables PA report reassembly up to 1650 bytes
and reserves 255 bytes each for BASE codec configuration data and metadata.
No additional command-line configuration is needed for these buffers.
USB output and the sample's codec-managed transport remain separate alternatives,
not simultaneous outputs with the shared playback helper.

Playback starts at VCS volume 200/255, mapped to WM8962 volume 99/127.
Check loudness before wearing headphones. Controller firmware must support
LE Audio ISO reception. Firmware is generated as ``zephyr/zephyr.bin`` and
``zephyr/zephyr.elf`` in the build directory.

The ``sample.bluetooth.audio.bap_broadcast_sink.playback`` scenario builds the
native path using native_sim's emulated I2S and dummy codec. The
``sample.bluetooth.audio.bap_broadcast_sink.rt1060_2el.no_blobs`` scenario builds
the RT1060 path without controller firmware and must not be flashed. Both are
build-only checks, not tests of Bluetooth reception or analog audio output.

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
