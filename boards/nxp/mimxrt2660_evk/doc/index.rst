.. zephyr:board:: mimxrt2660_evk

.. _mimxrt2660_evk:

MIMXRT2660-EVK
##############

Overview
********

The MIMXRT2660-EVK is an evaluation board for the NXP i.MX RT266x family, built around
the MIMXRT2663 crossover MCU. The i.MX RT266x is a subsystem-partitioned design: a single
Arm Cortex-M85 compute core sits alongside HSP, MAIN, WAKE, AUDIO, MEDIA, COMM, SYSCON and
VBAT domains, each with its own clock and power controls.

Hardware
********

- MIMXRT2663 crossover MCU:

  - Arm Cortex-M85 at up to 1 GHz, with Helium, TrustZone, MPU and L1 caches
  - 256 KB ITCM, 256 KB DTCM, and three 256 KB banks of on-chip RAM
  - Neutron N256 neural processing unit and a display/graphics subsystem
  - Two xSPI interfaces (one 8-bit, one 16-bit), 8 UART, 4 I2C, 2 I3C, 6 SPI
  - Two Gbps Ethernet with TSN, two 10BASE-T1S, three CAN-FD
  - Security enclave (EdgeLock) and a last-level cache

- Board:

  - MIMXRT2663CVVAA, Industrial grade, 289BGA 0.8 mm, 1 GHz
  - 64 MB Winbond W25H512NWEAM serial NOR flash on XSPI0
  - 32 MB Winbond W958D6NMYA Xccela PSRAM on XSPI1
  - eMMC, SD card slot, Ethernet, USB
  - On-board MCU-Link debug probe

For more information about the i.MX RT266x SoC and this board, see the
`i.MX RT2660 Reference Manual`_ and the `i.MX RT2660 Data Sheet`_.

Memory Layout
=============

Code executes in place from the XSPI0 NOR flash. By default, ``zephyr,sram``
selects the 32 MiB XSPI1 PSRAM through the last-level cache (LLC) at
``0x88000000``. Clock initialization uses ITCM for code and DTCM for its
temporary stack while the XSPI controllers are unavailable.

To use all 768 KiB of on-chip SRAM instead, set ``zephyr,sram = &sys_sram;``
in the devicetree ``chosen`` node. Keep all three banks fully enabled and do
not place objects in their individual linker sections. To use just one bank,
select ``&sram0``, ``&sram1``, or ``&sram2`` instead.

For DMA buffers in PSRAM, use the same LLC-window address for both the CPU
and DMA. The direct window at ``0x80000000`` reaches the same storage; it is
not extra RAM. With :kconfig:option:`CONFIG_NOCACHE_MEMORY`, the nocache
section follows the chosen RAM and bypasses the CPU's L1 cache. In PSRAM it
remains cacheable in the LLC. Other cacheable DMA buffers still require L1
cache maintenance.

SoC initialization enables Cortex-M85 branch prediction, matching the
MCUXpresso SDK configuration, before enabling the L1 caches. This avoids the
benchmark instruction-fetch fault observed with branch prediction disabled,
without limiting the NOR port's outstanding reads. Both L1 caches and the
PSRAM's write-back policy remain enabled. DMA buffers in cacheable PSRAM
still require L1 cache maintenance.

SoC initialization enables Cortex-M85 branch prediction, matching the
MCUXpresso SDK configuration, before enabling the L1 caches. This avoids the
benchmark instruction-fetch fault observed with branch prediction disabled,
without limiting the NOR port's outstanding reads. Both L1 caches and the
PSRAM's write-back policy remain enabled. DMA buffers in cacheable PSRAM
still require L1 cache maintenance.

.. note::
   This SoC's boot ROM uses a container-based (AHAB) image format and does not
   read an image vector table. The build emits all three blocks the ROM reads --
   the flash configuration block at offset 0x400, the external-memory
   configuration data at 0xA00 and the AHAB container at 0x1000 -- and places
   the image itself at 0xC000, so ``zephyr.bin`` written to the boot flash runs
   from a cold reset with no post-build step. Signing is not required on an
   evaluation board: the out-of-fab life cycle ignores authentication errors, so
   the container carries an empty signature block.

