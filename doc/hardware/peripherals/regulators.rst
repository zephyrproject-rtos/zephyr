.. _regulator_api:

Regulators
##########

This subsystem provides control of voltage and current regulators. A common
example is a GPIO that controls a transistor that supplies current to a device
that is not always needed. Another example is a PMIC, typically a much more
complex device.

The ``*-supply`` devicetree properties are used to identify the regulator(s)
that a devicetree node directly depends on. Within the driver for the node the
regulator API is used to issue requests for power when the device is to be
active, and release the power request when the device shuts down.

The simplest case where a regulator is needed is one where there is only one
client. For those situations the cost of using the regulator device
infrastructure is not justified, and ``*-gpios`` devicetree properties should be
used. There is no device interface to these regulators as they are entirely
controlled within the driver for the corresponding node, e.g. a sensor.

.. _regulator_consumer:

Regulator consumer framework
****************************

By default the regulator API acts on the regulator device directly. A single reference count
cannot tell which driver holds a shared rail enabled, and a voltage request is programmed without
regard to the other users of the rail. Enabling :kconfig:option:`CONFIG_REGULATOR_CONSUMER` adds a
consumer layer, modeled on the Linux regulator core, that lets several drivers share one regulator
such as a PMIC rail. The option is off by default and existing drivers and users are not affected
while it is off.

Each consumer statically defines a ``struct regulator`` descriptor from its ``*-supply``
devicetree property with ``DT_REGULATOR_GET_DEVICE``, and acquires it with
``regulator_get()``:

.. code-block:: devicetree

   vdd_io: vreg-1 {
           compatible = "vendor,regulator";
           regulator-min-microvolt = <1800000>;
           regulator-max-microvolt = <3300000>;
   };

   my_device: my-device@1000 {
           compatible = "vendor,my-device";
           vdd-supply = <&vdd_io>;
   };

.. code-block:: c

   static struct regulator vdd = DT_REGULATOR_GET_DEVICE(DT_NODELABEL(my_device), vdd);

   regulator_get(&vdd);
   regulator_set_voltage(&vdd, 1800000, 1800000);
   regulator_enable(&vdd);

When the option is enabled, ``regulator_enable()``, ``regulator_disable()``,
``regulator_set_voltage()``, ``regulator_set_mode()`` and ``regulator_set_current_limit()`` take
a ``struct regulator`` instead of a device. They are declared in
``zephyr/drivers/regulator/regulator_consumer.h``.

Enable aggregation
==================

Each consumer counts its own enables, and the regulator device counts the consumers that hold it
enabled. The driver ``enable`` operation runs when the first consumer enables the rail, and
``disable`` runs when the last one releases it. Inspecting the descriptors shows which consumer is
keeping a rail on.

.. code-block:: none

   Consumer A                    Consumer B              Regulator Device
       |                             |                   refcnt
       |                             |                     0
       |-- regulator_enable() -------|-------------------->|
       |   A.enable_count: 0->1      |                     |
       |   (first enable for A,      |                     |
       |    call api->enable)        |              HW ON  |
       |                             |                     1
       |                             |-- regulator_enable()|
       |                             |   B.enable_count:   |
       |                             |   0->1              |
       |                             |   (first enable for |
       |                             |    B), skip HW ON   |
       |                             |                     2
       |-- regulator_disable() ------|-------------------->|
       |   A.enable_count: 1->0      |                     |
       |   refcnt > 1, skip HW off   |                     |
       |                             |                     1
       |                             |-- regulator_disable()|
       |                             |   B.enable_count:   |
       |                             |   1->0              |
       |                             |   refcnt == 1,      |
       |                             |   call api->disable |
       |                             |              HW OFF |
       |                             |                     0

Voltage aggregation
===================

The framework keeps each consumer's requested range and programs the rail with the intersection of
all of them, limited to the ``regulator-min-microvolt`` and ``regulator-max-microvolt`` of the
device. A request that cannot be satisfied together with the other consumers' ranges fails with
``-EINVAL`` and leaves the rail and the other consumers unchanged. A request identical to the
consumer's previous one is ignored, and the hardware is only programmed when the rail does not
already meet the aggregated range.

.. code-block:: none

   Device HW bounds: [1750000, 2100000] uV

   Consumer A requests [1800000, 1900000] uV
   Consumer B requests [1850000, 2000000] uV

     seed:    [1750000, 2100000]   (HW bounds)
     after A: [1800000, 1900000]
     after B: [1850000, 1900000]   <- aggregated target
     get_voltage() differs from the target -> set_voltage(1850000, 1900000)

   Consumer C then requests [1950000, 2100000] uV

     after C: min 1950000 > max 1900000 -> conflict
     -> -EINVAL, the rail and consumers A and B are unchanged

Exclusive access
================

``regulator_get_type()`` with ``REGULATOR_EXCLUSIVE`` gives one consumer sole
ownership of a regulator. It fails if another consumer already acquired the regulator, and later
``regulator_get()`` calls from other consumers return ``-EPERM``.

Hardware enable status
======================

Drivers can implement the ``is_enabled`` operation so that :c:func:`regulator_is_enabled` reports
the hardware state. This matters when a PMIC enables a rail during its power-on sequence, before
the driver runs and while the reference count is still zero. Without the operation the status
follows the reference count, and a rail marked ``regulator-always-on`` always reports enabled.

.. _regulator_api_reference:

API Reference
*************

.. doxygengroup:: regulator_interface

.. doxygengroup:: regulator_fake
