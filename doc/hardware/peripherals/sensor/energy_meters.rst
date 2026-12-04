.. _sensor-energy-meters:

Energy Meters
#############

Energy meters measure an AC power line: metering ICs, meters on a field bus
such as Modbus, or meters computed in software from ADC samples. They report
their values through standard channels, so that an application can read any of
them without knowing its driver.

Energy meters are read with :ref:`sensor-read-and-decode`. Their definitions
are in :zephyr_file:`include/zephyr/drivers/sensor/energy_meter.h`.

Channels
********

.. list-table::
   :header-rows: 1

   * - Channel
     - Unit
     - Decoded as
   * - :c:enumerator:`SENSOR_CHAN_VOLTAGE`
     - V, between a phase and the neutral
     - :c:struct:`sensor_q31_data`
   * - :c:enumerator:`SENSOR_CHAN_VOLTAGE_LL`
     - V, between two phases
     - :c:struct:`sensor_q31_data`
   * - :c:enumerator:`SENSOR_CHAN_CURRENT`
     - A
     - :c:struct:`sensor_q31_data`
   * - :c:enumerator:`SENSOR_CHAN_POWER`
     - W, active power, positive when imported
     - :c:struct:`sensor_q31_data`
   * - :c:enumerator:`SENSOR_CHAN_REACTIVE_POWER`
     - var
     - :c:struct:`sensor_q31_data`
   * - :c:enumerator:`SENSOR_CHAN_APPARENT_POWER`
     - VA
     - :c:struct:`sensor_q31_data`
   * - :c:enumerator:`SENSOR_CHAN_POWER_FACTOR`
     - -1 to 1
     - :c:struct:`sensor_q31_data`
   * - :c:enumerator:`SENSOR_CHAN_PHASE_ANGLE`
     - degrees, between the voltage and the current of a line
     - :c:struct:`sensor_q31_data`
   * - :c:enumerator:`SENSOR_CHAN_VOLTAGE_ANGLE`
     - degrees, relative to the voltage of line A
     - :c:struct:`sensor_q31_data`
   * - :c:enumerator:`SENSOR_CHAN_FREQUENCY`
     - Hz
     - :c:struct:`sensor_q31_data`
   * - :c:enumerator:`SENSOR_CHAN_ACTIVE_ENERGY_IMPORT`,
       :c:enumerator:`SENSOR_CHAN_ACTIVE_ENERGY_EXPORT`
     - mWh
     - :c:struct:`sensor_uint64_data`
   * - :c:enumerator:`SENSOR_CHAN_REACTIVE_ENERGY_IMPORT`,
       :c:enumerator:`SENSOR_CHAN_REACTIVE_ENERGY_EXPORT`
     - mvarh
     - :c:struct:`sensor_uint64_data`
   * - :c:enumerator:`SENSOR_CHAN_APPARENT_ENERGY`
     - mVAh
     - :c:struct:`sensor_uint64_data`

Energy is an unsigned, monotonic counter, so that two readings give an exact
difference. A driver that accumulates energy in software, from registers that
clear on read or from ADC samples, keeps the remainder below 1 mWh, so that no
energy is lost between readings. :c:macro:`SENSOR_CHANNEL_IS_ENERGY` tells the
energy channels apart.

A driver that implements :ref:`sensor-fetch-and-get` returns energy in whole units in ``val1``
of a :c:struct:`sensor_value`, which limits it to ``INT32_MAX`` mWh, about 2.1 MWh. The default
decoder converts it to a :c:struct:`sensor_uint64_data` counter.

Lines
*****

Most values are reported once per line of the installation. The line is the
channel index:

.. list-table::
   :header-rows: 1

   * - Index
     - Line
   * - :c:macro:`SENSOR_CHAN_IDX_PHASE_A`
     - Phase A (L1)
   * - :c:macro:`SENSOR_CHAN_IDX_PHASE_B`
     - Phase B (L2)
   * - :c:macro:`SENSOR_CHAN_IDX_PHASE_C`
     - Phase C (L3)
   * - :c:macro:`SENSOR_CHAN_IDX_NEUTRAL`
     - Neutral
   * - :c:macro:`SENSOR_CHAN_IDX_TOTAL`
     - Total over the phases, and values of the whole installation

