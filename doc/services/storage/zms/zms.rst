.. _zms_api:

Zephyr Memory Storage (ZMS)
###########################

Zephyr Memory Storage is a new key-value storage system that is designed to work with all types
of non-volatile storage technologies. It supports classical on-chip NOR flash as well as new
technologies like RRAM and MRAM that do not require a separate erase operation at all, that is,
data on these types of devices can be overwritten directly at any time.

General behavior
****************

ZMS divides the memory space into sectors (minimum 2), and each sector is filled with key-value
pairs until it is full.

The key-value pair is divided into two parts:

- The key part is written in an ATE (Allocation Table Entry) called "ID-ATE" which is stored
  starting from the bottom of the sector.
- The value part is defined as "data" and is stored raw starting from the top of the sector.

Additionally, for each sector we store at the last positions header ATEs which are ATEs that
are needed for the sector to describe its status (closed, open) and the current version of ZMS.

When the current sector is full we verify first that the following sector is empty, we garbage
collect the sector N+2 (where N is the current sector number) by moving the valid ATEs to the
N+1 empty sector, we erase the garbage-collected sector and then we close the current sector by
writing a garbage_collect_done ATE and the close ATE (one of the header entries).
Afterwards we move forward to the next sector and start writing entries again.

This behavior is repeated until it reaches the end of the partition. Then it starts again from
the first sector after garbage collecting it and erasing its content.

Composition of a sector
=======================

A sector is organized in this form (example with 3 sectors):

.. list-table::
   :widths: 25 25 25
   :header-rows: 1

   * - Sector 0 (closed)
     - Sector 1 (open)
     - Sector 2 (empty)
   * - Data_a0
     - Data_b0
     - Data_c0
   * - Data_a1
     - Data_b1
     - Data_c1
   * - Data_a2
     - Data_b2
     - Data_c2
   * - GC_done
     -    .
     -    .
   * -    .
     -    .
     -    .
   * -    .
     -    .
     -    .
   * -    .
     - ID ATE_b2
     - ID ATE_c2
   * - ID ATE_a2
     - ID ATE_b1
     - ID ATE_c1
   * - ID ATE_a1
     - ID ATE_b0
     - ID ATE_c0
   * - ID ATE_a0
     - GC_done ATE
     - GC_done ATE
   * - Close ATE (cyc=1)
     - Close ATE (cyc=1)
     - Close ATE (cyc=1)
   * - Empty ATE (cyc=1)
     - Empty ATE (cyc=2)
     - Empty ATE (cyc=2)

Definition of each element in the sector
========================================

``Empty ATE`` is written when erasing a sector (last position of the sector).

``Close ATE`` is written when closing a sector (second to last position of the sector).

``GC_done ATE`` is written to indicate that the next sector has already been garbage-collected.
This ATE could be at any position of the sector.

``ID ATE`` contains a key of type :c:type:`zms_id_t` and describes where the data is stored, its
size and its CRC32.

``Data`` is the actual value associated to the ID-ATE.

How does ZMS work?
******************

Mounting the storage system
===========================

Mounting the storage system starts by getting the flash parameters, checking that the file system
properties are correct (sector_size, sector_count ...) then calling the zms_init function to
make the storage ready.

By default, :c:func:`zms_mount` returns an error if the partition cannot be mounted.
For recovery-oriented use cases, :c:func:`zms_mount_force` can be used to automatically
wipe and reinitialize the partition when the first mount attempt fails.

Mount flags
-----------

ZMS mount behavior can be controlled with optional flags in ``zms_fs.mount_flags``.

- Default behavior (no optional flags set, ``mount_flags = 0``): if the partition is erased and no valid
  ZMS header is found, :c:func:`zms_mount` formats the partition by creating the
  initial ZMS header.
- ``ZMS_MOUNT_FLAG_NO_FORMAT``: if the partition is erased and no valid ZMS
  header is found, :c:func:`zms_mount` does not format the partition and returns
  ``-ENOTSUP``.

To mount the filesystem the following elements in the :c:struct:`zms_fs` structure must be initialized:

.. code-block:: c

	struct zms_fs {
		/** File system offset in flash **/
		off_t offset;

		/** Storage system is split into sectors, each sector size must be multiple of
		 * erase-blocks if the device has erase capabilities
		 */
		uint32_t sector_size;
		/** Number of sectors in the file system */
		uint32_t sector_count;

		/** Optional mount behavior flags (enum zms_mount_flags) */
		uint32_t mount_flags;

		/** Flash device runtime structure */
		const struct device *flash_device;
	};

Initialization
==============

