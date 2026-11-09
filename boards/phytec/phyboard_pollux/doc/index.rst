.. zephyr:board:: phyboard_pollux

phyBOARD-Pollux i.MX8M Plus
###########################

Overview
********

The phyBOARD-Pollux is based upon the phyCORE-i.MX8M Plus SoM which is based on
the NXP i.MX8M Plus SoC. The SoC includes four Coretex-A53 cores, one
Coretex-M7 core for real time applications like Zephyr and one Cadence
Tensilica HiFi 4 audio DSP. Zephyr supports both the M7 core and the audio DSP.
The phyBOARD-Pollux can be used for various applications like SmartHome,
Industry 4.0, IoT etc. It features a lot of interfaces and computing capacity.
It can be used as a reference, to develop or in the final product too.


Board features:

- Memory:

   - RAM: 256MB - 8GB LPDDR4
   - EEPROM: 4kB - 32kB
   - eMMC: 4GB - 64GB (eMMC 5.1)
   - SPI NOR Flash: 4MB - 256MB
- Interfaces:

   - Ethernet: 2x 10/100/1000BASE-T (1x TSN Support)
   - USB: 2x 3.0 Host
   - Serial: 1x RS232 / RS485 Full Duplex / Half Duplex
   - CAN: 2x CAN FD
   - Digital I/O: via Expansion Connector
   - PCIe: 1x miniPCIe
   - MMX/SD/SDIO: microSD slot
   - Display: LVDS(1x4 or 1x8), MIPI DSI(1x4), HDMI
   - Audio: SAI
   - Camera: 2x MIPI CSI-2 (phyCAM-M)
   - Expansion Bus: I2C, SPI, SDIO, UART, USB
   - JTAG: via PEB-EVAL-01
- LEDs:

   - 1x Multicolor Status LED via I2C


.. image:: img/Phyboard_Pollux.jpg
   :width: 720px
   :align: center
   :height: 405px
   :alt: phyBOARD-Pollux

More information about the board can be found at the `PHYTEC website`_.

Supported Features
==================

.. zephyr:board-supported-hw::

.. note::
   It's recommended to disable peripherals used by the M7-Core or the audio DSP
   on the Linux host.

Connections and IOs
===================

The following components are tested and working correctly.

UART
----

+-----------------+----------+----------------------------+
| Board Name      | SoM Name | Usage                      |
+=================+==========+============================+
| Debug USB (A53) | UART1    | UART Debug Console via USB |
+-----------------+----------+----------------------------+
| Wo WiFi Module  | UART3    | UART to WiFi/BLE Module    |
+-----------------+----------+----------------------------+
| Debug USB (M7)  | UART4    | UART Debug Console via USB |
| / (Audio DSP)   |          |                            |
+-----------------+----------+----------------------------+

.. note::
  The WiFi/BLE Module connected to UART3 isn't working with Zephyr yet. UART3
  can also be used through pin 31(RX) and 33(TX) of connector X6.

GPIO
----

GPIO is fully functional.
GPIO usage can interfere with Linux if GPIO isn't disabled on Linux

The Pinout of the phyBOARD-Pollux can be found here:
`PHYTEC website`_

I2C
---

There are multiple on-device I2C devices already connected to
I2C buses.
Some of these devices should not be used by the M7-Core if
running the PHYTEC BSP on the A53-Core.

Here is an overview of the on-device I2C devices:

+-----------------+-----------------+--------------------+--------------------+
| I2C Device      | Address         | Usage              | Can be used by M7? |
+=================+=================+====================+====================+
| PMIC            | 0x25 on i2c1    | Power Management   | Should not be used |
+-----------------+-----------------+--------------------+--------------------+
| EEPROM          | 0x51 on i2c1    | EEPROM             | Should not be used |
| (Atmel 24C32)   |                 | (U-Boot config)    |                    |
+-----------------+-----------------+--------------------+--------------------+
| RTC (RV3028)    | 0x51 on i2c1    | Real Time Clock    | Should not be used |
+-----------------+-----------------+--------------------+--------------------+
| EEPROM          | 0x51 on i2c2    | EEPROM             | yes                |
| (Atmel 24C02)   |                 | (On carrier-board) |                    |
+-----------------+-----------------+--------------------+--------------------+
| PCA9553         | 0x62 on i2c2    | RGB LED            | yes                |
+-----------------+-----------------+--------------------+--------------------+

