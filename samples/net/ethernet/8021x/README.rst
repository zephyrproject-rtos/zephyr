.. zephyr:code-sample:: ethernet-8021x
   :name: IEEE 802.1X supplicant
   :relevant-api: ethernet_8021x eap_peer tls_credentials

   Authenticate an Ethernet interface to the network with IEEE 802.1X and EAP-TLS.

Overview
********

This sample enables the :ref:`IEEE 802.1X supplicant <ethernet_8021x_interface>` on the first
Ethernet interface and authenticates with EAP-TLS. The interface gets its IPv4 and IPv6 addresses
once the port is authorized.

The credentials in :zephyr_file:`samples/net/ethernet/8021x/credentials`, for the device and
for the authentication server, are for testing only: their private keys are public.

Requirements
************

- A board with an Ethernet interface, or :zephyr:board:`native_sim` with the setup of
  :ref:`networking_with_native_sim`.
- An IEEE 802.1X authenticator: a managed switch with a RADIUS server, or Linux with
  `hostapd`_ built with its ``wired`` driver.

Building and Running
********************

Build the sample for a board with Ethernet:

.. zephyr-app-commands::
   :zephyr-app: samples/net/ethernet/8021x
   :board: <board to use>
   :goals: build
   :compact:

Authenticator on Linux
======================

:zephyr_file:`samples/net/ethernet/8021x/hostapd/hostapd.conf` configures ``hostapd`` as
authenticator and authentication server on the ``zeth`` interface of
:ref:`networking_with_native_sim`. For a board, set ``interface`` to the Ethernet interface of
the host the board is connected to.

.. code-block:: console

   cd samples/net/ethernet/8021x/hostapd
   sudo hostapd hostapd.conf

Then start the sample. With :zephyr:board:`native_sim`:

.. code-block:: console

   west build -b native_sim samples/net/ethernet/8021x -t run

Sample output
=============

.. code-block:: console

   <inf> net_eth_8021x: Authenticated on iface 1
   <inf> eth_8021x_sample: Interface 1 got an IPv6 address
   <inf> eth_8021x_sample: Port of interface 1 authorized

The supplicant can be inspected and controlled from the shell:

.. code-block:: console

   uart:~$ net 8021x
   Interface  State           Port
   1          authenticated   authorized

.. _hostapd: https://w1.fi/hostapd/
