.. _mspi_api:

Multi-bit SPI Bus
#################

The MSPI (multi-bit SPI) is provided as a generic API to accommodate
advanced SPI peripherals and devices that typically require command,
address and data phases, and multiple signal lines during these phases.
While the API supports advanced features such as :term:`XIP` and scrambling,
it is also compatible with generic SPI.

.. contents::
    :local:
    :depth: 2

.. _mspi-controller-api:

MSPI Controller API
*******************

Zephyr's MSPI controller API may be used when a multi-bit SPI controller
is present. E.g. Ambiq MSPI, QSPI, OSPI, Flexspi, etc.
The API supports single to hex SDR/DDR IO with variable latency and advanced
features such as :term:`XIP` and scrambling. Applicable devices include but
not limited to high-speed, high density flash/psram memory devices, displays
and sensors.

Zephyr implements the peripheral and controller drivers separately so the
same peripheral driver can work with different controllers. The two drivers
work together to complete each operation. Applications normally use the
peripheral's subsystem API. For example, when an application calls
:c:func:`flash_read`, the flash driver selects the read command, address
format and timing for the flash chip. The controller driver selects the chip
and performs the transfer on the bus.

.. _mspi-bus-ownership:

Bus ownership
=============

The two drivers protect different parts of the operation.

* The **peripheral driver** serializes access to one device. For example, a
  flash driver takes a per-device semaphore before calling :c:func:`mspi_dev_config`
  and holds it across all transfers. It releases the bus with
  :c:func:`mspi_get_channel_status` before giving back the semaphore.
* The **controller driver** arbitrates access to the bus across devices. It
  can use the :c:struct:`mspi_dev_id` pointer to recognize the current device.
  If two threads pass the same ID, the controller can treat both calls as
  part of the same operation. The peripheral driver's semaphore makes the
  second thread wait until the first has finished.

Code that calls the MSPI API directly takes on the peripheral driver's work.
It must implement the device protocol, maintain the device's settings and
serialize the entire operation with other users of that device. A separate
lock around each MSPI call leaves gaps where another caller can change the
configuration.

Driver initialization
=====================

Initialize the controller before the peripherals attached to its bus.

#. Initialize the data structure of the MSPI controller driver instance.
   The usual device defining macros such as :c:macro:`DEVICE_DT_INST_DEFINE`
   can be used, and the initialization function, config and data provided
   as a parameter to the macro.

#. Initialize the hardware, including but not limited to:

   * Check :c:struct:`mspi_cfg` against hardware's own capabilities to prevent
     incorrect usages.

   * Setup default pinmux.

   * Setup the clock for the controller.

   * Power on the hardware.

   * Configure the hardware using :c:struct:`mspi_cfg` and possibly more
     platform specific settings.

   * Usually, the :c:struct:`mspi_cfg` is filled from device tree and contains
     static, boot time parameters. However, if needed, one can use :c:func:`mspi_config`
     to re-initialize the hardware with new parameters during runtime.

   * Release any lock if applicable.

#. Perform device driver initialization. As usually, :c:macro:`DEVICE_DT_INST_DEFINE`
   can be used. Inside device driver initialization function, perform the following
   required steps.

   #. Call :c:func:`mspi_dev_config` with device specific hardware settings obtained
      from device datasheets.

      * The :c:struct:`mspi_dev_cfg` should be filled by device tree and helper macro
        :c:macro:`MSPI_DEVICE_CONFIG_DT` can be used.

      * The controller driver should then validate the members of :c:struct:`mspi_dev_cfg`
        to prevent incorrect usage.

      * The controller driver should protect access to the shared bus as
        described in :ref:`mspi-bus-ownership`.

      * The controller driver may also switch between different devices based on
        :c:struct:`mspi_dev_id`.

   #. Call API for additional setups if supported by hardware

      * :c:func:`mspi_memmap_config` for memory mapped access (e.g. :term:`XIP`)

        Once memory mapping is enabled, a device driver may ask for a transfer
        to be serviced through the mapped region by setting
        ``xfer_mode`` to ``MSPI_MEMMAP``. This only applies to packets that
        access the memory array of the peripheral; command and register
        accesses stay on ``MSPI_PIO`` or ``MSPI_DMA``. Controllers that do not
        implement it return ``-ENOTSUP``, so the device driver should be
        prepared to repeat the transfer in one of the other modes.

      * :c:func:`mspi_scramble_config` for scrambling feature

      * :c:func:`mspi_timing_config` for platform specific timing setup.

   #. Register any callback with :c:func:`mspi_register_callback` if needed.

   #. When the device no longer needs the bus, release it with
      :c:func:`mspi_get_channel_status`.

