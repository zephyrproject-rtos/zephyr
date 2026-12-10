.. _twister_power_harness:

Power
#####

The ``power`` harness is used to measure and validate the current consumption.
It integrates with 'pytest' to perform automated data collection and analysis using a hardware power monitor.

The harness executes the following steps:

1. Initializes a power monitoring device (e.g., ``stm_powershield``) via the ``PowerMonitor`` abstract interface.
#. Starts current measurement for a defined ``measurement_duration``.
#. Collects raw current waveform data.
#. Uses a peak detection algorithm to segment data into defined execution phases based on power transitions.
#. Computes RMS current values for each phase using a utility function.
#. Compares the computed values with user-defined expected RMS values.

.. code-block:: yaml

    harness: power
    harness_config:
      fixture: pm_probe
      power_measurements:
        elements_to_trim: 100
        min_peak_distance: 40
        min_peak_height: 0.008
        peak_padding: 40
        measurement_duration: 6
        num_of_transitions: 4
        expected_rms_values: [56.0, 4.0, 1.2, 0.26, 140]
        tolerance_percentage: 20

- **elements_to_trim** – Number of samples to discard at the start of measurement to eliminate noise.
- **min_peak_distance** – Minimum distance between detected current peaks (helps detect distinct transitions).
- **min_peak_height** – Minimum current threshold to qualify as a peak (in amps).
- **peak_padding** – Number of samples to extend around each detected peak.
- **measurement_duration** – Total time (in seconds) to record current data.
- **num_of_transitions** – Expected number of power state transitions in the DUT during test execution.
- **expected_rms_values** – Target RMS values for each identified execution phase (in milliamps).
- **tolerance_percentage** – Allowed deviation percentage from the expected RMS values.

General ADC measurements
************************

The power measurement application is available from the
`power_shield repository <https://github.com/hakehuang/power_shield>`_.
It provides the ADC monitor image used by the general ADC power-monitor path.
Build and program the monitor image from this application before running the
Twister test, then mark the monitor as ``pre_programmed`` in the hardware map.

The ``general_powershield`` probe uses a second DUT with a pre-installed ADC monitor image.
The ``pm.soc.measure`` test reserves this monitor through ``required_devices``.
It exports route current in milliamps instead of applying the STM probe's RMS validation.
Single-ended channel pairs also export rail voltage in millivolts and power in milliwatts.
Differential routes use the signed reading from ``channels_p`` to calculate current;
they do not require a separate reading from ``channels_n``. Since a differential shunt
reading does not provide the rail voltage, these routes do not export voltage or power.

Configure the power shield DUTs
================================

The general ADC probe needs two DUTs:

* the primary DUT running the test image; and
* a second DUT running the ADC monitor image from the power shield
  application.

For hardware testing, register both boards in the Twister hardware map. The
``id`` field must contain the connected debugger or probe identifier, not a
logical name for the DUT. Use one shared, parameterized
``pm_probe:<label>`` fixture to keep the electrically paired boards together.
The label is local to the hardware map and identifies one primary-DUT and
monitor-DUT pair.

The ``platform`` field is required for each hardware-map entry so Twister can
identify the board and select its build and runner settings. Use the
``pm_probe:<label>`` fixture to associate the primary DUT and its monitor in
the hardware map. The ``required_devices`` entry uses the generic
``pm_probe`` fixture and therefore does not need to repeat the monitor
platform.

.. code-block:: yaml

   - connected: true
     id: <main-debugger-id>
     platform: mimxrt1060_evk@C/mimxrt1062/qspi
     serial: /dev/ttyACM0
     fixtures:
       - pm_probe:lab1

   - connected: true
     id: <monitor-debugger-id>
     platform: frdm_mcxc444
     serial: /dev/ttyACM1
     pre_programmed: true
     fixtures:
       - pm_probe:lab1

Twister binds the two DUTs through the hardware-map and harness fixtures.
The first reserved DUT is the primary DUT and is built and flashed for the
selected test. The entry matching the ``required_devices`` criteria is
reserved as the second DUT and is passed to ``general_powershield`` as the
ADC monitor.

The binding uses the following fields:

* ``id`` selects the physical debugger or probe used to identify and flash the
  DUT. It must be the connected probe identifier, not a logical DUT name.
* ``serial`` selects the DUT UART. Prefer a stable
  ``/dev/serial/by-id/`` path on Linux instead of a transient ``/dev/ttyACM``
  path. On Windows, use the configured COM port.