As ZMS has a fast-forward write mechanism, it must find the last sector and the last pointer of
the entry where it stopped the last time.
It must look for a closed sector followed by an open one, then within the open sector, it finds
(recovers) the last written ATE.
After that, it checks that the sector after this one is empty, or it will erase it.

ZMS ID/data write
=================

To avoid rewriting the same data with the same ID again, ZMS must look in all the sectors if the
same ID exists and then compares its data. If the data is identical, no write is performed.
If it must perform a write, then an ATE and the data (if the operation is not a delete) are written
in the sector.
If the sector is full (cannot hold the current data + ATE), ZMS has to move to the next sector,
garbage collect the sector after the newly opened one then erase it.

ZMS ID/data read (with history)
===============================

By default ZMS looks for the last data with the same ID by browsing through all stored ATEs from
the most recent ones to the oldest ones. If it finds a valid ATE with a matching ID it retrieves
its data and returns the number of bytes that were read.
If a history count is provided and different than 0, older data with same ID is retrieved.

ZMS physical delete
===================

:c:func:`zms_delete` only writes a delete ATE. The data of the entry and of all its previous
versions stays in the storage until garbage collection erases their sector, so it can still be
read directly from the flash.

When :kconfig:option:`CONFIG_ZMS_PHYSICAL_DELETE` is enabled, :c:func:`zms_delete_physical`
additionally overwrites the stored data of every version of the entry. It works in this order:

#. A delete ATE is written, as :c:func:`zms_delete` does. The entry is logically deleted from
   this point on. This ATE is always written, even if the entry is already deleted, and its
   ``offset`` field is flagged and holds the end of the data written in the sector so far.
#. Every open and closed sector is scanned once. In the ATEs written during the current cycle of
   the sector, from the newest to the oldest, each ATE with the requested ID is erased: the data
   is overwritten if it is stored outside of the ATE, then the whole ATE is overwritten, which
   makes it invalid. The ATE is overwritten from its last byte to its first one, so that the data
   is erased before the ID.

The ATEs of the erased entries are not valid anymore, so the mount can no longer use them to
recover the address where the next data must be written. It uses the end of the data stored in
the flagged delete ATE instead, otherwise new data could be written over bytes that were
overwritten.

The value written is the inverse of the flash erase value (``0x00`` for an erase value of
``0xFF``). Programming the erase value itself would not change the content of a flash that needs
an explicit erase.

The operation is not atomic, but it is safe against power loss: if it is interrupted, the entry is
already deleted and calling :c:func:`zms_delete_physical` again completes the erasure. Areas that
were already overwritten are not written again.

The scrub writes some memory cells a second time during the current write cycle of their sector.
To keep the cycle count a valid estimation of the wear, this extra write is added to the cycle
count of the sector when the sector is erased by garbage collection. The sector is then recycled
with a cycle count increased by 2 instead of 1, whatever the number of entries that were erased
physically in it, because every cell is overwritten at most once per cycle.
A sector holding overwritten data is recognized by the garbage collection, which scans all its
ATEs anyway: an ATE made only of the overwritten value cannot be a valid one. The garbage
collection stores the result in its ``gc_done`` ATE, so that the extra write is also counted if the
mount has to complete an interrupted erase of the sector. With :kconfig:option:`CONFIG_ZMS_ID_64BIT`
the cycle counter is the ``uint8_t`` counter of the empty ATE, which is incremented twice.
An erasure that was interrupted is counted once :c:func:`zms_delete_physical` has been called
again and completed it.

Sectors recycled by garbage collection
--------------------------------------

On a device that does not erase sectors, the erase of a sector that garbage collection recycles
does nothing: the data and the ATEs of the entries that were deleted or moved stay in the cells.
The new cycle of the sector overwrites some of them, but not all, and the ATEs that designated
the remaining data can be overwritten, so :c:func:`zms_delete_physical` could no longer find it.
When :kconfig:option:`CONFIG_ZMS_PHYSICAL_DELETE` is enabled, the garbage collection therefore
overwrites the sector that it recycles, from its first byte to the ATE area, with the inverse of the
erase value. Afterwards, no cell of a sector holds anything that does not belong to its current
cycle, which bounds the time during which data stays readable, whatever the entry it belongs to and
however it was deleted. This is done by the erase of the sector, after its live entries were moved:

* The two header ATEs of the sector are not overwritten. The mount needs them to complete an
  interrupted garbage collection.
* A write block that is already overwritten, or that holds the erase value only, is not written.
  A block that mixes both values holds data and is overwritten.
* The garbage collection records in its ``gc_done`` ATE that the sector is overwritten, before it
  starts to overwrite it. If the power is lost, the mount completes the erase, overwrites
  what is left and accounts for the extra write, as for an uninterrupted garbage collection.
