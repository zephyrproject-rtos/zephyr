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

Two mutually exclusive engines share the LC3 decoder and PCM output backend:

* Native (``CONFIG_SAMPLE_BT_AUDIO_PLAYBACK``): ISO SDU -> decode/output worker
  -> LC3 -> stereo S16 PCM -> SAI1 I2S -> WM8962.
* mpipe (``CONFIG_SAMPLE_BT_AUDIO_MPIPE``): copied ISO SDU -> mpipe source
  -> LC3 transform -> PCM queue/output worker -> SAI1 I2S -> WM8962.

The board configuration defaults to mpipe. Mono LC3 is duplicated to both output
channels. Both engines keep LC3 decoding and I2S writes outside the Bluetooth RX
context; stop, disable, release and disconnect stop playback. A source ASE still
transmits the sample's test tone independently of the sink playback engine.

Configuration responsibilities:

* ``prj.conf`` contains the sample's common Bluetooth and BAP settings.
* The board ``.conf`` enables I2S/codec hardware, selects the default engine,
  limits playback to one sink ASE and configures codec volume and RX buffers.
* ``overlay-native.conf`` and ``overlay-mpipe.conf`` explicitly select an engine
  and matching diagnostic settings. They do not change the board wiring.
* The board ``.overlay`` supplies the SAI1 clock settings and I2S output alias.

From the Zephyr repository directory, build the default mpipe path:

.. code-block:: console

   west build -b mimxrt1060_evk@C/mimxrt1062/qspi \
     -d build/bap_unicast_server_rt1060evkc_2el_mpipe \
     samples/bluetooth/audio/bap_unicast_server -- \
     -DSHIELD=nxp_m2_2el_wifi_bt -DEXTRA_CONF_FILE=overlay-mpipe.conf

For direct LC3 -> I2S -> codec playback, build separately:

.. code-block:: console

   west build -b mimxrt1060_evk@C/mimxrt1062/qspi \
     -d build/bap_unicast_server_rt1060evkc_2el_native \
     samples/bluetooth/audio/bap_unicast_server -- \
     -DSHIELD=nxp_m2_2el_wifi_bt -DEXTRA_CONF_FILE=overlay-native.conf

Both builds expose one sink ASE, matching the single playback engine, while
retaining the source ASE. They accept the same LC3 sink formats for comparison:
8/16/24/32/48 kHz, 7.5/10 ms, one or two channels, 30..155 octets/channel and
one frame block per SDU. The existing RT1060 board default remains mpipe.
The native build does not enable ``CONFIG_MPIPE``.

Each directory contains firmware in ``zephyr/zephyr.bin``
and ``zephyr/zephyr.elf``. Use an LC3-enabled RT1060 or RT1170 unicast client to send its 400 Hz
LC3 tone, and monitor the server console in this order:

* ``BAP server playback`` identifies the selected backend.
* ``I2S device ... and codec ... ready`` confirms driver readiness.
* Codec configuration and QoS logs show negotiated frequency, frame size,
  interval and presentation delay.
* ``Playback owner`` and ``Playback start`` identify the active sink ASE.
* ``Configure I2S`` and ``I2S TX started`` identify the output format and device.
* ``Codec configured`` reports MCLK (as returned in the codec configuration;
  WM8962 obtains it from its clock controller). ``Codec volume`` and ``Codec mute``
  report requested output properties accepted by the driver, not register readback.
* ``ISO RX`` reports the first SDU and every 100 SDUs, including sequence number,
  timestamp, length, flags, invalid count and sequence discontinuities.
* ``Native PCM`` reports cumulative decoded/PLC/silence blocks, current PCM peak
  and current decode time at most once per five seconds. A nonzero peak confirms
  non-silent PCM, not successful analog output.
* Rate-limited queue-full, queue-empty and PLC warnings distinguish worker
  starvation, SDU loss and invalid SDU sizes. I2S/codec errors are logged.

Both server playback backends start at VCS volume 200/255. On RT1060 with the
configured WM8962 range 0..127, this requests output volume 99. The native
server explicitly overrides the shared helper's default VCS 100, which maps to
49, near the WM8962 driver's minimum output value 47 and far below its default
121. This avoids near-silent playback despite valid nonzero decoded PCM.
The startup volume is not full scale; remove headphones before the first test
and check loudness before wearing them.

If valid nonzero PCM is reported but
there is no sound, check I2S clocks/data, WM8962 routing/mute and the physical
audio output before switching to mpipe. A successful build alone does not verify
controller ISO support, DMA timing or analog audio on hardware.

Build-only coverage
-------------------

The ``sample.bluetooth.audio.unicast_server.playback.native`` and
``sample.bluetooth.audio.unicast_server.playback.mpipe`` scenarios compile both
engines against native_sim's emulated I2S and dummy codec:

.. code-block:: console

   ./scripts/twister -T samples/bluetooth/audio/bap_unicast_server \
     -p native_sim/native/64 --build-only \
     -s sample.bluetooth.audio.unicast_server.playback.native \
     -s sample.bluetooth.audio.unicast_server.playback.mpipe

These scenarios check compilation and linkage, not Bluetooth or analog playback.
The ``nxp_m2_2el_wifi_bt.native.no_blobs`` and
``nxp_m2_2el_wifi_bt.mpipe.no_blobs`` scenarios also compile the RT1060 hardware
paths. They omit controller firmware and must not be flashed.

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