.. _mspi-ce-selection:

Chip enable selection
=====================

The child's ``reg`` identifies the device index in DT. :c:macro:`MSPI_DEVICE_ID_DT`
initializes the device index and chip enable (CE) selection in
:c:struct:`mspi_dev_id`. :c:macro:`MSPI_DEVICE_CONFIG_DT` initializes
the timing and other transfer settings in :c:struct:`mspi_dev_cfg`.

The device index and CE selection stay fixed for the lifetime of the device.
To change CE, release the bus with :c:func:`mspi_get_channel_status` and
call :c:func:`mspi_dev_config` with the new device ID,
:c:enumerator:`MSPI_DEVICE_CONFIG_ALL` and the complete device settings.
This applies even when both devices have identical transfer settings.

Controllers may switch devices in hardware or software. A controller that
switches in software does so in :c:func:`mspi_dev_config`. Use a supported
partial mask only while the same CE remains selected.
:c:enumerator:`MSPI_DEVICE_CONFIG_NONE` keeps the current settings while the
device holds the bus.

The peripheral driver chooses how to reacquire the bus. It keeps the current
:c:struct:`mspi_dev_cfg` so it can restore the device's settings. The
:c:func:`mspi_device_acquire` helper performs the choice described below and
returns the controller's result, so a caller never has to retry in a loop.

* With ``software-multiperipheral`` enabled, the peripheral driver passes
  :c:enumerator:`MSPI_DEVICE_CONFIG_ALL` and the complete settings on every
  acquisition. Another peripheral may have used the bus since the last release.
* Otherwise, the peripheral driver passes
  :c:enumerator:`MSPI_DEVICE_CONFIG_NONE` with the same static
  :c:struct:`mspi_dev_id` object it used to acquire the bus.

Do not retry any error from this call. ``-EBUSY`` means the bus is in use, and
the configuration errors (``-EINVAL``, ``-ENOTSUP``, ``-ENODEV``, ``-EIO``)
cannot be fixed by retrying. A retry loop over every error turns a
configuration mistake into a hang.

A controller only returns ``-ESTALE`` for
:c:enumerator:`MSPI_DEVICE_CONFIG_NONE` when @p dev_id is not the device it has
configured. While a peripheral driver holds the bus it owns the device lock
from acquisition to release, so no other device can reconfigure the controller
in between. ``-ESTALE`` therefore means the caller was not holding the bus, or
used a different :c:struct:`mspi_dev_id` object than the one it acquired with.
Treat it as a caller error and fix the call sequence rather than retrying with
:c:enumerator:`MSPI_DEVICE_CONFIG_ALL`, which would hide the mistake.

.. _mspi-sw-multiperipheral:

Declaring software multiperipheral support
==========================================

``software-multiperipheral`` is a controller property and must be set in the
controller's devicetree node to declare that the controller can switch devices
in software in :c:func:`mspi_dev_config`. The peripheral driver reads it to
decide whether :c:enumerator:`MSPI_DEVICE_CONFIG_ALL` is required on every
acquisition, so a controller that implements software switching must declare
it here.

.. code-block:: devicetree

   &mspi0 {
           software-multiperipheral;

           mspi_dev0: mspi_dev0@0 { ... };
           mspi_dev1: mspi_dev1@1 { ... };
   };

If the property is absent, each peripheral driver acquires the bus with
:c:enumerator:`MSPI_DEVICE_CONFIG_NONE`. On a multi-device bus that means every
acquisition after another device used the bus fails with ``-ESTALE``. Set the
property on any controller that implements software switching so the
peripheral drivers take the direct :c:enumerator:`MSPI_DEVICE_CONFIG_ALL` path.

.. _mspi-ce-timing:

Chip enable timing
==================

Set ``mspi-ce-timing`` on the device for either hardware or GPIO CE. The four
values are minimum setup time (ps), minimum hold time (ps), minimum inactive
time (ps), and maximum active time (µs), in that order. A zero value removes
that constraint. For example, the following device requires 2.5 ns of setup
time and at most 4 µs of continuous CE assertion. This is typically required
for high speed operations.

.. code-block:: devicetree

   mspi-ce-timing = <2500 0 0 4>;

If a minimum delay exceeds 4294967295 ps, use ``MSPI_CE_TIMING_64()`` from
``<zephyr/dt-bindings/mspi/mspi.h>``. It takes the same four arguments and
appends the upper 32 bits of each minimum. For example, this device requires
a 10 ms inactive interval.