.. note::
   The flash is used for execution only: this target carries no flash driver and
   no partitions, so the flash API, MCUboot and settings-on-flash are not
   available. Enabling the flash driver requires portability work in Zephyr's
   shared XSPI drivers, which use ``xspi_config_t`` fields this SoC does not
   implement.

Supported Features
==================

.. zephyr:board-supported-hw::

TRDC Master Assignments
=======================

The SoC devicetree assigns all non-core TRDC masters to domain 0 by default, matching the
CPU's access-control domain. Boards and application overlays can override these assignments.
Each child of a ``trdc_*`` node describes one hardware
Master Domain Assignment Controller (MDAC). DMA channel pairs share an MDAC: for example,
``trdc_main_edma5_ch0_1`` configures both eDMA5 channels 0 and 1, not two independent
assignments.

An application overlay can change one master without replacing the other SoC defaults:

.. code-block:: devicetree

   &trdc_main_edma5_ch0_1 {
           domain-id = <1>;
   };

   &trdc_media_jpeg {
           domain-id = <1>;
   };

The RT266x supports four domains, so the domain ID must be between 0 and 3.
Assigning a master to another domain does not grant that domain memory or peripheral
access; the corresponding resource permissions
must already allow its transactions. Disable or delete an assignment child to leave its
register unchanged.

Connections and I/Os
====================

+-----------+-----------------+------------------------------------+
| Function  | Signal          | Pad                                |
+===========+=================+====================================+
| Console   | LPUART0 TXD     | PIO3_30                            |
+-----------+-----------------+------------------------------------+
| Console   | LPUART0 RXD     | PIO3_31                            |
+-----------+-----------------+------------------------------------+
| User LED  | HSP GPIO0 26    | PIO2_26 (D16, active low)          |
+-----------+-----------------+------------------------------------+
| User SW   | WAKE GPIO0 0    | PIO1_0 (WAKE_SS_BTN)               |
+-----------+-----------------+------------------------------------+
| CAN1      | FlexCAN1 TX, RX | PIO2_16, PIO2_17 (TJA1040 U44,     |
|           |                 | J74; J82 at 2-3)                   |
+-----------+-----------------+------------------------------------+
| XSPI0     | SCLK0, SS0_N,   | PIO6_0, PIO6_1, PIO6_2..PIO6_5     |
|           | DATA0..DATA3    | (quad; the flash is not wired      |
|           |                 | octal on this board)               |
+-----------+-----------------+------------------------------------+
| LPI2C1    | SDA, SCL        | PIO2_24, PIO2_25 (on-board         |
|           |                 | P3T1755DP temperature sensor at    |
|           |                 | 0x48, ``ambient-temp0``)           |
+-----------+-----------------+------------------------------------+
| LPSPI0    | SCK, SDO, SDI,  | PIO3_20, PIO3_21 (J56 pin 5),      |
|           | PCS0            | PIO3_22 (J56 pin 6), PIO3_23       |
|           |                 | (needs J53 at 1-2, see below)      |
+-----------+-----------------+------------------------------------+
| GPIO test | VBAT GPIO0 2,   | PIO0_2 (J51 pin 2),                |
|           | VBAT GPIO0 3    | PIO0_3 (J51 pin 3)                 |
+-----------+-----------------+------------------------------------+
| LPADC0    | ADC0 CH0A input | PIO3_0 (ball R2), J94 pin 13       |
|           |                 | Input range 0-1.8 V                |
+-----------+-----------------+------------------------------------+
| LPDAC     | DAC_OUT         | ball L5, test point TP29           |
+-----------+-----------------+------------------------------------+

The debug console runs at 115200 8N1 on the MCU-Link virtual COM port.

PIO3_20..PIO3_23 are shared between the LCD interface and LPSPI0 through the U33
and U34 analog switches, which select the LCD by default: move J53 to 1-2 to
route them to LPSPI0. The board has no SPI target, so ``spi_loopback`` also needs
J56 pin 5 (SDO) shorted to J56 pin 6 (SDI). ``gpio_basic_api`` needs J51 pin 2
shorted to pin 3; no jumper change is required for those pads.

SRAMC Expansion Interface
=========================

