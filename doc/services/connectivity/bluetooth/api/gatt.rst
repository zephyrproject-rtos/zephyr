.. _bt_gatt:


Generic Attribute Profile (GATT)
################################

The GATT layer manages the service database providing APIs for service
registration and attribute declaration.

The GATT Client initiates commands and requests towards the GATT Server, and can
receive responses, indications and notifications sent by the server. It is
enabled through the configuration option:
:kconfig:option:`CONFIG_BT_GATT_CLIENT`

The GATT Server accepts incoming commands and requests from the GATT Client, and
sends responses, indications and notifications to the client.

Services can be registered using the :c:func:`bt_gatt_service_register` API
which takes the :c:struct:`bt_gatt_service` struct that provides the list of
attributes the service contains. The helper macro :c:macro:`BT_GATT_SERVICE()`
can be used to declare a service.

Attributes can be declared using the :c:struct:`bt_gatt_attr` struct or using
one of the helper macros:

    :c:macro:`BT_GATT_PRIMARY_SERVICE`
        Declares a Primary Service.

    :c:macro:`BT_GATT_SECONDARY_SERVICE`
        Declares a Secondary Service.

    :c:macro:`BT_GATT_INCLUDE_SERVICE`
        Declares a Include Service.

    :c:macro:`BT_GATT_CHARACTERISTIC`
        Declares a Characteristic.

    :c:macro:`BT_GATT_DESCRIPTOR`
        Declares a Descriptor.

    :c:macro:`BT_GATT_ATTRIBUTE`
        Declares an Attribute.

    :c:macro:`BT_GATT_CCC`
        Declares a Client Characteristic Configuration.

    :c:macro:`BT_GATT_CEP`
        Declares a Characteristic Extended Properties.

    :c:macro:`BT_GATT_CUD`
        Declares a Characteristic User Format.

Each attribute contain a ``uuid``, which describes their type, a ``read``
callback, a ``write`` callback and a set of permission. Both read and write
callbacks can be set to NULL if the attribute permission don't allow their
respective operations. An attribute with the deferred methods described below
has neither.

.. note::
   32-bit UUIDs are not supported in GATT. All 32-bit UUIDs shall be converted
   to 128-bit UUIDs when the UUID is contained in an ATT PDU.

.. note::
  Attribute ``read`` and ``write`` callbacks are called directly from RX Thread
  thus it is not recommended to block for long periods of time in them.

With :kconfig:option:`CONFIG_BT_GATT_DEFERRED_RSP` an attribute whose value the
application cannot produce right away, for example because it lives behind
another link, can be declared with :c:macro:`BT_GATT_DEFERRED_CHARACTERISTIC` or
:c:macro:`BT_GATT_DEFERRED_ATTRIBUTE`. Its :c:member:`bt_gatt_deferred_attr.read`,
:c:member:`bt_gatt_deferred_attr.write` and :c:member:`bt_gatt_deferred_attr.authorize_prepare`
methods receive an id for the request and may return before the request has a response. The
application keeps the id and responds to the request later with :c:func:`bt_gatt_deferred_rsp`
or :c:func:`bt_gatt_deferred_error_rsp`, from any thread.
Errors are given as :c:macro:`BT_GATT_ERR` values, the same as
:c:member:`bt_gatt_attr.read` and :c:member:`bt_gatt_attr.write` return them.

An attribute uses either :c:member:`bt_gatt_attr.read` and
:c:member:`bt_gatt_attr.write` or the deferred methods. One that uses the
deferred methods has no :c:member:`bt_gatt_attr.read`, so it cannot be read
locally. Attributes the host reads itself keep :c:member:`bt_gatt_attr.read`
and cannot use the deferred methods:

* service, include and characteristic declarations
* Characteristic Extended Properties descriptors
* Client Characteristic Configuration descriptors

These requests can be responded to later:

* Read
* Read Blob
* Read By Type
* Read Multiple
* Read Multiple Variable Length
* Write
* Prepare Write
* Execute Write

A Read Multiple request asks each deferred attribute it lists in turn, once the
previous one has a response, and an error for any of them fails the request. An
Execute Write request writes its prepared values the same way, in the order the
client prepared them (Core Specification 7.0 Vol 3 Part F 3.4.6.3), and an error
for one of them is the response. It is only deferred when every value in it is
for a deferred attribute (see :c:type:`bt_gatt_deferred_attr_write_func_t`), and
then other bearers are served between its values, so the application keeps the
request atomic when that matters. :c:member:`bt_gatt_cb.execute_write_ended`
reports its end as for any other Execute Write request. A Write Command has no
response: :c:member:`bt_gatt_deferred_attr.write_cmd` serves it, and an attribute
without that method takes no Write Command.

For an attribute with :c:enumerator:`BT_GATT_PERM_PREPARE_WRITE`, a Prepare
Write request is checked against the prepare queue before
:c:member:`bt_gatt_deferred_attr.authorize_prepare` is asked, as for an
attribute without the deferred methods. While the application decides, the value
holds a buffer of the prepare queue and counts against its limit, as a queued
value does, so once accepted it is queued. The values an Execute Write
request writes are the ones the write method gets with
:c:enumerator:`BT_GATT_WRITE_FLAG_EXECUTE`.

