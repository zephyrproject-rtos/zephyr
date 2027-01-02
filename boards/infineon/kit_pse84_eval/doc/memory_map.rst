..
   SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
   SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
   SPDX-License-Identifier: Apache-2.0

.. _kit_pse84_eval_memory_map:

########################################
KIT_PSE84_EVAL Memory Map and Protection
########################################

This page describes the memories of the PSE846GPS2DBZC4A, how they are partitioned, which
protection domain owns each region, and what must be updated to relocate a region. The
protection setup differs between builds that use TF-M (``m33/ns`` target) and builds that do
not (``m33`` and ``m55`` in sysbuild mode targets).

Physical Memories
*****************

.. list-table::
   :header-rows: 1

   * - Memory type (``IFX_MEMORY_TYPE_*``)
     - Kind
     - Notes
   * - ``CM55_DTCM_INTERNAL`` (0)
     - Tightly-coupled data RAM
     - CM55 data TCM
   * - ``CM55_ITCM_INTERNAL`` (1)
     - Tightly-coupled code RAM
     - CM55 instruction TCM
   * - ``RRAM`` (2)
     - On-chip non-volatile memory
     - Bootloader, user NVM, TF-M ITS/PS/NV counters
   * - ``SMIF0MEM1`` (3)
     - External QSPI NOR flash (16 MB)
     - Application images and MCUboot slots
   * - ``SOCMEM_RAM`` (4)
     - System-on-chip RAM (5 MB)
     - CM55 code/data, graphics, shared memory
   * - ``SRAM`` (5)
     - System RAM (1 MB)
     - CM33 code/data and shared regions

TF-M Builds
***********

In TF-M builds the memory layout and the protection setup applied by TF-M come from the
pre-generated BSP files in ``modules/hal/infineon/zephyr-ifx-cycfg/pse84/kit_pse84_eval/``:
the regions are defined in :file:`cymem_CM33_0_S.h` and :file:`cymem_CM33_0.h`, and the MPC and
PPC configuration in :file:`cycfg_system.c`. The Zephyr Non-Secure images are placed by the
board devicetree, so the regions above the secure/non-secure boundaries listed in `Summary`_
are only nominal.

Memory Regions
==============

Addresses are the non-secure aliases; the secure alias of each region is at +0x10000000.

RRAM
----

.. list-table::
   :header-rows: 1

   * - Region
     - Start
     - Size
     - Purpose
   * - ``bootloader_nvm``
     - ``0x22011000``
     - ``0x28000`` (160 KB)
     - MCUboot (secure)
   * - ``user_nvm``
     - ``0x22039000``
     - ``0x2A000`` (168 KB)
     - User NVM (non-secure)
   * - ``TFM_ITS``
     - ``0x22063000``
     - ``0x02000`` (8 KB)
     - TF-M Internal Trusted Storage
   * - ``TFM_PS``
     - ``0x22065000``
     - ``0x04000`` (16 KB)
     - TF-M Protected Storage
   * - ``TFM_NV_COUNTERS``
     - ``0x22069000``
     - ``0x01000`` (4 KB)
     - TF-M non-volatile counters

SRAM
----

.. list-table::
   :header-rows: 1

   * - Region
     - Start
     - Size
     - Purpose
   * - ``m33s_shared``
     - ``0x24001000``
     - ``0x01000`` (4 KB)
     - Shared between CM33 Secure and the secure enclave
   * - ``m33s_data``
     - ``0x24037000``
     - ``0x21000`` (132 KB)
     - CM33 Secure (TF-M) data
   * - ``m33_code``
     - ``0x24058000``
     - ``0x65000`` (404 KB)
     - CM33 Non-Secure code
   * - ``m33_data``
     - ``0x240BD000``
     - ``0x40000`` (256 KB)
     - CM33 Non-Secure data
   * - ``m33s_allocatable_shared``
     - ``0x240FD000``
     - ``0x01000`` (4 KB)
     - Allocatable shared memory, CM33 Secure
   * - ``m33_allocatable_shared``
     - ``0x240FE000``
     - ``0x01000`` (4 KB)
     - Allocatable shared memory, CM33 Non-Secure
   * - ``m55_allocatable_shared``
     - ``0x240FF000``
     - ``0x01000`` (4 KB)
     - Allocatable shared memory, CM55

ITCM and DTCM
-------------

.. list-table::
   :header-rows: 1

   * - Region
     - Non-secure start
     - Secure start
     - Size
     - Purpose
   * - ``m55_code``
     - ``0x48000000``
     - ``0x58000000``
     - ``0x40000`` (256 KB)
     - CM55 ITCM
   * - ``m55_data``
     - ``0x48040000``
     - ``0x58040000``
     - ``0x40000`` (256 KB)
     - CM55 DTCM

