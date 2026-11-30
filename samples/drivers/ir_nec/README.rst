.. SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
.. SPDX-License-Identifier: Apache-2.0

.. zephyr:code-sample:: ir_nec
   :name: QCR373 NEC infrared transceiver

   Transmit and receive NEC infrared frames on the QCR373 EVK.

Overview
********

The sample prints complete 32-bit NEC frames received through the Zephyr Input
subsystem. It also sends the frame ``0xe916ff00`` every second.

Wiring
******

The overlay selects GPIO 7 for RX and GPIO 6 for TX. Verify that these pads are
available on your EVK revision. Connect the active low output of a 38 kHz
demodulating IR receiver to GPIO 7. Match the receiver output voltage to the
EVK I/O voltage and connect the grounds.

Connect GPIO 6 to the input of an IR LED driver circuit with suitable current
limiting. If the circuit turns the LED on for a low input, set ``tx-invert``
in the overlay. For a receive only setup, remove ``tx-enabled`` and the TX
pinctrl group from the sample overlay.

Build and run
*************

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/ir_nec
   :board: qcr373_evk/qcr373/ap
   :goals: build flash
   :flash-args: --dev-id /dev/ttyACM0
   :compact:

Use the EVK serial console at 115200 baud. After reset it prints
``NEC receiver ready``. Point a known NEC remote at the receiver and check
that the console prints ``NEC RX`` followed by the scan code. Only complete
frames are reported. The driver passes the hardware word through unchanged
and does not validate the address and command bytes or interpret repeat frames.

``NEC TX: 0xe916ff00`` indicates that the peripheral reported end of
transmission. Point the LED at the receiver connected to GPIO 7. The sample
prints ``NEC loopback OK`` when it receives the matching frame during
transmission or within 150 ms after transmission completes. The receive line
may appear before the transmit line. Use a logic analyzer on GPIO 6 to check
the carrier and on GPIO 7 to check the demodulated signal.