* Every recycle of a sector increases its cycle count by 2 instead of 1, because each cell is
  written once more per cycle. Cells that :c:func:`zms_delete_physical` already overwrote are
  not written again, so the count is the same whether or not the function was used.
  A sector then supports half as many recycles, which the estimation of
  :ref:`zms_device_lifetime_calculator` does not take into account.

The wipe done by :c:func:`zms_clear` overwrites the sectors in the same way, and adds the extra
write to their cycle count.

Devices that erase sectors do not need this, as the erase removes the data. A sector that was
recycled by a ZMS without this option still holds what its former cycle left until it is
recycled again.

Erasing only the old versions
-----------------------------

:c:func:`zms_delete_physical_hist` takes the number of old versions to erase. With ``-1`` it is
:c:func:`zms_delete_physical`. Otherwise the entry stays alive and its newest version is not
touched: the data and then the ATE of the older versions are overwritten, starting with the
one that precedes the newest version. ``0`` erases all of them and a positive value erases at
most that number, so the older versions that remain can still be read with
:c:func:`zms_read_hist`. If the newest state of the entry is a delete, it stays and all the
versions before it are old ones. The same scan is used, from the newest sector to the oldest
one, so that the newest version is the first one met.

No delete ATE is written in this case, so the end of the data of the sector cannot be kept in
it. A data end marker ATE is written instead. It has the ``ZMS_HEAD_ID``, a zero length and a
flagged ``offset`` field that holds the end of the data, and the mount uses it as it uses the
delete ATE of :c:func:`zms_delete_physical`. It is not written again if the last ATE written is
already a marker for the same end of the data.

.. note::

   - The storage must accept programming an already written location without an erase. This is
     the case for RRAM and for NOR flash without ECC or write-once words. Otherwise the call
     fails with the error returned by the flash driver.
   - The whole storage is browsed, so the call can take a long time. The lookup cache does not
     speed it up.
   - The delete ATE of the entry stays in the storage, with its ID.
   - A storage on which :c:func:`zms_delete_physical` or :c:func:`zms_delete_physical_hist` was
     used must not be mounted again by a ZMS that does not have them. Such a ZMS does not know the
     end of the data kept in the delete ATE and in the marker ATE. If the entry that was erased
     held the last data of the open sector, it writes new data over the overwritten bytes. This
     corrupts the data on devices that need an erase before a location can be written again, and
     it is harmless on devices that can be overwritten freely. A storage written by a ZMS
     without these functions can be mounted by one that has them.
   - On devices that do not erase sectors, the garbage collection is slower and the cells of the
     storage wear twice as fast as without :kconfig:option:`CONFIG_ZMS_PHYSICAL_DELETE`, as every
     recycled sector is overwritten. This does not depend on the use of the functions.

ZMS entry enumeration (iterator API)
====================================

Applications can enumerate stored entries without supplying a predefined list of IDs.
This is useful when IDs are derived from payload data (for example packed addresses) and the
application does not keep a separate index in flash.

This API family is generally used at boot, when the application rebuilds its in-memory state from
the ID/length metadata persisted in ZMS.

The iterator API consists of:

- :c:func:`zms_iter_init` to initialize iterator state.
- :c:func:`zms_iter_init_with_config` to initialize iterator state with optional ID mask and
  inclusive ID range and predicate filters.
- :c:func:`zms_iter_next` to retrieve one live entry (unique ID) at a time.
- :c:func:`zms_iter_next_all` to retrieve all matching entries (full history, including delete markers).

Choosing between :c:func:`zms_iter_next` and :c:func:`zms_iter_next_all`
--------------------------------------------------------------------------

- :c:func:`zms_iter_next` returns unique live ``(id, len)`` pairs:

  - Sector/header entries are skipped.
  - Delete markers (entries with ``len == 0``) are skipped.
  - If the same ID appears multiple times in storage history, only the newest valid occurrence is
    returned.
  - To guarantee uniqueness, ZMS checks for newer entries of each candidate ID, which can require
    additional scanning.

- :c:func:`zms_iter_next_all` is faster and returns all matching ``(id, len)`` pairs as encountered:

  - Historical entries for the same ID are returned.
  - Delete markers (entries with ``len == 0``) are returned.
  - No uniqueness filtering is performed.
  - The application is responsible for filtering/compacting the returned pairs according to its
    own policy.

  Use :c:func:`zms_iter_init_with_config` when you want to enumerate only IDs matching a bitmask,
  a specific inclusive ID range, a predicate callback, or any combination of those filters.

Iterator return values
----------------------

