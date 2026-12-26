.. _external_module_feplib:

FEPLib
######

Introduction
************

`FEPLib`_ (Firmware Energy Profiling Library) lets firmware mark *energy points* on an
`OpenEPT`_ Energy Profiler Probe, an open hardware current and voltage analyzer. Each energy
point is a SYNC GPIO edge, which the probe timestamps against its current samples, followed by
the point's name over UART. The probe's GUI then shows named markers on the current and voltage
graphs, and can report the energy consumed between pairs of points.

FEPLib is a small portable C library with ports for Zephyr, FreeRTOS, bare-metal STM32 HAL,
Arduino and Linux. The Zephyr port uses any UART driver through the polling API and a GPIO
from devicetree, serializes access with a ``k_mutex``, and integrates with Zephyr power
management:

* with ``CONFIG_FEPLIB_PM_STATE_MARKERS``, a PM notifier marks every power state entry and exit
  at the transition itself, so for example each STOP mode shows on the probe's graph;
* with ``CONFIG_PM_DEVICE_RUNTIME``, the UART is resumed only while FEPLib uses it.

FEPLib is licensed under the Apache-2.0 license. Its CI tests the module against Zephyr's main
branch and its latest release.

Usage with Zephyr
*****************

To pull in FEPLib as a Zephyr module, either add it as a West project in the :file:`west.yml`
file or pull it in by adding a submanifest (e.g. ``zephyr/submanifests/feplib.yaml``) file
with the following content and run :command:`west update`:

.. code-block:: yaml

   manifest:
     projects:
       - name: feplib
         url: https://github.com/OpenEPT/FEPLib.git
         revision: zephyr-v2.0.0
         path: modules/lib/feplib # adjust the path as needed

.. note::

   The revision shown above is the latest release at the time of writing. Check the
   `FEPLib tags`_ for the latest ``zephyr-vX.Y.Z`` release, or use ``zephyr`` to follow every
   change.

The ``zephyr`` branch holds the module alone (library, Zephyr port, samples and tests). It is
generated from the main branch and only moves forward, and each FEPLib release ``vX.Y.Z`` is
tagged on it as ``zephyr-vX.Y.Z``.

Enable the library with ``CONFIG_FEPLIB`` and name the UART connected to the probe and the SYNC
pin on the ``zephyr,user`` node:

.. code-block:: devicetree

   / {
           zephyr,user {
                   feplib-uart = <&usart1>;
                   feplib-sync-gpios = <&gpioa 8 GPIO_ACTIVE_HIGH>;
           };
   };

Then initialize FEPLib with the Zephyr port, start the link with the probe and mark points:

.. code-block:: c

   #include "feplib.h"
   #include "feplib_port_zephyr.h"

   static const feplib_zephyr_t fep_hw = FEPLIB_ZEPHYR_DT_SPEC(DT_PATH(zephyr_user));
   static feplib_zephyr_os_t fep_os;
   static const feplib_cfg_t fep_cfg = { &feplib_port_zephyr, (void *)&fep_hw,
                                         &feplib_os_zephyr, &fep_os };
   static feplib_t fep;

   feplib_init(&fep, &fep_cfg);
   feplib_start(&fep);
   feplib_ep(&fep, "radio_on");

The module provides the `power phases sample`_, which runs workloads with distinct current draw
on a NUCLEO-L476RG (STOP2, sleep, LED, CPU, FPU and flash phases) and marks each one, and a
ztest suite that runs the port against a probe emulator on ``native_sim``, including the power
state markers.

References
**********

.. target-notes::

.. _FEPLib:
   https://github.com/OpenEPT/FEPLib

.. _OpenEPT:
   https://openept.net

.. _FEPLib tags:
   https://github.com/OpenEPT/FEPLib/tags

.. _power phases sample:
   https://github.com/OpenEPT/FEPLib/tree/zephyr/samples/feplib_power_phases