.. code-block:: devicetree

   mspi-ce-timing = <MSPI_CE_TIMING_64(2000, 2000, 10000000000, 10)>;

Use :c:enumerator:`MSPI_DEVICE_CONFIG_CE_TIMING` to update ``ce_timing``
for the selected device. When changing CE, :c:enumerator:`MSPI_DEVICE_CONFIG_ALL`
includes the new device's timing.

The bitbang driver waits for setup after asserting CE and for hold before
releasing CE. It rounds each delay up to whole microseconds and returns
``-ENOTSUP`` for a nonzero minimum inactive time or maximum active time.
Set ``hold_ce`` in :c:struct:`mspi_xfer` to keep CE asserted after a transfer
on controllers that support it.

Transceive
==========
The transceive request is of type :c:struct:`mspi_xfer` which allows dynamic change to
the transfer related settings once the mode of operation is determined and configured
by :c:func:`mspi_dev_config`.

The API also supports bulk transfers with different starting addresses and sizes with
:c:struct:`mspi_xfer_packet`. However, it is up to the controller implementation
whether to support scatter IO and callback management. The controller can determine
which user callback to trigger based on :c:enum:`mspi_bus_event_cb_mask` upon completion
of each async/sync transfer if the callback had been registered using
:c:func:`mspi_register_callback`. Or not to trigger any callback at all with
:c:enum:`MSPI_BUS_NO_CB` even if the callbacks are already registered. If the implemented
driver support it, the API supports :c:enum:`MSPI_BUS_XFER_COMPLETE_CB` to signal when a
transfer finishes and :c:enum:`MSPI_BUS_TIMEOUT_CB` to signal when a transfer or request
has timed-out. In which case that a controller supports hardware command queue, user could
take full advantage of the hardware performance if scatter IO and callback management are
supported by the driver implementation.

Device Tree
===========

Here is an example for defining an MSPI controller in device tree:
The mspi controller's bindings should reference mspi-controller.yaml as one of the base.

.. code-block:: devicetree

   mspi0: mspi@400 {
            status = "okay";
            compatible = "zephyr,mspi-emul-controller";

            reg = <0x400 0x4>;
            #address-cells = <0x1>;
            #size-cells = <0x0>;

            clock-frequency = <0x17d7840>;
            op-mode = "MSPI_OP_MODE_CONTROLLER";
            duplex = "MSPI_HALF_DUPLEX";
            ce-gpios = <&gpio0 0x5 0x1>, <&gpio0 0x12 0x1>;
            dqs-support;
   };

Here is an example for defining an MSPI device in device tree:
The mspi device's bindings should reference mspi-device.yaml as one of the base.

.. code-block:: devicetree

   #include <zephyr/dt-bindings/mspi/mspi.h>

   &mspi0 {

            mspi_dev0: mspi_dev0@0 {
                     status = "okay";
                     compatible = "zephyr,emul-device-mspi";

                     reg = <0x0>;

                     mspi-max-frequency = <0x2dc6c00>;
                     mspi-io-mode = "MSPI_IO_MODE_QUAD";
                     mspi-data-rate = "MSPI_DATA_RATE_SINGLE";
                     mspi-ce = <0 MSPI_CE_LOW>;
                     read-command = <0xb>;
                     write-command = <0x2>;
                     command-length = "INSTR_1_BYTE";
                     address-length = "ADDR_4_BYTE";
                     rx-dummy = <0x8>;
                     tx-dummy = <0x0>;
                     memmap-config = <0x0 0x0 0x0 0x0>;
                     memory-boundary = <1024>;
                     mspi-ce-timing = <2250 2000 50000 4>;
            };

   };

User should specify target operating parameters in the DTS such as ``mspi-max-frequency``,
``mspi-io-mode`` and ``mspi-data-rate`` even though they may subject to change during runtime.
It should represent the typical configuration of the device during normal operations.

Configuration Options
*********************

Related configuration options:

* :kconfig:option:`CONFIG_MSPI`
* :kconfig:option:`CONFIG_MSPI_ASYNC`
* :kconfig:option:`CONFIG_MSPI_PERIPHERAL`
* :kconfig:option:`CONFIG_MSPI_MEMMAP`
* :kconfig:option:`CONFIG_MSPI_SCRAMBLE`
* :kconfig:option:`CONFIG_MSPI_TIMING`
* :kconfig:option:`CONFIG_MSPI_INIT_PRIORITY`
* :kconfig:option:`CONFIG_MSPI_COMPLETION_TIMEOUT_TOLERANCE`
* :kconfig:option:`CONFIG_MSPI_DMA`

API Reference
*************

.. doxygengroup:: mspi_interface