Calling either :c:func:`zms_iter_next` or :c:func:`zms_iter_next_all` returns:

- ``1`` when an entry is found; output arguments contain ID and data length.
- ``0`` when there are no more entries to enumerate.
- Negative errno on error (for example ``-EINVAL``, ``-EIO``, ``-ENXIO``).

The iterator always reports metadata (ID and length). In addition, when the caller provides a
non-NULL ``data`` buffer, the iterator also copies the entry's content directly into it, but
only for entries small enough to be stored inside the ATE. For larger entries, or when no
buffer is provided, the data must be read explicitly using :c:func:`zms_read` for the latest
value, or :c:func:`zms_read_hist` for older revisions.

.. _zms_iterator_concurrency:

Concurrency and snapshot behavior
---------------------------------

The iterator captures a traversal boundary when :c:func:`zms_iter_init` is called.
Entries written after initialization are not part of that traversal.

Do not call :c:func:`zms_write` (including delete operations) on the same :c:struct:`zms_fs`
between two iterator-step calls (:c:func:`zms_iter_next` or :c:func:`zms_iter_next_all`).
If a write triggers garbage collection while iterating, iterator behavior is undefined.
This rule applies to the thread doing the iteration regardless of locking: taking the lock
described below only keeps *other* threads from writing during the traversal.

Locking out concurrent writers
------------------------------

:c:struct:`zms_fs` exposes its internal write lock as a plain ``struct k_mutex zms_lock``
field. :c:func:`zms_write` and :c:func:`zms_delete` take this mutex internally for the
duration of the write. An application with multiple threads sharing the same
:c:struct:`zms_fs` can hold this same mutex across an entire iteration to block writes
from *other* threads for as long as the traversal boundary must stay valid:

.. code-block:: c

  k_mutex_lock(&fs.zms_lock, K_FOREVER);

  rc = zms_iter_init(&fs, &iter);
  /* ... */

  while ((rc = zms_iter_next(&fs, &iter, &id, &len, NULL, 0)) == 1) {
    /* ... */
  }

  k_mutex_unlock(&fs.zms_lock);

Usage example
-------------

.. code-block:: c

  struct zms_iter iter;
  bool predicate_id_not_2(zms_id_t id)
  {
    return id != (zms_id_t)2;
  }

  struct zms_iter_config iter_config = {
    .mask_id = (zms_id_t)0x03,
    .min_id = (zms_id_t)0x01,
    .max_id = (zms_id_t)0x03,
    .use_mask = true,
    .use_range = true,
    .use_predicate = true,
    .predicate_func = predicate_id_not_2,
  };
  zms_id_t id;
  size_t len;
  uint8_t data[ZMS_DATA_IN_ATE_SIZE];
  int rc;

  /* Block writes from other threads for the duration of the traversal. */
  k_mutex_lock(&fs.zms_lock, K_FOREVER);

  rc = zms_iter_init_with_config(&fs, &iter, &iter_config);
  if (rc) {
    /* handle error */
  }

  while ((rc = zms_iter_next(&fs, &iter, &id, &len, data, sizeof(data))) == 1) {
    /* id: entry ID matching configured mask/range/predicate, len: current stored size */
    /* data: filled with the entry's content when it is small enough to be
     * stored directly inside the ATE; otherwise left untouched, in which case
     * zms_read() must be used to fetch it.
     */
    printk("id=0x%llx len=%zu\n", (unsigned long long)id, len);
  }

  k_mutex_unlock(&fs.zms_lock);

  if (rc < 0) {
    /* handle iterator error */
  }

The optional ``data``/``data_len`` arguments can be set to ``NULL``/``0`` when only the
``(id, len)`` pairs are needed. When a buffer is provided, only the data that ZMS stores
directly inside the ATE is copied; larger entries must still be retrieved with
:c:func:`zms_read`.

Zero-initialize :c:struct:`zms_iter_config` or leave ``use_mask``, ``use_range``, and
``use_predicate`` disabled to keep the default behavior: accept all IDs and the full
``zms_id_t`` range.

To determine how many revisions exist for an ID returned by the iterator,
call :c:func:`zms_read_hist` with increasing ``cnt`` until ``-ENOENT`` is returned.

ZMS free space calculation
==========================

ZMS can also return the free space remaining in the partition.
However, this operation is very time-consuming as it needs to browse through all valid ATEs
in all sectors of the partition and for each valid ATE try to find if an older one exists.
It is not recommended for applications to use this function often, as it is time-consuming and
could slow down the calling thread.

The cycle counter
=================

