Bluetooth: Telephone and Media Audio Profile Shell
##################################################

This document describes how to run the Telephone and Media Audio Profile functionality.
Unlike most other low-layer profiles, TMAP is a profile that exists and has a service (TMAS) on all
devices. Thus both the initiator and acceptor (or central and peripheral) should do a discovery of
the remote device's TMAS to see what TMAP roles they support.

Using the TMAP Shell
********************

When the Bluetooth stack has been initialized (:code:`bt init`), the TMAS can be registered by
calling :code:`tmap init`.

.. code-block:: console


   tmap --help
   tmap - Bluetooth TMAP shell commands
   Subcommands:
     init          :Initialize and register the TMAS
      discover      :Discover TMAS on remote device

Board audio backend
*******************

The application in :zephyr_file:`tests/bluetooth/shell` can route a unicast server sink to
headphone playback and a source to an I2S microphone. Enable
:kconfig:option:`CONFIG_TEST_BT_SHELL_TMAP_AUDIO` with ``tmap-audio.conf``. Without this option,
the application retains the shell's packet and sine-wave behavior.

The backend reserves one stream per direction until release. Stopping one direction does not stop
the other. Playback accepts mono or stereo LC3 at 16, 32, or 48 kHz; capture encodes mono LC3 at
8, 16, 24, 32, or 48 kHz. Both directions require 10 ms frames, one frame block per SDU, and
unframed QoS with a 10 ms interval. Each channel uses 30 to 155 octets per frame.
The backend advertises a 20 to 40 ms presentation delay range and prefers the LE 2M PHY,
two retransmissions, and a maximum transport latency of 10 ms.

Building
========

For native build coverage with dummy audio devices:

.. code-block:: console

   west build -b native_sim/native/64 tests/bluetooth/shell -- \
     -DCONF_FILE="prj.conf;tmap-audio.conf" \
     -DEXTRA_DTC_OVERLAY_FILE=tmap-audio.overlay

For the RT1170 EVKB, supply an ISO-capable controller configuration and devicetree overlay:

.. code-block:: console

   west build -b mimxrt1170_evk@B/mimxrt1176/cm7 tests/bluetooth/shell -- \
     -DCONF_FILE="prj.conf;tmap-audio.conf;tmap-audio-rt1170.conf" \
     -DEXTRA_CONF_FILE=/path/to/controller.conf \
     -DEXTRA_DTC_OVERLAY_FILE="tmap-audio-rt1170.overlay;/path/to/controller.overlay"

Specifying ``CONF_FILE`` explicitly excludes the application's default board configuration for the
NXP controller module. Controller firmware, wiring, and transport configuration are separate from
the audio backend. The controller must support connected isochronous streams in both directions.

The RT1170 overlay uses SDRAM for the audio buffers. The codec and I2S interface remain at
48 kHz while playback and capture start and stop independently. Capture uses the onboard
microphone. J101 provides headphone output and plug detection, but has no microphone input
connection.

Starting audio
==============

Initialize Bluetooth, wait for ``Bluetooth initialized`` and settings loading to complete, then
initialize the audio services and advertise:

.. code-block:: console

   bt init
   bap init
   vcp_vol_rend init
   tmap init
   bt advertise on

``bap init`` and ``tmap init`` share an idempotent board-backend initialization; they do not replace
each other's service registration. The ``cap_acceptor init`` command is only available when
coordinated-set membership is enabled and is not needed by this configuration.

An ACL connection alone does not start audio. The peer must configure, enable, and start each
BAP stream. A streaming sink plays received audio; a streaming source transmits microphone audio
automatically. Playback does not require the source to be streaming. Release or disconnection
frees the stream reservation for a later connection.

``bap send``, ``bap start_sine``, and ``bap stop_sine`` cannot control streams owned by the board
backend. Sine-wave transmission tests a generated signal, not the local microphone.

VCP volume and mute changes control headphone playback without stopping capture. On the RT1170,
VCP volume maps to a codec gain of -30 to 0 dB independently of mute. The default VCP volume
is 100 of 255. Keep headphones off your ears when first testing a new setup.
