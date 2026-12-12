.. _nxp_sb_dfu:

NXP SB container staging
########################

Overview
********

NXP parts that boot from an SB (secure-binary) container apply an update through their own
boot code. An SB file is a signed, encrypted list of commands that the boot ROM executes, and
the ROM itself writes the firmware it carries. :ref:`dfu` does not describe that scheme,
because no MCUboot bootloader, secondary slot or swap is involved.

The NXP SB staging subsystem (:kconfig:option:`CONFIG_NXP_SB`) covers the part an
application plays in such an update:

* stage an opaque SB container byte for byte in a dedicated flash partition,
* refuse something that is not a container of the expected format before any flash is
  written,
* tell the boot loader where the container is and that it must run it on the next boot, and
* read back the outcome the boot loader recorded once the device has restarted.

The application never decrypts, authenticates or executes the container, and never parses
its payload. It only inspects the leading, unencrypted bytes of the container header, to
catch a wrong or truncated file early.

Update flow
***********

A complete update is:

1. :c:func:`nxp_sb_erase` erases the staging area. It also abandons an upload in progress.
2. :c:func:`nxp_sb_write` appends container bytes. The first bytes are buffered in RAM, and
   as soon as the header is complete it is validated. Nothing is written to flash before
   that.
3. :c:func:`nxp_sb_commit` checks that the whole container arrived and that the staged
   header is the one that was validated, then asks the boot loader backend to run the
   container at the next reset.
4. The application resets the device. See `Reset policy`_: this subsystem never resets on
   its own.
5. On the next boot the boot ROM runs the container before the application starts and
   records its outcome.
6. :c:func:`nxp_sb_get_result` reads that outcome.

:c:func:`nxp_sb_cancel` withdraws the request after step 3 and leaves the staged container
in place, so it can be committed again.

:c:func:`nxp_sb_get_status` reports the state of the session:

.. table::
    :align: center

    +---------------+---------------------------------------------------+
    | State         | Meaning                                           |
    +===============+===================================================+
    | ``idle``      | Nothing staged.                                   |
    +---------------+---------------------------------------------------+
    | ``uploading`` | Container bytes accepted. The header may still be |
    |               | incomplete in a session that has just started.    |
    +---------------+---------------------------------------------------+
    | ``committed`` | Container handed to the boot loader.              |
    +---------------+---------------------------------------------------+
    | ``error``     | Container refused. Erase before trying again.     |
    +---------------+---------------------------------------------------+

The session lives in RAM. The bytes already in the staging flash survive a reset, but the
session does not: after a reset the next upload starts again at offset 0 and erases what
the previous one left. Commit a container in the boot that received it.

Reset policy
************

Committing stores a request. The reset that makes the boot loader act on it belongs to the
application, which may still have a protocol response to send, settings to write or a
transfer to finish. For that reason :c:func:`nxp_sb_commit` resets nothing, and neither does
any protocol layer built on this API. The application calls :c:func:`sys_reboot`, or the
reset comes from outside: the shell's ``kernel reboot cold``, the MCUmgr ``os`` reset
command, or an operator.

One attempt per container
*************************

The boot loader is offered a staged container once. A backend reads the outcome the boot
loader recorded, keeps it for the rest of that boot and discards the request. A container the
boot loader refused therefore does not come back on the next reset. The device is idle again
and a new container has to be uploaded. That keeps a failed update from turning into a loop
of reset, boot loader, reset.

How long an outcome stays readable is up to the backend. A request with no outcome at all,
because the device was reset or lost power before the boot loader got to it, stays in place
and the boot loader still runs that container once.

Staging area
************

The staging partition is selected by the ``zephyr,nxp-sb-staging`` chosen node. Its write
block and erase block sizes are read from the flash map, so the subsystem needs
:kconfig:option:`CONFIG_FLASH`, :kconfig:option:`CONFIG_FLASH_MAP`,
:kconfig:option:`CONFIG_STREAM_FLASH` and :kconfig:option:`CONFIG_FLASH_PAGE_LAYOUT`.
The partition must not be the ``zephyr,code-partition``, which a build assertion checks.

.. code-block:: devicetree

    / {
            chosen {
                    zephyr,nxp-sb-staging = &sb_staging_partition;
            };

            partitions {
                    compatible = "fixed-partitions";
                    #address-cells = <1>;
                    #size-cells = <1>;

                    sb_staging_partition: partition@7a000 {
                            label = "sb_staging";
                            reg = <0x0007a000 DT_SIZE_K(424)>;
                    };
            };
    };