Each sector has a lead cycle counter which is a ``uint8_t`` that is used to validate all the other
ATEs.
The lead cycle counter is stored in the empty ATE.
To become valid, an ATE must have the same cycle counter as the one stored in the empty ATE.
Each time an ATE is moved from a sector to another it must get the cycle counter of the
destination sector.
To erase a sector, the cycle counter of the empty ATE is incremented and a single write of the
empty ATE is done.
All the ATEs in that sector become invalid.

Closing sectors
===============

To close a sector a close ATE is added at the end of the sector and it must have the same cycle
counter as the empty ATE.
When closing a sector, all the remaining space that has not been used is filled with garbage data
to avoid having old ATEs with a valid cycle counter.

Triggering garbage collection
=============================

Some applications need to make sure that storage writes have a maximum defined latency.
When calling ZMS to make a write, the current sector could be almost full such that ZMS needs to
trigger the GC to switch to the next sector.
This operation is time-consuming and will cause some applications to not meet their real time
constraints.
ZMS adds an API for the application to get the current remaining free space in a sector.
The application could then decide when to switch to the next sector if the current one is almost
full. This will of course trigger the garbage collection operation on the next sector.
This will guarantee the application that the next write won't trigger the garbage collection.

ATE (Allocation Table Entry) structure
======================================

An entry uses 16 bytes to encode its information.
The exact structure is determined by ATE format which can be selected for a given application.

ZMS defines multiple ATE formats tailored for different feature sets. At runtime, it recognizes
the format using the metadata field in empty ATEs, which has the same byte position in all formats.

.. table:: Entry format for 32-bit IDs

   +-----+----------+--+--+--+--+--+--+--+--+---+---+---+---+---+---+
   | 0   | 1        | 2| 3| 4| 5| 6| 7| 8| 9| 10| 11| 12| 13| 14| 15|
   +=====+==========+==+==+==+==+==+==+==+==+===+===+===+===+===+===+
   |     |          |     |           | data (if len <= 8)          |
   |     |          |     |           +-------------+---------------+
   | crc8| cycle_cnt| len | id        |             | data_crc      |
   |     |          |     |           | offset      +---------------+
   |     |          |     |           |             | metadata      |
   +-----+----------+-----+-----------+-------------+---------------+

This is the default format which is captured in the API documentation for :c:struct:`zms_ate`.
The ``data_crc`` is optionally included to integrity-check data stored at the top of the sector.

.. note:: The CRC of the data is checked only when a full read of the data is made.
   The CRC of the data is not checked for a partial read, as it is computed for the whole element.

.. warning:: Enabling the CRC feature on previously existing ZMS content that did not have it
   enabled will make all existing data invalid.

.. table:: Entry format for 64-bit IDs

   +-----+----------+--+--+--+--+--+--+--+--+---+---+----+----+----+----+
   | 0   | 1        | 2| 3| 4| 5| 6| 7| 8| 9| 10| 11| 12 | 13 | 14 | 15 |
   +=====+==========+==+==+==+==+==+==+==+==+===+===+====+====+====+====+
   |     |          |     |                         | data (if len <= 4)|
   |     |          |     |                         +-------------------+
   | crc8| cycle_cnt| len | id                      | offset            |
   |     |          |     |                         +-------------------+
   |     |          |     |                         | metadata          |
   +-----+----------+-----+-------------------------+-------------------+

This format is selected when :kconfig:option:`CONFIG_ZMS_ID_64BIT` is enabled.

.. warning:: Selecting a different ATE format than the one used by previously existing ZMS content
   will make all existing data invalid.

.. note:: The ZMS backend for :ref:`Settings <settings_api>` does not support this format.

Available space for user data (key-value pairs)
***********************************************

ZMS always needs an empty sector to be able to perform the garbage collection (GC).
So, if we suppose that 4 sectors exist in a partition, ZMS will only use 3 sectors to store
key-value pairs and keep one sector empty to be able to perform GC.
The empty sector will rotate between the 4 sectors in the partition.

.. note:: The maximum single data length that can be written at once in a sector is 64K
   (this could change in future versions of ZMS).

Small data values
=================

Values which are sufficiently small will be stored within the entry (ATE) itself, without
writing data at the top of the sector.
The amount of data that can fit inside the entry depends on its selected format.
See the `ATE structure <#ate-allocation-table-entry-structure>`_ section.

ZMS has an entry size of 16 bytes which means that the maximum available space in a partition to
store data is computed in this scenario as:

.. math::

   \small\frac{(NUM\_SECTORS - 1) \times (SECTOR\_SIZE - (5 \times ATE\_SIZE)) \times (DATA\_SIZE)}{ATE\_SIZE}

Where:

