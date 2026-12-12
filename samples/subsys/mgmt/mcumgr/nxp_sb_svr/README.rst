:orphan:

.. zephyr:code-sample:: nxp-sb-svr
   :name: NXP SB staging server

   Stage an NXP SB (secure-binary) container for the SoC boot loader over SMP.

Overview
********

This sample application runs a Simple Management Protocol (SMP) server that stages an NXP
SB (secure-binary) container in a flash partition and hands it to the SoC boot loader,
which executes the container on the next boot. Unlike the image upload flow of
:zephyr:code-sample:`smp-svr`, there is no MCUboot bootloader involved and no image slots
to swap: the container is opaque to the application, and the boot ROM of the part applies
it. See :ref:`nxp_sb_dfu` for the staging library behind this sample and
:ref:`nxp_sb_mgmt_group` for the SMP command group it serves.

With this sample, an update is:

1. upload the ``.sb3`` container to the staging partition,
2. commit it, which hands the request to the boot loader,
3. reset the device: the sample does not reset itself, the host or the shell does,
4. read the outcome the boot loader recorded, once the device is back.

The sample prints the outcome of an update that ran during this boot, serves the ``nxp-sb``
SMP group, and enables the local ``nxp_sb`` shell commands for bring-up and recovery. Both
transports are described below: Bluetooth Low Energy, which is what an over-the-air update
is usually about, and the console UART, which needs nothing but a cable.

Requirements
************

* A board whose boot loader backend exists in tree: FRDM-MCXW71 or
  FRDM-MCXW72 (MCX W71 and MCX W72 series). Other parts need a backend of their own, see
  :ref:`nxp_sb_dfu`.
* A serial or Bluetooth Low Energy connection to the board. For the Bluetooth flow, the host
  also needs a working BLE adapter, see :ref:`mcumgr_smp_transport_ble`.
* An SB3 container to stage. Containers are produced by NXP tooling (``nxpimage`` to
  build one, ``blhost`` to push one in ISP mode); they are not built by this sample.
* An MCUmgr client, see :ref:`mcumgr_tools_libraries`. The commands used below are the
  ``smpmgr`` plugin in ``tools/nxp_sb_group.py`` of this sample.

Building and Running
********************

The sample has two transport flavours: SMP over the console UART, and SMP over Bluetooth
Low Energy. The staging behaviour is identical.

.. tabs::

   .. group-tab:: Serial

      To build the sample for FRDM-MCXW71 with the UART SMP transport:

      .. zephyr-app-commands::
         :zephyr-app: samples/subsys/mgmt/mcumgr/nxp_sb_svr
         :board: frdm_mcxw71
         :goals: build
         :gen-args: -DEXTRA_CONF_FILE="serial.conf"
         :compact:

   .. group-tab:: Bluetooth

      To build the sample for FRDM-MCXW72 with the Bluetooth SMP transport:

      .. zephyr-app-commands::
         :zephyr-app: samples/subsys/mgmt/mcumgr/nxp_sb_svr
         :board: frdm_mcxw72
         :goals: build
         :gen-args: -DEXTRA_CONF_FILE="bt.conf"
         :compact:

The staging area itself is chosen by the ``zephyr,nxp-sb-staging`` devicetree chosen node.
Both board overlays here point it at ``slot1_partition``, which is unused without MCUboot;
see ``boards/frdm_mcxw71.overlay`` and ``boards/frdm_mcxw72.overlay``.

The two serial roles are separate on these boards: the log and the shell are on
``lpuart1``, while the raw UART SMP transport uses the UART named by the
``zephyr,uart-mcumgr`` chosen node (``lpuart0``, which the FRDM-MCXW72 overlay picks because
its board files do not name one). The port ``smpmgr`` opens is therefore not the port the
log appears on; the board documentation says where each of them comes out.

Flash the sample with the runner of your choice (``jlink`` or ``linkserver``):

.. code-block:: console

    west flash

Sample output
=============

At boot the application reports what the boot loader did during this boot and the staging
area it was given (log timestamps omitted, console UART):

.. code-block:: console

    *** Booting Zephyr OS build zephyr-v4.5.99 ***
    <inf> nxp_sb_svr: No update was applied during this boot
    <inf> nxp_sb_svr: Staging area: 434176 bytes, write block 16, erase block 8192
    <inf> nxp_sb_svr: Container format: SB3.1
    <inf> nxp_sb_svr: Boot loader: mcxw ifr0 ota_cfg
    <inf> nxp_sb_svr: Waiting for SMP requests; use the nxp_sb shell or the SMP nxp-sb group

The boot loader backend reads the outcome the boot ROM wrote, keeps it in RAM and erases the
sector it came from, as part of starting up, and logs what it found: ``<inf> nxp_sb: Boot
loader update succeeded (status word 0x5ac3c35a)``. That is why the first application line
above becomes ``<inf> nxp_sb_svr: Update applied by the boot loader succeeded`` on the boot
right after an update, and goes back to ``No update was applied during this boot`` on the
boot after that.

