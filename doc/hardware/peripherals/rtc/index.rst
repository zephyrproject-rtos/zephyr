.. _rtc_api:

.. zephyr:subsys:: rtc
   :name: Real-Time Clock (RTC)
   :kconfig: CONFIG_RTC
   :relevant-api: rtc_interface
   :device-api: rtc

   An RTC is a low power device which tracks time using broken-down time.

Overview
********

.. list-table:: **Glossary**
    :widths: 30 80
    :header-rows: 1

    * - Word
      - Definition
    * - Real-time clock
      - Low power device tracking time using broken-down time
    * - Real-time counter
      - Low power counter which can be used to track time
    * - RTC
      - Acronym for real-time clock

An RTC is a low power device which tracks time using broken-down time.
It should not be confused with low-power counters which sometimes share
the same name, acronym, or both.

RTCs are usually optimized for low energy consumption and are usually
kept running even when the system is in a low power state.

RTCs usually contain one or more alarms which can be configured to
trigger at a given time. These alarms are commonly used to wake up the
system from a low power state.

Configuration Options
*********************

.. zephyr:kconfig-options::

   CONFIG_RTC_ALARM
      Adds the alarm functions, such as :c:func:`rtc_alarm_set_time`.

   CONFIG_RTC_UPDATE

   CONFIG_RTC_CALIBRATION
      Adds :c:func:`rtc_set_calibration` and :c:func:`rtc_get_calibration`, which not all
      drivers implement: see the operations in :ref:`rtc_implementing`.

API Reference
*************

.. doxygengroup:: rtc_interface

.. doxygengroup:: rtc_fake

History of RTCs in Zephyr
*************************

RTCs have been supported before this API was created, using the
:ref:`counter_api` API. The unix timestamp was used to convert
between broken-down time and the unix timestamp within the RTC
drivers, which internally used the broken-down time representation.

The disadvantages of this approach were that hardware counters could
not be set to a specific count, requiring all RTCs to use device
specific APIs to set the time, converting from unix time to
broken-down time, unnecessarily in some cases, and some common
features missing, like input clock calibration and the update
callback.
