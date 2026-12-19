.. zephyr:code-sample:: bluetooth_bap_unicast_client
   :name: Basic Audio Profile (BAP) Unicast Audio Client
   :relevant-api: bluetooth bt_audio bt_bap bt_conn

   Use BAP Unicast Client functionality.

Overview
********

Application demonstrating the BAP Unicast Client functionality. Scans for and
connects to a BAP Unicast Server and establishes an audio stream.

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
   :zephyr-app: samples/bluetooth/audio/bap_unicast_client/
   :board: nrf52840dk/nrf52840
   :goals: build
   :gen-args: -DEXTRA_CONF_FILE=overlay-bt_ll_sw_split.conf

Building for an nrf5340dk
-------------------------

You can build both the application core image and an appropriate controller image for the network
core with:

.. zephyr-app-commands::
   :zephyr-app: samples/bluetooth/audio/bap_unicast_client/
   :board: nrf5340dk/nrf5340/cpuapp
   :goals: build
   :west-args: --sysbuild

If you prefer to only build the application core image, you can do so by doing instead:

.. zephyr-app-commands::
   :zephyr-app: samples/bluetooth/audio/bap_unicast_client/
   :board: nrf5340dk/nrf5340/cpuapp
   :goals: build

In that case you can pair this application core image with the
:zephyr:code-sample:`bluetooth_hci_ipc` sample
:zephyr_file:`samples/bluetooth/hci_ipc/extra-iso-bt_ll_sw_split.conf` extra configuration.

RT1060 EVK Rev.C with Murata 2EL
--------------------------------

From the Zephyr repository directory, build with the 2EL shield:

.. code-block:: console

   west build -b mimxrt1060_evk@C/mimxrt1062/qspi \
     -d build/bap_unicast_client_rt1060evkc_2el \
     samples/bluetooth/audio/bap_unicast_client -- \
     -DSHIELD=nxp_m2_2el_wifi_bt

The shield enables FPU and LC3 support for this board. No additional client
board configuration is required. With LC3 enabled, the sample transmits its
generated test tone to the server; it does not capture audio from the codec.
Use controller firmware with LE Audio ISO support.

The ``sample.bluetooth.audio.unicast_client.nxp_m2_2el_wifi_bt.no_blobs``
scenario checks compilation and linkage without controller firmware. Its output
must not be flashed and does not verify Bluetooth streaming.

Building for a simulated nrf52_bsim
-----------------------------------

Similarly to how you would for real HW, you can do:

.. zephyr-app-commands::
   :zephyr-app: samples/bluetooth/audio/bap_unicast_client/
   :board: nrf52_bsim
   :goals: build
   :gen-args: -DEXTRA_CONF_FILE=overlay-bt_ll_sw_split.conf

Note this will produce a Linux executable in :file:`./build/zephyr/zephyr.exe`.
For more information, check :ref:`this board documentation <nrf52_bsim>`.

Building for a simulated nrf5340bsim
------------------------------------

.. zephyr-app-commands::
   :zephyr-app: samples/bluetooth/audio/bap_unicast_client/
   :board: nrf5340bsim/nrf5340/cpuapp
   :goals: build
   :west-args: --sysbuild