Responding to a request only records the response; the host then queues it
for sending from the RX thread, the same path any other response takes.

A request has to be responded to within :c:macro:`BT_ATT_TIMEOUT_SEC` seconds,
or the client fails it and stops using the bearer. A client may only have one request outstanding
per bearer; when it sends another one before the deferred request has a response,
the host disconnects that bearer, which for the unenhanced bearer of an LE connection means the
ACL connection. The host reserves one deferred-response slot for every bearer that
can exist at once, and allocates the response buffer when the request arrives.
The buffer is held until the response is sent.

Attribute value changes can be notified using :c:func:`bt_gatt_notify` API,
alternatively there is :c:func:`bt_gatt_notify_cb` where it is possible to
pass a callback to be called when it is necessary to know the exact instant when
the data has been transmitted over the air. Indications are supported by
:c:func:`bt_gatt_indicate` API.

Discover procedures can be initiated with the use of
:c:func:`bt_gatt_discover` API which takes the
:c:struct:`bt_gatt_discover_params` struct which describes the type of
discovery. The parameters also serves as a filter when setting the ``uuid``
field only attributes which matches will be discovered, in contrast setting it
to NULL allows all attributes to be discovered.

.. note::
  Caching discovered attributes is not supported.

Read procedures are supported by :c:func:`bt_gatt_read` API which takes the
:c:struct:`bt_gatt_read_params` struct as parameters. In the parameters one or
more attributes can be set, though setting multiple handles requires the option:
:kconfig:option:`CONFIG_BT_GATT_READ_MULTIPLE`

Write procedures are supported by :c:func:`bt_gatt_write` API and takes
:c:struct:`bt_gatt_write_params` struct as parameters. In case the write
operation don't require a response :c:func:`bt_gatt_write_without_response`
or :c:func:`bt_gatt_write_without_response_cb` APIs can be used, with the
later working similarly to :c:func:`bt_gatt_notify_cb`.

Subscriptions to notification and indication can be initiated with use of
:c:func:`bt_gatt_subscribe` API which takes
:c:struct:`bt_gatt_subscribe_params` as parameters. Multiple subscriptions to
the same attribute are supported so there could be multiple ``notify`` callback
being triggered for the same attribute. Subscriptions can be removed with use of
:c:func:`bt_gatt_unsubscribe` API.

.. note::
  When subscriptions are removed ``notify`` callback is called with the data
  set to NULL.

.. _bt_gatt_over_br:

GATT over BR/EDR
****************

With :kconfig:option:`CONFIG_BT_ATT_BR`, GATT is also available on BR/EDR connections. The ATT
bearer is then an L2CAP channel on the ATT PSM (0x001F) in Basic mode (Core Vol 3, Part G, 5.1).
Either device can create it: the local L2CAP server accepts incoming connections and
:c:func:`bt_att_br_connect` connects to the peer. :c:func:`bt_att_br_disconnect` closes the
bearer and leaves the ACL connection up. The callbacks registered with
:c:func:`bt_att_br_cb_register` report when a bearer connects, also one that the peer connects,
when one requested with :c:func:`bt_att_br_connect` fails to, and when one disconnects. Once the
bearer is connected, the GATT client and server APIs are used with the BR/EDR connection object
as with an LE connection, and :c:member:`bt_gatt_cb.att_mtu_updated` reports the ATT MTU.

Compared to LE:

* The ATT MTU is the result of the L2CAP configuration. :c:func:`bt_gatt_exchange_mtu` is not
  supported and returns ``-ENOTSUP``.
* The L2CAP channel requires an encrypted link, at least :c:enumerator:`BT_SECURITY_L2`. Signed
  writes are not used.
* An ATT transaction timeout or a protocol error closes the bearer, not the ACL connection, and
  :c:member:`bt_att_br_cb.disconnected` reports it.
* The GATT state of a peer, such as its CCC values, is keyed by its BD_ADDR as a public address
  and is stored if the peer is bonded on BR/EDR. A dual-mode peer whose LE identity is the same
  public address shares this state between its LE and BR/EDR connections, and it is kept until
  both bonds are removed.

The GATT server publishes an SDP record for every primary service, as required for each
GATT-based service supported on BR/EDR (Core Vol 3, Part C, 15.4; Part G, 9). This currently
includes services whose specification is used on LE only and which do not accept BR/EDR
connections; keeping those off the BR/EDR bearer and out of SDP is a follow-up. A record has the
service UUID, the ATT PSM and the service handle range. The records are updated
when services are registered or unregistered, and the records of the services that did not change
keep their handles. While a peer has an SDP session open, the update waits until the session is
closed. :kconfig:option:`CONFIG_BT_ATT_BR_SDP_RECORDS` sets the maximum number of records,
including those of the GATT service and, when present, the GAP service. A service beyond this
number has no record, and a warning is logged.

The Enhanced ATT bearer is not supported on BR/EDR.

API Reference
*************

.. doxygengroup:: bt_gatt

GATT Server
===========

.. doxygengroup:: bt_gatt_server

GATT Client
===========

.. doxygengroup:: bt_gatt_client
