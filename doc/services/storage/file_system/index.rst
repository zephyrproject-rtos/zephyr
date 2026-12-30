.. _file_system_api:

File Systems
############

Zephyr RTOS Virtual Filesystem Switch (VFS) allows applications to mount multiple
file systems at different mount points (e.g., ``/fatfs`` and ``/lfs``). The
mount point data structure contains all the necessary information required
to instantiate, mount, and operate on a file system. The File system Switch
decouples the applications from directly accessing an individual file system's
specific API or internal functions by introducing file system registration
mechanisms.

In Zephyr, any file system implementation or library can be plugged into or
pulled out through a file system registration API.  Each file system
implementation must have a globally unique integer identifier; use
:c:enumerator:`FS_TYPE_EXTERNAL_BASE` to avoid clashes with in-tree identifiers.

.. code-block:: c

        int fs_register(int type, const struct fs_file_system_t *fs);

        int fs_unregister(int type, const struct fs_file_system_t *fs);

Zephyr RTOS supports multiple instances of a file system by making use of
the mount point as the disk volume name, which is used by the file system library
while formatting or mounting a disk.

A file system is declared as:

.. code-block:: c

	static struct fs_mount_t mp = {
	.type = FS_FATFS,
	.mnt_point = FATFS_MNTP,
	.fs_data = &fat_fs,
	};

where

- ``FS_FATFS`` is the file system type like FATFS or LittleFS.
- ``FATFS_MNTP`` is the mount point where the file system will be mounted.
- ``fat_fs`` is the file system data which will be used by fs_mount() API.



tmpfs
*****

:kconfig:option:`CONFIG_FILE_SYSTEM_TMPFS` provides ``FS_TMPFS``, a file system
that lives entirely in pages mapped on demand: its nodes, the contents of its
files and its own bookkeeping come from :c:func:`k_mem_map` on targets with an
MMU and from page-aligned heap blocks elsewhere, one
:kconfig:option:`CONFIG_TMPFS_PAGE_SIZE` at a time. No device is involved: a
mount starts empty and unmounting releases every page. Files and directories
are supported; a page is only allocated for a part of a file that has been
written, so a sparse file costs what it holds. A mount needs nothing
but a mount point:

.. code-block:: c

	static struct fs_mount_t tmp = {
		.type = FS_TMPFS,
		.mnt_point = "/tmp",
	};

Such a mount may hold :kconfig:option:`CONFIG_TMPFS_DEFAULT_SIZE_PERCENT` percent
of the memory its pages come from, its nodes included: by default half of the page
frames free when it is mounted, or all of the system heap without an MMU. A
``struct fs_tmpfs`` as the mount's ``fs_data`` gives it a size of its own; each
mount has its own bound, reported by :c:func:`fs_statvfs`:

.. code-block:: c

	static struct fs_tmpfs run_opts = {
		.size = 256 * 1024,
	};

	static struct fs_mount_t run = {
		.type = FS_TMPFS,
		.mnt_point = "/run",
		.fs_data = &run_opts,
	};

Samples
*******

Samples for the VFS are mainly supplied in ``samples/subsys/fs``, although various examples of the
VFS usage are provided as important functionalities in samples for different subsystems.
Here is the list of samples worth looking at:

- :zephyr:code-sample:`fs` is an example of FAT file system usage with SDHC media;
- :zephyr:code-sample:`shell-fs` is an example of Shell fs subsystem, using internal flash partition
  formatted to LittleFS;
- :zephyr:code-sample:`usb-mass` example of USB Mass Storage device that uses FAT FS driver with RAM
  or SPI connected FLASH, or LittleFS in flash, depending on the sample configuration.

API Reference
*************

.. doxygengroup:: file_system_api
