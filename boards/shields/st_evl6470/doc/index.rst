.. _st_evl6470_shield:

ST EVL6470 dSPIN Evaluation Board
#################################

Overview
********

The ST `EVL6470`_ is an evaluation board for the `L6470`_ dSPIN, a fully integrated
microstepping motor driver with a built-in motion engine, controlled over SPI. The board drives
one bipolar stepper motor from an 8 V to 45 V supply, at up to 3 A r.m.s., and plugs into
the Arduino Uno R3 connector of an STM32 Nucleo board.

The L6470 is exposed through two devices:

- ``st,l6470-stepper-driver``: enable, disable and micro-step resolution, plus stall and fault
  events (see :ref:`stepper_api`).
- ``st,l6470-stepper-ctrl``: positioning, speed and ramp, executed by the L6470 motion engine.

Pin Assignments
***************

+-----------------------+-----------------+----------------------------------------+
| Arduino header pin    | EVL6470 signal  | Notes                                  |
+=======================+=================+========================================+
| D3                    | STBY\\RESET     | Active low reset input                 |
+-----------------------+-----------------+----------------------------------------+
| D5                    | STCK            | Step clock input, not used             |
+-----------------------+-----------------+----------------------------------------+
| D8                    | CS1             | SPI chip select, default (R16 mounted) |
+-----------------------+-----------------+----------------------------------------+
| D9                    | CS2             | Alternative chip select (R17)          |
+-----------------------+-----------------+----------------------------------------+
| D10                   | CS3             | Alternative chip select (R18)          |
+-----------------------+-----------------+----------------------------------------+
| D11                   | SDI             | SPI MOSI                               |
+-----------------------+-----------------+----------------------------------------+
| D12                   | SDO             | SPI MISO                               |
+-----------------------+-----------------+----------------------------------------+
| D13                   | CK              | SPI clock                              |
+-----------------------+-----------------+----------------------------------------+
| A4                    | FLAG            | Open drain alarm output, pulled up     |
+-----------------------+-----------------+----------------------------------------+
| A5                    | BUSY\\SYNC      | Open drain busy output, pulled up      |
+-----------------------+-----------------+----------------------------------------+

Requirements
************

The shield can be used with any board that defines the ``arduino_header`` and ``arduino_spi``
node labels (see :ref:`shields` for more details). The motor supply must be connected to the
board's power connector; the logic is supplied by the Nucleo board.

The overlay keeps the L6470 reset values for the phase voltages (``kval-*``), the back-EMF
compensation and the overcurrent and stall thresholds. These depend on the motor and its
supply: set them in an application overlay before running a motor at speed. For example:

.. code-block:: devicetree

   &l6470_st_evl6470 {
           kval-run = <0x40>;
           kval-acc = <0x40>;
           kval-dec = <0x40>;
           ocd-th = <0x0f>;
   };

Programming
***********

The :zephyr:code-sample:`stepper` sample steps through the stepper modes each time the
user button is pressed:

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/stepper/generic/
   :board: nucleo_g431rb
   :shield: st_evl6470
   :goals: build flash

References
**********

.. target-notes::

.. _EVL6470:
   https://www.st.com/en/evaluation-tools/evl6470.html

.. _L6470:
   https://www.st.com/en/motor-drivers/l6470.html