``NUM_SECTOR``: Total number of sectors

``SECTOR_SIZE``: Size of the sector

``ATE_SIZE``: 16 bytes

``(5 * ATE_SIZE)``: Reserved ATEs for header and delete items

``DATA_SIZE``: 8 bytes or 4 bytes depending on the ATE format

For example for 4 sectors of 1024 bytes, with the default ATE format, free space for 8-byte length
data is :math:`\frac{3 \times 944 \times 8}{16} = 1416 \, \text{ bytes}`.

Large data values
=================

Values exceeding ``DATA_SIZE`` are stored outside of the ATE at the top of the sector.
In this case, it is hard to estimate the free available space, as this depends on the size of
the data. But we can take into account that for N bytes of data added at the top of the sector,
an additional 16 bytes of ATE must be added at the bottom of the sector, which adds up to
:math:`N + 16` bytes for the key-value pair.

Let's take an example:

For a partition that has 4 sectors of 1024 bytes and for data size of 64 bytes.
Only 3 sectors are available for writes with a capacity of 944 bytes each,
which makes it possible to store 11 key-value pairs in each sector (:math:`\frac{944}{64 + 16}`).
Total data that could be stored in this partition for this case is :math:`11 \times 3 \times 64 = 2112 \text{ bytes}`.

.. only:: html

  .. raw:: html
     :file: zms-calculator-common.html

.. _zms_available_space_calculator:

Available space calculator
==========================

.. only:: html

  .. raw:: html
     :file: available-space-calculator.html

Wear leveling
*************

This storage system is optimized for devices that do not require an erase.
Storage systems that rely on an erase value (NVS as an example) need to emulate the erase with
write operations. This causes a significant decrease in the life expectancy of these devices
as well as more delays for write operations and initialization of the device when it is empty.
ZMS uses a cycle count mechanism that avoids emulating erase operations for these devices.
It also guarantees that every memory location is written only once for each cycle of sector write.
The only exception is the data erased by :c:func:`zms_delete_physical` and the sectors overwritten
by the garbage collection, which are accounted for in the cycle count when
:kconfig:option:`CONFIG_ZMS_PHYSICAL_DELETE` is enabled.

As an example, to erase a 4096-byte sector on devices that do not require an erase operation
using NVS, 256 flash writes must be performed (supposing that ``write-block-size`` = 16 bytes), while
using ZMS, only 1 write of 16 bytes is needed. This operation is 256 times faster in this case.

The garbage collection operation also reduces the memory cell life expectancy as it performs write
operations when moving blocks from one sector to another.
To make the garbage collector not affect the life expectancy of the device it is recommended
to dimension the partition appropriately. Its size should be the double of the maximum size of
data (including headers) that could be written in the storage.

See `Available space for user data <#available-space-for-user-data-key-value-pairs>`_.

Device lifetime calculation
===========================

Storage devices, whether they are classical flash or new technologies like RRAM/MRAM, have a
limited life expectancy which is determined by the number of times memory cells can be
erased/written.
Flash devices are erased one page at a time as part of their functional behavior (otherwise
memory cells cannot be overwritten), and for storage devices that do not require an erase
operation, memory cells can be overwritten directly.

A typical scenario is shown here to calculate the life expectancy of a device:
Let's suppose that we store a 4-byte variable using the same ID but its content changes every
minute. The partition has 4 sectors with 1024 bytes each.
Each write of the variable requires 16 bytes of storage.
As we have 944 bytes available for ATEs for each sector, and because ZMS is a fast-forward
storage system, we are going to rewrite the first location of the first sector after
:math:`\frac{(944 \times 4)}{16} = 236 \text{ minutes}`.

In addition to the normal writes, the garbage collector will move the data that is still valid
from old sectors to new ones.
As we are using the same ID and a big partition size, no data will be moved by the garbage
collector in this case.
For storage devices that can be written 20 000 times, the storage will last about
4 720 000 minutes (~9 years).

To make a more general formula we must first compute the effective used size in ZMS by our
typical set of data.
For ID/data pairs with `small data <#small-data-values>`_, ``effective_size`` is ``16`` bytes,
while for `large data <#large-data-values>`_, ``effective_size`` is ``16 + sizeof(data)`` bytes.
Let's suppose that ``total_effective_size`` is the total size of the data that is written in
the storage and that the partition is sized appropriately (double of the effective size) to avoid
having the garbage collector moving blocks all the time.

The expected lifetime of the device in minutes is computed as:

.. math::

   \small\frac{(SECTOR\_EFFECTIVE\_SIZE \times SECTOR\_NUMBER \times MAX\_NUM\_WRITES)}{(TOTAL\_EFFECTIVE\_SIZE \times WR\_MIN)}