In the Bluetooth flavour the application has one more line, once the stack is up:
``<inf> nxp_sb_svr: Advertising for SMP over Bluetooth``.

The ``smpmgr`` plugin
=====================

``tools/nxp_sb_group.py`` in this sample is a plugin for the ``smpmgr`` client (see
:ref:`mcumgr_tools_libraries`). ``smpmgr`` loads any ``*_group.py`` file found in a directory
given with ``--plugin-path``, which adds the ``nxp-sb`` command group with ``status``,
``upload``, ``erase``, ``commit`` and ``result``. The plugin has been used with ``smpmgr``
0.20.2, ``smpclient`` 7.4.0 and ``smp`` 4.3.0. It talks to group id 62
(``ZEPHYR_MGMT_GRP_NXP_SB``).

.. code-block:: console

    $ pipx install smpmgr

Upload over Bluetooth
=====================

Bluetooth LE is the transport this subsystem is for: a device wired to nothing. Build the
FRDM-MCXW72 flavour with ``bt.conf`` as above, and the sample enables Bluetooth and
advertises the SMP GATT service (``8D53DC1D-1DB7-4CD3-868B-8A527460AA84``, see
:ref:`mcumgr_smp_transport_ble`) under the name ``Zephyr SB``, which ``bt.conf`` sets with
:kconfig:option:`CONFIG_BT_DEVICE_NAME`.

A scan gives the address, and ``--ble`` then takes the place of ``--port``. Every command is
a connection of its own: the sample turns advertising back on when a host hangs up, so the
next command connects again by itself.

.. code-block:: console

    $ bluetoothctl scan on
    ...
    Device EE:37:96:C7:6C:A6
        Zephyr SB
    ...

    $ smpmgr --plugin-path=samples/subsys/mgmt/mcumgr/nxp_sb_svr/tools \
          --ble EE:37:96:C7:6C:A6 nxp-sb status
    ┏━━━━━━━━━━━━━━━━━━┳━━━━━━━━━━━━━━━━━━━━━┓
    ┃ capacity         ┃ 950272 bytes        ┃
    ┃ staged           ┃ 0 bytes             ┃
    ┃ expected         ┃ 0 bytes             ┃
    ┃ state            ┃ idle                ┃
    ┃ write block      ┃ 16 bytes            ┃
    ┃ erase block      ┃ 8192 bytes          ┃
    ┃ format           ┃ SB3.1               ┃
    ┃ boot loader      ┃ mcxw ifr0 ota_cfg   ┃
    ┃ last result      ┃ none (0)            ┃
    ┗━━━━━━━━━━━━━━━━━━┻━━━━━━━━━━━━━━━━━━━━━┛

Stage the container. The plugin asks the transport how much a request can carry and uses
chunks of that size, announces the total size with the first chunk, and resumes from the
offset the device reports when a chunk is refused:

.. code-block:: console

    $ smpmgr --plugin-path=samples/subsys/mgmt/mcumgr/nxp_sb_svr/tools \
          --ble EE:37:96:C7:6C:A6 nxp-sb upload update.sb3
    staging ━━━━━━━━━━━━━━━━━━ 100.0% • 240.0 kB/240.0 kB • 9.5 kB/s • 0:00:25
    Staged 245760 of 245760 bytes, state 'uploading'. Run 'nxp-sb commit' to hand the
    container to the boot loader.

What a request can carry over Bluetooth is set by the MTU negotiated with the host and by
what the device can reassemble: ``bt.conf`` raises
:kconfig:option:`CONFIG_MCUMGR_TRANSPORT_NETBUF_SIZE` to 2475 bytes and enables
:kconfig:option:`CONFIG_MCUMGR_TRANSPORT_BT_REASSEMBLY`, which is what lets a request much
larger than a single Bluetooth packet through. An upload interrupted while the device keeps
running is continued rather than repeated, because the device keeps what it has been given.
The state stays ``uploading`` until the commit moves it to ``committed``. A reset drops the
session: the next upload starts at offset 0.

Commit it, and have the plugin ask for the reset with the standard MCUmgr ``os`` group in
the same command:

.. code-block:: console

    $ smpmgr --plugin-path=samples/subsys/mgmt/mcumgr/nxp_sb_svr/tools \
          --ble EE:37:96:C7:6C:A6 nxp-sb commit --reset
    Container of 245760 bytes committed to the boot loader.
    The device does not reset by itself: the application decides when to reboot. Use
    --reset here, 'smpmgr ... os reset', or 'kernel reboot cold' on the board console,
    then read the outcome with 'nxp-sb result'.
    Reset requested; the boot loader runs the container before the application starts
    again.

