.. zephyr:board:: xenvm_arm64

Overview
********

This board allows to run Zephyr as Xen guest on any ARMv8 board that supports
ARM Virtualization Extensions. This is example configuration, as almost any VM
configuration is unique in many aspects.

It provides minimal set of devices:

* ARM Generic timer
* GICv2/GICv3

Hardware
********

Supported Features
==================

.. zephyr:board-supported-hw::

Devices
========

System Clock
------------

Zephyr reads the Arm Generic Timer frequency from the ``CNTFRQ_EL0`` register at boot,
so you do not need to configure it for your hardware.

Interrupt Controller
--------------------

Depending on the version of the GIC on your hardware, you may choose one of the
following board configuration variants:

- ``xenvm_arm64`` selects GICv2
- ``xenvm_arm64//gicv3`` selects GICv3

CPU Core type
-------------

Default core in this configuration is Cortex A72. Depending on yours actual
hardware you might want to change this option in the same way as Interrupt
Controller configuration.

Building and Running
********************

Use this configuration to run basic Zephyr applications and kernel tests as Xen
guest, for example, with the :zephyr:code-sample:`synchronization` sample:

- if your hardware is based on GICv2:

.. zephyr-app-commands::
   :zephyr-app: samples/synchronization
   :board: xenvm_arm64
   :goals: build

- if your hardware is based on GICv3:

.. zephyr-app-commands::
   :zephyr-app: samples/synchronization
   :board: xenvm_arm64//gicv3
   :goals: build

This will build an image with the synchronization sample app. Next, follow
:ref:`xen_guest_config` to create guest configuration file and run
:code:`build/zephyr/zephyr.bin`.

Updating configuration
**********************

Xen describes hardware using device tree and expects that
guest will parse device tree in runtime. On other hand, Zephyr supports only
static, build time configuration. While provided configuration should work on
almost any ARMv8 host running in aarch64 mode, there is no guarantee, that Xen
will not change some values (like RAM base address) in the future.

One can make Xen to dump generated DTB by using :code:`LIBXL_DEBUG_DUMP_DTB`
environment variable, like so:

.. code-block::

   $ LIBXL_DEBUG_DUMP_DTB=domu-libxl.dtb xl create zephyr.conf

Then, generated "domu-libxl.dtb" file can be de-compiled using "dtc" tool.

Use information from de-compiled DTB file to update all related entries in
provided ``xenvm_arm64.dts`` file. If memory layout is also changed, update
the memory node selected by the ``zephyr,sram`` chosen property as well.

References
**********

`Xen ARM with Virtualization Extensions <https://wiki.xenproject.org/wiki/Xen_ARM_with_Virtualization_Extensions>`_

`xl.conf (guest configuration file) manual <https://xenbits.xen.org/docs/unstable/man/xl.cfg.5.html>`_