Where:

``SECTOR_EFFECTIVE_SIZE``: The sector size - header size (80 bytes)

``SECTOR_NUMBER``: The number of sectors

``MAX_NUM_WRITES``: The life expectancy of the storage device in number of writes

``TOTAL_EFFECTIVE_SIZE``: Total effective size of the set of written data

``WR_MIN``: Number of writes of the set of data per minute

.. _zms_device_lifetime_calculator:

Device lifetime calculator
==========================

.. only:: html

  .. raw:: html
     :file: device-lifetime-calculator.html

Features
********

ZMS has introduced many features compared to existing storage system like NVS and will evolve
from its initial version to include more features that satisfies new technologies requirements
such as low latency and bigger storage space.

Existing features
=================

Version 1
---------

- Supports storage devices that do not require an erase operation (only one write operation
  to invalidate a sector)
- Supports large partition and sector sizes (64-bit address space)
- Supports 32-bit IDs and 64-bit IDs
- Small data values are stored in the ATE itself
- Built-in data CRC32 (included in the ATE)
- Versioning of ZMS (to handle future evolutions)
- Supports large ``write-block-size`` (only for platforms that need it)
- Supports multiple ATE formats to satisfy the requirements of different applications
- Supports forced mount recovery via :c:func:`zms_mount_force` (automatic partition wipe
  and reinitialization on mount failure)
- Supports a lookup cache to speed up repeated ID lookups with optional per-instance cache
  configuration to customize the cache size on a per-partition basis
- Supports live-entry enumeration without predeclared ID lists via
  :c:func:`zms_iter_init` and :c:func:`zms_iter_next`

Future features
===============

- Add the possibility to mount multiple filesystems with different ATE formats
  (currently, all filesystems in the same application must use the same format)
- Add the possibility to skip garbage collector for some application usage where ID/value pairs
  are written periodically and do not exceed half of the partition size (there is always an old
  entry with the same ID).
- Divide IDs into namespaces and allocate IDs on demand from application to handle collisions
  between IDs used by different subsystems or samples.
- Add the possibility to retrieve the wear out value of the device based on the cycle count value
- Add a recovery function that can recover a storage partition if something went wrong
- Add a library/application to allow migration from NVS entries to ZMS entries

ZMS and other storage systems in Zephyr
=======================================

This section describes ZMS in the wider context of storage systems in Zephyr (not full filesystems,
but simpler, non-hierarchical ones).
Today Zephyr includes at least two other systems that are somewhat comparable in scope and
functionality: :ref:`NVS <nvs_api>` and :ref:`FCB <fcb_api>`.
Which one to use in your application will depend on your needs and the hardware you are using,
and this section provides information to help make a choice.

- If you are using devices that do not require an erase operation like RRAM or MRAM, :ref:`ZMS <zms_api>` is definitely the
  best fit for your storage subsystem as it is designed to avoid emulating erase operation using
  large block writes for these devices and replaces it with a single write call.
- For devices that have a large ``write_block_size`` and/or need a sector size that is different than the
  classical flash page size (equal to erase_block_size), :ref:`ZMS <zms_api>` is also the best fit as there is
  the possibility to customize these parameters and add the support of these devices in ZMS.
- For classical flash technology devices, :ref:`NVS <nvs_api>` is recommended as it has low footprint (smaller
  ATEs and smaller header ATEs). Erasing flash in NVS is also very fast and do not require an
  additional write operation compared to ZMS.
  For these devices, NVS reads/writes will be faster as well than ZMS as it has smaller ATE size.
- If your application needs more than 64K IDs for storage, :ref:`ZMS <zms_api>` is recommended here
  because the ID field is up to 64-bit.
- If your application is working in a FIFO mode (First-in First-out) then :ref:`FCB <fcb_api>` is
  the best storage solution for this use case.

More generally to make the right choice between NVS and ZMS, all the blockers should be first
verified to make sure that the application could work with one subsystem or the other, then if
both solutions could be implemented, the best choice should be based on the calculations of the
life expectancy of the device described in this section: `Wear leveling <#wear-leveling>`_.

Recommendations to increase performance
***************************************

Sector size and count
=====================

- The total size of the storage partition should be set appropriately to achieve the best
  performance with ZMS.
  All the information regarding the effectively available free space in ZMS can be found
  in the documentation. See `Available space for user data <#available-space-for-user-data-key-value-pairs>`_.
  It's recommended to choose a storage partition size that is double the size of the key-value pairs
  that will be written in the storage.
