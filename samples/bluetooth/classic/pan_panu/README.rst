.. zephyr:code-sample:: bluetooth_classic_pan_panu
   :name: PAN User
   :relevant-api: bt_pan bluetooth

   Act as a Bluetooth PAN User, get an address over DHCPv4 and ping the gateway.

Overview
********

This sample registers a PAN User (PANU) and binds the PAN session to a Zephyr
Ethernet network interface. It runs BR/EDR inquiry and keeps the devices
whose Class of Device suggests a network access point (major class LAN or
Phone, or the Networking service bit). Class of Device is only a hint, so the
sample connects to each candidate in turn, looks up the NAP SDP record, and
moves on to the next candidate if the record is missing or the PAN connection
fails.

Once connected, it starts a DHCPv4 client on the PAN interface and pings the
router learned from DHCP every 5 seconds. When the PAN session ends, it runs
inquiry again.

Requirements
************

* A board with Bluetooth Classic (BR/EDR) support
* A Network Access Point peer that also serves DHCPv4 with a router option,
  one of:

  * The :zephyr:code-sample:`bluetooth_classic_pan_ap` sample on another board
  * A phone with Bluetooth tethering enabled
  * A Linux host with BlueZ acting as NAP, for example
    ``bt-network -s nap <bridge>`` from ``bluez-tools`` with a DHCP server on
    the bridge

Building and Running
********************

.. zephyr-app-commands::
   :zephyr-app: samples/bluetooth/classic/pan_panu
   :board: sf32lb52_devkit_lcd
   :goals: build flash
   :compact:

Sample Output
=============

With the :zephyr:code-sample:`bluetooth_classic_pan_ap` sample as the peer:

.. code-block:: console

   Bluetooth PAN User initialized
   Device[0]: XX:XX:XX:XX:XX:XX, rssi -40, cod 0x020300
   Trying XX:XX:XX:XX:XX:XX
   ACL connected, looking for the NAP service
   Peer offers NAP, connecting PAN
   PAN connected
   DHCPv4 client started
   DHCP address: 192.168.44.2
   DHCP gateway: 192.168.44.1
   Ping sent to 192.168.44.1
   Ping reply received
