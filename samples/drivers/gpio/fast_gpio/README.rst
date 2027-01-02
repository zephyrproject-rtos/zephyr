.. zephyr:code-sample:: fast_gpio
   :name: Fast GPIO with the driver inlined into the application

   Fuse the GPIO driver with the application hot path in one translation unit.

Overview
********

This sample toggles ``led0`` in tight bursts through the regular GPIO API and
shows how much of the cost of that API is dispatch rather than hardware.

Driver calls normally go through the device api vtable: the compiler cannot
see which function a call lands in, so every ``gpio_pin_toggle_dt()`` pays for
a vtable load, an indirect call and the callee's own pointer chasing. With
:kconfig:option:`CONFIG_LIBRARY_DRIVERS_GPIO_INTERFACE` (enabled in ``prj.conf``)
the GPIO driver library becomes a CMake ``INTERFACE`` library, whose sources
compile in the target that links it. The sample's ``CMakeLists.txt`` links it
into ``app`` and puts the driver sources in one CMake ``UNITY_GROUP`` with
``main.c``, so they build as one translation unit. Another application could
link the library into a target of its own instead, for example an ``OBJECT``
library that combines several drivers into one translation unit.
The device, its const api vtable and the call site are then visible together,
and the compiler folds the whole call stack: the toggle loop compiles to one
store to the port's invert register per edge. The driver stays enabled and
registered normally. ``consumer.c`` is compiled as an ordinary separate
translation unit and blinks ``led1`` through the same API to show regular
vtable dispatch still works.

The loop runs sixteen toggles back to back and then idles briefly so each
burst stands alone on an oscilloscope. On a PSOC™ Edge E84 evaluation
kit at 200 MHz, the fused loop sustains one edge per ~25 ns, which is the bus
write throughput to the GPIO block; the same loop with the driver in its own
library measures roughly six times slower per iteration.

Requirements
************

The board must define ``led0`` and ``led1`` aliases. Any GPIO driver builds
in the application; the sample is tuned and measured on the Infineon GPIO
driver.

On the :zephyr:board:`kit_pse84_eval` an overlay moves ``led0`` to Arduino A3
(P15.5, header J2.7, 1.8 V), which is routed directly to the MCU pad. Probe
J2.7 against ground to observe the bursts.

Building and Running
********************

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/gpio/fast_gpio
   :board: kit_pse84_eval/pse846gps2dbzc4a/m33
   :goals: build flash
   :compact:

To compare against the baseline, build the GPIO drivers in their own library:

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/gpio/fast_gpio
   :board: kit_pse84_eval/pse846gps2dbzc4a/m33
   :gen-args: -DCONFIG_LIBRARY_DRIVERS_GPIO_INTERFACE=n
   :goals: build
   :compact:

Link time optimization composes with this and can be added with the
``lto.conf`` extra configuration file:

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/gpio/fast_gpio
   :board: kit_pse84_eval/pse846gps2dbzc4a/m33
   :gen-args: -DEXTRA_CONF_FILE=lto.conf
   :goals: build
   :compact:

LTO alone devirtualizes the api calls but cannot inline them, because its
inliner runs before the vtable constant is folded; the unity group fuses the
translation unit before LTO runs, so the two are independent and additive.

The sample also runs on the 400 MHz CM55 core, which requires sysbuild to
create the CM33 companion image that boots it:

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/gpio/fast_gpio
   :board: kit_pse84_eval/pse846gps2dbzc4a/m55
   :west-args: --sysbuild
   :goals: build flash
   :compact:

The measured edge rate is the same from either core: the sustained rate is
set by the bridge into the GPIO block, not by the CPU.

Sample Output
*************

.. code-block:: console

   fast_gpio: toggling gpio@52810780 pin 5

The pin output is the measurement: bursts of sixteen edges, roughly 25 ns
apart on kit_pse84_eval, separated by 10 us pauses.