J73 is a reserved SRAMC connector. The board pinctrl defines DA00..DA15 on
PIO5_1..PIO5_16, CS0# on PIO5_0, WE# on PIO5_17, OE# on PIO5_18, ADV# on
PIO5_19 and WAIT0 on PIO5_20. LB# and UB# are not routed to J73.

On revision C1, the SRAMC routing resistors are unpopulated, and these PIO5
pads connect to the XSPI1 PSRAM by default. Using J73 requires hardware rework
and an external SRAM device. The SRAMC controller is disabled by default to
preserve the boot-initialized PSRAM used for application data, stacks and heap.
Hardware use also requires a memory layout that does not depend on that PSRAM.

The :zephyr_file:`tests/drivers/build_all/memc` overlay enables SRAMC and
supplies a hypothetical external SRAM and timings for compilation only.
It must not be run with the default PSRAM memory layout.

System Clock
============

The board's boot clock configuration enters the Over Drive Run operating point through
the power controller, so the Cortex-M85 runs at 1 GHz. Because that transition also has
to hand the PLL reference over from the on-chip oscillator to the board crystal, part of
it executes from RAM with the caches off and both xSPI controllers disabled -- which is
why that code, and the stack it runs on, live in ITCM and DTCM rather than in
either external memory.

The system timer counts an external 24 MHz reference derived from the board crystal
(the compute subsystem's SysTick clock root), not the core clock, so tick timing is
crystal-accurate rather than dependent on the core frequency.

Peripheral clock roots are described in devicetree as ``nxp,imx-ccm-rev3-root`` nodes,
and there are two ways to program them, matching where a root sits in the tree.

Upstream and shared roots -- the CGU distribution roots and any root without a single
consumer, such as ``main_rootclk`` or the ``peri3_rootclk`` root that feeds every
PERI3-sourced peripheral -- carry their mux and divider as properties on the root node
itself. An application overlay can retarget one of these without editing board C code,
which moves every leaf that draws from it at once. For example, to re-source the shared
PERI3 root:

.. code-block:: devicetree

   &peri3_rootclk {
           clock-mux = <IMX_CCM_MUX_PERI3_SYSPLL_DIVOUT2>;
           clock-div = <1>;
   };

Leaf peripheral roots -- the per-instance functional-clock roots owned by a single
device, such as each LPUART -- instead carry their default mux and divider
inline on the consuming peripheral node, as a second ``clocks`` entry alongside the gate.
This gives every such device a board default without a separate overlay. The console
LPUART0 uses PERI3 divided by 5 (80 MHz):

.. code-block:: devicetree

   &lpuart0 {
           clock-names = "gate", "source";
           clocks = <&ccm IMX_CCM_CLK(IMX_CCM_LPCG_MAIN_HSP_LPUART0,
                                      IMX_CCM_ROOT_MAIN_LPUART0_FCLK)>,
                    <&ccm IMX_CCM_ROOT_CFG(IMX_CCM_ROOT_MAIN_LPUART0_FCLK,
                                           IMX_CCM_MUX_LPUART0_PERI3, 5, 1)>;
   };

The LPUART, LPADC, LPIT counter, LPTMR counter and LPTMR system timer drivers
read that second entry. A peripheral whose driver does not yet apply it keeps its root
at the reset value, so adding the entry alone changes nothing for LPSPI, LPI2C
or the others.

.. note::
   Only the leaf peripheral roots are safe to retarget this way. The analog sources, the
   CPU and bus roots and the PLL-distribution roots are devicetree nodes too -- the SoC
   clock bring-up reads them rather than hardcoding values -- but they are parked, powered
   down and re-hopped by the reference hand-over described above, so a property edit alone
   does not make a different setting work. The two xSPI functional roots are declared on
   ``xspi0``/``xspi1`` instead of as controller children, and are additionally written by
   hand inside that window.

Timers and Counters
===================

VBAT LPTMR0 is enabled as the default counter, at 32768 Hz. The counter basic API
test covers LPIT0/1 channel 0, QTMR0 channel 0 and STM0. Its
``drivers.counter.basic_api.mcux_lptmr_alarm`` scenario additionally enables
VBAT LPTMR0 and WAKE LPTMR1/2 for the optional LPTMR alarm API. LPTMR periodic
TOP callback coverage is deferred because the current counter driver can
report duplicate callbacks on this board.

The PWM API test uses TPM. QTMR counter capture and PWM test configurations
are not included in this board's test coverage.

SysTick remains the default system timer. The timer behavior test provides
``kernel.timer.timer.mcux_lptmr`` and ``kernel.timer.timer.mcux_stm`` scenarios;
``-DFILE_SUFFIX=lptmr`` and ``-DFILE_SUFFIX=stm`` select the same configurations
when using ``west build``. Each variant gives its chosen timer exclusively to
the system clock driver rather than the counter driver:

* LPTMR uses VBAT LPTMR0 with its fixed 32768 Hz source, bypassing the prescaler,
  at 1024 ticks per second. The hardware cycle rate is derived from the chosen
  node's ``clock-frequency`` property rather than a test configuration override.
  This instance has no CCM source root to configure.
  If a WAKE LPTMR instance is selected instead, the system timer driver applies
  its named ``source`` clock before initializing the peripheral and propagates
  clock configuration errors.
* STM divides the default 166666666 Hz MAIN divided clock by 43. The reported
  3875968 Hz rate is an exact multiple of 128 ticks per second, as required by
  the STM system timer driver. Retargeting the shared MAIN clock also requires
  revisiting this prescaler and tick rate.

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

Build and flash applications as usual (see :ref:`build_an_application` and
:ref:`application_run` for more details).

Configuring a Debug Probe
=========================

This board is configured by default to use the on-board
:ref:`mcu-link-cmsis-onboard-debug-probe`.

Using LinkServer
----------------

LinkServer is the default runner for this board. LinkServer v26.09 or newer
is required; older versions do not include the MIMXRT2663 device. Install
:ref:`linkserver-debug-host-tools` and make sure they are in your search
path, then build and flash with:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: mimxrt2660_evk/mimxrt2663/cm85
   :goals: flash

Using J-Link
------------

The onboard debug circuit can be updated with Segger J-Link firmware by
following the instructions in :ref:`mcu-link-jlink-onboard-debug-probe`, or
attach an external :ref:`jlink-external-debug-probe` to the SWD header.

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: mimxrt2660_evk/mimxrt2663/cm85
   :goals: flash
   :flash-args: -r jlink

Open a serial terminal on the MCU-Link virtual COM port at 115200 8N1, reset
the board, and the sample prints:

.. code-block:: console

   *** Booting Zephyr OS build v4.5.0 ***
   Hello World! mimxrt2660_evk/mimxrt2663/cm85

Display Support
***************

The mimxrt2660_evk board supports following in-tree display module(s). Setup for
each module is described below.

NXP LCD_PAR_S035
================

The :ref:`lcd_par_s035` connects to the board's LCD socket J94 directly, but some
modifications are required. See
:zephyr_file:`boards/shields/lcd_par_s035/boards/mimxrt2660_evk_mimxrt2663_cm85.overlay`.
Select J6 1&2 to use external power supply. The display sample can be built for this
module like so:

.. zephyr-app-commands::
   :board: mimxrt2660_evk/mimxrt2663/cm85
   :shield: lcd_par_s035_8080
   :zephyr-app: samples/drivers/display
   :goals: build
   :compact:

NXP RK055HDMIPI4MA0 720p MIPI Display
=====================================

The :ref:`lcd_par_s035` connects to the board's LCD socket J94 directly, but some
modifications are required. See
:zephyr_file:`boards/shields/rk055hdmipi4ma0/boards/mimxrt2660_evk_mimxrt2663_cm85.overlay`.
Select J6 1&2 to use external power supply. The display sample can be built for this
module like so:

.. zephyr-app-commands::
   :board: mimxrt2660_evk/mimxrt2663/cm85
   :shield: rk055hdmipi4ma0
   :zephyr-app: samples/drivers/display
   :goals: build
   :compact:

References
**********

.. target-notes::

.. note::
   The links below point to the NXP website's landing pages rather than a
   specific document, because the i.MX RT2660 reference manual and data
   sheet are not yet published. These links will be updated to the actual
   documents once NXP publishes them.

.. _i.MX RT2660 Reference Manual:
   https://www.nxp.com/

.. _i.MX RT2660 Data Sheet:
   https://www.nxp.com/
