.. _i2s_api:

Inter-IC Sound (I2S) Bus
########################

Overview
********

The I2S (Inter-IC Sound) API provides support for the standard I2S interface
as well as common non-standard extensions such as PCM Short/Long Frame Sync,
Left/Right Justified and PDM Data Formats.

Shell
*****

When :kconfig:option:`CONFIG_I2S_SHELL` is enabled, an ``i2s`` shell command is
available to stream a generated sine test tone over any I2S controller without
writing application code. It is transport only; pair it with the ``codec`` shell
to route the audio through a codec.

The tone commands are grouped under ``i2s tone``:

* ``i2s tone start <device> [frequency_hz] [sample_rate] [bits]`` starts a
  stereo test tone on the given I2S device. ``frequency_hz`` defaults to 440 Hz,
  ``sample_rate`` defaults to 48000 Hz, and ``bits`` defaults to 16 (valid
  values are 16, 24 and 32).
* ``i2s tone stop`` stops the running tone.
* ``i2s tone info`` shows the current tone stream status.

For example, to stream a 1 kHz, 48 kHz, 16-bit tone:

.. code-block:: console

   uart:~$ i2s tone start i2s@0 1000 48000 16
   Streaming 1000 Hz tone on i2s@0 @ 48000 Hz, 16-bit stereo
   uart:~$ i2s tone info
   state    : streaming
   i2s dev  : i2s@0
   tone     : 1000 Hz
   rate     : 48000 Hz
   format   : 16-bit stereo, 64-frame blocks x 8
   uart:~$ i2s tone stop
   Stopped

The TX buffering used by the shell is controlled by
:kconfig:option:`CONFIG_I2S_SHELL_BLOCK_FRAMES` and
:kconfig:option:`CONFIG_I2S_SHELL_BLOCK_COUNT`.

Transitioning to RTIO
*********************

RTIO support for I2S devices is now available as an experimental feature. Device drivers are
expected to transition from the non-RTIO I2S APIs (APIs without ``iodev`` in their names) to the
I2S RTIO APIs. The transition is expected to happen in these steps:

1. Integrating :zephyr_file:`i2s_fallback <include/zephyr/drivers/i2s/fallback.h>`, which
   implements the I2S RTIO APIs on top of the non-RTIO I2S APIs, into existing device drivers. This
   allows interacting with existing device drivers using the I2S RTIO APIs.

#. Extending in-tree users of I2S devices to optionally use the I2S RTIO APIs. This enables
   switching to I2S RTIO during the experimental phase while keeping the option to fall back to
   the non-RTIO I2S APIs.

#. Adding new I2S device drivers that implement only the I2S RTIO APIs :c:func:`i2s_iodev_submit`
   and :c:func:`i2s_iodev_cancel`, based on the
   :zephyr_file:`i2s_rtio <include/zephyr/drivers/i2s/rtio.h>` common implementation, alongside the
   existing drivers. These drivers are selected by default when :kconfig:option:`CONFIG_I2S_RTIO` is
   enabled, as they provide a more efficient implementation.

#. Deprecating the non-RTIO I2S APIs, along with the non-RTIO-based device drivers and the
   ``i2s_fallback`` implementation, once all in-tree I2S devices have I2S RTIO-based drivers and
   the I2S RTIO APIs are stable.

#. Removing non-RTIO I2S API usage and implementations from the tree once the deprecation period
   ends.

At every stage except the last, it remains possible to fall back to the existing I2S APIs and
drivers, ensuring there is no forced transition from a stable interface to an experimental one.

I2S fallback integration
************************

The I2S fallback implementation is integrated into existing non-RTIO-based device drivers as
follows:

Add a pointer to an I2S fallback instance into the device driver's config structure and include
the :zephyr_file:`i2s fallback header <include/zephyr/drivers/i2s/fallback.h>`:

.. code-block:: c

   #include <zephyr/drivers/i2s/fallback.h>

   ...

   struct driver_config {
           ...
           struct i2s_fallback *fallback;
   };

Add device driver API implementations for :c:func:`i2s_iodev_submit` and
:c:func:`i2s_iodev_cancel` which pass the I2S fallback instance and additional arguments to the
I2S fallback implementations of those APIs, namely :c:func:`i2s_fallback_iodev_submit` and
:c:func:`i2s_fallback_iodev_cancel`, conditioned on :kconfig:option:`CONFIG_I2S_RTIO`:

