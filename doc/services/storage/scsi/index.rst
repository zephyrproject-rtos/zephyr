.. _scsi_midlayer:

SCSI mid-layer
##############

Overview
********

The SCSI mid-layer in :file:`subsys/scsi/` implements transport-neutral command
execution, sense decoding, and device probe. An initiator transport implements
:c:struct:`scsi_driver_api`, binds a :c:struct:`scsi_device`, and uses the
shared CDB helpers in :zephyr_file:`include/zephyr/scsi/scsi_cmd.h`.

The mid-layer does not include bus-specific headers.

Public headers are marked **experimental** (API version 0.1.0 in Doxygen); see
:ref:`api_lifecycle_experimental`.

Initiator and ``disk_access``
*****************************

The mid-layer can run **without** :kconfig:option:`CONFIG_DISK_DRIVER_SCSI` for
probe and management commands (INQUIRY, TEST UNIT READY, READ CAPACITY, MODE
SENSE, REQUEST SENSE, and direct :c:func:`scsi_io_read` / :c:func:`scsi_io_write`).

For block/filesystem consumers, enable :kconfig:option:`CONFIG_SCSI` and
:kconfig:option:`CONFIG_DISK_DRIVER_SCSI` with :kconfig:option:`CONFIG_DISK_ACCESS`.
The usual initiator flow is:

#. :c:func:`scsi_device_probe` on a bound :c:struct:`scsi_device`
#. :c:func:`scsi_disk_register` (or :c:func:`scsi_disk_volume_register`) for the
   **whole LUN** (``lba_offset = 0``, ``sector_count = 0``) or a preset slice
#. ``disk_access`` read/write on the registered volume name

Registration may run from driver initialization (static LUN) or after runtime
discovery (hot-plug). USB Host MSC uses runtime registration because plugged
LUNs have no Devicetree phandle.

Non-zero :c:member:`scsi_disk.lba_offset` / :c:member:`scsi_disk.sector_count`
expose explicit slices; the SCSI disk driver does not parse partition tables.

USB Mass Storage **gadget** is a SCSI **target**, not this initiator mid-layer.
It uses :kconfig:option:`CONFIG_USBD_MSC_CLASS` with local CDB handlers backed by
``disk_access``. Shared opcode constants live in
:zephyr_file:`include/zephyr/scsi/scsi_opcode.h`. Gadget MSC does not call
:c:func:`scsi_exec` or :c:func:`scsi_disk_register`.

Device lifecycle
****************

Each :c:struct:`scsi_device` is bound to a transport-specific :c:type:`device`
(one LUN per binding). :c:func:`scsi_exec` passes that binding to
:c:member:`scsi_driver_api.exec`.

:c:func:`scsi_device_mark_removed` is for detach: further I/O returns
``-ENODEV``. :c:func:`scsi_device_media_changed` and
:c:func:`scsi_device_invalidate` refresh cached geometry after media change.
On disconnect: stop new transport I/O, call :c:func:`scsi_device_mark_removed`,
quiesce in-flight operations, ensure no active ``disk_access`` users, then
:c:func:`scsi_disk_unregister`. Unregister removes the name from
:c:func:`disk_access` when removal succeeds; failures leave the volume
registered. Unregister does not drain I/O that already entered the driver;
the caller must keep :c:struct:`scsi_disk`, :c:struct:`scsi_device`, and the
disk name string valid while operations may still run.

Block I/O limits
****************

``disk_access`` read and write pass sector counts as ``uint32_t``. The SCSI disk
driver caps each SCSI command at 65535 blocks and rejects cumulative
transfer lengths above ``UINT32_MAX`` bytes within one ``disk_access`` call.
Callers must supply a buffer large enough for ``num_sector * sector_size``.

Configuration
*************

.. list-table::
   :header-rows: 1

   * - Kconfig
     - Purpose
   * - :kconfig:option:`CONFIG_SCSI`
     - Enable the SCSI mid-layer
   * - :kconfig:option:`CONFIG_DISK_DRIVER_SCSI`
     - ``disk_access`` slice on a SCSI LUN
   * - :kconfig:option:`CONFIG_SCSI_DISK_BOUNCE_BUF`
     - Static bounce buffer for unaligned ``disk_access`` buffers
   * - :kconfig:option:`CONFIG_SCSI_SYNC_CACHE_RETRY_COUNT`
     - Retries for SYNCHRONIZE CACHE when failure is not a non-fatal
       synchronization sense (see below)

SYNCHRONIZE CACHE and cache flush
*********************************

:c:func:`scsi_synchronize_cache_10` is used when the disk layer handles
flush/synchronize ioctls. Some removable media does not support cache sync and
returns a sense code that callers may treat as non-fatal; see
:c:func:`scsi_synchronize_cache_10` and :kconfig:option:`CONFIG_SCSI_SYNC_CACHE_RETRY_COUNT`.

Filesystem and partition handling are outside the scope of the SCSI subsystem.
