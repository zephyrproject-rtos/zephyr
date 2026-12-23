.. _mcumgr_smp_transport_specification:

SMP Transport Specification
###########################

The documents specifies information needed for implementing server and client
side SMP transports.

.. _mcumgr_smp_transport_ble:

Bluetooth Low Energy (LE)
*************************

MCUmgr Clients need to use following Bluetooth Characteristics, when implementing
SMP client:

- **Service UUID**: ``8D53DC1D-1DB7-4CD3-868B-8A527460AA84``
- **Characteristic UUID**: ``DA2E7828-FBCE-4E01-AE9E-261174997C48``

All SMP communication utilizes a single GATT characteristic.  An SMP request is
sent via a GATT Write Without Response command. An SMP response is sent in the form
of a GATT Notification

If an SMP request or response is too large to fit in a single GATT command, the
sender fragments it across several packets.  No additional framing is
introduced when a request or response is fragmented; the payload is simply
split among several packets. Since GATT guarantees ordered delivery of
packets, the SMP header in the first fragment contains sufficient information
for reassembly.

.. _mcumgr_smp_transport_uart:

UART/serial and console
***********************

SMP protocol specification by MCUmgr subsystem of Zephyr uses basic framing
of data to allow multiplexing of UART channel. Multiplexing requires
prefixing each frame with two byte marker and terminating it with newline.
Currently MCUmgr imposes a 127 byte limit on frame size, although there
are no real protocol constraints that require that limit.
The limit includes the prefix and the newline character, so the allowed payload
size is actually 124 bytes.

Although no such transport exists in Zephyr, it is possible to implement
MCUmgr client/server over UART transport that does not have framing at all,
or uses hardware serial port control, or other means of framing.

Frame fragmenting
=================

SMP protocol over serial is fragmented into frames of up to 127 bytes; each
frame consists of two byte start marker, body and terminating newline
character.

There are four types of types of frames: initial, partial, partial-final
and initial-final; each frame type differs by start marker and/or body
contents.

Frame formats
-------------

Initial frame requires to be followed by optional sequence of partial
frames and finally by partial-final frame.
Body is always Base64 encoded, so the body size, here described as
MTU - 3, is able to actually carry N = (MTU - 3) / 4 * 3 bytes
of raw data.

Body of initial frame is preceded by two byte total packet length,
encoded in Big Endian, and equals size of a raw body plus two bytes,
size of CRC16; this means that actual body size allowed into an
initial frame is N - 2.

If a body size is smaller than N - 4, than it is possible to carry
entire body with preceding length and following it CRC in a single
frame, here called initial-final; for the description of initial-final
frame look below.

Initial frame format:

.. table::
    :align: center

    +---------------+---------------+---------------------------+
    | Content       | Size          | Description               |
    +===============+===============+===========================+
    | 0x06 0x09     | 2 bytes       | Frame start marker        |
    +---------------+---------------+---------------------------+
    | <base64-i>    | no more than  | Base64 encoded body       |
    |               | MTU - 3 bytes |                           |
    +---------------+---------------+---------------------------+
    | 0x0a          | 1 byte        | Frame termination         |
    +---------------+---------------+---------------------------+

``<base64-i>`` is Base64 encoded body of format:

.. table::
    :align: center

    +---------------+---------------+---------------------------+
    | Content       | Size          | Description               |
    +===============+===============+===========================+
    | total length  | 2 bytes       | Big endian 16-bit value   |
    |               |               | representing total length |
    |               |               | of body + 2 bytes for     |
    |               |               | CRC16; note that size of  |
    |               |               | total length field is not |
    |               |               | added to total length     |
    |               |               | value.                    |
    +---------------+---------------+---------------------------+
    | body          | no more than  | Raw body data fragment    |
    |               | MTU - 5       |                           |
    +---------------+---------------+---------------------------+

Initial-final frame format is similar to initial frame format,
but differs by ``<base64-i>`` definition.

``<base64-i>`` of initial-final frame, is Base64 encoded data taking
form:

.. table::
    :align: center

    +---------------+---------------+---------------------------+
    | Content       | Size          | Description               |
    +===============+===============+===========================+
    | total length  | 2 bytes       | Big endian 16-bit value   |
    |               |               | representing total length |
    |               |               | of body + 2 bytes for     |
    |               |               | CRC16; note that size of  |
    |               |               | total length field is not |
    |               |               | added to total length     |
    |               |               | value.                    |
    +---------------+---------------+---------------------------+
    | body          | no more than  | Raw body data fragment    |
    |               | MTU - 7       |                           |
    +---------------+---------------+---------------------------+
    | crc16         | 2 bytes       | CRC16 of entire packet    |
    |               |               | body, preceding length    |
    |               |               | not included.             |
    +---------------+---------------+---------------------------+

