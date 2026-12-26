.. _dsa:

Distributed Switch Architecture (DSA)
#####################################

.. contents::
    :local:
    :depth: 2

Distributed Switch Architecture (DSA) is not something new. It has been a mature
subsystem in Linux for many years. This document just skips the background,
terms and any knowledge related description, as user may find all of these in
`Linux DSA documentation`_.


DSA switch TX/RX process
************************

The DSA switch TX/RX process is as below.

.. image:: dsa_txrx_process.svg

Host interface
**************

Host interface network devices use regular and unmodified ethernet driver working
as DSA conduit port, which manages the switch through processor.

Switch interface
****************

The switch interfaces are also exposed as standard ethernet interfaces in zephyr.
The one connected to conduit port work as CPU port, and the others for user purpose
work as user ports.

A user port without a MAC address of its own, for example from ``local-mac-address`` or
``zephyr,random-mac-address``, takes the one of the conduit when its interface is started.

Switch tagging protocols
************************

Generally, switch tagging protocols are vendor specific. They all contain something which:

- identifies which port the Ethernet frame came from/should be sent to
- provides a reason why this frame was forwarded to the management interface

And tag on the packets to give them a switch frame header. But there are also tag-less case.
It depends on the vendor.

A tag protocol is defined with :c:macro:`DSA_TAG_DEFINE`, with a function that removes the tag of
a received packet and one that adds the tag to a packet to transmit. The driver of a switch
declares the protocol it uses with :c:macro:`DSA_TAG_DECLARE` and sets it in the ``tag``
member of the :c:struct:`dsa_port_config` of its CPU port with :c:macro:`DSA_TAG_GET`, or leaves
it ``NULL`` for a switch without tags. A driver of a switch that can run with more than one tag
protocol can let the ``dsa-tag-protocol`` property of the CPU port choose between them.

Networking stack process
************************

In order to have the DSA subsystem process the Ethernet switch specific tagging protocol
via conduit port.

For RX path, put ``dsa_recv()`` at beginning of ``net_recv_data()`` in ``subsys/net/ip/net_core.c``
to handle first for untagging and re-directing interface.

For TX path, the switch interfaces register as standard ethernet devices with ``dsa_xmit()``
as ``ethernet_driver_api->send``. The ``dsa_xmit()`` processes the tagging and re-directing to
conduit port work.

DSA device driver support
*************************

As the DSA core driver interacts with subsystems/drivers including MDIO, PHY and device tree to
to support the common DSA setup and working process. The device driver support is much easy.

For device tree, the switch description should be following the ``dts/bindings/dsa/dsa.yaml``.

For device driver, all needed to prepare are :c:struct:`dsa_api`, private data if has, and
:c:struct:`dsa_port_config`. The macro functions could be utilized. And below is an example
of i.MX NETC.

- :c:macro:`DSA_SWITCH_INST_INIT`
- :c:macro:`DSA_PORT_INST_INIT`