.. code-block:: c

   #if CONFIG_I2S_RTIO
   static void driver_iodev_submit(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe)
   {
           const struct driver_config *drv_cfg = dev->config;

           i2s_fallback_iodev_submit(drv_cfg->fallback, iodev_sqe);
   }

   static void driver_iodev_cancel(const struct device *dev)
   {
           const struct driver_config *drv_cfg = dev->config;

           i2s_fallback_iodev_cancel(drv_cfg->fallback);
   }
   #endif

   ...

   static DEVICE_API(i2s, driver_api) = {
           ...
   #if CONFIG_I2S_RTIO
         .iodev_submit = driver_iodev_submit,
           .iodev_cancel = driver_iodev_cancel,
   #endif
   };

Call :c:func:`i2s_fallback_init` from the device driver's init function, passing it the I2S
fallback instance and a pointer to the device driver's device structure:

.. code-block:: c

   static int driver_init(const struct device *dev)
   {
           const struct driver_config *drv_cfg = dev->config;
           ...
           i2s_fallback_init(drv_cfg->fallback, dev);
           ...
   }

Define an I2S fallback instance in the device driver's define macro and point to it from the
device driver's config structure's fallback member (use :c:macro:`I2S_FALLBACK_DEFINE_IN_SECT`
if the RX or TX DMA memory slabs require specific section attributes, such as ``__nocache``):

.. code-block:: c

   #define DRIVER_DEFINE(inst)                                                             \
           I2S_FALLBACK_DEFINE(fallback##inst, 4);                                         \
           ...                                                                             \
           static const struct driver_config drv_cfg##inst = {                             \
                   ...                                                                     \
                   .fallback = &fallback##inst,                                            \
           };                                                                              \
           ...

The I2S fallback implementation will be compiled out if :kconfig:option:`CONFIG_I2S_FALLBACK` is
not enabled, and provide stubs for the RTIO I2S APIs if :kconfig:option:`CONFIG_I2S_RTIO` is
enabled, with :kconfig:option:`CONFIG_I2S_FALLBACK` disabled, leaving the driver unaffected if
neither of those options is enabled.

When a native I2S RTIO device driver is added, its Kconfig must be updated to follow this
pattern to ensure the appropriate driver is enabled by default based on the states of
:kconfig:option:`CONFIG_I2S_RTIO`, :kconfig:option:`CONFIG_I2S_FALLBACK` and
:kconfig:option:`CONFIG_I2S_RTIO_DEFAULT_FALLBACK`:

.. code-block:: none

   config I2S_DRIVER
           bool "I2S device driver"
           default y if !I2S_RTIO || I2S_RTIO_DEFAULT_FALLBACK
           depends on !I2S_DRIVER_RTIO
           select I2S_FALLBACK if I2S_RTIO
           ...

   config I2S_DRIVER_RTIO
           bool "I2S RTIO device driver"
           default y if !I2S_RTIO_DEFAULT_FALLBACK
           depends on !I2S_DRIVER
           depends on I2S_RTIO
           ...

This will ensure the existing non-RTIO device driver is selected by default if
:kconfig:option:`CONFIG_I2S_RTIO` is not enabled, or it is enabled and
:kconfig:option:`CONFIG_I2S_RTIO_DEFAULT_FALLBACK` is enabled, while the new I2S RTIO device driver
is selected by default if :kconfig:option:`CONFIG_I2S_RTIO` is enabled and
:kconfig:option:`CONFIG_I2S_RTIO_DEFAULT_FALLBACK` is disabled.

Though it should always be optimal to use the native I2S RTIO device driver if present,
:kconfig:option:`CONFIG_I2S_RTIO_DEFAULT_FALLBACK` is there to use the non-RTIO device driver
by default, which is useful for testing the integration of the I2S fallback implementation into
non-RTIO device drivers.

Configuration Options
*********************

Related configuration options:

* :kconfig:option:`CONFIG_I2S`
* :kconfig:option:`CONFIG_I2S_SHELL`
* :kconfig:option:`CONFIG_I2S_RTIO`
* :kconfig:option:`CONFIG_I2S_FALLBACK`
* :kconfig:option:`CONFIG_I2S_RTIO_DEFAULT_FALLBACK`

API Reference
*************

.. doxygengroup:: i2s_interface
