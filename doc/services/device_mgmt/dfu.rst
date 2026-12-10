.. _dfu:

Device Firmware Upgrade
#######################

Overview
********

The Device Firmware Upgrade subsystem provides the necessary frameworks to
upgrade the image of a Zephyr-based application at run time. It currently
consists of two different modules:

* :zephyr_file:`subsys/dfu/boot/`: Interface code to bootloaders
* :zephyr_file:`subsys/dfu/img_util/`: Image management code

The interface code to bootloaders is an image manager, selected with Kconfig. The image manager
for MCUboot is :kconfig:option:`CONFIG_MCUBOOT_IMG_MANAGER`.
:kconfig:option:`CONFIG_NXP_BOOT_IMG_MANAGER` is an image manager specific to NXP SoCs, which
hands images to the NXP boot ROM, see :ref:`nxp_boot_api`.

The DFU subsystem deals with image management, but not with the transport
or management protocols themselves required to send the image to the target
device. For information on these protocols and frameworks please refer to the
:ref:`device_mgmt` section.

.. _flash_img_api:

Flash Image
===========

The flash image API as part of the Device Firmware Upgrade (DFU) subsystem
provides an abstraction on top of Flash Stream to simplify writing firmware
image chunks to flash.

API Reference
-------------

.. doxygengroup:: flash_img_api

.. _mcuboot_api:

MCUBoot API
===========

The MCUboot API is provided to get version information and boot status of
application images. It allows to select application image and boot type
for the next boot. Both image managers implement it. The NXP boot image manager does not
support the RAM load and direct XIP modes.

API Reference
-------------

.. doxygengroup:: mcuboot_api

.. _nxp_boot_api:

NXP boot image manager
======================

:kconfig:option:`CONFIG_NXP_BOOT_IMG_MANAGER` is an image manager specific to NXP SoCs. It
installs images that the boot ROM of the NXP SoC can install, for example the firmware of the
radio core. It stores the image in slot 1 and asks the boot ROM to install it at the next reset.
It works with MCUboot as boot loader and without a boot loader. An NXP SoC supports it with
:kconfig:option:`CONFIG_HAS_NXP_BOOT`. MCX W71 and MCX W72 support it, see
:zephyr:board:`frdm_mcxw71` for the container format, the status values and the update flow.

An image for the boot ROM is a container in the format of the boot ROM, wrapped in an MCUboot
image header with ``imgtool sign --non-bootable``. The MCUboot header lets any MCUboot image
client upload it, and the non-bootable flag tells it from an application image.

The image manager implements the API of :zephyr_file:`include/zephyr/dfu/mcuboot.h`:

* :c:func:`boot_set_next_slot` and :c:func:`boot_request_upgrade` check the image in slot 1. If
  it is a container, they select slot 1 and store a request for the boot ROM. The boot ROM
  installs the container at the next reset, whatever its cause.
* At the next boot, the image manager logs the result of the boot ROM, removes the request and
  clears slot 1, so that each container is offered to the boot ROM once.

With MCUboot as boot loader, the supported modes are swap using offset, swap using move, swap
using scratch and overwrite only. MCUboot does not swap an image marked non-bootable, so it keeps
booting slot 0 while the boot ROM handles the container. An application image, which is not
marked non-bootable, is installed by MCUboot as usual. A container is refused while slot 0 is not
confirmed, because slot 1 then holds the image that MCUboot reverts to.

Without a boot loader, the boot ROM starts the application from the start of the flash. Slot 0
starts there and the application has no boot partition. Every upload must be a container.

MCUmgr image group
------------------

With :kconfig:option:`CONFIG_MCUMGR_GRP_IMG`, an unmodified SMP client uploads the container and
marks it for test or confirm. :kconfig:option:`CONFIG_NXP_BOOT_IMG_MANAGER_MCUMGR` is enabled by
default and adds two checks:

* The first chunk of an upload is checked with :c:func:`nxp_boot_check_header`. The upload fails
  with :c:enumerator:`IMG_MGMT_ERR_INVALID_IMAGE_HEADER` if the image is not a container or if a
  container is not marked non-bootable, and with :c:enumerator:`IMG_MGMT_ERR_NO_FREE_SLOT` if slot
  0 is not confirmed.
* A request that has not run yet is dropped when a new upload starts.

Without these checks, a wrong payload is only refused when the image is selected, after the whole
upload, and a request that has not run yet stays. If the boot ROM then finds a container that does
not match its signature, it refuses it and the configuration sector of the boot ROM takes one more
erase cycle.

Other clients
-------------

A client that gets the image over another transport includes
:zephyr_file:`include/zephyr/dfu/nxp_boot.h` and does the following:

#. Call :c:func:`nxp_boot_cancel` before it writes slot 1.
#. Call :c:func:`nxp_boot_check_header` on the first bytes of the upload, and stop on an error.
   It returns ``-EAGAIN`` if the bytes are too few to decide.
#. Write the image to slot 1, for example with :ref:`flash_img_api`.
#. Optionally call :c:func:`nxp_boot_check_slot` on the written image.
#. Call :c:func:`boot_set_next_slot`, which checks the image again, and reset the device.

Steps 2 and 4 are optional, because :c:func:`boot_set_next_slot` does the check of step 4. A
client that selects the image with ``boot_set_next()`` of the MCUboot library does not reach the
boot ROM, so it has to call :c:func:`boot_set_next_slot` instead.

SoC support
-----------

An NXP SoC selects :kconfig:option:`CONFIG_HAS_NXP_BOOT` and implements the functions
:c:func:`nxp_boot_soc_check_container`, :c:func:`nxp_boot_soc_arm`, :c:func:`nxp_boot_soc_cancel`
and :c:func:`nxp_boot_soc_get_status` declared in :zephyr_file:`include/zephyr/dfu/nxp_boot.h`.
They check the format of the container, store and drop the request for the boot ROM, and report
and clear the result of the boot ROM at each boot.

API Reference
-------------

.. doxygengroup:: nxp_boot_api

Bootloaders
***********

.. _mcuboot:

MCUboot
=======

Zephyr is directly compatible with the open source, cross-RTOS
`MCUboot boot loader`_. It interfaces with MCUboot and is aware of the image
format required by it, so that Device Firmware Upgrade is available when MCUboot
is the boot loader used with Zephyr. The source code itself is hosted in the
`MCUboot GitHub Project`_ page.

In order to use MCUboot with Zephyr you need to take the following into account:

1. You will need to define the flash partitions required by MCUboot; see
   :ref:`flash_map_api` for details.
2. You will have to specify your flash partition as the chosen code partition

.. code-block:: devicetree

   / {
      chosen {
         zephyr,code-partition = &slot0_partition;
      };
   };

3. Your application's :file:`.conf` file needs to enable the
   :kconfig:option:`CONFIG_BOOTLOADER_MCUBOOT` Kconfig option in order for Zephyr to
   be built in an MCUboot-compatible manner
4. You need to build and flash MCUboot itself on your device
5. You might need to take precautions to avoid mass erasing the flash and also
   to flash the Zephyr application image at the correct offset (right after the
   bootloader)

More detailed information regarding the use of MCUboot with Zephyr  can be found
in the `MCUboot with Zephyr`_ documentation page on the MCUboot website.

.. _MCUboot boot loader: https://mcuboot.com/
.. _MCUboot with Zephyr: https://docs.mcuboot.com/readme-zephyr
.. _MCUboot GitHub Project: https://github.com/runtimeco/mcuboot