.. code-block:: c

   #define DSA_NETC_PORT_INST_INIT(port, n)                                                    \
           COND_CODE_1(DT_NUM_PINCTRL_STATES(port),                                            \
                           (PINCTRL_DT_DEFINE(port);), (EMPTY))                                \
           struct dsa_netc_port_config dsa_netc_##n##_##port##_config = {                      \
                   .pincfg = COND_CODE_1(DT_NUM_PINCTRL_STATES(port),                          \
                                   (PINCTRL_DT_DEV_CONFIG_GET(port)), NULL),                   \
                   .phy_mode = NETC_PHY_MODE(port),                                            \
           };                                                                                  \
           struct dsa_port_config dsa_##n##_##port##_config = {                                \
                   .mcfg = NET_ETH_MAC_DT_CONFIG_INIT(port),                                   \
                   .port_idx = DT_REG_ADDR(port),                                              \
                   .phy_dev = DEVICE_DT_GET_OR_NULL(DT_PHANDLE(port, phy_handle)),             \
                   .phy_conn_type = DSA_PORT_PHY_CONN_TYPE(port),                              \
                   .tag = DSA_NETC_PORT_TAG(port),                                             \
                   .ethernet_connection = DEVICE_DT_GET_OR_NULL(DT_PHANDLE(port, ethernet)),   \
                   .prv_config = &dsa_netc_##n##_##port##_config,                              \
           };                                                                                  \
           DSA_PORT_INST_INIT(port, n, &dsa_##n##_##port##_config)

   #define DSA_NETC_DEVICE(n)                                                                  \
           AT_NONCACHEABLE_SECTION_ALIGN(static netc_cmd_bd_t dsa_netc_##n##_cmd_bd[8],        \
                                         NETC_BD_ALIGN);                                       \
           static struct dsa_netc_data dsa_netc_data_##n = {                                   \
                   .cmd_bd = dsa_netc_##n##_cmd_bd,                                            \
           };                                                                                  \
           DSA_SWITCH_INST_INIT(n, &dsa_netc_api, &dsa_netc_data_##n, DSA_NETC_PORT_INST_INIT);

Switch chips on a bus
*********************

A switch chip that is managed through a bus such as SPI is a node of that bus. Its driver
defines a device for the switch node, which resets and identifies the chip, next to the port
devices the macros above define.

The ports of the switch are its child nodes with the ``zephyr,dsa-port`` compatible. Other
child nodes are left to their own drivers. One of them can be an MDIO bus for the PHYs
integrated in the chip, whose registers are reached through the registers of the switch. A
port then refers to its PHY with ``phy-handle`` as it does for an external PHY. Every user
port needs a PHY, as its interface follows the link state of it.

The host connects to such a switch with a MAC to MAC link, so the Ethernet controller of the
conduit has a fixed link:

.. code-block:: devicetree

   &mac {
           phy-handle = <&conduit_link>;
           phy-connection-type = "rmii";
   };

   &mdio {
           conduit_link: ethernet-phy@0 {
                   compatible = "ethernet-phy-fixed-link";
                   reg = <0>;
                   default-speeds = "100BASE Full-Duplex";
           };
   };

   &spi1 {
           switch@0 {
                   compatible = "microchip,ksz8567";
                   reg = <0>;
                   spi-max-frequency = <25000000>;
                   microchip,avddh-microvolt = <2500000>;
                   #address-cells = <1>;
                   #size-cells = <0>;

                   port@0 {
                           compatible = "zephyr,dsa-port";
                           reg = <0>;
                           phy-handle = <&switch_phy0>;
                           zephyr,random-mac-address;
                   };

                   port@5 {
                           compatible = "zephyr,dsa-port";
                           reg = <5>;
                           ethernet = <&mac>;
                           phy-connection-type = "rmii";
                   };

                   mdio {
                           compatible = "microchip,ksz9477-mdio";
                           #address-cells = <1>;
                           #size-cells = <0>;

                           switch_phy0: ethernet-phy@0 {
                                   compatible = "ethernet-phy";
                                   reg = <0>;
                           };
                   };
           };
   };

A tag makes the frames on the conduit longer than a standard Ethernet frame by
:kconfig:option:`CONFIG_DSA_TAG_SIZE` bytes, which a tag protocol sets a default for. The
driver of the conduit has to send and receive frames of that length. For a tag at the end of
the frame it also has to hand over received frames without their FCS. The conduit receives
frames for the MAC addresses of all the user ports, for which the DSA core enables the
promiscuous mode with :kconfig:option:`CONFIG_DSA_CONDUIT_PROMISC_ON`.

The user ports are separate interfaces: a frame received on a user port is forwarded to the
host only, and the switch does not forward between its user ports unless they are bridged, see
`Bridging user ports`_.

Bridging user ports
*******************

User ports can be added to an Ethernet bridge (:kconfig:option:`CONFIG_NET_ETHERNET_BRIDGE`)
with :c:func:`eth_bridge_iface_add`. With
:kconfig:option:`CONFIG_NET_ETHERNET_BRIDGE_HW_OFFLOAD`, a switch whose driver supports it then
forwards between its ports in that bridge in hardware, see :ref:`ethernet_bridge_interface`.
Without the option, or with a driver that does not support it, the frames between the bridged
ports are forwarded in software, through the host.

A switch that forwards in hardware passes the frames to the reserved group addresses
``01:80:C2:00:00:00`` to ``01:80:C2:00:00:0F``, such as LLDP and IEEE 802.1X frames, to the host
only. The switches of the KSZ9477 family still forward BPDUs between the bridged ports, as they
take no part in a spanning tree.

The host takes part in the network of the bridged ports with the IP addresses of the bridge
interface.

Common pitfalls using DSA setups
********************************

This is copied from Linux DSA documentation. It applies to zephyr too. Although conduit port and
cpu port exposed as ethernet device in zephyr, they are not able to be used.

.. note::

  Once a conduit network device is configured to use DSA (dev->dsa_ptr becomes non-NULL), and
  the switch behind it expects a tagging protocol, this network interface can only exclusively
  be used as a conduit interface. Sending packets directly through this interface (e.g.: opening
  a socket using this interface) will not make us go through the switch tagging protocol transmit
  function, so the Ethernet switch on the other end, expecting a tag will typically drop this frame.

.. _Linux DSA documentation:
   https://www.kernel.org/doc/html/latest/networking/dsa/dsa.html
