.. zephyr:board:: xiao_nrf54lm20a

Overview
********

`Seeed Studio XIAO nRF54LM20A`_ is a compact, high-performance development board featuring the
Nordic nRF54LM20A chip. This SoC integrates an ultra-low power multiprotocol 2.4 GHz radio and
an MCU with a 128 MHz Arm(R) Cortex(R)-M33 processor and a RISC-V Fast Lightweight Peripheral
Processor (FLPR) coprocessor. It offers 1.5 MB RRAM and 512 KB RAM.

The board features a built-in PMIC (Nordic NPM1300) with battery charging support, an RGB LED,
an LSM6DS3TR-C 6-axis IMU, USB HS, NFCT, and an external SPI flash (PY25Q64HA, 64 Mbit).
The XIAO form factor provides 28 pins (D0-D27) with support for GPIO, I2C, SPI, UART, ADC,
PWM, and more.

Designed for exceptional ultra-low power consumption, it significantly extends battery life.
Its robust radio supports Bluetooth(R), Matter, Thread, Zigbee, and a high-throughput
2.4 GHz proprietary mode. The board is ideal for compact, secure, and energy-efficient IoT
solutions such as smart wearables, industrial sensors, and advanced human-machine interfaces.


Hardware
********

- 128 MHz Arm(R) Cortex(R)-M33 processor
- RISC-V FLPR coprocessor for peripheral processing
- 1.5 MB RRAM (non-volatile memory)
- 512 KB RAM
- Multiprotocol 2.4 GHz radio supporting Bluetooth Low Energy, 802.15.4-2020,
  and 2.4 GHz proprietary modes
- Comprehensive set of peripherals including 14-bit ADC, high-speed serial interfaces,
  PDM/DMIC, and PWM
- Built-in PMIC (Nordic NPM1300) with battery charging
- RGB LED (blue, red, green)
- LSM6DS3TR-C 6-axis IMU (accelerometer + gyroscope); see :ref:`mixed IMU BOM <xiao_nrf54lm20a_mixed_imu_bom>`
- USB HS
- NFCT (Near Field Communication)
- External SPI flash (PY25Q64HA, 64 Mbit)
- 28-pin XIAO connector (D0-D27)
- Advanced security including TrustZone(R) isolation and cryptographic engine protection


Hardware Revisions
==================

The board is available in two hardware revisions:

* Revision 1.0.0 (default): the original board, with an on-board SAMD11
  USB-UART debugger providing the console, a 64 Mbit PY25Q64HA SPI NOR
  flash, and the SoC default dual-slot internal flash layout.
* Revision 2.0.0: reuses the XIAO nRF54LM20B PCB with the nRF54LM20A SoC.
  The SAMD11 debugger is removed and the nRF54 native USB CDC ACM device
  is the console; the SPI NOR is the 128 Mbit PY25Q128HA; and the internal
  RRAM uses the factory MCUboot firmware-loader layout (24 KiB bootloader,
  1784 KiB image-0 slot, 116 KiB image-1 USB loader slot, 16 KiB storage).

Select the revision in the board target name, for example
``west build -b xiao_nrf54lm20a@2.0.0/nrf54lm20a/cpuapp``.


For more information about the nRF54LM20A SoC and XIAO nRF54LM20A board, refer to these
documents:

- `nRF54LM20A Website`_
- `Seeed Studio XIAO nRF54LM20A`_
- `XIAO nRF54LM20A Wiki`_

Supported Features
==================

.. zephyr:board-supported-hw::

Connections and IOs
===================

In the following table, the column **Name** contains Pin names. For example, P1_0
means Pin number 0 on PORT1, as used in the board's datasheets and manuals.

+-------+-------------+--------------------------+
| Name  | Function    | Usage                    |
+=======+=============+==========================+
| P1_22 | GPIO        | LED1 (Red)               |
+-------+-------------+--------------------------+
| P1_23 | GPIO        | LED0 (Blue)              |
+-------+-------------+--------------------------+
| P1_24 | GPIO        | LED2 (Green)             |
+-------+-------------+--------------------------+
| P0_9  | GPIO        | Button 0                 |
+-------+-------------+--------------------------+
| P1_11 | USART20_TX  | UART Console TX          |
+-------+-------------+--------------------------+
| P1_10 | USART20_RX  | UART Console RX          |
+-------+-------------+--------------------------+
| P1_8  | USART21_TX  | XIAO Serial TX           |
+-------+-------------+--------------------------+
| P1_9  | USART21_RX  | XIAO Serial RX           |
+-------+-------------+--------------------------+
| P1_3  | TWIM22_SDA  | XIAO I2C SDA             |
+-------+-------------+--------------------------+
| P1_7  | TWIM22_SCL  | XIAO I2C SCL             |
+-------+-------------+--------------------------+
| P1_4  | SPIM23_SCK  | XIAO SPI SCK             |
+-------+-------------+--------------------------+
| P1_6  | SPIM23_MOSI | XIAO SPI MOSI            |
+-------+-------------+--------------------------+
| P1_5  | SPIM23_MISO | XIAO SPI MISO            |
+-------+-------------+--------------------------+
| P0_8  | TWIM30_SDA  | IMU I2C SDA              |
+-------+-------------+--------------------------+
| P0_7  | TWIM30_SCL  | IMU I2C SCL              |
+-------+-------------+--------------------------+
| P1_0  | GPIO        | XIAO D0                  |
+-------+-------------+--------------------------+
| P1_31 | GPIO        | XIAO D1                  |
+-------+-------------+--------------------------+
| P1_30 | GPIO        | XIAO D2                  |
+-------+-------------+--------------------------+
| P1_29 | GPIO        | XIAO D3                  |
+-------+-------------+--------------------------+
| P1_3  | GPIO        | XIAO D4                  |
+-------+-------------+--------------------------+
| P1_7  | GPIO        | XIAO D5                  |
+-------+-------------+--------------------------+
| P1_8  | GPIO        | XIAO D6                  |
+-------+-------------+--------------------------+
| P1_9  | GPIO        | XIAO D7                  |
+-------+-------------+--------------------------+
| P1_4  | GPIO        | XIAO D8                  |
+-------+-------------+--------------------------+
| P1_5  | GPIO        | XIAO D9                  |
+-------+-------------+--------------------------+
| P1_6  | GPIO        | XIAO D10                 |
+-------+-------------+--------------------------+
| P1_18 | GPIO        | PMIC I2C SDA             |
+-------+-------------+--------------------------+
| P1_17 | GPIO        | PMIC I2C SCL             |
+-------+-------------+--------------------------+
| P1_13 | PDM20_CLK   | DMIC Clock               |
+-------+-------------+--------------------------+
| P1_14 | PDM20_DIN   | DMIC Data                |
+-------+-------------+--------------------------+
| P2_1  | SPIM00_SCK  | External SPI Flash SCK   |
+-------+-------------+--------------------------+
| P2_2  | SPIM00_MOSI | External SPI Flash MOSI  |
+-------+-------------+--------------------------+
| P2_4  | SPIM00_MISO | External SPI Flash MISO  |
+-------+-------------+--------------------------+
| P0_0  | USART30_TX  | TF-M log TX (D19)        |
+-------+-------------+--------------------------+
| P0_1  | USART30_RX  | TF-M log RX (D20)        |
+-------+-------------+--------------------------+

