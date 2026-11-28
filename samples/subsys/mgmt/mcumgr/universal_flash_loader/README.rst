:orphan:

.. zephyr:code-sample:: universal-flash-loader
   :name: Universal Flash Loader

   Implement a RAM-loaded Universal Flash Loader using a custom MCUmgr management group.

Overview
********

This sample application implements a Simple Management Protocol (SMP) server configured to serve
a MCUmgr management protocol subset geared to provide functions for managing non-volatile memory
without any pre-existing on-device state. Unlike :zephyr:code-sample:`smp-svr`,
is it completely independent from the target device's existing configuration.
For more information about MCUmgr and SMP, please see :ref:`device_mgmt`.
For a description of the specific subset used for NVM management,
refer to :ref:`mcumgr_smp_group_241`.

``universal_flash_loader`` enables support for the following command groups:

    * ``flash_img_mgmt``
    * ``os_mgmt``
    * ``settings_mgmt``

Prerequisites
*************

Use of a tool
=============

To interact remotely with the management subsystem on a device, a tool is required to interact with
it. There are various tools available which are listed on the :ref:`mcumgr_tools_libraries` page
of the Management subsystem documentation which can be used as a client for a Zephyr MCUmgr SMP
server. The standard tools only provide support for the ``img_mgmt`` group, which requires
:kconfig:option:`CONFIG_MCUMGR_GRP_FLASH_IMG_MIMIC_IMG_MGMT` to be enabled.
Additionally, a specific variant of smpmgr is available on pypi with support for
the ``flash_img_mgmt`` group, called ``smpmgr-flash-img``.

RAM loading
===========

This sample is intended to be RAM-loaded: This means that it should be loaded directly into the
target device's working memory, and executed from there.

As a result, running this sample requires a target that is capable of one of two paths:
Either using a vendor tool to load the binary into memory,
or using a debugger to do the same.

.. _universal_flash_loader_sample_build:

Building the sample application
*******************************

The below steps describe how to build and run the ``universal_flash_loader`` sample in Zephyr.
The ``universal_flash_loader`` sample comes in different flavours.

.. tabs::

   .. group-tab:: Shell

      To build the sample in the default configuration, using the shell transport:

      .. zephyr-app-commands::
         :tool: west
         :zephyr-app: samples/subsys/mgmt/mcumgr/universal_flash_loader
         :board: ai_m64p_32s_kit
         :goals: build
         :compact:

   .. group-tab:: Serial

      To build the sample using the serial-only transport:

      .. zephyr-app-commands::
         :tool: west
         :zephyr-app: samples/subsys/mgmt/mcumgr/universal_flash_loader
         :board: ai_m64p_32s_kit
         :goals: build
         :gen-args: -DEXTRA_CONF_FILE="serial.conf"
         :compact:

   .. group-tab:: USB CDC_ACM

      To build the serial sample with USB CDC_ACM backend:

      .. zephyr-app-commands::
         :tool: west
         :zephyr-app: samples/subsys/mgmt/mcumgr/universal_flash_loader
         :board: m0sense
         :goals: build
         :gen-args: -DEXTRA_CONF_FILE="cdc.conf" -DEXTRA_DTC_OVERLAY_FILE="usb.overlay"
         :compact:

      .. note::
         If you are building the sample with the CDC overlay files
         and plan to test it, make sure to connect to the USB port
         on your board that is connected directly to the MCU.

Sysbuild usage
**************

The primary way to use this sample is as the practical flash tool for a platform, via sysbuild.
On supported targets, building and using it is as simple as using sysbuild for MCUboot.

.. zephyr-app-commands::
   :tool: west
   :zephyr-app: samples/hello_world
   :board: ai_m64p_32s_kit
   :goals: build flash
   :west-args: --sysbuild
   :compact:

.. note::
      Using sysbuild for Universal Flash Loader and MCUboot at the same time is supported:
      Universal Flash Loader will be used to write MCUboot to NVM.
