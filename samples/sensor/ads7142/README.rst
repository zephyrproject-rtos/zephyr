.. zephyr:code-sample:: ads7142
   :name: ADS7142 Nanopower Sensor Monitor
   :relevant-api: sensor_interface

   Read voltages from a TI ADS7142 and monitor them with its window comparator.

Overview
********

This sample shows the two operating modes of the :dtcompatible:`ti,ads7142` driver.

Poll (manual mode, default)
   Reads CH0 and, with the ``dual-channel`` devicetree property, CH1 once per second
   and prints the voltages.

Monitor (autonomous mode)
   Each channel gets a window of 1.5 V ± 100 mV. When a voltage leaves its window,
   the ALERT pin triggers a :c:enumerator:`SENSOR_TRIG_THRESHOLD`. The sample prints
   the voltage that tripped the alert and the crossed threshold, then moves the window
   of that channel by 100 mV in that direction and re-arms monitoring. Large jumps are
   followed in steps, one alert per step.

Requirements
************

An ADS7142 connected over I2C, with the ALERT pin connected to a GPIO for the monitor
variant. The BUSY/RDY pin is optional.

The sample provides an overlay for the :zephyr:board:`xg24_ek2703a` with a MikroE
ADC 16 Click (ADS7142) on the mikroBUS socket: I2C0 on PB4/PB5, ALERT on PB1 and
BUSY on PB0. For other boards, add an overlay with an ``ads7142`` node label.

Building and Running
********************

Poll variant:

.. zephyr-app-commands::
   :zephyr-app: samples/sensor/ads7142
   :board: xg24_ek2703a
   :goals: build flash
   :compact:

Monitor variant:

.. zephyr-app-commands::
   :zephyr-app: samples/sensor/ads7142
   :board: xg24_ek2703a
   :gen-args: -DEXTRA_CONF_FILE=overlay-monitor.conf
   :goals: build flash
   :compact:

Sample Output
=============

Poll variant:

.. code-block:: console

   *** Booting Zephyr OS build v4.5.0-8266-g4de97358bcb4 ***
   CH0 1.500146 V  CH1 1.500146 V
   CH0 1.499340 V  CH1 1.500146 V
   CH0 1.500146 V  CH1 1.499340 V

Monitor variant, both inputs on one supply that is turned up and down. When CH0
jumps from below 1.8 V to 1.94 V, its window follows in two steps:

.. code-block:: console

   *** Booting Zephyr OS build v4.5.0-8266-g4de97358bcb4 ***
   CH0 window 1.400000 .. 1.600000 V
   CH1 window 1.400000 .. 1.600000 V
   CH1 ALERT upper: 1.599243 V crossed threshold 1.599243 V
   CH1 window 1.500000 .. 1.700000 V
   CH0 ALERT upper: 1.599243 V crossed threshold 1.599243 V
   CH0 window 1.500000 .. 1.700000 V
   CH0 ALERT lower: 1.490478 V crossed threshold 1.499340 V
   CH0 window 1.400000 .. 1.600000 V
   CH1 ALERT lower: 1.480004 V crossed threshold 1.499340 V
   CH1 window 1.400000 .. 1.600000 V
   ...
   CH1 ALERT upper: 1.833691 V crossed threshold 1.799853 V
   CH1 window 1.700000 .. 1.900000 V
   CH0 ALERT upper: 1.941650 V crossed threshold 1.799853 V
   CH0 window 1.700000 .. 1.900000 V
   CH0 ALERT upper: 1.940844 V crossed threshold 1.899755 V
   CH0 window 1.800000 .. 2.000000 V
