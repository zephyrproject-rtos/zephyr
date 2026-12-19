.. SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
.. SPDX-License-Identifier: Apache-2.0

.. _ti_dlp_7970abp:

DLP-7970ABP NFC/RFID BoosterPack
################################

Overview
********

The DLP Design DLP-7970ABP contains a TRF7970A 13.56 MHz NFC/RFID transceiver,
an antenna, a power LED, and three GPIO LEDs. It has no push buttons.
This shield describes **revision 4.7**, using the outer 20-pin BoosterPack connector.
The ``DLP-RFID2 V4.2`` marking identifies the RF section, not the shield revision.

.. figure:: images/dlp_7970abp.webp
   :alt: DLP-7970ABP marked TRF7970A NFC/RFID BOOSTERPACK, with PCB antenna and RF shield
   :align: center
   :width: 400px

   Earlier PCB layout. Credit: Texas Instruments (`TI product photograph`_).

Zephyr describes the wiring through :dtcompatible:`ti,trf7970a`, GPIO LEDs,
and :dtcompatible:`ti,dlp-7970abp-ulp`. No NFC driver, direct-mode implementation,
or card-detection algorithm is provided.

Pinout
******

.. figure:: dlp_7970abp_pinout.svg
   :alt: Revision 4.7 outer connector: SPI, EN, IRQ, LEDs, direct-mode signals, and analog ULP
   :align: center
   :width: 560px

   Logical pinout. J3 numbers refer to the inner module contacts.

The table follows the `Revision 4.7 schematic`_ and `Hardware changes (SLOA226)`_.
TRF pin numbers refer to the 32-pin RHB package. The general `BoosterPack User's Guide`_
contains an older pinout.

.. list-table:: Connections and functions
   :header-rows: 1
   :widths: 8 20 72

   * - Pin
     - Signal
     - Connection / use
   * - 1
     - 3.3 V
     - J3.9 to VIN (TRF 2); nominal shield supply.
   * - 2
     - ULP detection
     - D6/C27/R13/R15/R16 RF-envelope detector; analog input to a host ADC or comparator.
   * - 5
     - I/O_5
     - J3.7; TRF 22. SDM/DM1 bit clock to the host, separate from SYS_CLK.
   * - 6
     - I/O_2
     - J3.21; TRF 19. SDM TX enable; high before EN for SPI startup.
       R18: 10 kohm pull-up to pin 1.
   * - 7
     - SPI SCK
     - J3.12 to DATA_CLK (TRF 26); host-generated SPI clock.
   * - 8 / 18
     - IRQ
     - J3.17 to IRQ (TRF 13); active-high chip events. Pin 18 is the default.
   * - 9
     - SPI CS
     - R17 (0 ohm), J3.14 to I/O_4 (TRF 21); active-low chip select.
   * - 10
     - EN
     - R21 (0 ohm), J3.10 to EN (TRF 28); active-high power control, pulled down.
   * - 11
     - ISO14443B LED
     - Blue D2 through R4 (750 ohm); host-controlled, active high.
   * - 12
     - ISO14443A LED
     - Red D3 through R7 (470 ohm); host-controlled, active high.
   * - 13
     - ISO15693 LED
     - Green D4 through R8 (470 ohm); host-controlled, active high.
   * - 14
     - SPI MISO
     - J3.16 to I/O_6 (TRF 23); SPI status/RX data, shared with DM1 bits and DM0 samples.
   * - 15
     - SPI MOSI
     - J3.13 to I/O_7 (TRF 24); host commands, configuration, and TX data.
   * - 19
     - I/O_3
     - J3.22; TRF 20. Host-generated SDM TX data, timed by I/O_5.
   * - 20
     - GND
     - Common power and signal return.

Y1 is 13.56 MHz. EN2 (TRF 25) is grounded; VDD_I/O (TRF 16) uses VDD_X.
Green D1 is the power indicator (R1: 270 ohm). D2-D4 protocol names are labels;
software controls their meaning.

.. note::

   Bench tests on a revision 4.7 assembly confirm SPI, EN, IRQ on pin 18,
   reader SDM TX/DM1 RX, DM0 acquisition, and ULP ADC response. Continuity checks
   confirm 5 to J3.7, 6 to J3.21, 19 to J3.22, and the R18 pull-up between pins 1 and 6.
   This evidence takes precedence over the contradictory older module subdrawing.
   Functional tests do not imply that every intermediate node or voltage was probed.

SDM uses I/O_2/I/O_3/I/O_5 for transmission; DM1 receives on MISO with I/O_5 as
its bit clock (`Special Direct Mode (SLOA214)`_). Sample DM1 data on rising edges;
SDM latches I/O_3 on falling edges. Set I/O_2/I/O_3 low before enabling SDM;
keep CS low during DM1 capture. DM0 supplies a digitized demodulated signal on MISO.
Direct reception excludes concurrent SPI access. If reusing the SPI shifter for
DM0 sampling, isolate external SCK through the host pin mux.