* ``serial_baud`` (or the legacy ``baud`` field) selects the UART speed. If it
  is omitted, the harness uses 115200 baud.
* ``platform`` selects the board build and runner configuration. The monitor
  platform may differ from the primary platform.
* ``fixtures`` associates hardware. The primary and monitor entries use the
  same parameterized ``pm_probe:<label>`` fixture, while the test's
  ``required_devices`` entry matches the generic ``pm_probe`` fixture.
* ``pre_programmed: true`` identifies an existing monitor image. Twister
  connects to its UART but does not build, assign a build directory, or flash
  that DUT.

The binding sequence is therefore:

.. code-block:: none

   hardware-map serial/id
           -> DUT objects
           -> required_devices reservation
           -> pytest DeviceConfig
           -> monitor UART adapter
           -> GeneralPowerShield

For example, the following entries bind ``lab1``'s primary and monitor DUTs:

.. code-block:: yaml

   - connected: true
     id: <main-debugger-id>
     platform: mimxrt1064_evk
     serial: /dev/serial/by-id/<main-uart>
     serial_baud: 115200
     fixtures:
       - pm_probe:lab1

   - connected: true
     id: <monitor-debugger-id>
     platform: frdm_mcxc444
     serial: /dev/serial/by-id/<monitor-uart>
     serial_baud: 115200
     pre_programmed: true
     fixtures:
       - pm_probe:lab1

The test configuration reserves the monitor using the generic fixture:

.. code-block:: yaml

   harness: pytest
   harness_config:
     fixture: pm_probe:lab1
     required_devices:
       - pre_programmed: true
         fixture:
           - pm_probe

Program the ADC monitor image from the power shield application onto the
monitor DUT before running Twister. Mark that hardware-map entry as
``pre_programmed: true`` so Twister reserves the serial port without building
or flashing the monitor. The primary DUT and monitor DUT must be wired
according to the selected route configuration in ``probe_settings.yaml``.

The harness loads route and calibration settings from
``probe_settings.yaml``. Set ``PROBE_SETTING_PATH`` to a directory containing
that file when the wiring differs from the bundled default configuration:

.. code-block:: console

   set PROBE_SETTING_PATH=C:\work\power-shield\config

On Linux or macOS, use:

.. code-block:: console

   export PROBE_SETTING_PATH=/work/power-shield/config

The file is expected at
``$PROBE_SETTING_PATH/probe_settings.yaml``. When the environment variable is
not set, the harness uses the bundled
``scripts/pylib/power-twister-harness/general_adc_platform/probe_settings.yaml``.
The environment variable takes precedence, so it can define board-specific
channel pairs,
shunt resistors, gains, and calibration values without modifying the harness.

When the test is declared as a Twister pytest test, reserve the monitor DUT
with a required-device entry matching the same fixture parameter:

.. code-block:: yaml

   harness: pytest
   harness_config:
     fixture: pm_probe:lab1
     required_devices:
       - pre_programmed: true
         fixture:
           - pm_probe

The probe and measurement settings can be supplied on the pytest command line.
This is useful when running the harness directly or when the test YAML does
not provide ``pytest_args``:

.. code-block:: console

   pytest scripts/pylib/power-twister-harness/test_power.py \
     --probe-class general_powershield \
     --testdata '{"elements_to_trim":100,"min_peak_distance":40,"min_peak_height":0.008,"peak_padding":40,"measurement_duration":20,"num_of_transitions":6,"expected_rms_values":[],"tolerance_percentage":20}'

On Linux or macOS, use the following environment variables for the general
ADC monitor shell:

.. code-block:: console

   export PROBE_CLASS=general_powershield
   export POWER_SHIELD_SHELL=1

``POWER_SHIELD_SHELL=1`` selects the monitor shell interaction and uses
``adc status`` and ``adc read`` commands. Supported probe values are
``stm_powershield`` and ``general_powershield``. If
``PROBE_CLASS`` is unset, ``stm_powershield`` is selected. An explicit
``--probe-class`` argument takes precedence over the environment variable.
The ``--testdata`` option is required by the pytest fixture and must contain
all eight measurement keys. A direct pytest run still needs the Twister
harness ``duts`` fixture, or an equivalent fixture supplied by the caller, to
provide the primary and monitor DUT adapters.

Missing channel data, malformed readings, and incomplete sample counts fail the measurement.
They are not converted into zero-valued measurements. A valid zero ADC reading is accepted.
