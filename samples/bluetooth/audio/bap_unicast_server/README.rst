.. zephyr:code-sample:: bluetooth_bap_unicast_server
   :name: Basic Audio Profile (BAP) Unicast Audio Server
   :relevant-api: bluetooth bt_audio bt_bap bt_pacs

   Use BAP Unicast Server functionality.

Overview
********

Application demonstrating the BAP Unicast Server functionality.
Starts advertising and awaits connection from a BAP Unicast Client.

Check the :zephyr:code-sample-category:`bluetooth` samples for general information.

Requirements
************

* BlueZ running on the host, or
* A board with Bluetooth Low Energy 5.2 support

Building and Running
********************

When building targeting an nrf52 series board with the Zephyr Bluetooth Controller,
use ``-DEXTRA_CONF_FILE=overlay-bt_ll_sw_split.conf`` to enable the required ISO
feature support.

Building for an nrf52840dk
--------------------------

.. zephyr-app-commands::
   :zephyr-app: samples/bluetooth/audio/bap_unicast_server/
   :board: nrf52840dk/nrf52840
   :goals: build
   :gen-args: -DEXTRA_CONF_FILE=overlay-bt_ll_sw_split.conf

RT1060 EVK Rev.C with Murata 2EL
--------------------------------

The board configuration enables ``CONFIG_SAMPLE_BT_AUDIO_PLAYBACK`` and the
I2S backend. Received LC3 SDUs are queued to the shared playback worker, decoded
to stereo S16 PCM and sent through SAI1 to WM8962. No mpipe pipeline is used.
Mono audio is duplicated to both output channels.

From the Zephyr repository directory:

.. code-block:: console

   west build -b mimxrt1060_evk@C/mimxrt1062/qspi \
     -d build/rt1060_native_bap_unicast_server \
     samples/bluetooth/audio/bap_unicast_server -- \
     -DSHIELD=nxp_m2_2el_wifi_bt

The board ``.conf`` selects the native worker, limits the sink ASE count to one,
sets ISO RX buffer headroom and the WM8962 volume range, and increases the system
workqueue stack for deferred codec setup. The source ASE retains test-tone
transmission. The board ``.overlay`` enables MCLK output and selects the
48 kHz-family audio PLL for the supported sample rates; the board already
supplies the ``i2s-tx0`` alias and ``audio_codec`` node.

Playback supports 8/16/24/32/48 kHz, 7.5/10 ms, one or two channels,
30..155 octets per channel and one frame block per SDU. Codec configuration is
validated before accepting a sink ASE. Only one sink can own playback;
disable, stop, release and disconnect stop the output.
When the helper is disabled, the existing receive/decode-only path is retained.

Playback starts at VCS volume 200/255, mapped to WM8962 volume 99/127.
Check loudness before wearing headphones. Controller firmware must support
LE Audio ISO reception. Firmware is generated as ``zephyr/zephyr.bin`` and
``zephyr/zephyr.elf`` in the build directory.

The ``sample.bluetooth.audio.unicast_server.playback`` scenario builds the
native path using native_sim's emulated I2S and dummy codec. The
``sample.bluetooth.audio.unicast_server.rt1060_2el.no_blobs`` scenario builds the
RT1060 path without controller firmware and must not be flashed. Both are
build-only checks, not tests of Bluetooth streaming or analog audio output.

Building for an nrf5340dk
-------------------------

You can build both the application core image and an appropriate controller image for the network
core with:

.. zephyr-app-commands::
   :zephyr-app: samples/bluetooth/audio/bap_unicast_server/
   :board: nrf5340dk/nrf5340/cpuapp
   :goals: build
   :west-args: --sysbuild

If you prefer to only build the application core image, you can do so by doing instead:

.. zephyr-app-commands::
   :zephyr-app: samples/bluetooth/audio/bap_unicast_server/
   :board: nrf5340dk/nrf5340/cpuapp
   :goals: build

In that case you can pair this application core image with the
:zephyr:code-sample:`bluetooth_hci_ipc` sample
:zephyr_file:`samples/bluetooth/hci_ipc/extra-iso-bt_ll_sw_split.conf` extra configuration.

Building for a simulated nrf52_bsim
-----------------------------------

Similarly to how you would for real HW, you can do:

.. zephyr-app-commands::
   :zephyr-app: samples/bluetooth/audio/bap_unicast_server/
   :board: nrf52_bsim
   :goals: build
   :gen-args: -DEXTRA_CONF_FILE=overlay-bt_ll_sw_split.conf

Note this will produce a Linux executable in :file:`./build/zephyr/zephyr.exe`.
For more information, check :ref:`this board documentation <nrf52_bsim>`.

Building for a simulated nrf5340bsim
------------------------------------

.. zephyr-app-commands::
   :zephyr-app: samples/bluetooth/audio/bap_unicast_server/
   :board: nrf5340bsim/nrf5340/cpuapp
   :goals: build
   :west-args: --sysbuild