SOCMEM RAM
----------

.. list-table::
   :header-rows: 1

   * - Region
     - Start
     - Size
     - Purpose
   * - ``m55_code_secondary``
     - ``0x26000000``
     - ``0x040000`` (256 KB)
     - CM55 code
   * - ``m55_data_secondary``
     - ``0x26040000``
     - ``0x2BC000`` (2800 KB)
     - CM55 data
   * - ``m33_m55_shared``
     - ``0x262FC000``
     - ``0x040000`` (256 KB)
     - CM33/CM55 shared IPC buffers
   * - ``gfx_mem``
     - ``0x2633C000``
     - ``0x1C4000`` (1808 KB)
     - Graphics frame buffers

External QSPI Flash (``SMIF0MEM1``)
-----------------------------------

.. list-table::
   :header-rows: 1

   * - Region
     - Start
     - Size
     - Purpose
   * - ``m33s_nvm``
     - ``0x60100000``
     - ``0x200000`` (2 MB)
     - CM33 Secure primary slot (XIP code)
   * - ``m33s_trailer``
     - ``0x60300000``
     - ``0x040000`` (256 KB)
     - CM33 Secure image trailer
   * - ``m33_nvm``
     - ``0x60340000``
     - ``0x200000`` (2 MB)
     - CM33 Non-Secure primary slot
   * - ``m33_trailer``
     - ``0x60540000``
     - ``0x040000`` (256 KB)
     - CM33 Non-Secure image trailer
   * - ``m55_nvm``
     - ``0x60580000``
     - ``0x2C0000`` (2.75 MB)
     - CM55 primary slot
   * - ``m55_trailer``
     - ``0x60840000``
     - ``0x040000`` (256 KB)
     - CM55 image trailer
   * - ``m33s_upgrade_slot``
     - ``0x60880000``
     - ``0x240000`` (2.25 MB)
     - CM33 Secure secondary slot
   * - ``m33_upgrade_slot``
     - ``0x60AC0000``
     - ``0x240000`` (2.25 MB)
     - CM33 Non-Secure secondary slot
   * - ``m55_upgrade_slot``
     - ``0x60D00000``
     - ``0x300000`` (3 MB)
     - CM55 secondary slot

The MCUboot flash areas in :file:`memorymap.h` are ``FLASH_AREA_BOOTLOADER``, the primary and
secondary pairs ``FLASH_AREA_IMG_1`` to ``FLASH_AREA_IMG_5``, and the swap status and scratch
areas.

Protection Domains
==================

Two protection mechanisms are configured:

- The Memory Protection Controller (MPC) sets the security attribute and access rights of
  memory per Protection Context (PC).
- The Peripheral Protection Controller (PPC) does the same for peripherals.

Both are configured from :file:`cycfg_system.c` and only by the CM33 Secure image
(``CY_PDL_TZ_ENABLED`` and ``COMPONENT_SECURE_DEVICE``), that is by TF-M.

Protection Contexts
-------------------

Access is granted per bus master Protection Context:

.. list-table::
   :header-rows: 1

   * - PC
     - Role
   * - PC1
     - Boot, CM33 Secure privileged (root of trust)
   * - PC2
     - CM33 Secure, TF-M SPE
   * - PC5
     - CM33 Non-Secure, NSPE
   * - PC6
     - CM55 Non-Secure
   * - PC7
     - Auxiliary masters (DMA, debug, secure enclave)

The PPC ``pcMask`` values are ``0x86`` (PC1, PC2, PC7) for secure domains and ``0xE6`` (PC1,
PC2, PC5, PC6, PC7) for the domain shared between secure and non-secure.

MPC Memory Domains
------------------

Each entry of ``unified_mpc_domains`` lists the PCs allowed and the memory it covers:

.. list-table::
   :header-rows: 1

   * - Domain
     - PCs and attributes
     - Covered memory
   * - ``M33S``
     - PC2, PC7: Secure, RW
     - RRAM ``bootloader_nvm`` and ``TFM_NV_COUNTERS``, QSPI ``m33s_trailer``, SRAM
       ``m33s_shared`` and ``m33s_data``
   * - ``M33_M55``
     - PC2, PC5, PC6, PC7: Non-Secure, RW
     - RRAM ``user_nvm``, QSPI from ``m33_nvm`` to the end of the flash, all of SOCMEM, SRAM
       from ``m33_code`` to the end of the SRAM
   * - ``M33S_CODE``
     - PC2, PC7: Secure, R
     - QSPI ``m33s_nvm``
   * - ``TFM_SP_ITS``
     - PC2, PC7: Secure, RW
     - RRAM ``TFM_ITS``
   * - ``TFM_SP_PS``
     - PC2, PC7: Secure, RW
     - RRAM ``TFM_PS``
   * - ``TFM_SP_INITIAL_ATTESTATION``
     - PC2, PC7: Secure, RW
     - None
   * - ``TFM_SP_CRYPTO``
     - PC2, PC7: Secure, RW
     - None
   * - ``M33NSC``
     - PC2, PC5, PC6, PC7: Secure, R
     - None
   * - ``M33``
     - PC2, PC5, PC7: Non-Secure, RW
     - None
   * - ``M55``
     - PC2, PC6, PC7: Non-Secure, RW
     - None