The USART30 pins are used only by the ``cpuapp/ns`` target, see
:ref:`xiao_nrf54lm20a_tfm`.


Programming and Debugging
*************************

.. zephyr:board-supported-runners::

The XIAO nRF54LM20A contains a SAMD11 with CMSIS-DAP, allowing flashing, debugging, logging, etc. over
the USB port.

On revision 2.0.0 boards the SAMD11 debugger is absent: flashing and debugging require an
external debug probe, and the console is the nRF54 native USB CDC ACM port. Applications for
revision 2.0.0 are loaded by the factory MCUboot firmware updater and must be built for its
image slot.

Flashing
========

Connect the XIAO nRF54LM20A board to your host computer using the USB port. A USB CDC ACM serial port
should appear on the host, that can be used to view logs from the flashed application.

Here is an example for the :zephyr:code-sample:`hello_world` application.

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: xiao_nrf54lm20a/nrf54lm20a/cpuapp
   :goals: flash

Open a serial terminal (minicom, putty, etc.) connecting to the USB CDC ACM serial port.

Reset the board and you should see the following message in the terminal:

.. code-block:: console

   Hello World! xiao_nrf54lm20a/nrf54lm20a/cpuapp

.. _xiao_nrf54lm20a_mixed_imu_bom:

Mixed IMU BOM
=============

Some boards produced during the V1 production run carry an LSM6DSV16X IMU
instead of the LSM6DS3TR-C, as a BOM transition towards later hardware
revisions. The two parts sit on the same I2C bus and address (0x6A) with the
same INT1 wiring, and cannot be distinguished other than by their WHO_AM_I
register value (0x6A for LSM6DS3TR-C, 0x70 for LSM6DSV16X).

By default the board devicetree keeps the LSM6DS3TR-C node enabled and the
LSM6DSV16X node (``imu1``) disabled. If your board has the newer part, enable
it with a devicetree overlay:

.. code-block:: devicetree

   &lsm6dsv16x {
      status = "okay";
   };

   &lsm6ds3tr_c {
      status = "disabled";
   };

Pass the overlay to the build (``-DEXTRA_DTC_OVERLAY_FILE=imu.overlay``);
the ``CONFIG_LSM6DSV16X`` driver is selected automatically once the node is
enabled. Note the LSM6DSV16X ODR ladder differs from the LSM6DS3TR-C (e.g.
the closest setting to 104/208 Hz is 120 Hz).

.. _xiao_nrf54lm20a_tfm:

Building Non-Secure applications with TF-M
==========================================

The ``xiao_nrf54lm20a/nrf54lm20a/cpuapp/ns`` target builds the application as a Non-Secure
image and `Trusted Firmware M`_ (TF-M) as the Secure image, using Arm(R) TrustZone(R)-M.
TF-M is built by default for this target (``CONFIG_BUILD_WITH_TFM``), and the two images are
merged into ``tfm_merged.hex``, which is the file flashed by ``west flash``.

The memory layout is defined in ``nrf54lm20a_cpuapp_ns_partition.dtsi`` and matches the TF-M
platform layout. TF-M writes its log to USART30, on pins D19 (TX) and D20 (RX), while the
Non-Secure application keeps the UART console on USART20. On this target, D19 and D20 are
Secure and cannot be used by the application.

.. zephyr-app-commands::
   :zephyr-app: samples/tfm_integration/tfm_ipc
   :board: xiao_nrf54lm20a/nrf54lm20a/cpuapp/ns
   :goals: build flash

.. _Trusted Firmware M:
   https://www.trustedfirmware.org/projects/tf-m/

.. _Seeed Studio XIAO nRF54LM20A:
   https://www.seeedstudio.com/

.. _XIAO nRF54LM20A Wiki:
   https://wiki.seeedstudio.com/

.. _nRF54LM20A Website:
   https://www.nordicsemi.com/
