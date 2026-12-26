.. _snmp_interface:

SNMP Agent
##########

.. contents::
    :local:
    :depth: 2

Overview
********

The SNMP agent answers SNMPv1 (:rfc:`1157`) and SNMPv2c (:rfc:`3416`) requests over UDP. It
supports the GET, GETNEXT, GETBULK and SET operations, the MIB-2 system and snmp groups of
:rfc:`3418`, the SNMP-MPD-MIB of :rfc:`3412` and, optionally, the SNMP-FRAMEWORK-MIB of
:rfc:`3411`. It sends the coldStart and authenticationFailure notifications and notifications
of the application as traps. Informs and SNMPv3 are not supported.

The agent is enabled with :kconfig:option:`CONFIG_SNMP` and started by the application with
:c:func:`snmp_agent_start`. It listens on :kconfig:option:`CONFIG_SNMP_PORT` on every enabled
address family and answers from the socket service thread, so it needs no thread of its own.

Community strings
*****************

The agent accepts a request whose community string is in its community table, which maps each
community to a security name: the name on whose behalf the request is processed. Unless a policy of
`View-based access control`_ decides otherwise, :c:macro:`SNMP_SECURITY_NAME_READ` may read every
object with GET, GETNEXT and GETBULK, :c:macro:`SNMP_SECURITY_NAME_WRITE` may also write with SET.
SET requests are only processed when :kconfig:option:`CONFIG_SNMP_SET_ENABLE` is set.

Until the application sets a table with :c:func:`snmp_agent_set_communities`, the table maps
:kconfig:option:`CONFIG_SNMP_COMMUNITY_WRITE` to the write and
:kconfig:option:`CONFIG_SNMP_COMMUNITY_READ` to the read security name. An entry can also limit
the addresses that its community is accepted from, for example to let the write community be used
from a service network only:

.. code-block:: c

   static const struct snmp_address_prefix service_net[] = {
           {.family = NET_AF_INET, .len = 24, .in = {.s4_addr = {192, 168, 10, 0}}},
   };

   static const struct snmp_community communities[] = {
           {
                   .name = "private",
                   .security_name = SNMP_SECURITY_NAME_WRITE,
                   .sources = service_net,
                   .source_count = ARRAY_SIZE(service_net),
           },
           {
                   .name = "public",
                   .security_name = SNMP_SECURITY_NAME_READ,
           },
   };

   snmp_agent_set_communities(communities, ARRAY_SIZE(communities));

The first entry whose community and sources match a request decides, other than one for
notifications only, see `Notifications`_. A request that no entry matches is dropped without a
response and counted in ``snmpInBadCommunityNames``. A request that its security name may not make,
a SET of the read security name or any request of another security name, is answered with
authorizationError and counted in ``snmpInBadCommunityUses``, unless it has no bindings. An empty
community string matches no request.

The agent does not copy the table. To change it at runtime, for example after loading the
communities from the settings subsystem, the application fills a second table and sets it:
:c:func:`snmp_agent_set_communities` returns once no request or notification uses the first one
any more, which can then be filled for the next change. A request in progress is answered with the
table it began with, and a notification that is being sent goes on with it as well. The function
waits for that request, so the caller must not hold a lock that a getter, a setter or a storage
callback takes: a handler of the settings subsystem, for example, holds the lock that a storage
callback needs to save a value with it.

SNMPv1 and SNMPv2c send community strings unencrypted, so anyone who can read the traffic
learns them. On an untrusted network they do not protect the agent.

Managed objects
***************

Managed objects are registered at build time, from any part of the application or the tree, and
collected in an iterable section. A scalar is one object with the single instance ``.0``:

.. code-block:: c

   static int uptime_get(const struct snmp_object *obj, void *row, struct snmp_value *val)
   {
           val->u32 = (uint32_t)(k_uptime_get() / 10);

           return 0;
   }

   SNMP_SCALAR_DEFINE(my_uptime, SNMP_TYPE_TIMETICKS, uptime_get, NULL, NULL,
                      1, 3, 6, 1, 4, 1, 99999, 1);

The definition names the type of the object, the SYNTAX of its definition in the MIB module. The
getter fills in a value of that type.

