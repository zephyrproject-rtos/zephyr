.. zephyr:code-sample:: sdi12-sensor
   :name: SDI-12 sensor
   :relevant-api: sdi12_interface

   Answer the commands of an SDI-12 data recorder as a simulated sensor.

Overview
********

This sample answers an SDI-12 bus as a sensor at address ``0``. It reports a
measurement of two values that takes three seconds, derives the values from the
uptime, and sends a service request one second early so a recorder that waits
for one can be exercised.

Together with the :zephyr:code-sample:`sdi12-recorder` sample on a second board
it drives both roles of the bus against each other, which is how the
implementation can be exercised without a commercial sensor.

Requirements
************

The same wiring as the :zephyr:code-sample:`sdi12-recorder` sample, plus a UART
that reports a break through :c:func:`uart_err_check`. The sensor role cannot
be served without it, because a sensor is woken by the break the recorder sends.

Connect the data lines of the two boards together and tie their grounds. Both
sides drive the line through their own translator, so no further part is needed.

Building and Running
********************

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/sdi12/sensor
   :board: rak3312/esp32s3/procpu
   :goals: build flash
   :compact:

Sample Output
=============

.. code-block:: console

    [00:00:00.010,000] <inf> main: Sensor answering at address '0'
    [00:00:12.418,000] <inf> main: measurement started, 2 values in 3 s
    [00:00:14.420,000] <inf> main: service request sent
    [00:00:14.556,000] <inf> main: values collected
