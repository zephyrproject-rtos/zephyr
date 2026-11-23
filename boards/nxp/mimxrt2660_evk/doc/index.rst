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

This board executes in place from external flash and uses external RAM:

- ``zephyr,flash`` is the 64 MB XSPI0 NOR flash; code runs in place from it.
- ``zephyr,sram`` is the 32 MB XSPI1 PSRAM; ``.data``, ``.bss`` and the kernel
  stacks and heap live there.
- ITCM holds the clock bring-up window code, and a scratch stack in the DTCM
  carries the window itself: reprogramming the PLLs requires parking both XSPI
  controllers, so for as long as the window is open neither the code nor the
  stack it runs on may be in external memory. Nothing else has to move, so an
  application keeps the full PSRAM for its own stacks and heap and the TCMs stay
  free for it to use.

The boot ROM initializes both memories from the boot header before this image
runs -- the flash configuration block for the NOR and the external memory
configuration data for the PSRAM.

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

The debug console runs at 115200 8N1 on the MCU-Link virtual COM port.

PIO3_20..PIO3_23 are shared between the LCD interface and LPSPI0 through the U33
and U34 analog switches, which select the LCD by default: move J53 to 1-2 to
route them to LPSPI0. The board has no SPI target, so ``spi_loopback`` also needs
J56 pin 5 (SDO) shorted to J56 pin 6 (SDI). ``gpio_basic_api`` needs J51 pin 2
shorted to pin 3; no jumper change is required for those pads.

.. _mimxrt2660_evk_regulators:

Power supply
============

The non-PMIC board configuration describes MP2143DJ and UM1750S as separate
3.3 V :dtcompatible:`regulator-fixed` devices. MP2143DJ supplies VDD_PMU and
the DCDC and main LDO inputs. UM1750S supplies VBAT_AON and both fixed AON LDOs.
The CM85 default configuration enables :kconfig:option:`CONFIG_REGULATOR`.
Its devicetree enables the six programmable outputs under the
:dtcompatible:`nxp,pmu-powercon-regulator` controller, so
:kconfig:option:`CONFIG_REGULATOR_NXP_PMU_POWERCON` defaults to enabled.

The CM85 configuration selects ``PRE_KERNEL_1`` through
:kconfig:option:`CONFIG_REGULATOR_FIXED_INIT_LEVEL_PRE_KERNEL_1` so that the fixed
supplies initialize before the programmable regulators. These
fixed supplies have no GPIO control or startup delay. The fixed supplies, shared
controller and six programmable regulators initialize at ``PRE_KERNEL_1``.
The default priorities are 75 for fixed supplies, 79 for the
controller, 80 for PMU outputs and 81 for LDOA/LDOQ. Regulator references use the
common mutex only after the kernel starts.

.. list-table:: Regulator supplies and board voltage constraints
   :header-rows: 1

   * - Devicetree node
     - Input supply
     - Output voltage
   * - ``dcdc``
     - MP2143DJ
     - 725000--925000 microvolts
   * - ``ldo0v8``
     - MP2143DJ
     - 800000, 840000 or 880000 microvolts
   * - ``ldo1v8`` and ``ldovdda``
     - MP2143DJ
     - 1800000 or 1890000 microvolts
   * - ``ldoa0v8`` and ``ldoq0v8``
     - ``ldovdda``
     - 800000 microvolts
   * - ``ldo_core_aon``
     - UM1750S
     - 800000 microvolts, always on
   * - ``ldo_1v8_aon``
     - UM1750S
     - 1800000 microvolts, always on

The programmable outputs have boot-on references. DCDC starts in PWM and the
main LDOs start in HP. The LDO0V8 and LDO1V8 LP voltage targets default to
800000 and 1800000 microvolts, respectively. LDOA supplies FRO192M, FRO12M,
MAIN PLL, SYS PLL and CORE PLL; LDOQ supplies SXOSC, Audio PLL and Video PLL.
Clock-source consumers can retain power after a regulator request is released.

MP2143DJ's EN input is connected to PMIC_ON_REQ on PIO0_5. VBATCON owns this
function and enables the supply before CPU boot. Its fixed-regulator node uses
``regulator-boot-on`` without ``enable-gpios``; regulator API calls manage
references without driving that pin. System power-off requires separate
VBATCON shutdown sequencing. UM1750S and both AON LDOs are always on and have
no software-controlled enable GPIO.

Supply connections are in ``mimxrt2660_evk.dtsi``; the CM85 DTS sets output
status, voltage bounds and initial modes. Application overlays can restrict
these settings through the regulator binding.

Regulator shell
---------------

Use the common :zephyr:code-sample:`regulator_shell` sample to inspect the
board's supplies.

The CM85 target enables the six on-chip programmable outputs and their input
supplies. Build without a shield or application overlay:

.. zephyr-app-commands::
   :zephyr-app: samples/regulator/regulator_shell
   :board: mimxrt2660_evk/mimxrt2663/cm85
   :goals: build flash
   :compact:

The programmable regulator device names are ``dcdc``, ``ldo0v8``, ``ldo1v8``,
``ldovdda``, ``ldoa0v8`` and ``ldoq0v8``. For example, list voltage targets,
read the selected voltage and mode, inspect a fixed current limit, and query
fault flags:

.. code-block:: console

   regulator vlist dcdc
   regulator vget dcdc
   regulator modeget ldo0v8
   regulator clist ldo0v8
   regulator errors dcdc

Mode identifiers come from ``zephyr/dt-bindings/regulator/nxp_pmu_powercon.h``.
DCDC supports PFM (0) and PWM (2). The main LDOs support HP (1) and LP (2);
LDOA and LDOQ have no mode selection. The board initializes DCDC in PWM and the
main LDOs in HP. DCDC analog and PWM settings, main-LDO limiter settings, and
PMU sensor thresholds and fault actions are initialized once. Runtime requests
change voltage targets, operating modes and sensor gates while preserving these
settings. Runtime mode changes remain subject to the SoC's power and clock
requirements; the shell does not coordinate CPU frequency changes.

DCDC shutdown is unsupported. LDOA and LDOQ can remain powered by clock
consumers after their regulator request is released. ``regulator is_enabled``
reports whether a common enable reference is held. Fault queries retain previously
recorded faults, so a reported flag can describe an earlier event.

See :dtcompatible:`nxp,pmu-powercon-regulator` for voltage, mode and sensor
configuration properties. Regulator profile children reference system power
states and declare output, mode, voltage and sensor targets; the Active driver
does not apply them. Selecting an LDO's LP operating mode through the shell
does not enter a system sleep state.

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

Only the LPUART driver reads that second entry today. A peripheral whose driver does
not yet apply it keeps its root at the reset value, so adding the entry alone changes
nothing for LPSPI, LPI2C or the others.

.. note::
   Only the leaf peripheral roots are safe to retarget this way. The analog sources, the
   CPU and bus roots and the PLL-distribution roots are devicetree nodes too -- the SoC
   clock bring-up reads them rather than hardcoding values -- but they are parked, powered
   down and re-hopped by the reference hand-over described above, so a property edit alone
   does not make a different setting work. The two xSPI functional roots are declared on
   ``xspi0``/``xspi1`` instead of as controller children, and are additionally written by
   hand inside that window.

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