A writable object also provides a setter. The agent checks that the request may write and that
the new value is of the object's type before invoking it. A SET request is processed in two
phases, as :rfc:`3416` requires: the setter of every binding is first called with
``SNMP_SET_CHECK`` to validate length and range, and only when all checks pass is each called
again with ``SNMP_SET_COMMIT`` to apply the value. The error codes a setter reports are
documented in :c:struct:`snmp_object`. Nothing is rolled back, so a commit that fails after
another binding was committed is reported as undoFailed.

Tables
******

A table is registered column by column. All columns of one table share a
:c:struct:`snmp_table`, the row provider, which derives the rows on demand from the data that
owns them instead of storing them:

* ``foreach_row`` invokes a callback for every existing row.
* ``row_index`` encodes the index of a row as OID sub-identifiers, for example the interface
  index for ``ifTable``.
* ``row_lookup`` resolves an exact index to a row for GET and SET.

The agent walks the rows on every request and selects the lexicographically next one itself,
so a row that appears or disappears between two requests cannot corrupt a walk. The
``sysORTable`` provider in :zephyr_file:`subsys/net/lib/snmp/mib2_system.c` shows the pattern
on top of an iterable section; a table over the network interfaces would enumerate them with
:c:func:`net_if_foreach` and resolve an index with :c:func:`net_if_get_by_index` the same way.

The registry is not sorted. Every request scans all registered objects, which is cheap for the
tens of objects a device typically exposes but grows linearly with their number.

Notifications
*************

With :kconfig:option:`CONFIG_SNMP_NOTIFICATIONS` the application sets a table of receivers with
:c:func:`snmp_agent_set_notification_targets`, each described by a
:c:struct:`snmp_notification_target` with its own protocol version and security name. Like the
community table, the agent uses it in place, so it can be constant, and the application changes it
by setting another one. A notification carries the community of the first entry of the community
table with that security name that has no sources or a source whose address is the receiver's: as
:rfc:`3584` section 5.3 asks, the length of a prefix is not used for a notification. A source with
a ``port`` is only that of a receiver at this UDP port, which gives receivers on one host different
communities; a request is accepted from every port, and from every address in the prefix of the
source, so give the source of a receiver the full prefix length, or set ``notify_only``. A receiver
without such an entry gets no notifications. An entry with ``notify_only`` set gives receivers a
community that no request is accepted with:

.. code-block:: c

   static const struct snmp_community communities[] = {
           {.name = "public", .security_name = SNMP_SECURITY_NAME_READ},
           {.name = "traps", .security_name = "nms", .notify_only = true},
   };

   static const struct snmp_notification_target receivers[] = {
           {
                   .addr = (const struct net_sockaddr *)&nms_addr,
                   .addrlen = sizeof(nms_addr),
                   .version = SNMP_VERSION_V2C,
                   .security_name = "nms",
           },
   };

   snmp_agent_set_communities(communities, ARRAY_SIZE(communities));
   snmp_agent_set_notification_targets(receivers, ARRAY_SIZE(receivers));

The agent sends coldStart when it starts, so receivers that should see it are set before
:c:func:`snmp_agent_start`, and authenticationFailure when it drops a request that no entry of the
community table matches (unknown community, source address not allowed, or an entry for
notifications only), as long as ``snmpEnableAuthenTraps`` permits. The application sends its own
notifications with :c:func:`snmp_agent_notify`, passing the instances of the notification's OBJECTS
clause as :c:struct:`snmp_varbind` bindings. Version 2c receivers get an SNMPv2-Trap-PDU with
``sysUpTime.0``, ``snmpTrapOID.0`` and the bindings; version 1 receivers get a Trap-PDU translated
as :rfc:`3584` section 3.2 describes, carrying the same bindings, except that a notification with a
Counter64 value cannot be expressed in version 1 and is not sent to them. There are no informs.

View-based access control
*************************

With :kconfig:option:`CONFIG_SNMP_VACM`, the View-based Access Control Model of :rfc:`3415` decides
what a request may access and which notifications a receiver gets, by a policy that the application
sets with :c:func:`snmp_agent_set_vacm`. The policy maps a security model and a security name to a
group, and the group to an access entry, whose read view applies to GET, GETNEXT and GETBULK, whose
write view to SET and whose notify view to notifications. A view is made of families of subtrees
that are included or excluded; of the families that contain an object identifier, the one with the
longest subtree decides. A mask turns sub-identifiers of a subtree into wildcards, for example to
give access to one row of a table in all its columns.