Partial frame is continuation after previous initial or other partial
frame. Partial frame takes form:

.. table::
    :align: center

    +---------------+---------------+---------------------------+
    | Content       | Size          | Description               |
    +===============+===============+===========================+
    | 0x04 0x14     | 2 bytes       | Frame start marker        |
    +---------------+---------------+---------------------------+
    | <base64-i>    | no more than  | Base64 encoded body       |
    |               | MTU - 3 bytes |                           |
    +---------------+---------------+---------------------------+
    | 0x0a          | 1 byte        | Frame termination         |
    +---------------+---------------+---------------------------+

The ``<base64-i>`` of partial frame is Base64 encoding of data,
taking form:

.. table::
    :align: center

    +---------------+---------------+---------------------------+
    | Content       | Size          | Description               |
    +===============+===============+===========================+
    | body          | no more than  | Raw body data fragment    |
    |               | MTU - 3       |                           |
    +---------------+---------------+---------------------------+

The ``<base64-i>`` of partial-final frame is Base64 encoding of data,
taking form:

.. table::
    :align: center

    +---------------+---------------+---------------------------+
    | Content       | Size          | Description               |
    +===============+===============+===========================+
    | body          | no more than  | Raw body data fragment    |
    |               | MTU - 5       |                           |
    +---------------+---------------+---------------------------+
    | crc16         | 2 bytes       | CRC16 of entire packet    |
    |               |               | body, preceding length    |
    |               |               | not included.             |
    +---------------+---------------+---------------------------+


CRC Details
-----------

The CRC16 included in final type frames is calculated over only
raw data and does not include packet length.
CRC16 polynomial is 0x1021 and initial value is 0.

.. _mcumgr_smp_transport_raw_uart:

Raw UART/serial (without console)
*********************************

In Zephyr, an alternative transport is available for UART which does not use Base64 as the SMP
over console transport does, this allows for smaller code size and faster transfers - but
cannot be used on devices which have shell or log output on the same UART or are connected to
terminals that are displaying ASCII data, as all communication is done using the raw binary
SMP protocol.

To use this protocol, use :kconfig:option:`CONFIG_MCUMGR_TRANSPORT_RAW_UART`, it requires the
MCUmgr UART console driver to be enabled in raw mode.

Timeout
=======

Because there is no framing when using this transport, it is possible that there might be invalid
data received on the UART which causes the system to wait for e.g. a very long packet which is
not going to arrive. To prevent this, a timeout system exists whereby if the full packet is not
received within a specific timeframe, the whole receive buffer is cleared. It is recommended that
this option should be enabled on UART ports, for transports like USB CDC whereby it is a "virtual"
UART and the data can be verified before being passed, this option is not needed. The option can
be enabled with :kconfig:option:`CONFIG_MCUMGR_TRANSPORT_RAW_UART_INPUT_TIMEOUT`, the timeout for
this can be set with :kconfig:option:`CONFIG_MCUMGR_TRANSPORT_RAW_UART_INPUT_TIMEOUT_TIME_MS`.

.. _mcumgr_smp_transport_i2c:

I2C
***

The MCUmgr SMP transport over I2C carries the raw SMP packet with nothing added.
The packet length is taken from the SMP header, so the transport adds no framing
of its own. The I2C START and STOP conditions bound each transaction, so there
is no CRC or byte-stuffing.

The transport works in two roles, each selected by its own Kconfig option and
devicetree compatible, and both can be enabled together. The target
(``zephyr,smp-i2c``, :kconfig:option:`CONFIG_MCUMGR_TRANSPORT_I2C`) answers SMP
requests as an I2C target device. The controller (``zephyr,smp-i2c-client``,
:kconfig:option:`CONFIG_MCUMGR_TRANSPORT_I2C_CLIENT`) drives a remote target as
the I2C master and is used through the SMP client API.

A request can arrive in a single I2C write or be split over several writes,
which the common reassembly code chains together into one message of up to
:kconfig:option:`CONFIG_MCUMGR_TRANSPORT_NETBUF_SIZE` bytes. The first write
must contain the whole SMP header. A request that stays incomplete for
:kconfig:option:`CONFIG_MCUMGR_TRANSPORT_I2C_REASSEMBLY_TIMEOUT_MS` is dropped.
A response is read back in a single transaction.

