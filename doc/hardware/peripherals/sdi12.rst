.. _sdi12_api:

SDI-12 Bus
##########

Overview
********

SDI-12 is a single-controller multidrop serial bus for environmental sensors,
specified in the `SDI-12 Specification`_. One cable carries ground, a 12 volt
supply and a single bidirectional data line shared by up to 62 sensors. The
standard names the controller a *data recorder* and the peripherals *sensors*.

Every section this page and the implementation refer to is a section of version
1.4 of the specification, dated 2023-02-20.

Characters travel at 1200 baud with seven data bits, even parity and one stop
bit. The data line uses negative logic: a mark is between -0.5 and 1.0 volts
and a space between 3.5 and 5.5 volts, so a 5 volt bus sits idle at ground.
A transmitter drives the line through a source resistance of 1000 to 2000 ohms
and presents 160 to 360 kiloohms to ground when it is off, which lets any node
pull the line down without contention damage.

The recorder wakes every sensor on the bus with a *break*, continuous spacing
for at least 12 milliseconds, and then addresses one of them. Each command ends
with ``!`` and each response with ``<CR><LF>``. A measurement is taken in two
steps: the recorder asks the sensor to start one, the sensor answers with the
time it needs and the number of values it will produce, and the recorder
collects the values afterwards. Only the addressed sensor transmits, so the
protocol needs no arbitration.

In Zephyr the bus is split into two layers.

* The transport driver carries characters between the subsystem and the data
  line and owns the line timing of section 7.0 of the specification. It knows
  nothing of addresses or commands. A driver using the Zephyr :ref:`uart_api`
  interface is provided.
* The subsystem composes commands, addresses sensors, checks the CRC and
  applies the break and retry rules. Both roles are implemented: the data
  recorder that issues the commands, and the sensor that answers them.

A sensor is woken by the break the recorder sends, so the sensor role needs a
transport that reports a break. The UART transport reports one when the UART
driver raises :c:enumerator:`UART_BREAK` from :c:func:`uart_err_check`, which
not every driver does.

The SDI-12 API is considered experimental.

Wiring
******

SDI-12 cannot be reached from a UART peripheral alone. The bus runs at 5 volts
with negative logic and the data line is shared, so a translator between the
controller and the line has to

* invert the signal in both directions, or have the controller invert it
  instead where its UART offers signal inversion,
* present the source and off-state resistances of section 3.1.2,
* limit the slew rate to 1.5 volts per microsecond or less, and
* be switched between transmitting and receiving, usually by one GPIO wired to
  the output enable of a tri-state buffer.

A translator that drives the line through a buffer also feeds the controller
its own transmission back, so a transport driver discards what it receives
while it transmits.

Configuration Options
*********************

Related configuration options:

* :kconfig:option:`CONFIG_SDI12`
* :kconfig:option:`CONFIG_SDI12_RECORDER`
* :kconfig:option:`CONFIG_SDI12_SENSOR`
* :kconfig:option:`CONFIG_SDI12_UART`

SDI-12 UART Driver
******************

The ``zephyr,sdi12-uart`` driver carries the bus over a UART peripheral. The
node is a child of the UART, which the driver configures for the byte frame
format of the specification, so the parent node needs no ``current-speed``,
``data-bits`` or ``parity`` property.

The break is transmitted as one all-zero character at a lower bit rate, chosen
with the ``break-baud`` property. Every bit of such a character but its stop
bit is spacing, in both byte frame formats, because the even parity of an
all-zero character is itself zero. The default of 600 baud therefore holds the
line spacing for 15 milliseconds.

The driver needs a UART that reaches 1200 baud with seven data bits and even
parity, that accepts ``break-baud``, and that supports the interrupt driven
API and runtime reconfiguration.

API Reference
*************

.. doxygengroup:: sdi12_interface
.. doxygengroup:: sdi12_recorder
.. doxygengroup:: sdi12_sensor

SDI-12 transport driver
=======================

.. doxygengroup:: sdi12_transport_interface

.. _SDI-12 Specification:
   https://sdi-12.org/specification
