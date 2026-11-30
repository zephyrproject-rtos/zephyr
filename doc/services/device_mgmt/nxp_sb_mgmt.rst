.. _nxp_sb_mgmt_group:

NXP SB staging management group
###############################

Overview
********

This MCUmgr group stages an NXP SB (secure-binary) container in the staging partition of a
device and hands it to the boot loader, which executes the container on the next boot. It
is a thin protocol layer over :ref:`nxp_sb_dfu`: it decodes CBOR, calls the staging API,
and maps the returned error codes onto group specific SMP errors. It touches no flash
itself, and it has nothing to do with MCUboot image slots, so it can be used together with,
or instead of, :ref:`mcumgr_smp_group_1`.

The group is enabled with :kconfig:option:`CONFIG_MCUMGR_GRP_NXP_SB` and uses the fixed
group id ``62``. That is a Zephyr-specific id in the reserved range, counting down from the
start of the user range at ``64`` (see :ref:`mcumgr_smp_protocol_group_ids`), so it cannot
collide with a user-defined group. With
:kconfig:option:`CONFIG_MCUMGR_GRP_ENUM_DETAILS_NAME` the group is listed by the
enumeration group under the name ``nxp sb``.

Commands
********

.. table::
    :align: center

    +-------+----------------+----------------+-----------------------------+
    | ID    | Command        | Request keys   | Response keys               |
    +=======+================+================+=============================+
    | ``0`` | status (read)  | (none)         | cap, off, exp, state, blk,  |
    |       |                |                | erase, fmt, boot, res       |
    +-------+----------------+----------------+-----------------------------+
    | ``1`` | upload (write) | off, data, len | off                         |
    +-------+----------------+----------------+-----------------------------+
    | ``2`` | erase (write)  | len            | off                         |
    +-------+----------------+----------------+-----------------------------+
    | ``3`` | commit (write) | (none)         | off, res                    |
    +-------+----------------+----------------+-----------------------------+
    | ``4`` | result (read)  | (none)         | res                         |
    +-------+----------------+----------------+-----------------------------+
    | ``4`` | result (write) | clear          | res                         |
    +-------+----------------+----------------+-----------------------------+


Status command
**************

Read only. Reports the geometry of the staging area, the state of the session, and the
result of the last update as far as the boot loader backend can tell. A backend that cannot
report a result gives ``res`` as ``0``.

.. table::
    :align: center

    +------------+----------+------------------------------------------------------------+
    | Key        | Type     | Meaning                                                    |
    +============+==========+============================================================+
    | ``cap``    | unsigned | size of the staging partition, in bytes                    |
    +------------+----------+------------------------------------------------------------+
    | ``off``    | unsigned | container bytes accepted so far                            |
    +------------+----------+------------------------------------------------------------+
    | ``exp``    | unsigned | container size the device expects, ``0`` while unknown     |
    +------------+----------+------------------------------------------------------------+
    | ``state``  | text     | session state: idle, uploading, committed, error           |
    +------------+----------+------------------------------------------------------------+
    | ``blk``    | unsigned | write block size of the staging flash, in bytes            |
    +------------+----------+------------------------------------------------------------+
    | ``erase``  | unsigned | erase block size of the staging flash, in bytes            |
    +------------+----------+------------------------------------------------------------+
    | ``fmt``    | text     | name of the container format                               |
    +------------+----------+------------------------------------------------------------+
    | ``boot``   | text     | name of the boot loader backend                            |
    +------------+----------+------------------------------------------------------------+
    | ``res``    | unsigned | result of the last update, see the result command          |
    +------------+----------+------------------------------------------------------------+


Upload command
**************

Write only. Appends a chunk of container data. ``len``, the total container size, is
required in the request that starts the session and is ignored afterwards.

.. table::
    :align: center

    +----------+-------------+-------------------------------------------------------+
    | Key      | Type        | Meaning                                               |
    +==========+=============+=======================================================+
    | ``off``  | unsigned    | offset of this chunk within the container; must       |
    |          |             | equal the offset the device has accepted              |
    +----------+-------------+-------------------------------------------------------+
    | ``data`` | byte string | the chunk; must not be empty                          |
    +----------+-------------+-------------------------------------------------------+
    | ``len``  | unsigned    | total container size; required when ``off`` is ``0``, |
    |          |             | ignored afterwards                                    |
    +----------+-------------+-------------------------------------------------------+


A request whose ``data`` is empty is rejected: unlike the image management group, this
group cannot be probed with an empty chunk, so a client works its chunk size out from the
transport instead.

