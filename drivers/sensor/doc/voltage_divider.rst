.. _voltage_divider:

.. zephyr:driver:: voltage-divider
   :name: Voltage divider

   Measures a voltage, such as the battery voltage, through a resistor divider on an ADC channel.

Overview
********

The driver reads one ADC channel through a resistor divider and reports the voltage at the input
of the divider on :c:enumerator:`SENSOR_CHAN_VOLTAGE`, in volts. Most boards use it for their
battery voltage, in a ``vbatt`` node.

Configuration
*************

``io-channels`` points to the ADC channel, whose node sets the gain, reference and resolution of
the conversion; its properties depend on the ADC. The driver multiplies the voltage at the ADC
input by ``full-ohms`` / ``output-ohms``, the ratio of the divider. Several dividers can share an
ADC, as the driver sets up its channel before each conversion.

.. code-block:: devicetree

   / {
      vbatt: vbatt {
         compatible = "voltage-divider";
         io-channels = <&adc 0>;
         output-ohms = <100000>;
         full-ohms = <(100000 + 100000)>;
         power-gpios = <&gpio0 14 GPIO_ACTIVE_HIGH>;
      };
   };

   &adc {
      #address-cells = <1>;
      #size-cells = <0>;
      status = "okay";

      channel@0 {
         reg = <0>;
         zephyr,gain = "ADC_GAIN_1";
         zephyr,reference = "ADC_REF_INTERNAL";
         zephyr,acquisition-time = <ADC_ACQ_TIME_DEFAULT>;
         zephyr,resolution = <12>;
      };
   };

Power
=====

``power-gpios`` powers the divider only while it is in use, so that it does not drain the
battery. The driver sets the GPIO when the device resumes, waits ``power-on-sample-delay-us``
before the next conversion, and clears the GPIO when the device suspends.

Unless :ref:`device runtime power management <pm-device-runtime>` is enabled for it, the device
resumes at boot and the divider stays powered. With runtime power management, enabled by the
``zephyr,pm-device-runtime-auto`` property of the node or by
:kconfig:option:`CONFIG_PM_DEVICE_RUNTIME_DEFAULT_ENABLE`, the device starts suspended: call
:c:func:`pm_device_runtime_get` before :c:func:`sensor_sample_fetch` and
:c:func:`pm_device_runtime_put` after it.

Battery level
*************

The :dtcompatible:`zephyr,fuel-gauge-composite` driver turns the voltage of the divider into a
state of charge, from the open-circuit voltage curve of the battery, and takes care of the
runtime power management of the divider:

.. code-block:: devicetree

   #include <zephyr/dt-bindings/battery/battery.h>

   / {
      fuel_gauge: fuel-gauge {
         compatible = "zephyr,fuel-gauge-composite";
         source-primary = <&vbatt>;
         device-chemistry = "lithium-ion-polymer";
         ocv-capacity-table-0 = <BATTERY_OCV_CURVE_LITHIUM_ION_POLYMER_DEFAULT>;
      };
   };

With :kconfig:option:`CONFIG_FUEL_GAUGE` enabled, :c:func:`fuel_gauge_get_prop` returns the state
of charge for :c:enumerator:`FUEL_GAUGE_RELATIVE_STATE_OF_CHARGE_PCT` and the battery voltage for
:c:enumerator:`FUEL_GAUGE_VOLTAGE_UV`. See :ref:`fuel_gauge_api`.

Limitations
***********

* :c:enumerator:`SENSOR_CHAN_VOLTAGE` is the only channel; the driver has no attributes or
  triggers.
* Without ``full-ohms``, the driver reports the voltage at the ADC input. It does not compute the
  resistance of the upper leg that the binding describes in that case.