An MPC violation on the SRAM, SOCMEM and QSPI controllers returns ``CY_MPC_BUS_ERR``.

PPC Peripheral Domains
----------------------

PPC0 (PERI0), ``cycfg_ppc_0_domains_config``:

.. list-table::
   :header-rows: 1

   * - Domain
     - Attributes
     - Representative peripherals
   * - ``M33S``
     - Secure, ``pcMask`` 0x86
     - SYSCPUSS, RAMC0/1 controllers and MPC registers, MXCM33 secure, IPC0 structure 0, fault
       structures, SRSS hibernate/power, DFT
   * - ``M33_M55``
     - Non-Secure, ``pcMask`` 0xE6
     - GPIO/HSIOM (all ports), SCB0 to SCB11, TCPWM0, CANFD0, I3C, ETH0, DW0/DW1 DMA channels,
       IPC0 structures 1 to 15, LPCOMP, NNLITE
   * - ``TFM_SP_INITIAL_ATTESTATION``
     - Secure, ``pcMask`` 0x86
     - SRSS general/main
   * - ``TFM_SP_CRYPTO``
     - Secure, ``pcMask`` 0x86
     - CRYPTO (main, boot, key, buffer)

PPC1 (PERI1), ``cycfg_ppc_1_domains_config``:

.. list-table::
   :header-rows: 1

   * - Domain
     - Attributes
     - Representative peripherals
   * - ``M33S``
     - Secure, ``pcMask`` 0x86
     - APPCPUSS boot, MXCM55 secure/boot, SMIF0/1 cache and AXI MPC configuration, SMIF GPIO
       ports, SOCMEM boot/MPC
   * - ``M33_M55``
     - Non-Secure, ``pcMask`` 0xE6
     - MXCM55 core, SAXI DMAC, PDM0, TDM0, SMIF0/1 core, U55 NPU, SOCMEM main, GFXSS (GPU, DC,
       MIPI DSI), SDHC0/1, USBHS, ITCM/DTCM

A PPC violation returns ``CY_PPC_BUS_ERR``.

Summary
=======

The secure/non-secure boundaries are:

- RRAM: ``bootloader_nvm`` (offsets ``0x11000`` to ``0x39000``) and the TF-M regions (``0x63000``
  to ``0x6A000``) are secure; ``0x39000`` to ``0x63000`` is non-secure.
- SRAM: below offset ``0x58000`` is secure, the rest is non-secure.
- QSPI flash: below offset ``0x340000`` is secure, the rest is non-secure.
- SOCMEM: non-secure.

Relocating Regions
==================

The Non-Secure images can be moved and resized as long as they stay above the SRAM and QSPI
flash boundaries. Changes are made in
:zephyr_file:`boards/infineon/kit_pse84_eval/kit_pse84_eval_memory_map.dtsi` and the per-core
board files, and in some cases mirrored in the BSP files listed in `TF-M Builds`_.

``m55_xip``
-----------

#. Update ``m55_xip`` in :file:`kit_pse84_eval_memory_map.dtsi`. Moving it to a lower address
   may require resizing ``m33_xip``.
#. Update the unit address of the ``slot0_partition`` node in
   :zephyr_file:`boards/infineon/kit_pse84_eval/kit_pse84_eval_m55.dts`.
#. Rebuild the CM55 image and the CM33 Non-Secure image. The CM33 Non-Secure image starts the
   CM55 from the ``m55_xip`` address.

``m33_xip``
-----------

#. Update ``m33_xip`` in :file:`kit_pse84_eval_memory_map.dtsi`. Enlarging it may require moving
   ``m55_xip``.
#. Update the unit address of the ``slot0_partition`` node in
   :zephyr_file:`boards/infineon/kit_pse84_eval/kit_pse84_eval_m33_ns.dts`.
#. Update the ``m33_nvm`` defines in :file:`cymem_CM33_0.h`.
#. Rebuild the CM33 Non-Secure image.