.. code-block:: c

   static const uint32_t system_group[] = {1, 3, 6, 1, 2, 1, 1};
   static const uint32_t sys_contact[] = {1, 3, 6, 1, 2, 1, 1, 4};
   static const uint32_t product[] = {1, 3, 6, 1, 4, 1, 32473, 1};

   static const struct snmp_view_family monitor_families[] = {
           {.subtree = system_group, .subtree_len = ARRAY_SIZE(system_group)},
           {.subtree = sys_contact, .subtree_len = ARRAY_SIZE(sys_contact), .excluded = true},
           {.subtree = product, .subtree_len = ARRAY_SIZE(product)},
   };
   static const struct snmp_view_family product_families[] = {
           {.subtree = product, .subtree_len = ARRAY_SIZE(product)},
   };
   static const struct snmp_view views[] = {
           {"monitor", monitor_families, ARRAY_SIZE(monitor_families)},
           {"product", product_families, ARRAY_SIZE(product_families)},
   };
   static const struct snmp_vacm_group groups[] = {
           {"monitoring", SNMP_SECURITY_MODEL_V2C, SNMP_SECURITY_NAME_READ},
           {"operators", SNMP_SECURITY_MODEL_V2C, SNMP_SECURITY_NAME_WRITE},
   };
   static const struct snmp_vacm_access access[] = {
           {.group_name = "monitoring", .read_view = "monitor"},
           {.group_name = "operators", .read_view = "monitor", .write_view = "product"},
   };
   static const struct snmp_vacm_config policy = {
           .groups = groups,
           .group_count = ARRAY_SIZE(groups),
           .access = access,
           .access_count = ARRAY_SIZE(access),
           .views = views,
           .view_count = ARRAY_SIZE(views),
   };

   snmp_agent_set_vacm(&policy);

A group entry applies to one security model. The policy above has none for SNMPv1 and so refuses
every SNMPv1 request; to serve both versions, each group gets a second entry with
``SNMP_SECURITY_MODEL_V1``.

A GET of an instance outside the read view is answered with ``noSuchInstance`` when the view has a
potential instance of its object (the instance 0 of a scalar, any instance of a column) and with
``noSuchObject`` otherwise, GETNEXT and GETBULK pass over such instances without calling their
getters, and a SET of an instance outside the write view is answered with ``noAccess``; SNMPv1
sees ``noSuchName`` for both. A request whose group or access entry is missing, or whose access
entry has no view for the operation, is answered with ``authorizationError``, unless it has no
bindings. ``snmpInBadCommunityUses`` counts the messages answered with ``authorizationError`` or
``noAccess``.

A notification goes to a receiver only when the notify view of the receiver's security model and
security name contains the notification and the names of the bindings the application passes. This
follows :rfc:`3413` section 3.3, except that ``sysUpTime.0`` and ``snmpTrapOID.0``, the bindings the
agent adds, are not checked. A version 1 receiver is checked with the identifier of the
notification, not with the enterprise of its Trap-PDU.

The policy above has no notify view, so with it no receiver gets a notification: a receiver needs a
group for its security model and security name whose access entry has a ``notify_view``.

Like the community table, the policy is used in place and changed at runtime by setting another one.
Until the application sets one, :c:macro:`SNMP_SECURITY_NAME_READ` and
:c:macro:`SNMP_SECURITY_NAME_WRITE` may read and write every object as without the option, and every
receiver gets every notification. The policy is local: the agent implements none of the MIB modules
that would let a manager change it, and it has only the default context.

Storage
*******

The agent holds no copy of the objects a manager can change. It reads each one from a
:c:struct:`snmp_storage` whenever a request or the agent itself needs it, and writes it there
when it changes, on a SET or in one of the application's setters. MIB modules can keep values
of their own in the storage as well, as their sections below describe. The items are listed in
:c:enum:`snmp_storage_item`.

An object nothing is stored for has its initial value. One that cannot be loaded, or whose
stored value is not one of its values, is an error: a request that reads it is answered with
genErr. A SET is acknowledged only once the storage accepted the value; a failed write is
reported to the manager as commitFailed, or as undoFailed when another binding of the same
request was already committed, and to the application as an error.

