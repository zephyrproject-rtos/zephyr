.. SPDX-FileCopyrightText: Copyright 2026 NXP
.. SPDX-License-Identifier: Apache-2.0

NBU update with the NXP boot image manager
==========================================

Only the boot ROM can write the NBU flash. It installs a signed NXP SB3.1 container.
:kconfig:option:`CONFIG_NXP_BOOT_IMG_MANAGER` is an image manager that stores the container in
slot 1 and hands it to the boot ROM. It needs :kconfig:option:`CONFIG_REBOOT`. With
:kconfig:option:`CONFIG_MCUMGR_GRP_IMG`, any SMP client and any SMP transport work. The image
manager, the checks of an upload and the API for other transports are described in
:ref:`nxp_boot_api`.

.. rubric:: Preparing the container

Wrap the container in the MCUboot image format with imgtool:

.. code-block:: console

   imgtool sign --version 1.0.0 --header-size 0x200 --pad-header --non-bootable \
       --slot-size <slot 1 size> --align 16 nbu.sb3 nbu_signed.bin

- ``--non-bootable`` is required. It marks the image as a container for the boot ROM. An upload
  without this flag is an application image.
- ``--slot-size`` is the size of ``slot1_partition``.
- ``--align 16`` matches the flash write block size.
- No key is needed, because the boot ROM checks the signature of the container. imgtool adds a
  SHA-256 hash, and the client uses it to select the image.

.. rubric:: Update flow

#. Upload the image to slot 1.
#. Mark it for test or confirm. The image manager checks the container and writes the install
   request to the OTA_CFG sector of IFR0.
#. Reset the device. Any reset works. The boot ROM authenticates the container and writes it to
   the NBU flash.
#. At the next boot, the image manager logs the boot ROM status, removes the request, and erases
   the header and trailer of slot 1. The image is no longer listed.

A new upload cancels a request that has not run yet.

Example with smpmgr over Bluetooth:

.. code-block:: console

   smpmgr --ble <address> image upload --slot 1 nbu_signed.bin
   smpmgr --ble <address> image state-write <hash>
   smpmgr --ble <address> os reset

The image manager logs one of these boot ROM status values:

- ``0x5ac3c35a``: the container is installed.
- ``0x4412d283``: the boot ROM refused the container, for example because of a wrong signature
  or a corrupted block.
- ``0x2d61e1ac``: the boot ROM failed to erase the NBU flash.

.. rubric:: Without MCUboot

The boot ROM starts the application at address 0x0. ``slot0_partition`` must start at 0x0, and
the boot partition must be removed. Every upload must be a container. ``image state-read`` does
not list the running application, because slot 0 has no MCUboot header.

.. rubric:: With MCUboot

The supported MCUboot modes are swap using offset, swap using move, swap using scratch and
overwrite only. MCUboot does not boot a non-bootable image. It keeps booting slot 0 while the
boot ROM installs the container.

- An application image, without the non-bootable flag, is updated by MCUboot as usual.
- A container is refused while slot 0 is not confirmed, because slot 1 then holds the image
  that MCUboot reverts to. Confirm the running application first.

.. rubric:: Rejected uploads

With :kconfig:option:`CONFIG_NXP_BOOT_IMG_MANAGER_MCUMGR`, an upload is refused at the first chunk
if the image is marked non-bootable but its payload is not an SB3.1 container, or if it is an
SB3.1 container that is not marked non-bootable. A container is also refused while slot 0 is not
confirmed. See :ref:`nxp_boot_api` for the error codes and for what is lost without the check.

.. rubric:: Sample

The :zephyr:code-sample:`smp-svr` sample has two configurations for ``frdm_mcxw71``.
``FILE_SUFFIX=nxp_boot`` builds it with MCUboot. ``FILE_SUFFIX=nxp_boot_no_mcuboot`` builds it
without MCUboot.