The device answers a chunk that does not continue the session (a wrong offset, or a size
the staging area cannot take) the way the image management group does: with a successful
response whose ``off`` is the offset the client must send next. A container whose header is
refused is a different matter: the session moves to ``error``, the staging area holds
nothing useful, and the reply is the group error ``CONTAINER_REJECTED`` rather than an
offset, so that the client stops pushing the rest of the file.

Erase command
*************

Write only. Optional ``len`` erases only that many bytes from the start of the staging
area; without it, the whole area is erased. The session returns to ``idle``, a pending
update request is withdrawn, and the response carries ``off`` as ``0``.

Commit command
**************

Write only. Checks that the whole container was received and stores the request with the
boot loader. The response carries the staged size in ``off`` and the current result in
``res``. Committing an already committed container is not an error: the device answers
again.

A commit made before the whole container arrived fails with ``WRONG_STATE`` and leaves the
upload open, so the client can send the rest and commit again. A container whose header was
never accepted fails with ``CONTAINER_REJECTED``.

The command does not reset the device, and the group does not schedule a reset either. The
reset is the moment the update runs, and only the application knows what it has to finish
before that: a reply still on its way out, settings to save, a transfer to close. A host
that wants the update to run therefore asks for the reset separately, with the standard
``os`` group (:kconfig:option:`CONFIG_MCUMGR_GRP_OS`, whose reset command sends the response
before rebooting), or leaves it to the device's shell or to an operator. The application side
is described in :ref:`nxp_sb_dfu`.

Result command
**************

Read to fetch the outcome of an update the boot loader ran during this boot. Write with
``clear`` set to withdraw the update request and forget the result first. The staged
container stays in flash.

A container is offered to the boot loader a single time, so a rejected container does not
come back on a further reset and cannot be retried by resetting. A host that wants another
attempt uploads a different container. ``res`` is ``0`` again after a further reset.

Both replies carry the same key:

.. table::
    :align: center

    +---------+----------+---------------------------------------------------------+
    | Key     | Type     | Meaning                                                 |
    +=========+==========+=========================================================+
    | ``res`` | unsigned | ``0`` none, ``1`` success, ``2`` failure, ``3`` unknown |
    +---------+----------+---------------------------------------------------------+


Group error codes
*****************

Errors are reported in SMP error format v2 with the group id of this group, as described in
:ref:`mcumgr_smp_protocol_specification`:

.. table::
    :align: center

    +--------+--------------------+-----------------------------------------------------+
    | ``rc`` | Name               | Cause                                               |
    +========+====================+=====================================================+
    | ``1``  | STAGING_FAILED     | a flash operation on the staging area failed        |
    +--------+--------------------+-----------------------------------------------------+
    | ``2``  | CONTAINER_REJECTED | the container header was refused                    |
    +--------+--------------------+-----------------------------------------------------+
    | ``3``  | WRONG_STATE        | the command does not fit the session state          |
    +--------+--------------------+-----------------------------------------------------+
    | ``4``  | BACKEND_FAILED     | the boot loader backend failed                      |
    +--------+--------------------+-----------------------------------------------------+
    | ``5``  | STATUS_FAILED      | staging status could not be read                    |
    +--------+--------------------+-----------------------------------------------------+
    | ``6``  | RESULT_FAILED      | the boot loader result could not be read or cleared |
    +--------+--------------------+-----------------------------------------------------+
    | ``7``  | UNKNOWN            | unspecified failure                                 |
    +--------+--------------------+-----------------------------------------------------+


Size of an upload chunk
***********************

A chunk is limited by the transport, not by the staging logic: the MCUmgr buffer size
(:kconfig:option:`CONFIG_MCUMGR_TRANSPORT_NETBUF_SIZE`), the Bluetooth MTU and, for SMP
over a console UART, the line length of the client. The device accepts any chunk length but
writes in whole write blocks of the staging flash, so a chunk length that is a multiple of
that write block avoids partial phrases and gives the best throughput.

Host tool
*********

The ``smpmgr`` client is extended with these commands by the ``nxp_sb_group.py`` plugin
that ships with :zephyr:code-sample:`nxp-sb-svr`:

.. code-block:: console

    $ smpmgr --plugin-path=samples/subsys/mgmt/mcumgr/nxp_sb_svr/tools \
          --port /dev/ttyACM0 nxp-sb status

The plugin resumes an interrupted upload from the offset the device reports, and refuses a
container larger than the staging partition before sending anything.
