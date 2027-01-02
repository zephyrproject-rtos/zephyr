.. _bluetooth_classic_att_br_tests:

Bluetooth Classic ATT Bearer Tests
##################################

Overview
********

This test suite uses ``bumble`` for testing GATT over BR/EDR between a host PC (running
:ref:`Twister <twister_script>`) and a device under test (DUT) running Zephyr. The DUT is the
Bluetooth shell built with :kconfig:option:`CONFIG_BT_ATT_BR` and two test services, driven through
its ``br`` and ``gatt`` commands. ``bumble`` has no GATT client or server on BR/EDR, so the test
exchanges raw ATT PDUs with the DUT over an L2CAP channel on the ATT PSM.

The suite covers:

* an SDP record for each primary service, with the handle range of the ATT discovery, and the
  records following service registration and unregistration, also when an SDP session was open,
  with the handles of unchanged services kept when the records are rebuilt,
* a service beyond :kconfig:option:`CONFIG_BT_ATT_BR_SDP_RECORDS` reported and without a record,
  while the others keep theirs,
* the ATT MTU negotiated by L2CAP, read, write, insufficient authentication, the rejection of
  Exchange MTU, and the DUT server ignoring Signed Write,
* notifications, closing the ATT bearer without closing the ACL connection, and the CCC value of
  a bonded peer kept for the next bearer,
* the DUT client connecting the bearer, discovering services, rejecting Exchange MTU and a
  second bearer, and disconnecting the bearer,
* a bearer that the peer refuses, reported as failed and requested again.

Prerequisites
*************

The test suite has the following prerequisites:

* The ``bumble`` library installed on the host PC.
* A Bluetooth Classic controller on the PC side for ``bumble``. Refer to getting started of
  `bumble`_ for details.

The HCI transport for ``bumble`` can be configured as follows:

* A specific configuration context can be provided along with the ``usb_hci`` fixture separated
  by a ``:`` (e.g. specify fixture ``usb_hci:usb:0`` to use ``usb:0`` as the `hci transport`_ for
  ``bumble``).
* The configuration context can be overridden with the ``--hci-transport`` test suite argument
  (e.g. run ``twister`` with the ``--pytest-args=--hci-transport=usb:0`` argument to use
  ``usb:0`` as the HCI transport for ``bumble``).

Building and Running
********************

Running on ``native_sim``
=========================

The DUT runs on ``native_sim`` against a second Bluetooth controller through the HCI User
Channel driver, so two controllers are needed: one for the DUT and one for ``bumble``. The
DUT controller has to be released by the operating system's Bluetooth stack first, and the
suite has to be run with the privileges the HCI User Channel requires.

If the DUT controller is ``hci1`` and the controller for ``bumble`` is the USB device
``7392:F611``, the test suite can be launched using Twister:

.. code-block:: shell

   west twister -p native_sim -T tests/bluetooth/classic/att_br -O att_br \
       -X usb_hci -X usb_hci:usb:7392:F611 -- --bt-dev=hci1

.. _bumble:
   https://google.github.io/bumble/getting_started.html

.. _hci transport:
   https://google.github.io/bumble/transports/index.html
