.. _sensor:

.. zephyr:subsys:: sensor
   :name: Sensors
   :kconfig: CONFIG_SENSOR
   :relevant-api: sensor_interface
   :device-api: sensor

   The sensor driver API provides functionality to uniformly read, configure,
   and setup event handling for devices that take real world measurements in
   meaningful units.

The sensor driver API provides functionality to uniformly read, configure,
and setup event handling for devices that take real world measurements in
meaningful units.

Sensors range from very simple temperature-reading devices that must be polled
with a fixed scale to complex devices taking in readings from multitudes of
sensors and themselves producing new inferred sensor data such as step counts,
presence detection, orientation, and more.

Supporting this wide breadth of devices is a demanding task and the sensor API
attempts to provide a uniform interface to them.


.. _sensor-using:

Using Sensors
*************

Using sensors from an application there are some APIs and terms that are helpful
to understand. Sensors in Zephyr are composed of :ref:`sensor-channel`,
:ref:`sensor-attribute`, and :ref:`sensor-trigger`. Attributes and triggers may
be device or channel specific.

.. note::
   Getting samples from sensors using the sensor API today can be done in one of
   two ways. A stable and long-lived API :ref:`sensor-fetch-and-get`, or a newer
   but rapidly stabilizing API :ref:`sensor-read-and-decode`. It's expected that
   in the near future :ref:`sensor-fetch-and-get` will be deprecated in favor of
   :ref:`sensor-read-and-decode`. Triggers are handled entirely differently for
   :ref:`sensor-fetch-and-get` or :ref:`sensor-read-and-decode` and the
   differences are noted in each of those sections.

.. toctree::
   :maxdepth: 1

   attributes.rst
   channels.rst
   triggers.rst
   power_management.rst
   device_tree.rst
   fetch_and_get.rst
   read_and_decode.rst


Configuration Options
*********************

.. zephyr:kconfig-options::

   CONFIG_SENSOR_ASYNC_API
      Adds the :ref:`sensor-read-and-decode` API.

   CONFIG_SENSOR_SHELL

.. _sensor-api-reference:

API Reference
***************

.. doxygengroup:: sensor_interface
.. doxygengroup:: sensor_emulator_backend
