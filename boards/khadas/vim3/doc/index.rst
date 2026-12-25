.. zephyr:board:: vim3

Overview
********

The Khadas VIM3 Basic is a single-board computer with an Amlogic A311D
(Meson G12B) SoC. This Zephyr port targets the 2 GB LPDDR4 variant and runs
on a single core.

Hardware
********

* Amlogic A311D (Meson G12B) SoC with four Arm Cortex-A73 cores up to 2.2 GHz
  and two Arm Cortex-A53 cores up to 1.8 GHz
* Arm Mali-G52 MP4 GPU and 5.0 TOPS neural processing unit (NPU)
* 2 GB LPDDR4/LPDDR4X memory
* 16 GB eMMC 5.1 storage, 16 MiB SPI NOR flash, and microSD card slot
* M.2 slot for NVMe SSDs (switchable between PCIe and USB 3.0)
* Gigabit Ethernet (RJ45) with Wake-on-LAN
* Dual-band 802.11a/b/g/n/ac Wi-Fi (2x2 MIMO) and Bluetooth 5.0
* One USB 3.0 Type-A host port, one USB 2.0 Type-A host port, and one USB
  Type-C port for data and USB Power Delivery (5 V to 20 V)
* HDMI output (up to 4Kp60), MIPI-DSI display interface, and 4-lane MIPI-CSI
  camera interface
* STM8S003 programmable MCU for power management and control
* 40-pin GPIO header exposing the ``uart_ao`` debug console, I2C, I2S, SPI,
  PWM, ADC, and GPIOs
* Power, Function, and Reset buttons, IR receiver, and user LEDs

Supported Features
==================

.. zephyr:board-supported-hw::

The devicetree lists all six CPU cores. By default, Zephyr runs on the boot
Cortex-A53 and uses the Arm architected timer, GIC-400 interrupt controller,
and ``uart_ao`` console.

CPU Frequency Scaling
---------------------

The boot Cortex-A53 cluster supports :ref:`CPU frequency scaling <cpu_freq>` in
uniprocessor builds with 1200, 1000, 500, and 250 MHz performance states.
Scaling changes only the cluster clock at the boot supply voltage and caps
higher states at the firmware startup frequency. The Arm architected timer
continues to run at 24 MHz.

Build the :zephyr:code-sample:`cpu_freq_on_demand` sample with the idle hook
backend to avoid underestimating CPU load in the timer interrupt:

.. zephyr-app-commands::
   :zephyr-app: samples/subsys/cpu_freq/on_demand
   :host-os: unix
   :board: vim3
   :gen-args: -DCONFIG_CPU_LOAD_BACKEND_IDLE_HOOK=y
   :goals: build

Connections and IOs
===================

Connect to the ``uart_ao`` debug console on the 40-pin GPIO header. Set the
terminal to 115200 baud with 8 data bits, no parity, and 1 stop bit.

.. list-table:: Debug UART Pinout (40-Pin GPIO Header)
   :widths: 15 25 25 35
   :header-rows: 1

   * - Pin
     - Header Signal
     - SoC Pin
     - Function
   * - 17
     - ``GND``
     - N/A
     - Ground
   * - 18
     - ``Linux_RX``
     - ``GPIOAO_1``
     - ``uart_ao`` RX
   * - 19
     - ``Linux_TX``
     - ``GPIOAO_0``
     - ``uart_ao`` TX

The UART driver supports polling. Enable
:kconfig:option:`CONFIG_UART_INTERRUPT_DRIVEN` for interrupt-driven operation.
Zephyr enables the ``uart_ao`` bus clock and uses the 24 MHz crystal for
baud generation. Boot firmware must configure the UART pin mux and leave
the crystal and parent clocks running.

On the 40-pin GPIO header, pin 10 (``ADC_CH0``) connects to ``saradc`` channel 0
and pin 12 (``ADC_CH3``) connects to channel 3. Both inputs accept 0 to 1.8 V.
Do not apply 3.3 V. Use the :zephyr:code-sample:`adc_dt` sample to read them.

Programming and Debugging
*************************

Load Zephyr at ``0x08000000`` in U-Boot. The 64 MiB RAM window starts above
the BL31 and BL32 reserved regions.

Use a U-Boot build with ``dcache``, ``icache``, and ``go``. If you build U-Boot
yourself, set ``CONFIG_CMD_CACHE=y`` to include the cache commands. The
`U-Boot board guide`_ covers building and packaging U-Boot for the VIM3.

Building and Running Zephyr
===========================

From the Zephyr source directory, build :zephyr:code-sample:`hello_world`.

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :host-os: unix
   :board: vim3
   :goals: build

TFTP
----

Load the raw binary over TFTP at the U-Boot prompt. Turn off both caches
before jumping to Zephyr. On Arm64, ``dcache off`` also disables the MMU for
Zephyr's early boot code.

.. code-block:: console

   => tftpboot 0x08000000 zephyr.bin
   => dcache off
   => icache off
   => go 0x08000000

USB DFU
-------

Use a U-Boot build with USB DFU and the RAM backend. Connect the host to
the board's USB-C data port and start DFU at the U-Boot prompt.

.. code-block:: console

   => setenv dfu_alt_info 'zephyr ram 0x08000000 0x04000000'
   => dfu 0 ram 0 && dcache off && icache off && go 0x08000000

Install ``dfu-util`` on the host and run the following command from the
Zephyr source directory.

.. code-block:: shell

   west flash

The runner downloads ``zephyr.bin`` to the ``zephyr`` RAM target on USB device
``1b8e:fada`` and detaches from DFU so U-Boot can start the image. The image
is lost on power-off.

Console Output
--------------

Hello World prints the Zephyr version and board target on ``uart_ao``.

.. code-block:: none

   *** Booting Zephyr OS build v4.5.99 ***
   Hello World! vim3/a311d

Debugging
=========

No debug runner is configured. Use the ``uart_ao`` console at 115200 baud for
diagnostics.

References
**********

* `Khadas VIM3 product page`_
* `Khadas VIM3 documentation`_
* `U-Boot board guide`_

.. _Khadas VIM3 product page:
   https://www.khadas.com/vim3
.. _Khadas VIM3 documentation:
   https://docs.khadas.com/products/sbc/vim3/start
.. _U-Boot board guide:
   https://docs.u-boot.org/en/latest/board/amlogic/khadas-vim3.html