.. note::
  i2c1 is used by the A53-Core to communicate with the PMIC.
  Because the PMIC is a crucial part of the system, i2c1 should be
  used by the A53-Core only to avoid conflicts.


Programming and Debugging
*************************

The i.MX8MP does not have a separate flash for the M7-Core. Because of this
the A53-Core has to load the program for the M7-Core to the right memory
address, set the PC and start the processor.
This can be done using U-Boot or Linux via remoteproc.

Please note that remoteproc only supports the TCM memory region.

The M7 can use up to 3 different RAMs (currently, only two configurations are
supported: ITCM and DDR). These are the memory mapping for A53 and M7:

+---------+-----------------------+------------------------+-----------------------+-------+
| Region  | Cortex-A53            | Cortex-M7 (System Bus) | Cortex-M7 (Code Bus)  | Size  |
+=========+=======================+========================+=======================+=======+
| OCRAM   | 0x00900000-0x0098FFFF | 0x20200000-0x2028FFFF  | 0x00900000-0x0098FFFF | 576KB |
+---------+-----------------------+------------------------+-----------------------+-------+
| DTCM    | 0x00800000-0x0081FFFF | 0x20000000-0x2001FFFF  |                       | 128KB |
+---------+-----------------------+------------------------+-----------------------+-------+
| ITCM    | 0x007E0000-0x007FFFFF |                        | 0x00000000-0x0001FFFF | 128KB |
+---------+-----------------------+------------------------+-----------------------+-------+
| OCRAM_S | 0x00180000-0x00188FFF | 0x20180000-0x20188FFF  | 0x00180000-0x00188FFF | 36KB  |
+---------+-----------------------+------------------------+-----------------------+-------+
| DDR     | 0x80000000-0x803FFFFF | 0x80200000-0x803FFFFF  | 0x80000000-0x801FFFFF | 2MB   |
+---------+-----------------------+------------------------+-----------------------+-------+

For more information about memory mapping see the
`i.MX 8M Plus Applications Processor Reference Manual`_  (section 2.1 to 2.3)

At compilation time you have to choose which memory region will be used. This
configuration is done in the devicetree and the defconfig / the config of your
program.

**By default Zephyr will use the TCM memory region.** You can configure it
to use the DDR region. In the devicetree overwrite you can select both options.

.. code-block:: DTS

   chosen {
      /* TCM */
      zephyr,flash = &itcm;
      zephyr,sram = &dtcm;
   };


.. code-block:: DTS

   chosen {
      /* DDR */
      zephyr,flash = &ddr_code;
      zephyr,sram = &ddr_sys;
   };


And in the prj.conf the configuration to the **DDR** memory region:

.. code-block:: cfg

   CONFIG_SOC_SERIES_IMX8M_M7_CODE_DDR=y
   CONFIG_SOC_SERIES_IMX8M_M7_CODE_ITCM=n

Connecting to the Serial Console
================================

A serial console for both the application CPU and the Cortex M7 coprocessor are
available via the onboard dual USB-to-UART converter. If you use Linux, you
need to create a udev rule (as ``root``) to fix a permission issue when not
using root for connecting to the serial port.

.. code-block:: console

   # echo 'ATTR{idProduct}=="0a70", ATTR{idVendor}=="10c4", MODE="0666", GROUP="plugdev"' > /etc/udev/rules.d/50-usb-uart.rules

Reload the rules and replug the device.

.. code-block:: console

   $ sudo udevadm control --reload-rules

Finally, unplug and plug the board again for the rules to take effect.

Connect to the console via your favorite terminal program. For example:

.. code-block:: console

   $ minicom -D /dev/ttyUSB1 -b 115200

