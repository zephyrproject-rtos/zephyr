.. zephyr:code-sample:: bluetooth_classic_pan_ap
   :name: PAN Access Point
   :relevant-api: bt_pan bluetooth

   Act as a Bluetooth PAN Network Access Point and ping the connected PAN User.

Overview
********

This sample registers a PAN Network Access Point (NAP) and binds the PAN
session to a Zephyr Ethernet network interface. The device becomes
connectable and discoverable as ``pan-ap``, runs a DHCPv4 server on the PAN
interface, and once a PAN User (PANU) connects and obtains a lease, it pings
the address leased to that peer every 5 seconds.

The sample is a single-peer IP endpoint:

* Only one PANU is accepted at a time, since there is one PAN interface.
* The PANU reaches the AP's own IP stack only. Frames are not forwarded
  between PANUs or to another network, so the NAP SDP record advertises
  network access type "Other" with no rate.

Requirements
************

* A board with Bluetooth Classic (BR/EDR) support
* A PAN User peer, one of:

  * The :zephyr:code-sample:`bluetooth_classic_pan_panu` sample on another board
  * A Linux host with BlueZ, using ``bt-network -c <AP address> nap`` from
    ``bluez-tools`` (or ``nmcli``), then a DHCP client on the ``bnep0``
    interface
  * A phone or PC that can join a Bluetooth network access point

Building and Running
********************

.. zephyr-app-commands::
   :zephyr-app: samples/bluetooth/classic/pan_ap
   :board: sf32lb52_devkit_lcd
   :goals: build flash
   :compact:

Sample Output
=============

With the :zephyr:code-sample:`bluetooth_classic_pan_panu` sample as the peer:

.. code-block:: console

   Bluetooth PAN AP initialized
   PAN AP address 192.168.44.1
   DHCPv4 server started, pool base 192.168.44.2
   Waiting for PANU connection...
   PAN connected
   Ping sent to 192.168.44.2
   Ping reply received
