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

Run ``west update hal_qualcomm`` to fetch the QConn tools. The build uses QConn Secure v1.3.9
from this module to produce ``build/zephyr/zephyr.flash.bin``, including the Boot ROM header.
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

The runner uses QConn Flash v2.0.7 from ``hal_qualcomm`` to program the board through its
serial port:

.. code-block:: console

   west flash --dev-id /dev/ttyUSB0

The runner writes the complete image at offset ``0x0`` of serial flash. If the build did not locate
QConn Flash, use ``west flash --qconn-flash <executable> --dev-id <port>``. Reset the board to run
the application.

ADC
***

The evaluation kit exposes the following ADC inputs.

.. list-table::
   :header-rows: 1

   * - Converter
     - Channel 1
     - Channel 2
     - Channel 3
     - Channel 13
   * - ADC0
     - GPIO13
     - GPIO16
     - GPIO18
     - VBAT
   * - ADC1
     - GPIO15
     - GPIO17
     - GPIO28
     -

Use a common ground and apply an input between 0 V and 1.8 V to the selected GPIO.
A floating input can give arbitrary readings. The samples report the voltage
before the internal VBAT divider by applying ``ADC_GAIN_1_2``.

The :zephyr:code-sample:`adc_dt`, :zephyr:code-sample:`adc_sequence`, and
:zephyr:code-sample:`adc_stream` samples use ADC0 at 16 bits. Zephyr loads
the EVK configuration from each sample's ``boards`` directory. Build the
samples from the Zephyr directory.

.. code-block:: console

   west build -b qcr373_evk/qcr373/ap samples/drivers/adc/adc_dt -d build/adc_dt
   west build -b qcr373_evk/qcr373/ap samples/drivers/adc/adc_sequence -d build/adc_sequence
   west build -b qcr373_evk/qcr373/ap samples/drivers/adc/adc_stream -d build/adc_stream

To sample both converters with ``adc_dt``, append the board's ``adc_all.overlay``.

.. code-block:: console

   west build -b qcr373_evk/qcr373/ap samples/drivers/adc/adc_dt -d build/adc_dt_all -- \
     -DEXTRA_DTC_OVERLAY_FILE="$PWD/boards/qcom/qcr373_evk/adc_all.overlay"

Pass the matching build directory to ``west flash -d``.

The ``adc_dt`` sample reads all entries in ``io-channels``, which can reference
both converters. The ``adc_sequence`` sample reads the channel child nodes of
the converter selected by the sample's ``adc0`` alias. The ``adc_stream`` sample uses
that same alias and expects every entry in ``io-channels`` to refer to the
selected converter.

The driver supports single-ended and differential external inputs at 12, 14
or 16 bits. The voltage conversion uses a nominal 1.8 V full-scale input.
The stream sample prints volts and indexes channels in ``io-channels`` order.
For the FIFO triggers, the driver buffers four scans by default and schedules
each scan 50 ms after the previous one completes.

JTAG
****

The :zephyr:code-sample:`qcr373-jtag` sample routes JTAG to GPIO0–3 and verifies
debug access to the AP core through OpenOCD.