Topology
********

The wiring of the installation, :c:enum:`sensor_ac_topology`, decides which
lines a channel has. It is the :c:enumerator:`SENSOR_ATTR_AC_TOPOLOGY`
attribute of the meter: every meter reports it, and a meter that can be
installed in several ways lets the application set it at runtime, as the
installer chooses it. :c:func:`sensor_ac_topology_lines` returns the lines of a
channel in a topology:

.. list-table::
   :header-rows: 1

   * - Channel
     - 1P2W
     - 1P3W, 2P3W
     - 3P3W
     - 3P4W
   * - ``VOLTAGE``
     - A
     - A, B
     - none
     - A, B, C
   * - ``VOLTAGE_LL``
     - none
     - A (A to B)
     - A (A to B), C (C to B)
     - A (A to B), B (B to C), C (C to A)
   * - ``CURRENT``
     - A, N
     - A, B, N
     - A, B, C
     - A, B, C, N
   * - ``PHASE_ANGLE``
     - A
     - A, B
     - A, C
     - A, B, C
   * - ``VOLTAGE_ANGLE``
     - none
     - B
     - C
     - B, C
   * - Power, power factor and energy
     - A, total
     - A, B, total
     - A, C, total
     - A, B, C, total
   * - ``FREQUENCY``
     - total
     - total
     - total
     - total

In a three-phase, three-wire installation (3P3W), phase B is the reference of
the two measuring elements on lines A and C. Their power and energy are not
those of the phases: only the total is the power or energy of the installation.

A meter does not necessarily measure every line of the table: a current on the
neutral, for instance, needs a sensor on the neutral. The decoder returns no
data for the lines that the meter does not report.

Attributes
**********

.. list-table::
   :header-rows: 1

   * - Attribute
     - Value
   * - :c:enumerator:`SENSOR_ATTR_AC_TOPOLOGY`
     - :c:enum:`sensor_ac_topology` in ``val1``
   * - :c:enumerator:`SENSOR_ATTR_AC_NOMINAL_FREQUENCY`
     - Hz
   * - :c:enumerator:`SENSOR_ATTR_AC_CT_RATIO`
     - Primary over secondary current of the current transformers
   * - :c:enumerator:`SENSOR_ATTR_AC_VT_RATIO`
     - Primary over secondary voltage of the voltage transformers

These attributes are set on :c:enumerator:`SENSOR_CHAN_ALL`. Devicetree holds
their defaults; the application persists the values chosen at installation and
sets them at boot.

Reading a meter
***************

.. code-block:: c

   #include <zephyr/drivers/sensor.h>
   #include <zephyr/drivers/sensor/energy_meter.h>

   SENSOR_DT_READ_IODEV(meter_iodev, DT_NODELABEL(meter),
                        {SENSOR_CHAN_VOLTAGE, SENSOR_CHAN_IDX_PHASE_A},
                        {SENSOR_CHAN_ACTIVE_ENERGY_IMPORT, SENSOR_CHAN_IDX_TOTAL});
   RTIO_DEFINE(meter_ctx, 1, 1);

   uint8_t buf[128];
   const struct sensor_decoder_api *decoder;
   struct sensor_uint64_data energy;
   struct sensor_q31_data voltage;
   uint32_t fit = 0;

   sensor_read(&meter_iodev, &meter_ctx, buf, sizeof(buf));
   sensor_get_decoder(DEVICE_DT_GET(DT_NODELABEL(meter)), &decoder);

   decoder->decode(buf, (struct sensor_chan_spec){SENSOR_CHAN_VOLTAGE,
                                                  SENSOR_CHAN_IDX_PHASE_A},
                   &fit, 1, &voltage);
   fit = 0;
   decoder->decode(buf, (struct sensor_chan_spec){SENSOR_CHAN_ACTIVE_ENERGY_IMPORT,
                                                  SENSOR_CHAN_IDX_TOTAL},
                   &fit, 1, &energy);

   printk("Va = %" PRIq(6) " V, energy = %" PRIu64 " mWh\n",
          PRIq_arg(voltage.readings[0].value, 6, voltage.shift),
          energy.readings[0].value);