MOD (TRF 14, J3.11) and ASK/OOK (TRF 12, J3.1) are not wired to the outer connector.
Emulation tests exercised MIFARE Classic authentication/reads with DM1 RX and MOD TX,
and a complete ISO15693 64-block image read with DM0 RX and MOD TX. These paths
require an added MOD wire, for example J3.11 to pin 4, and a host waveform output.
Reader SDM/DM1 needs no added wire. Pins 3/4 show optional manual wiring in the diagram;
the overlay describes the stock shield.

ULP senses antenna coupling through the analog RF envelope. An ADC can sample it;
TI's comparator/timer method measures its decay (`Card-presence detection (SLOA184)`_).
BP2 is high impedance and has no dedicated supply clamp; check input limits and loading.
ULP thresholds remain uncalibrated. MOD-based emulation does not qualify passive SDM TX;
successful exchanges do not establish calibrated RF timing or general interoperability.

Configuration
*************

The host must provide 3.3 V, ``boosterpack_spi``, and a
:dtcompatible:`ti,boosterpack-header` GPIO nexus mapping the pins used by the overlay
and preserving polarity flags. Route SPI SCK/MISO/MOSI to pins 7/14/15 in the
host's pin configuration. Check for unconnected pins and peripheral conflicts,
including I2C on pins 9/10.

The :zephyr_file:`boards/shields/ti_dlp_7970abp/ti_dlp_7970abp.overlay` records
all digital connections. Its SPI pad references describe wiring; the host
configures the SPI pin mux. The ULP node records analog pin 2 and remains disabled
until ``io-channels`` (ADC) or ``comparator`` and the host input routing are configured.

* **SPI:** mode 1, 8-bit, MSB first, 2 MHz; CS setup/hold 200 ns.
  Firmware must observe the 300 ns minimum CS inactive time, power-up sequence,
  and `TRF7970A silicon errata (SLOZ011)`_. FIFO access requires CS (Device#B02).
* **CS:** pin 9 with R17 fitted and R19/R20 open. R19/R20 can instead select pins 12/11;
  update ``cs-gpios`` and remove the corresponding LED node after changing the links.
* **IRQ:** pin 18 was tested; the alternate pin 8 route was not. After selecting pin 8
  with the solder links, add an application overlay:

  .. code-block:: devicetree

     &trf7970a_ti_dlp_7970abp {
         irq-gpios = <&boosterpack_header 8 GPIO_ACTIVE_HIGH>;
     };

Enable ``CONFIG_SPI`` and ``CONFIG_GPIO`` in your application, then build with:

.. zephyr-app-commands::
   :app: path/to/your_app
   :board: your_board
   :shield: ti_dlp_7970abp
   :goals: build

Applications can use ``SPI_DT_SPEC_GET`` and ``GPIO_DT_SPEC_GET`` with
``DT_NODELABEL(trf7970a_ti_dlp_7970abp)`` without an NFC device instance.
``DEVICE_DT_GET`` on that node requires a TRF7970A driver.

References
**********

* `DLP-7970ABP product page`_ (TI) and `DLP Design product page`_
* `Revision 4.7 schematic`_ and `Hardware changes (SLOA226)`_
* `TRF7970A datasheet`_ and `TRF7970A silicon errata (SLOZ011)`_
* `Special Direct Mode (SLOA214)`_ and `Card-presence detection (SLOA184)`_
* `BoosterPack User's Guide`_ (older pinout)

.. _DLP-7970ABP product page:
   https://www.ti.com/tool/DLP-7970ABP

.. _DLP Design product page:
   https://www.dlpdesign.com/rf/7970abp.php

.. _TI product photograph:
   https://dam.ti.com/transform/dfff3ea2-ac4b-40c0-b6b0-1d6b1790aac2/DLP-7970ABP-Angled

.. _BoosterPack User's Guide:
   https://www.dlpdesign.com/rf/dlp-7970abp-ds-v14.pdf

.. _Revision 4.7 schematic:
   https://www.dlpdesign.com/bpd/7970ABPv47.pdf

.. _Hardware changes (SLOA226):
   https://www.dlpdesign.com/bpd/DLP-7970ABP-Update-sloa226.pdf

.. _TRF7970A datasheet:
   https://www.ti.com/lit/ds/symlink/trf7970a.pdf

.. _TRF7970A silicon errata (SLOZ011):
   https://www.ti.com/lit/pdf/SLOZ011

.. _Special Direct Mode (SLOA214):
   https://www.ti.com/lit/an/sloa214/sloa214.pdf

.. _Card-presence detection (SLOA184):
   https://www.ti.com/lit/an/sloa184/sloa184.pdf
