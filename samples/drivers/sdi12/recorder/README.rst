.. zephyr:code-sample:: sdi12-recorder
   :name: SDI-12 recorder
   :relevant-api: sdi12_interface

   Scan an SDI-12 bus and read a measurement from every sensor found.

Overview
********

This sample drives an SDI-12 bus as the data recorder. It scans the 62
addresses of the specification once, then reads the identification and one
measurement from every sensor that answered.

Requirements
************

A board with a UART that reaches 1200 baud with seven data bits and even
parity, wired to the bus through a level translator as described in
:ref:`sdi12_api`, and at least one SDI-12 sensor powered from the bus.

The devicetree needs an ``sdi12`` alias pointing at a node with the
``zephyr,sdi12-uart`` compatible. The overlay under :file:`boards` wires the
bus to the WisBlock IO slot of a RAK3312, where IO5 and IO6 carry the receive
and transmit lines and IO4 switches the translator between them.

Building and Running
********************

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/sdi12/recorder
   :board: rak3312/esp32s3/procpu
   :goals: build flash
   :compact:

Sample Output
=============

.. code-block:: console

    [00:00:00.712,000] <inf> main: Number of sensors found on bus: 1
    [00:00:00.845,000] <inf> main: sensor '0': SDI-12 v1.4, vendor RAKWIREL, model SDI12TH,
    version 100
    [00:00:02.093,000] <inf> main: sensor '0': value 0: 21.400000
    [00:00:02.093,000] <inf> main: sensor '0': value 1: 43.100000