Once the board is back, read what the boot ROM recorded. It is reported for that boot only:

.. code-block:: console

    $ smpmgr --plugin-path=samples/subsys/mgmt/mcumgr/nxp_sb_svr/tools \
          --ble EE:37:96:C7:6C:A6 nxp-sb result
    boot loader result: success (1)

The Bluetooth transport this sample builds is unauthenticated: ``bt.conf`` sets no
:kconfig:option:`CONFIG_BT_SMP`, no bonding and no privacy, as the ``smp_svr`` sample does
for bring-up. That is not a configuration to ship.

Upload over the console UART
============================

The same commands over the serial transport, with ``--port`` naming the UART the
``zephyr,uart-mcumgr`` chosen node picks:

.. code-block:: console

    $ smpmgr --plugin-path=samples/subsys/mgmt/mcumgr/nxp_sb_svr/tools \
          --port /dev/ttyACM0 --baudrate 115200 nxp-sb upload update.sb3
    staging ━━━━━━━━━━━━━━━━━━ 100.0% • 240.0 kB/240.0 kB • 11.4 kB/s • 0:00:21
    Staged 245760 of 245760 bytes, state 'uploading'. Run 'nxp-sb commit' to hand the
    container to the boot loader.

    $ smpmgr --plugin-path=samples/subsys/mgmt/mcumgr/nxp_sb_svr/tools \
          --port /dev/ttyACM0 nxp-sb commit --reset

Use ``nxp-sb erase`` to discard a staged container and ``nxp-sb upload --fresh`` to start an
upload over. ``nxp-sb result --clear`` withdraws the update request and its result, which is
what drops a request the boot ROM has not been given yet.

Resetting the device
====================

A commit only stores the request: nothing in the device resets, because the application owns
that step and may have a reply to send or data to save first (see :ref:`nxp_sb_dfu`). Three
ways to get the container run:

.. code-block:: console

    # Over SMP, with the standard MCUmgr os group. This is what the --reset option of
    # the commit command does: the response goes out, and the device reboots
    # CONFIG_MCUMGR_GRP_OS_RESET_MS later.
    $ smpmgr --plugin-path=samples/subsys/mgmt/mcumgr/nxp_sb_svr/tools \
          --ble EE:37:96:C7:6C:A6 nxp-sb commit
    $ smpmgr --plugin-path=samples/subsys/mgmt/mcumgr/nxp_sb_svr/tools \
          --ble EE:37:96:C7:6C:A6 os reset

    # Over the shell on the console UART: stores the request of a container that is
    # already staged. The reboot below is what runs it.
    uart:~$ nxp_sb commit

    # A plain reboot from the shell (the "kernel reboot" command needs
    # CONFIG_REBOOT, which this sample sets) applies a request a host has
    # already committed.
    uart:~$ kernel reboot cold

    # Or press the reset button, or power cycle the board.

Local shell commands
====================

:kconfig:option:`CONFIG_NXP_SB_SHELL` provides the ``nxp_sb`` command tree for bring-up
and for recovering a device that no host can reach. It deliberately cannot write
container data, so there is only one staging path:

.. code-block:: console

    uart:~$ nxp_sb status
    staging: capacity 434176 bytes, write block 16, erase block 8192
    session: committed, accepted 245760, expected 245760, header accepted
    format: SB3.1, boot loader: mcxw ifr0 ota_cfg
    boot loader result: failure
    uart:~$ nxp_sb result
    Update failed
    uart:~$ nxp_sb cancel
    Update request withdrawn
    uart:~$ nxp_sb erase
    Staging area erased

``nxp_sb commit`` stores the request of a container that is already staged, which makes it
the way to apply an update when the host that uploaded it is gone; the ``kernel reboot cold``
above is what then runs it. A result shown here is the one the boot ROM recorded during this
boot: on the boot after it the same command reports ``No update applied during this boot``,
because the boot loader backend erased the request together with its result.

Caveats
*******

* An update is attempted once. The boot loader backend erases the request and the result
  the boot ROM wrote as it starts up, so a container the boot loader refused does not come
  back on the next reset, and a host has to upload a different one to try again.
  ``nxp_sb cancel`` (shell) or ``nxp-sb result --clear`` (SMP) withdraws a request that has
  not been given to the boot ROM yet.
* A container whose header is refused puts the session in state ``error``; the staging
  area holds nothing useful until it is erased.
* The staging area here is ``slot1_partition`` purely for evaluation. A production flash
  map carves out its own partition, sized for the largest container the product ships
  (application plus NBU firmware on parts that have one), and points
  ``zephyr,nxp-sb-staging`` at it.
* Over Bluetooth, an erase of the 8 KiB sector at the start of the upload takes
  noticeably longer than a write; :kconfig:option:`CONFIG_NXP_SB_BUF_SIZE` must stay a
  multiple of the 16 byte write block of the MCX W flash.
