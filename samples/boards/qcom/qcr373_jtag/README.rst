.. SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
.. SPDX-License-Identifier: Apache-2.0

.. zephyr:code-sample:: qcr373-jtag
   :name: QCR373 JTAG

   Debug the QCR373 AP over JTAG on GPIO0–3.

The board overlay selects the JTAG pins. With ``use-efuse-jtag`` set, the
sample reads ``jtag_cfg`` and switches any pins still assigned to the
boot JTAG group to GPIO inputs before applying the selected pin configuration.
On boards with JTAG disabled at boot, omit the property to apply the
selected pins directly.

Connect the adapter
*******************

Connect the adapter and board to a common ground. For four-wire JTAG, use
the following connections.

.. list-table::
   :header-rows: 1

   * - Board pin
     - JTAG
   * - GPIO0
     - TMS
   * - GPIO1
     - TCK
   * - GPIO2
     - TDO
   * - GPIO3
     - TDI

Build and flash
***************

Run these commands from the Zephyr checkout. Replace ``/dev/ttyACM0`` with
your board's serial device.

.. code-block:: console

   west build -b qcr373_evk/qcr373/ap samples/boards/qcom/qcr373_jtag -d build/qcr373_jtag
   west flash -d build/qcr373_jtag --dev-id /dev/ttyACM0

Reset the board and wait for ``JTAG pin configuration: PASS`` on the UART
at 115200 baud.

Start OpenOCD and GDB
*********************

With a Nuclei FTDI adapter, run the command for your host from
``modules/hal/qualcomm/tools/qcr373_tools/openocd``.

On Linux, run the bundled launcher.

.. code-block:: bash

   ./bin/openocd -f interface/nuclei_ftdi.cfg -f target/qcr373.cfg

On Windows, run the bundled executable.

.. code-block:: powershell

   .\bin\openocd.exe -f .\interface\nuclei_ftdi.cfg -f .\target\qcr373.cfg

For a CH347 adapter, use ``interface/ch347.cfg``. To select a specific adapter
by USB serial number, insert ``-c "adapter serial SERIAL"`` before loading
the target configuration.

Once OpenOCD is listening on port 3333, open
``build/qcr373_jtag/zephyr/zephyr.elf`` in the Zephyr SDK's RISC-V GDB from
the Zephyr checkout. Run ``target remote localhost:3333`` and then
``info registers pc`` to verify that GDB can read the AP's program counter.

Two-wire cJTAG
**************

Use a Nuclei FTDI adapter that supports NScan1. Connect TMSC to GPIO0,
TCKC to GPIO1, and share ground. Leave GPIO2 and GPIO3 disconnected.

Stop OpenOCD before switching modes. In the Nuclei FTDI command above, insert
``-c "set NUCLEI_NSCAN1 1"`` before the first ``-f``. Connect GDB as above.
When switching back to four-wire JTAG, reset the board and wait for ``PASS``
before starting OpenOCD.
