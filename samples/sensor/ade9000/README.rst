.. zephyr:code-sample:: ade9000
   :name: ADE9000 energy metering
   :relevant-api: sensor_interface ade9000_interface

   Read rms values, powers, energies and the waveform buffer of an Analog Devices ADE9000.

Overview
********

This sample uses the :dtcompatible:`adi,ade9000` driver. Once per
:kconfig:option:`CONFIG_SAMPLE_PRINT_INTERVAL_MS` it fetches all channels with
:c:func:`sensor_sample_fetch` and prints one value per phase of the custom channels, e.g.
:c:enumerator:`SENSOR_CHAN_ADE9000_VRMS`, :c:enumerator:`SENSOR_CHAN_ADE9000_WATT` and the energy
counters :c:enumerator:`SENSOR_CHAN_ADE9000_WATTHR`, followed by the neutral current and the die
temperature.

With :kconfig:option:`CONFIG_SAMPLE_WAVEFORM` (on by default with a trigger mode) the IC captures the
PCF samples of IA, VA, IB, VB, IC and VC at 8 kSPS continuously. Every full half of the waveform
buffer (128 sample sets, 16 ms) raises PAGE_FULL on IRQ0, the
:c:enumerator:`SENSOR_TRIG_ADE9000_IRQ0` handler wakes a thread that reads the half with
:c:func:`ade9000_waveform_read` and prints the rms values computed from the samples about once per
second, scaled with :c:func:`ade9000_wave_scale`.

Requirements
************

* `SAM E70 Xplained`_ (:zephyr:board:`sam_e70_xplained`)
* ADE9000 board with an SPI connector, e.g. the `EVAL-ADE9000SDZ`_, supplied with 3.3 V

Wiring
******

The ADE9000 is wired to the EXT1 header, see
:zephyr_file:`samples/sensor/ade9000/boards/sam_e70_xplained_same70q21b.overlay`:

+----------+---------+------------+---------+
| EXT1 pin | SAM E70 | Function   | ADE9000 |
+==========+=========+============+=========+
| 15       | PD25    | SPI0_NPCS1 | SS      |
+----------+---------+------------+---------+
| 16       | PD21    | SPI0_MOSI  | MOSI    |
+----------+---------+------------+---------+
| 17       | PD20    | SPI0_MISO  | MISO    |
+----------+---------+------------+---------+
| 18       | PD22    | SPI0_SPCK  | SCLK    |
+----------+---------+------------+---------+
| 9        | PD28    | GPIO       | IRQ0    |
+----------+---------+------------+---------+
| 10       | PC17    | GPIO       | IRQ1    |
+----------+---------+------------+---------+
| 8        | PC30    | GPIO       | RESET   |
+----------+---------+------------+---------+
| 19       |         | GND        | GND     |
+----------+---------+------------+---------+
| 20       |         | VCC 3.3 V  | VDD     |
+----------+---------+------------+---------+

PD28 is also TWCK of TWIHS2 on this board, the overlay disables ``twihs2``.

Set ``voltage-full-scale-microvolt`` and ``current-full-scale-microampere`` in the overlay to the
analog front end of the ADE9000 board, all rms, power and energy values scale with them.
:zephyr_file:`include/zephyr/dt-bindings/sensor/ade9000.h` computes them from the voltage divider,
the current transformer and burden resistor, or a measured weight of the rms registers.

Building and Running
********************

.. zephyr-app-commands::
   :zephyr-app: samples/sensor/ade9000
   :board: sam_e70_xplained/same70q21b
   :goals: build flash
   :compact:

Sample Output
=============

.. code-block:: console

                Phase A      Phase B      Phase C
   VRMS         230.012      229.874      230.101  V
   IRMS           4.998        5.003        5.001  A
   ...
   FREQ          50.001       50.001       50.001  Hz
   ...
   NIRMS          0.012  A
   TEMP            31.5  degC
   WFB rms  IA 4.998 A VA 230.010 V IB 5.003 A VB 229.871 V IC 5.001 A VC 230.099 V

.. _SAM E70 Xplained: https://www.microchip.com/en-us/development-tool/ATSAME70-XPLD
.. _EVAL-ADE9000SDZ: https://www.analog.com/en/resources/evaluation-hardware-and-software/evaluation-boards-kits/eval-ade9000.html