``m33_data``
------------

#. Update ``m33_data`` in :file:`kit_pse84_eval_memory_map.dtsi`. Neighboring regions may need to
   move as well.
#. Update the ``m33_data`` defines in :file:`cymem_CM33_0.h`.
#. Rebuild the CM33 Non-Secure image.

ITS, PS and NV Counters
-----------------------

#. Update ``reserved_security`` in :file:`kit_pse84_eval_memory_map.dtsi`. Neighboring regions
   may need to move as well.
#. Update the ``TFM_ITS``, ``TFM_PS`` and ``TFM_NV_COUNTERS`` defines in
   :file:`cymem_CM33_0_S.h`.
#. In :file:`cycfg_system.c`, update ``TFM_SP_ITS_mpc_regions``, ``TFM_SP_PS_mpc_regions`` and
   the NV counters entry of ``M33S_mpc_regions``.
#. In :file:`cycfg_system.c`, update the RRAM entry of ``M33_M55_mpc_regions`` with the new size
   of the non-secure RRAM area.
#. In :file:`cycfg_system.c`, update ``mxrramc_0_mpc_0_srf_protection_range_s`` with the new
   non-secure size and the new secure offsets and sizes.
#. Rebuild the CM33 Non-Secure image, which also rebuilds TF-M.

Builds Without TF-M
*******************

Without TF-M, :zephyr_file:`boards/infineon/kit_pse84_eval/kit_pse84_eval_memory_map.dtsi` is
the only description of the memory layout.

CM33 Secure
===========

A CM33 Secure application can change the memory map without updating any other file.

CM55
====

The CM55 is built with sysbuild, because the CM33 boots first and starts the CM55. The CM33
Secure image that starts the CM55 applies a static MPC configuration defined in
:zephyr_file:`soc/infineon/edge/pse84/security_config/pse84_s_protection.c`, which must match
the CM55 memory map.

Protection Setup
----------------

Unlike TF-M, this image configures the MPC with a mostly non-secure setup and opens all
peripherals through the PPC.

The ``unified_mpc_domains`` offsets are relative to each memory base: RRAM ``0x22000000``,
SRAM (RAMC0) ``0x24000000``, RAMC1 ``0x24080000``, SOCMEM ``0x26000000`` and QSPI flash (SMIF0)
``0x60000000``.

.. list-table::
   :header-rows: 1

   * - Domain
     - PCs and attributes
     - Regions (offset, size)
   * - ``m33s``
     - PC2, PC7: Secure, RW
     - RRAM ``0x11000``, ``0x52000``; SMIF0 ``0x100000``, ``0x200000``; RAMC0 ``0x1000``,
       ``0x57000``
   * - ``m33``
     - PC2, PC5, PC7: Non-Secure, RW
     - SMIF0 ``0x300000``, ``0x240000``; RAMC0 ``0x58000``, ``0x28000``; RAMC1 ``0x0``,
       ``0x3D000``
   * - ``m55``
     - PC2, PC6, PC7: Non-Secure, RW
     - SMIF0 ``0x500000``, ``0x300000``; SOCMEM ``0x0``, ``0x40000``
   * - ``m33_m55``
     - PC2, PC5, PC6, PC7: Non-Secure, RW
     - SOCMEM ``0x40000``, ``0x4C0000``; RAMC1 ``0x3D000``, ``0x43000``

An MPC violation returns ``CY_MPC_BUS_ERR``. The CM55 runs as PC6, so it can only access the
memory covered by the ``m55`` and ``m33_m55`` domains; any other access raises a bus fault.

Relocating CM55 Regions
-----------------------

#. Update the CM55 regions in :file:`kit_pse84_eval_memory_map.dtsi` and the unit address of the
   ``slot0_partition`` node in :file:`kit_pse84_eval_m55.dts`. Adjust the neighboring ``m33``
   regions if the change creates a gap or an overlap.
#. In :file:`pse84_s_protection.c`, update ``m55_mpc_regions``:

   - the ``SMIF0_CACHE_BLOCK_CACHEBLK_AHB_MPC0`` and ``SMIF0_CORE_AXI_MPC0`` entries for the CM55
     XIP code, which must match;
   - the ``SOCMEM_SRAM_MPC0`` entry for the CM55 code in SOCMEM.

#. If the CM55 data or shared SOCMEM area moves or changes size, update the
   ``SOCMEM_SRAM_MPC0`` entry of ``m33_m55_mpc_regions``, and its ``RAMC1_MPC0`` entry if SRAM
   is affected.
#. Rebuild the CM55 application with sysbuild, which also rebuilds the CM33 Secure image.
