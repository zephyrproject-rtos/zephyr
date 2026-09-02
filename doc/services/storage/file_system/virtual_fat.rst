Virtual FAT
###########

Virtual FAT implements a FAT12/FAT16 file system for use with USB MSC.

In contrast to a typical mass-storage device, with virtual FAT, the MCU "owns"
the file system. The host cannot make any changes to the file system itself,
like creating, modifying, or deleting files and directories. Any writes to
boot-sector, FAT, or root directory will be discarded. This includes attempts
to format the volume. The MCU has no possibility to inform the host about
failure of these writes. Depending on the caching behavior of the host, it
will get out of sync with the actual state of the file system on the MCU, if
any of these unsupported operations are attempted.
After remounting, the file system appears as it did originally.

Despite these limitations, there are two main use-cases for virtual FAT:

Receiving data from the host, e.g. the image file for a firmware update.
========================================================================

For receiving data from the host, the MCU application can register a callback
on a write. The application then receives the data and an offset corresponding
to the FAT data sector. Only writes to unallocated data sectors trigger the callback.
Writes to boot-sector, FAT and root directory, as well as writes to existing
files, are ignored.

There are some important limitations:

* MSC does not guarantee that data is written in order, even if it might often
  work that way in practice. Therefore the application must have a way to handle
  out-of-order writes, for example by using the UF2 file format.
* Written data cannot be read back.
* There is no way for the MCU to inform the host about application errors during the write.
* There is no distinction for writes of different files or even directories,
  the MCU only receives the sector info and the raw data. In particular, a host
  OS might already write some data upon mounting the disk, so it is typically
  necessary to implement some kind of parsing to detect intended writes.

Presenting data to the host in an easy-to-read format, such as version information or log files.
================================================================================================

There are again some limitations:

* After the host mounts the MSC, the MCU must not change the contents of the
  registered files until the host unmounts the disk.
* All files are essentially read-only; the host can never modify them,
  regardless of the file system attributes. If the host attempts to modify a
  file, the changes will be discarded.