Flashing and Debugging via JTAG
===============================

The phyBOARD-Pollux can be debugged using a JTAG or SWD debug adapter. A Segger
JLink can be connected to the compatible JTAG connector on Phytec's
``PEB-EVAL-01`` shield.

.. figure:: img/PEB-EVAL-01.jpg
   :alt: PEB-EVAL-01
   :width: 350

   PEB-EVAL-01

Here is an example for the :zephyr:code-sample:`hello_world` application:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: phyboard_pollux/mimx8ml8/m7
   :goals: flash

The console should now show the output of the application:

.. code-block:: console

   *** Booting Zephyr OS build v3.7.0 ***
   Hello World! phyboard_pollux/mimx8ml8/m7

Starting a debug session is similar to flashing:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: phyboard_pollux/mimx8ml8/m7
   :goals: debug

Starting and using the M7-Core from U-Boot and Linux
====================================================

Loading binaries and starting the M7-Core is supported from Linux via remoteproc
or from U-boot by directly copying the firmware binary. Please check the
`phyCORE-i.MX 8M Plus BSP Manual`_ for more information.

Usually M7-Core applications need to communicate to the Linux host.
Typically OpenAMP / RPMsg is used for that.
You can find more Information about how to use OpenAMP with the PHYTEC BSP here:
`Coprocessor Documentation`_

Audio DSP
=========

The ``phyboard_pollux/mimx8ml8/adsp`` target runs on the HiFi 4 audio DSP. It is
used by `Sound Open Firmware`_, which builds Zephyr as part of its firmware
image. The firmware is loaded and started by the Linux SOF driver. The board
devicetree enables only the debug console on UART4, so the M7-Core and the audio
DSP cannot use their console at the same time. SAI2 is routed to the expansion
connector. The board devicetree describes its pins but keeps it disabled, and
the application enables it, for example by a devicetree overlay in Sound Open
Firmware, depending on the audio hardware attached. The clocks of the audio
interfaces are configured by Linux.

Other applications can be built for the audio DSP as well, for example the
:zephyr:code-sample:`hello_world` sample:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: phyboard_pollux/mimx8ml8/adsp
   :goals: build

Linux loads and starts ``zephyr/zephyr.elf`` from the build directory with
the ``imx_dsp_rproc`` remoteproc driver. This needs the ``dsp`` node of the
Linux devicetree enabled with its default ``fsl,imx8mp-hifi4`` compatible and
the DSP reserved memory (``dsp_reserved``) as its memory region, instead of the
Sound Open Firmware setup. The driver's ``no_mailboxes`` parameter is needed,
as the samples do not answer its ready message:

.. code-block:: console

   # modprobe imx_dsp_rproc no_mailboxes=1
   # cp zephyr.elf /lib/firmware/
   # echo zephyr.elf > /sys/class/remoteproc/remoteprocN/firmware
   # echo start > /sys/class/remoteproc/remoteprocN/state

``remoteprocN`` is the instance whose ``name`` is the DSP. The console on
UART4 then shows:

.. code-block:: console

   Hello World! phyboard_pollux/mimx8ml8/adsp

References
==========

- `i.MX 8M Plus Applications Processor Reference Manual`_
- `phyCORE-i.MX 8M Plus BSP Manual`_

.. _PHYTEC website:
   https://www.phytec.de/produkte/single-board-computer/phyboard-pollux/

.. _i.MX 8M Plus Applications Processor Reference Manual:
   https://www.nxp.com/webapp/Download?colCode=IMX8MPRM

.. _JLink Software:
   https://www.segger.com/downloads/jlink/

.. _Sound Open Firmware:
   https://thesofproject.github.io/latest/index.html

.. _phyCORE-i.MX 8M Plus BSP Manual:
   https://phytec.github.io/doc-bsp-yocto/bsp/imx8/imx8mp/head.html#running-mcore-examples

.. _Coprocessor Documentation:
   https://phytec.github.io/doc-bsp-yocto/coprocessor/coprocessor.html