A read issued before a response is staged returns an all-zero SMP header, which
a real response never has. With an optional data-ready GPIO the target signals
when a response is ready. Without it the controller polls the SMP header until
it is non-zero.

The transport supports both the per-byte and the buffer (DMA) I2C target
callback styles, so it runs on either class of driver. In buffer mode the target
driver's own buffer must be large enough to hold the largest response, since a
response is read in one transaction.

.. _mcumgr_smp_transport_ethernet:

Raw Ethernet
************

Enable :kconfig:option:`CONFIG_MCUMGR_TRANSPORT_ETHERNET` to carry SMP packets directly in Ethernet
frames without using the IP stack. This transport is experimental.

EtherType
=========

Set :kconfig:option:`CONFIG_MCUMGR_TRANSPORT_ETHERNET_ETHERTYPE` explicitly on the device and configure
the host client to use the same value. There is no usable default; zero causes a build error.
EtherType values are in the range ``0x0600`` through ``0xFFFF``. This numeric range does not mean
that arbitrary values are available for a new protocol.

.. warning::

   The sample uses ``0x88B5``, IEEE Local Experimental EtherType 1. This value and ``0x88B6``,
   Local Experimental EtherType 2, are intended for development within a controlled experimental
   network and must not be used in shipped products. Production deployments require an EtherType
   assigned for the protocol. Independently developed protocols using the same experimental
   EtherType can conflict on the same network.

Payload format
==============

Each Ethernet payload carries one complete SMP packet followed by any Ethernet padding:

.. table::
    :align: center

    +------------------+------------------+--------------------------------------+
    | Content          | Size             | Description                          |
    +==================+==================+======================================+
    | SMP header       | 8 bytes          | Standard SMP header                  |
    +------------------+------------------+--------------------------------------+
    | SMP payload      | ``nh_len`` bytes | Command or response data             |
    +------------------+------------------+--------------------------------------+
    | Padding          | Variable         | Padding to the minimum Ethernet      |
    |                  |                  | frame size                           |
    +------------------+------------------+--------------------------------------+

The SMP packet length is eight bytes plus ``nh_len``. On reception, bytes after that packet are
ignored as Ethernet padding, regardless of their contents. Padding is not part of the SMP packet.
The transport does not fragment or reassemble packets; the complete SMP packet must fit within
:kconfig:option:`CONFIG_MCUMGR_TRANSPORT_NETBUF_SIZE` and the interface MTU. Transmissions exceeding
the interface MTU are rejected.

Reception and access
====================

The transport accepts unicast requests on any Ethernet interface. Replies are unicast to the
request's source MAC address, using the receiving interface's MAC address as their source.
Broadcast and multicast requests are always dropped before they reach SMP command handlers.
Group discovery is not supported.

If a request arrives on a VLAN interface, the reply is sent through that VLAN as well. Requests
received while the VLAN interface is down are dropped before reaching SMP. Requests accepted before
the interface goes down can still be processed, but their replies are dropped if the interface is
down when the replies are sent.

Destination checks are enforced by the transport regardless of the interface's hardware MAC
filter configuration. An interface may deliver multicast frames even without a configured filter
entry, for example when it accepts all multicast traffic or a multicast hash collides. Such
frames are still rejected by the SMP transport, as are missing or invalid destination addresses.

.. warning::

   Any host on the same Ethernet segment that can deliver frames to the device can reach this
   transport. The transport does not provide authentication or encryption. Accepted requests can
   invoke any enabled SMP command, including reset and firmware operations, subject to application
   access controls. Unicast addressing and EtherType selection do not provide authorization.

Opening and closing
===================

:kconfig:option:`CONFIG_MCUMGR_TRANSPORT_ETHERNET_AUTOMATIC_INIT` opens the transport at boot and is
enabled by default. Disable it to control reception from the application with
:c:func:`smp_ethernet_open` and :c:func:`smp_ethernet_close`. Both functions return zero, and repeated calls
are harmless. These APIs are not thread safe; the application must serialize calls.

Closing the transport drops subsequent incoming requests. It does not cancel requests already
passed to SMP for processing, and it does not prevent transmission of their replies.

API Reference
*************

.. doxygengroup:: mcumgr_transport_smp

.. doxygengroup:: mcumgr_transport_ethernet
