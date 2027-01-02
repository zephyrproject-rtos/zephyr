.. zephyr:board:: nuclei_ddr200t

Overview
********

The Nuclei DDR200T is an FPGA development board developed by Nuclei System
Technology, equipped with the Xilinx XC7A200T-2 FPGA, and can enable the
operation of the E203 MCU.

Hardware
********

The Nuclei DDR200T board provides:

- Nuclei E203 RISC-V core
- 64KB ITCM and 64KB DTCM
- 4MB NOR Flash
- Hummingbird Debugger

Supported Features
******************

The following features are currently supported:

- UART console
- GPIO
- Pin control

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

Building
========

Flashing the Nuclei DDR200T requires the GDB and OpenOCD tools.
The OpenOCD must be the official version provided by Nuclei,
used together with the Nuclei-provided configuration file,
for flashing to work properly.
The Nuclei-provided OpenOCD version can be obtained from the
following page:
https://www.nucleisys.com/download.php

Since the OpenOCD version is not integrated into the Zephyr SDK,
the ``west build`` command needs to add variables to configure the
corresponding paths.

**-DNUCLEI_OPENOCD**
Path to the Nuclei-provided OpenOCD executable.
Tells the build system which openocd binary to run,
since the Zephyr SDK's version doesn't support the DDR200T.

Navigate to the workspace directory and run the following command:

.. code-block:: shell

   west build -b nuclei_ddr200t zephyr/samples/hello_world/     \
   -DNUCLEI_OPENOCD=/path/to/nuclei_tool/openocd/bin/openocd

Flashing
========

Simply run the following command:

.. code-block:: shell

   west flash

You should see the following output in the UART terminal:

.. code-block:: console

   *** Booting Zephyr OS build 16a20b24403c ***
   Hello World! nuclei_ddr200t/nuclei_e203

Debugging
=========

Simply run the following command:

.. code-block:: shell

   west debug

You will then enter the GDB debugging interface directly.
