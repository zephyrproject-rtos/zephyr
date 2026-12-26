.. zephyr:code-sample:: snmp-agent
   :name: SNMP agent
   :relevant-api: snmp

   Answer SNMPv1 and SNMPv2c requests and send notifications.

Overview
********

This sample runs the :ref:`SNMP agent <snmp_interface>` with the MIB-2 system and snmp
groups, the SNMP-MPD-MIB, the SNMP-FRAMEWORK-MIB and two objects of its own: ``sampleUpTime``,
the seconds since boot, and ``sampleLevel``, a writable integer between 0 and 100. Changing
``sampleLevel`` with a SET request sends the ``sampleLevelChanged`` notification, carrying the
new value of ``sampleLevel``, to the configured receiver. The sample also lists itself in
``sysORTable`` and sets ``sysObjectID`` to its own subtree.

The sample's objects live below its product identifier ``1.3.6.1.4.1.32473.1``, in the subtree
of the enterprise number 32473, which :rfc:`5612` reserves for documentation and the sample sets
in :kconfig:option:`CONFIG_SNMP_ENTERPRISE_NUMBER`. An application places its objects under the
enterprise number IANA assigned to its vendor.

Requirements
************

- :ref:`networking_with_host`, which gives the host the address ``192.0.2.2`` and the sample
  ``192.0.2.1``
- The `Net-SNMP <http://www.net-snmp.org/>`_ command line tools on the host

The examples use names from the standard MIBs; Net-SNMP must have those MIBs enabled to
display and accept the names.

Building and Running
********************

Build and run the sample for :zephyr:board:`qemu_x86` or :zephyr:board:`native_sim` with the
host networking set up:

.. zephyr-app-commands::
   :zephyr-app: samples/net/snmp_agent
   :board: qemu_x86
   :goals: run
   :compact:

Walk the agent from the host. The subtree is given because ``snmpwalk`` walks ``mib-2`` by
default, which the sample's objects are not part of:

.. code-block:: console

   snmpwalk -v2c -c public 192.0.2.1 1.3.6.1

The output lists the system group, the snmp group, the sample's objects, ``snmpSetSerialNo``,
the objects of the SNMP-FRAMEWORK-MIB and the counters of the SNMP-MPD-MIB, in the order of
their identifiers:

.. code-block:: console

   SNMPv2-MIB::sysDescr.0 = STRING: Zephyr 4.5.99 qemu_x86
   SNMPv2-MIB::sysObjectID.0 = OID: SNMPv2-SMI::enterprises.32473.1
   DISMAN-EVENT-MIB::sysUpTimeInstance = Timeticks: (1234) 0:00:12.34
   SNMPv2-MIB::sysContact.0 = STRING: admin@example.com
   SNMPv2-MIB::sysName.0 = STRING: zephyr
   ...
   SNMPv2-MIB::snmpInPkts.0 = Counter32: 3
   ...
   SNMPv2-SMI::enterprises.32473.1.1.1.0 = Counter32: 12
   SNMPv2-SMI::enterprises.32473.1.1.2.0 = INTEGER: 50
   SNMPv2-MIB::snmpSetSerialNo.0 = INTEGER: 1278335803
   SNMP-FRAMEWORK-MIB::snmpEngineID.0 = Hex-STRING: 80 00 7E D9 04 73 6E 6D 70 2D 61 67 65 6E 74 2D
   73 61 6D 70 6C 65
   SNMP-FRAMEWORK-MIB::snmpEngineBoots.0 = INTEGER: 1
   SNMP-FRAMEWORK-MIB::snmpEngineTime.0 = INTEGER: 12 seconds
   SNMP-FRAMEWORK-MIB::snmpEngineMaxMessageSize.0 = INTEGER: 512
   SNMP-MPD-MIB::snmpUnknownSecurityModels.0 = Counter32: 0
   SNMP-MPD-MIB::snmpInvalidMsgs.0 = Counter32: 0
   SNMP-MPD-MIB::snmpUnknownPDUHandlers.0 = Counter32: 0

Change a value with the write community, and read it back:

.. code-block:: console

   $ snmpset -v2c -c private 192.0.2.1 1.3.6.1.4.1.32473.1.1.2.0 i 75
   SNMPv2-SMI::enterprises.32473.1.1.2.0 = INTEGER: 75
   $ snmpget -v2c -c public 192.0.2.1 1.3.6.1.4.1.32473.1.1.2.0
   SNMPv2-SMI::enterprises.32473.1.1.2.0 = INTEGER: 75
   $ snmpset -v2c -c private 192.0.2.1 SNMPv2-MIB::sysContact.0 s "ops@example.com"
   SNMPv2-MIB::sysContact.0 = STRING: "ops@example.com"
   $ snmpget -v2c -c public 192.0.2.1 SNMPv2-MIB::sysContact.0
   SNMPv2-MIB::sysContact.0 = STRING: "ops@example.com"