With :kconfig:option:`CONFIG_SNMP_STORAGE_RAM`, the default, the agent has a storage in RAM, so
the values last until a reset. An application that wants them to survive one, or that holds
them elsewhere already, registers its own storage with :c:func:`snmp_agent_set_storage` while
the agent is stopped: two callbacks that read and write one item each, backed by whatever the
application uses. The read callback is called for every read, so a storage on a slow medium
should cache the items. What the application configures itself, such as the community strings
and the notification receivers, is not kept in the storage.

Agent statistics and control
****************************

The agent always implements the snmp group of :rfc:`3418`: it counts every received message
and the reasons it discards or refuses one. ``snmpEnableAuthenTraps`` is writable by managers
and through :c:func:`snmp_mib2_snmp_set_authen_traps`. The agent also provides
``snmpSetSerialNo``, the advisory lock managers use to coordinate SET requests. With the snmp
group the agent implements the SNMP-MPD-MIB of :rfc:`3412`, the counters of message processing
and dispatching.

MIB-2 system group
******************

:kconfig:option:`CONFIG_SNMP_MIB2_SYSTEM` implements the system group of :rfc:`3418`: the seven
scalars of :rfc:`1213`, plus ``sysORLastChange`` and ``sysORTable``. The table lists the MIB
modules and capabilities statements declared with :c:macro:`SNMP_CAPABILITY_DEFINE`, from any
part of the build. The library declares ``snmpMIB``, the module of :rfc:`3418`, when the
notifications and :kconfig:option:`CONFIG_SNMP_SET_ENABLE` are enabled as well, since those
complete its mandatory groups, which include read-write objects; an application adds
the AGENT-CAPABILITIES statement of its own MIB the same way. ``sysName``, ``sysContact`` and
``sysLocation`` start with the values of the corresponding Kconfig options and can be changed by
managers with SET and by the application with
:c:func:`snmp_mib2_system_set_name` and its siblings; see Storage for where they are kept.
``sysObjectID`` reports the vendor's subtree ``1.3.6.1.4.1.<number>`` when
:kconfig:option:`CONFIG_SNMP_ENTERPRISE_NUMBER` names the vendor's IANA Private Enterprise
Number, and ``zeroDotZero`` otherwise, until the application sets its own identifier with
:c:func:`snmp_mib2_system_set_object_id`. :rfc:`3418` intends the identifier to tell what kind
of device is managed, so an application should set one below its enterprise subtree that names
the product. ``sysDescr`` is the value of
:kconfig:option:`CONFIG_SNMP_SYS_DESCR` until the application sets another with
:c:func:`snmp_mib2_system_set_descr`.

The strings ``sysDescr``, ``sysName``, ``sysContact`` and ``sysLocation`` deviate from the
``DisplayString`` syntax of :rfc:`2579` in two ways. The syntax allows only NVT ASCII, but the
agent accepts bytes above 127 as well, so that a value can be UTF-8. And the syntax allows NUL,
but the agent rejects it: a SET with a NUL is answered with ``wrongValue``. For maximum
compatibility with managers, use only ASCII in these strings.

SNMP-FRAMEWORK-MIB
******************

With :kconfig:option:`CONFIG_SNMP_FRAMEWORK_MIB` the agent is an SNMP engine of :rfc:`3411` and
implements ``snmpEngineGroup``, the mandatory group of the SNMP-FRAMEWORK-MIB: ``snmpEngineID``,
``snmpEngineBoots``, ``snmpEngineTime`` and ``snmpEngineMaxMessageSize``. The engine is
re-initialized whenever :c:func:`snmp_agent_start` starts the agent.

The application sets the engine identifier with :c:func:`snmp_agent_set_engine_id` while the
agent is stopped. Without one, the agent derives an identifier that stays the same across resets
from :kconfig:option:`CONFIG_SNMP_ENTERPRISE_NUMBER` and the device identifier that
:c:func:`hwinfo_get_device_id` reports. When the application sets none and none can be derived,
:c:func:`snmp_agent_start` fails with ``-ENODATA``.

``snmpEngineBoots`` is kept in the storage, so it counts across resets only with a storage that
keeps its values. When it cannot be loaded or stored, it latches at its maximum, as :rfc:`3414`
requires. Unlike the description of the object in :rfc:`3411`, the count does not start afresh
when the identifier changes, so that it never decreases for any identifier.

Sample
******

The :zephyr:code-sample:`snmp-agent` sample registers objects of its own, sends a notification
when one of them changes and shows the net-snmp commands to talk to the agent.

API Reference
*************

.. doxygengroup:: snmp
