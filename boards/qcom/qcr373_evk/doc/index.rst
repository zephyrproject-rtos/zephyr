.. SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
.. SPDX-License-Identifier: Apache-2.0

.. zephyr:board:: qcr373_evk

Overview
********

The QCR373 Evaluation Kit supports running Zephyr on the RISC-V application processor.
The default console is UART0 at 115200 baud.

Supported Features
==================

.. zephyr:board-supported-hw::

Building and Flashing
*********************

Build the :zephyr:code-sample:`hello_world` sample with the application processor target.

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: qcr373_evk/qcr373/ap
   :goals: build

With QConn Secure v1.3.9 installed under ``tools/QConn_Secure/v1.3.9`` in the Zephyr checkout or
west workspace, the build produces ``build/zephyr/zephyr.flash.bin``, including the Boot ROM header.
To use a different installation, configure the build with
``-DQCR373_QCONN_SECURE=<executable>``. Without QConn Secure, the build produces only the raw
application binary.

The application XIP region is defined by the board's ``app_xip`` devicetree node. Its default size
is 8 MiB minus the 4 KiB boot header region. For a board with a different flash size, override this
node's ``reg`` in a devicetree overlay. For example, for a board with 4 MiB of flash:

.. code-block:: devicetree

   &app_xip {
           reg = <0xb0000000 0x003ff000>;
   };

Install QConn Flash v2.0.7 under ``tools/QConn_Flash/v2.0.7_qcr373`` in the Zephyr checkout
or west workspace. Keep its ``chips`` and ``utils`` directories beside the executable. Program
the board through its serial port:

.. code-block:: console

   west flash --dev-id /dev/ttyUSB0

The runner writes the complete image at offset ``0x0`` of serial flash. If the build did not locate
QConn Flash, use ``west flash --qconn-flash <executable> --dev-id <port>``. Reset the board to run
the application.