The partition must be at least as large as the largest container the product ships.
Received data is accumulated in a buffer of :kconfig:option:`CONFIG_NXP_SB_BUF_SIZE`
bytes. The size must be a multiple of the write block size of the staging flash and at
least the header size, so that the staged header can be read back and compared when the
container is committed. Build assertions check both.

Data is erased on demand: before each write, the erase blocks (flash sectors, 8 KiB on
MCX W71) that the data lands in are erased if they are not already. A transfer therefore
never waits for the erase of the whole partition, and a flash write phrase is never
programmed twice.

Header-first validation
***********************

The format code validates the fixed, unencrypted prefix of the container as soon as it has
been received, before any container byte is written to the staging area. A container that
fails the check is refused with ``-EBADMSG``, the session moves to ``error``, and the
client has to start over instead of pushing the rest of the file. SB3.1 is the only format
today.

The SB3.1 prefix is read field by field at these offsets (little endian, as written by
NXP SPSDK):

.. code-block:: none

    offset  size  field
    0x00    4     magic "sbv3"
    0x04    2     version minor
    0x06    2     version major
    0x08    4     flags
    0x0C    4     block count
    0x10    4     block size (292 for SHA256, 308 for SHA384)
    0x14    8     timestamp
    0x1C    4     firmware version
    0x20    4     image total length (length of block 0, the header block)
    0x24    4     image type (6 = normal, 7 = NXP container)
    0x28    4     certificate block offset
    0x2C    16    description

The checks are: magic equal to ``sbv3``, version exactly 3.1, a block size that matches a
known hash length (292 or 308 bytes), at least one command block, a header block long
enough to carry its own hash, a header block no larger than the announced container, and a
geometry that does not overflow 32 bits. An unexpected image type, or a container size that
differs from the header block plus the command blocks, is logged as a warning. The boot ROM
authenticates the payload, and a container may carry trailing data that the header does not
count.

Boot loader interface
*********************

How the boot loader is told to run the staged container is specific to the part and its
boot ROM. The core staging code calls four functions, declared in the internal header
``subsys/dfu/nxp_sb/nxp_sb_boot.h``, and exactly one backend provides them. The backend is
selected at build time.

``nxp_sb_boot_get_name()``
    Returns the name of the backend, reported by :c:func:`nxp_sb_get_status`.

``nxp_sb_boot_commit()``
    Stores the address and size of the staged container so the boot loader runs it at the
    next reset. It discards any request or result left by a previous update.

``nxp_sb_boot_get_result()``
    Maps what the boot loader recorded onto :c:enum:`nxp_sb_result`.

``nxp_sb_boot_cancel()``
    Erases the stored request and result.

:c:func:`nxp_sb_erase` also calls ``nxp_sb_boot_cancel()``, because the request points at
the area that is about to be erased.

.. table::
    :align: center

    +----------------------------------------------+-------------------+------------------------------------+
    | Kconfig option                               | Backend name      | Applies to                         |
    +==============================================+===================+====================================+
    | :kconfig:option:`CONFIG_NXP_SB_BOOT_MCXW7X`  | MCX W7x boot ROM  | MCX W71 and MCX W72 (``nxp,msf1``) |
    +----------------------------------------------+-------------------+------------------------------------+

MCX W71 and MCX W72 boot ROM
^^^^^^^^^^^^^^^^^^^^^^^^^^^^

This backend writes the ``OTA_CFG`` sector, which is the fourth 8 KiB sector (index 3) of
the first IFR bank (IFR0), at address ``0x02006000``. IFR0 has no flash device of its own
in devicetree. It belongs to the same flash controller as program flash, and the MCUX flash
driver attaches one Zephyr flash device to that controller for its whole address space, so
the backend uses the ordinary flash API.

