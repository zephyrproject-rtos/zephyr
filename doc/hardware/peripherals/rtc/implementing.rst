.. _rtc_implementing:

Implementing RTC Drivers
########################

Operations
**********

.. zephyr:interface-ops:: rtc

Devicetree bindings
*******************

RTC bindings must include the ``rtc-device.yaml`` binding, which
includes the ``base.yaml`` binding and the required ``alarms-count``
property.

.. code-block:: yaml

   include: rtc-device.yaml

Device driver design
********************

Driver init
===========

RTCs are never powered off by the system. On init, drivers should
expect the RTC is either:

* Powered, configured, and running.
* Powered, unconfigured, and stopped.

On init, drivers shall ensure the RTC is configured correctly, while
preserving the time, alarms, and running status.

Time is set by calling :c:func:`rtc_set_time`, at which point the
RTC will start running. Alarms pending status is cleared by
:c:func:`rtc_alarm_is_pending` or by an alarm callback resulting
from :c:func:`rtc_alarm_set_callback`.

GPIO routed interrupts
======================

RTCs with connected interrupt output pins shall configure and enable
them on init. The host may enable and disable interrupts for its
GPIOs, but RTC interrupt output pins must remain enabled.

This ensures consistent behavior between internally and externally
connected RTCs, and allows for system wakeup through GPIO on any
enabled RTC event like alarms or update.

.. note::

   RTCs with unconnected interrupt output pins are not allowed to
   periodically poll the RTC to emulate it being connected.
   :c:func:`rtc_alarm_set_callback` and
   :c:func:`rtc_update_set_callback` shall return ``-ENOTSUP`` in
   this case.

Clock output
============

If supported, the clock output configuration is defined in the
devicetree. The output is configured by the driver on init.

RTC device driver test suite
****************************

The test suite validates the behavior of the RTC device driver. It
is designed to be portable between boards. It uses the device tree
alias ``rtc`` to designate the RTC device to test.

This test suite tests the following:

* Setting and getting the time.
* RTC Time incrementing correctly.
* Alarms if supported by hardware, with and without callback enabled
* Calibration if supported by hardware.

The calibration test tests a range of values which are printed to the
console to be manually compared. The user must review the set and
gotten values to ensure they are valid.

By default, only the mandatory setting and getting of time is enabled
for testing. To test the optional alarms, update event callback
and clock calibration, these must be enabled by selecting
:kconfig:option:`CONFIG_RTC_ALARM`, :kconfig:option:`CONFIG_RTC_UPDATE`
and :kconfig:option:`CONFIG_RTC_CALIBRATION`.

The following examples build the test suite for the ``native_sim``
board. To build the test suite for a different board, replace the
``native_sim`` board with your board.

To build the test application with the default configuration, testing
only the mandatory features, the following command can be used for
reference:

.. zephyr-app-commands::
   :tool: west
   :host-os: unix
   :board: native_sim
   :zephyr-app: tests/drivers/rtc/rtc_api
   :goals: build

To build the test with additional RTC features enabled, use menuconfig
to enable the additional features by updating the configuration. The
following command can be used for reference:

.. zephyr-app-commands::
   :tool: west
   :host-os: unix
   :board: native_sim
   :zephyr-app: tests/drivers/rtc/rtc_api
   :goals: menuconfig

Then build the test application using the following command:

.. zephyr-app-commands::
   :tool: west
   :host-os: unix
   :board: native_sim
   :zephyr-app: tests/drivers/rtc/rtc_api
   :maybe-skip-config:
   :goals: build

To run the test suite, flash and run the application on your board, the output will
be printed to the console.

.. note::

    The tests take up to 30 seconds each if they are testing real hardware.