- The sector size needs to be set such that a sector can fit the maximum data size that will be
  stored.
  Increasing the sector size will slow down the garbage collection operation and make it occur
  less frequently.
  Decreasing its size, on the opposite, will make the garbage collection operation faster but also
  occur more frequently.
- For some subsystems like :ref:`Settings <settings_api>`, all path-value pairs are split into two ZMS entries (ATEs).
  The headers needed by the two entries should be accounted for when computing the needed storage
  space.
- Using `small data values <#small-data-values>`_ can increase the performance, as this data is
  written within the entry.
  For example, for the :ref:`Settings <settings_api>` subsystem, choosing a path name that is
  less than or equal to 8 bytes can make reads and writes faster.

Cache size
==========

- When using the ZMS API directly, the recommendation for the cache size is to make it at least
  equal to the number of different entries that will be written in the storage.
- Each additional cache entry will add 8 bytes to your RAM usage. Cache size should be carefully
  chosen.
- If you use ZMS through :ref:`Settings <settings_api>`, you have to take into account that each Settings entry is
  divided into two ZMS entries. The recommendation for the cache size is to make it at least
  twice the number of Settings entries.

Manual per-instance cache
=========================

When :kconfig:option:`CONFIG_ZMS_LOOKUP_CACHE_MANUAL` is enabled, each :c:struct:`zms_fs`
instance can provide its own lookup cache buffer instead of using the global
:kconfig:option:`CONFIG_ZMS_LOOKUP_CACHE_SIZE` setting.

Call :c:func:`zms_set_lookup_cache` before :c:func:`zms_mount` to assign the cache buffer for
that instance. If no buffer is assigned, the lookup cache remains disabled for that
:c:struct:`zms_fs` instance.

.. code-block:: c

	static struct zms_fs zms_a;
	static struct zms_fs zms_b;
	static uint64_t zms_a_cache[512];
	static uint64_t zms_b_cache[32];

	zms_set_lookup_cache(&zms_a, zms_a_cache, ARRAY_SIZE(zms_a_cache));
	zms_set_lookup_cache(&zms_b, zms_b_cache, ARRAY_SIZE(zms_b_cache));

ID size
=======

- The 64-bit ID space is expected to be larger than necessary for most applications.
  Unless you have a particular need for this, it's recommended to stick with 32-bit IDs.
  This is expected to have a slight impact on code size and performance, even on 64-bit systems,
  because the byte position of IDs in storage is not aligned to an 8-byte boundary.

ZMS provisioning data generation
********************************

For products that need pre-loaded key-value data at manufacturing or first boot,
ZMS provides a build-time provisioning generator script:
``scripts/build/gen_zms_provision_data.py``.

Purpose
=======

The script generates ZMS-formatted provisioning data and exports it as an Intel HEX image.
This allows an application to start with pre-populated ZMS entries, without writing them
at runtime.

Typical use cases include:

- Device identity records
- Per-device calibration values
- Production configuration values

How it is used
==============

The script takes ZMS layout parameters (storage base address, storage size, write block
size, and sector size) and one or more data sources:

- ``-i`` for a text file containing ID/data pairs
- ``-d`` for inline ID/data pairs

It always produces a standalone provisioning-only image; it does not merge with an
application HEX file itself. To flash both together, merge the result with the application
HEX file separately, e.g. using ``scripts/build/mergehex.py``.

If no input data is provided using ``-i`` or ``-d`` then only the sector headers will be generated.

By default the script generates 32-bit IDs. Use ``--id-size 64`` when the application is built
with :kconfig:option:`CONFIG_ZMS_ID_64BIT`; ZMS cannot mount an image whose ID size does not
match its configuration.

Example workflow
================

1. Generate a raw provisioning image:

.. code-block:: shell

   python3 ${ZEPHYR_BASE}/scripts/build/gen_zms_provision_data.py \
     -f <storage_base_hex> \
     -s <storage_size_hex> \
     -w <write_block_size> \
     -c <sector_size_hex> \
     -i <input_data_file> \
     -o provisioned_raw.hex

2. Merge it with an application image:

.. code-block:: shell

   python3 ${ZEPHYR_BASE}/scripts/build/mergehex.py \
     provisioned_raw.hex zephyr.hex \
     -o zephyr_with_provision.hex

Sample
======

See :zephyr:code-sample:`zms-provisioning` for a complete sample that integrates
``gen_zms_provision_data.py`` into the build, merges the result with the application
image, and configures ``west flash`` to program the provisioned image.

API Reference
*************

The ZMS API is provided by ``zms.h``:

.. doxygengroup:: zms_data_structures

.. doxygengroup:: zms_high_level_api

.. comment
   not documenting .. doxygengroup:: zms