.. table::
    :align: center

    +----------+--------------------+---------------------------------------------+
    | Offset   | Field              | Value                                       |
    +==========+====================+=============================================+
    | ``0x00`` | Update available   | ``0x746f4278`` asks the ROM to run          |
    |          |                    | the container                               |
    +----------+--------------------+---------------------------------------------+
    | ``0x10`` | Dump location      | left erased: container in internal flash    |
    |          |                    | ``0x74784578``: container in external flash |
    +----------+--------------------+---------------------------------------------+
    | ``0x18`` | Dump address       | address the container was staged at         |
    +----------+--------------------+---------------------------------------------+
    | ``0x1C`` | File bytes         | container size                              |
    +----------+--------------------+---------------------------------------------+
    | ``0x20`` | FW update status   | written by the ROM:                         |
    |          |                    | ``0x5AC3C35A``: success                     |
    |          |                    | ``0x4412D283``: container refused           |
    |          |                    | ``0x2D61E1AC``: page write failed           |
    |          |                    | erased (``0xFFFFFFFF``): no result          |
    +----------+--------------------+---------------------------------------------+
    | ``0x30`` | Feature unlock key | 16 byte key the ROM requires for            |
    |          |                    | its update path                             |
    +----------+--------------------+---------------------------------------------+

The ``ifr0`` devicetree node gives the base address, size, erase sector and write phrase of
the bank. The one number the backend supplies is which sector carries an update request,
index 3, and a build assertion checks that it lands inside IFR0. Sector 0 of IFR0 is
write-once and sector 2 holds the CMAC and hash table the boot ROM maintains. The field block
above is a packed structure whose size and field offsets are checked against the reference
manual by build assertions. It reaches flash as a single phrase-aligned write once the
sector has been erased.

When the boot ROM acts on a request it erases the request and then writes the status word
that reports the outcome. The backend does not rely on what else the ROM leaves in the sector
after a refusal. It reads the status word as it starts up, remembers it in RAM and erases the
sector, whatever the outcome. That keeps the ROM from running a rejected container after
every reset (see `One attempt per container`_). The outcome stays readable through
:c:func:`nxp_sb_get_result` for the rest of that boot, and :c:func:`nxp_sb_cancel` erases the
sector and forgets the outcome. The sector is only erased when it holds a request or a
status word, because every erase uses up one of its limited erase cycles.

A part with a different sector or field layout, MCX W70 for example, needs its own backend
file with the same four functions and a Kconfig option next to
:kconfig:option:`CONFIG_NXP_SB_BOOT_MCXW7X`. The staging logic and the protocol layers on top
of it stay as they are.

Configuration options
*********************

* :kconfig:option:`CONFIG_NXP_SB` enables the subsystem and requires the flash
  configuration listed above. The reset that runs an update stays with the application, so
  :kconfig:option:`CONFIG_REBOOT` is theirs to enable.
* :kconfig:option:`CONFIG_NXP_SB_BUF_SIZE` is the size of the RAM buffer that accumulates
  received data.
* :kconfig:option:`CONFIG_NXP_SB_BOOT_MCXW7X` selects the MCX W71/MCX W72 boot loader
  backend. It is enabled by default on those parts. Exactly one backend has to provide the
  boot loader functions, so an application on another SoC supplies its own.
* :kconfig:option:`CONFIG_NXP_SB_SHELL` adds the ``nxp_sb`` shell commands.
* :kconfig:option:`CONFIG_NXP_SB_LOG_LEVEL` controls logging, as for any subsystem.

Shell commands
**************

:kconfig:option:`CONFIG_NXP_SB_SHELL` provides a command tree for bring-up and for
recovering a device that no host can reach. It cannot write container data, so that a
device has exactly one staging path:

.. code-block:: console

    uart:~$ nxp_sb status
    staging: capacity 434176 bytes, write block 16, erase block 8192
    session: uploading, accepted 245760, expected 245760, header accepted
    format: SB3.1, boot loader: MCX W7x boot ROM
    boot loader result: none
    uart:~$ nxp_sb erase [len]
    uart:~$ nxp_sb commit
    uart:~$ nxp_sb cancel
    uart:~$ nxp_sb result

``nxp_sb commit`` stores the request with the boot loader. The reset that runs it is the
operator's, most often ``kernel reboot cold`` on the same console. A request that another
protocol already committed is accepted too. ``nxp_sb cancel`` withdraws the request, and
``nxp_sb result`` shows what the boot loader did during this boot.

API reference
*************

.. doxygengroup:: nxp_sb

Notes
*****

* The application does not authenticate the container. The header checks catch a wrong or
  truncated file, but only the boot ROM catches an inauthentic container.
* :c:func:`nxp_sb_erase` with a length only erases from the start of the staging area. It
  clears the head of a bad upload and does not make a partly staged container reusable.
* An update is attempted once. Resetting again does not retry it, and a new upload is needed
  to try another container.