A value outside the range is refused with ``wrongValue``, and a SET with the read community
with ``authorizationError``. With ``-v1`` the same requests are refused with ``badValue`` and
``noSuchName``.

Notifications
=============

To receive notifications, start a receiver on the host and point the sample at it:

.. code-block:: console

   sudo snmptrapd -f -Lo --authCommunity="log public"

.. zephyr-app-commands::
   :zephyr-app: samples/net/snmp_agent
   :board: qemu_x86
   :gen-args: -DCONFIG_SAMPLE_SNMP_TRAP_RECEIVER=\"192.0.2.2\"
   :goals: run
   :compact:

The receiver logs a ``coldStart`` when the agent starts, an ``authenticationFailure`` for a
request with a wrong community, and ``enterprises.32473.1.0.1`` whenever ``sampleLevel`` is set,
with the new value as its binding:

.. code-block:: console

   DISMAN-EVENT-MIB::sysUpTimeInstance = Timeticks: (2345) 0:00:23.45
   SNMPv2-MIB::snmpTrapOID.0 = OID: SNMPv2-SMI::enterprises.32473.1.0.1
   SNMPv2-SMI::enterprises.32473.1.1.2.0 = INTEGER: 75

Set :kconfig:option:`CONFIG_SAMPLE_SNMP_TRAP_V1` to send SNMPv1 traps instead.

View-based access control
=========================

Build the sample with :file:`overlay-vacm.conf` to let a policy of view-based access control
decide what the communities may access:

.. zephyr-app-commands::
   :zephyr-app: samples/net/snmp_agent
   :board: qemu_x86
   :gen-args: -DEXTRA_CONF_FILE=overlay-vacm.conf
   :goals: run
   :compact:

The read community then sees the system group without ``sysContact`` and the sample's objects,
and the write community sees every object but may only set ``sampleLevel``. The notification
receiver still gets the standard notifications and those of the sample. The policy is in
:file:`src/main.c`.

A walk with the read community ends after the sample's objects:

.. code-block:: console

   snmpwalk -v2c -c public 192.0.2.1 1.3.6.1

.. code-block:: console

   SNMPv2-MIB::sysDescr.0 = STRING: Zephyr 4.5.99 qemu_x86
   SNMPv2-MIB::sysObjectID.0 = OID: SNMPv2-SMI::enterprises.32473.1
   DISMAN-EVENT-MIB::sysUpTimeInstance = Timeticks: (420) 0:00:04.20
   SNMPv2-MIB::sysName.0 = STRING: zephyr
   ...
   SNMPv2-SMI::enterprises.32473.1.1.1.0 = Counter32: 21
   SNMPv2-SMI::enterprises.32473.1.1.2.0 = INTEGER: 50
   SNMPv2-SMI::enterprises.32473.1.1.2.0 = No more variables left in this MIB View (It is past the end of the MIB tree)

An object outside the view does not exist for the read community, and the write community may
not change an object outside its write view:

.. code-block:: console

   $ snmpget -v2c -c public 192.0.2.1 SNMPv2-MIB::sysContact.0
   SNMPv2-MIB::sysContact.0 = No Such Object available on this agent at this OID
   $ snmpset -v2c -c private 192.0.2.1 SNMPv2-MIB::sysContact.0 s "ops@example.com"
   Error in packet.
   Reason: noAccess
   Failed object: SNMPv2-MIB::sysContact.0

With ``-v1`` both requests are answered with ``noSuchName``.

Configuration
*************

The community strings and the notification receiver are options of the sample, see
:file:`Kconfig` in the sample directory. The system group's strings come from
:kconfig:option:`CONFIG_SNMP_SYS_NAME`, :kconfig:option:`CONFIG_SNMP_SYS_CONTACT` and
:kconfig:option:`CONFIG_SNMP_SYS_LOCATION`; a manager can change them, and an application that
wants such changes to survive a reset registers its own :c:struct:`snmp_storage`.

The agent derives its engine identifier, ``snmpEngineID``, from the enterprise number and the
device identifier of the board's hwinfo driver. On a board without one, such as
:zephyr:board:`qemu_x86`, the sample assigns the text identifier ``snmp-agent-sample`` instead,
as shown above; a product gives every device an identifier of its own.
