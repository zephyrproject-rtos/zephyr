#!/usr/bin/env python3
# Copyright (c) 2026 NXP
# SPDX-License-Identifier: Apache-2.0

"""smpmgr plugin for the NXP SB (secure-binary) container staging group.

smpmgr loads plugins from every ``--plugin-path=DIR`` on its command line by
importing each ``*_group.py`` file it finds there and registering that module's
``app`` attribute, so this file is used with

    smpmgr --plugin-path=samples/subsys/mgmt/mcumgr/nxp_sb_svr/tools \
           --port /dev/ttyACM0 --baudrate 115200 nxp-sb status

The SMP group id is 62 (``ZEPHYR_MGMT_GRP_NXP_SB``).
"""

import asyncio
import logging
from enum import IntEnum, unique
from pathlib import Path
from typing import Annotated, Final, NoReturn, cast

import typer
from pydantic import BaseModel, ConfigDict
from rich.console import Console
from rich.progress import (
    BarColumn,
    DownloadColumn,
    Progress,
    TextColumn,
    TimeRemainingColumn,
    TransferSpeedColumn,
)
from rich.table import Table
from smp import error as smperror
from smp import message as smpmsg
from smpclient import SMPClient
from smpclient.generics import error
from smpclient.requests.os_management import ResetWrite
from smpmgr.common import Options, connect_with_spinner, get_smpclient, smp_request

# Note: no `from __future__ import annotations` in this module. smpmgr execs
# plugins without registering them in sys.modules, which leaves pydantic unable
# to resolve string annotations, so the message models below need real objects.

app = typer.Typer(name="nxp-sb", help="NXP SB container staging (boot loader OTA).")
logger = logging.getLogger(__name__)
console = Console()

# ZEPHYR_MGMT_GRP_NXP_SB in include/zephyr/mgmt/mcumgr/mgmt/mgmt_defines.h.
GROUP_ID: Final = 62

# Names of the "res" values, matching enum nxp_sb_result in nxp_sb.h.
RESULT_NAMES: Final = {0: "none", 1: "success", 2: "failure", 3: "unknown"}


@unique
class CommandId(IntEnum):
    """Command ids, matching enum nxp_sb_mgmt_id in nxp_sb_mgmt.h."""

    STATUS = 0
    UPLOAD = 1
    ERASE = 2
    COMMIT = 3
    RESULT = 4


@unique
class NxpSbError(IntEnum):
    """Group error codes, matching enum nxp_sb_mgmt_err in nxp_sb_mgmt.h."""

    NONE = 0
    STAGING_FAILED = 1
    CONTAINER_REJECTED = 2
    WRONG_STATE = 3
    BACKEND_FAILED = 4
    STATUS_FAILED = 5
    RESULT_FAILED = 6
    UNKNOWN = 7


class ErrorV1(smperror.ErrorV1):
    """Error response of this group, SMP error format v1."""

    _GROUP_ID = GROUP_ID


class GroupError(BaseModel):
    """The ``err`` map of an SMP v2 error response: reporting group and group rc."""

    model_config = ConfigDict(extra="forbid", frozen=True)

    group: int
    """Id of the group that reported the error."""
    rc: NxpSbError
    """Group specific error code, not a common ``MGMT_ERR`` value."""


class ErrorV2(smpmsg.Response):
    """Error response of this group, SMP error format v2.

    Written out rather than deriving ``smp.error.ErrorV2[NxpSbError]``: smpmgr's
    plugin loader execs plugin modules without registering them in
    ``sys.modules``, and pydantic needs the module registered to build a
    generic submodel.
    """

    RESPONSE_TYPE = smpmsg.ResponseType.ERROR_V2
    _GROUP_ID = GROUP_ID

    err: GroupError


class _GroupBase:
    _ErrorV1 = ErrorV1
    _ErrorV2 = ErrorV2


class StatusResponse(smpmsg.ReadResponse):
    """Staging geometry, session state and the last boot-loader result."""

    _GROUP_ID = GROUP_ID
    _COMMAND_ID = CommandId.STATUS

    cap: int
    """Size of the staging partition in bytes."""
    off: int
    """Bytes staged so far."""
    exp: int
    """Container size the device expects, 0 while unknown."""
    state: str
    """Session state: idle, uploading, committed or error."""
    blk: int
    """Write block size of the staging flash, in bytes."""
    erase: int
    """Erase block size of the staging flash, in bytes."""
    fmt: str
    """Name of the container format."""
    boot: str
    """Name of the boot loader backend."""
    res: int
    """Result of the last update: 0 none, 1 success, 2 failure, 3 unknown."""


class OffsetResponse(smpmsg.WriteResponse):
    """Where the device expects the next byte: reply to erase."""

    _GROUP_ID = GROUP_ID
    _COMMAND_ID = CommandId.ERASE

    off: int
    """Offset the device expects the next chunk at."""


class UploadResponse(smpmsg.WriteResponse):
    """Reply to an upload chunk: the offset the device expects next."""

    _GROUP_ID = GROUP_ID
    _COMMAND_ID = CommandId.UPLOAD

    off: int
    """Offset the device expects the next chunk at."""


class CommitResponse(smpmsg.WriteResponse):
    """Response to a successful commit."""

    _GROUP_ID = GROUP_ID
    _COMMAND_ID = CommandId.COMMIT

    off: int
    """Bytes staged when the container was committed."""
    res: int
    """Result recorded by the boot loader, 0 while the update has not run."""


class ResultResponse(smpmsg.ReadResponse):
    """Response to a result read or clear."""

    _GROUP_ID = GROUP_ID
    _COMMAND_ID = CommandId.RESULT

    res: int
    """Result of the last update: 0 none, 1 success, 2 failure, 3 unknown."""


class StatusRead(smpmsg.ReadRequest, _GroupBase):
    """Read staging status."""

    _GROUP_ID = GROUP_ID
    _COMMAND_ID = CommandId.STATUS
    _Response = StatusResponse


class UploadWrite(smpmsg.WriteRequest, _GroupBase):
    """Append a chunk of container data at ``off``.

    ``len``, the total container size, is required on the first chunk of a
    session and is ignored on later ones.
    """

    _GROUP_ID = GROUP_ID
    _COMMAND_ID = CommandId.UPLOAD
    _Response = UploadResponse

    off: int
    """Offset of this chunk within the container."""
    data: bytes
    """Chunk contents; must continue the session at ``off``."""
    len: int | None = None
    """Total container size, required when off == 0."""


class EraseWrite(smpmsg.WriteRequest, _GroupBase):
    """Erase the staging area and reset the session."""

    _GROUP_ID = GROUP_ID
    _COMMAND_ID = CommandId.ERASE
    _Response = OffsetResponse

    len: int | None = None
    """Erase only this many bytes from the start of the staging area."""


class CommitWrite(smpmsg.WriteRequest, _GroupBase):
    """Hand the staged container to the boot loader."""

    _GROUP_ID = GROUP_ID
    _COMMAND_ID = CommandId.COMMIT
    _Response = CommitResponse


class ResultRead(smpmsg.ReadRequest, _GroupBase):
    """Read the result the boot loader left behind."""

    _GROUP_ID = GROUP_ID
    _COMMAND_ID = CommandId.RESULT
    _Response = ResultResponse


class ResultWrite(smpmsg.WriteRequest, _GroupBase):
    """Withdraw the update request and its result, then read back."""

    _GROUP_ID = GROUP_ID
    _COMMAND_ID = CommandId.RESULT
    _Response = ResultResponse

    clear: bool = False
    """Withdraw the update request and its result before reading them back."""


def _client(ctx: typer.Context) -> SMPClient:
    """An `SMPClient` for the transport chosen on the smpmgr command line."""

    return get_smpclient(cast(Options, ctx.obj))


def _die(response: ErrorV1 | ErrorV2, context: str) -> NoReturn:
    """Report an error the device returned and exit with code 1."""

    if isinstance(response, ErrorV2):
        name: str = response.err.rc.name
        rc: int = int(response.err.rc)
    else:
        name = response.rc.name
        rc = int(response.rc)
    typer.echo(f"{context}: {name} ({rc})", err=True)
    raise typer.Exit(code=1)


def _result_name(res: int) -> str:
    """Text for a "res" value, ``unknown`` for a value this client does not know."""

    return RESULT_NAMES.get(res, "unknown")


def _print_result(res: int) -> None:
    """Print a boot-loader result in one line."""

    name = _result_name(res)
    style = {"success": "green", "failure": "red", "none": "dim"}.get(name, "yellow")
    console.print(f"boot loader result: [{style}]{name}[/] ({res})")


@app.command()
def status(ctx: typer.Context) -> None:
    """Show staging geometry, session state and the last update result."""

    smpclient = _client(ctx)

    async def f() -> None:
        await connect_with_spinner(smpclient)
        r = await smp_request(smpclient, StatusRead(), "Reading staging status")
        if error(r):
            _die(r, "Status read failed")
        table = Table(title="NXP SB staging", show_header=False, expand=False)
        table.add_column("key", style="cyan")
        table.add_column("value")
        table.add_row("capacity", f"{r.cap} bytes")
        table.add_row("staged", f"{r.off} bytes")
        table.add_row("expected", f"{r.exp} bytes")
        table.add_row("state", r.state)
        table.add_row("write block", f"{r.blk} bytes")
        table.add_row("erase block", f"{r.erase} bytes")
        table.add_row("format", r.fmt)
        table.add_row("boot loader", r.boot)
        table.add_row("last result", f"{_result_name(r.res)} ({r.res})")
        console.print(table)

    asyncio.run(f())


async def _upload(smpclient: SMPClient, data: bytes, resume_from: int) -> None:
    """Upload `data` in the largest chunks the transport carries."""

    st = await smpclient.request(StatusRead())
    if error(st):
        _die(st, "Status read failed")
    if len(data) > st.cap:
        typer.echo(
            f"Container is {len(data)} bytes but the staging area holds {st.cap}: too large.",
            err=True,
        )
        raise typer.Exit(code=1)

    # How much payload a request of this shape can carry, keeping one byte
    # spare for the CBOR length prefix that an empty bstr does not need.
    probe = UploadWrite(off=0, data=b"", len=len(data))
    _, transport_chunk = smpclient.get_max_cbor_and_data_size(probe)
    chunk_size = max(1, min(transport_chunk - 1, len(data)))
    logger.info(f"Uploading {len(data)} bytes in chunks of at most {chunk_size} bytes")

    with Progress(
        TextColumn("[bold blue]{task.fields[name]}", justify="right"),
        BarColumn(),
        "[progress.percentage]{task.percentage:>3.1f}%",
        "•",
        DownloadColumn(),
        "•",
        TransferSpeedColumn(),
        "•",
        TimeRemainingColumn(),
    ) as progress:
        task = progress.add_task("upload", total=len(data), name="staging")
        off = resume_from
        while off < len(data):
            size = min(chunk_size, len(data) - off)
            # The total size is announced on the first chunk of the session.
            total = len(data) if off == 0 else None
            r = await smpclient.request(
                UploadWrite(off=off, data=data[off : off + size], len=total)
            )
            if error(r):
                progress.stop()
                _die(r, f"Upload at offset {off} failed")
            if r.off == off:
                # The device refused the chunk and did not move: sending the
                # same request again cannot make progress.
                progress.stop()
                typer.echo(
                    f"Device stayed at offset {off}; start over with 'nxp-sb erase' "
                    "or re-run the upload with --fresh.",
                    err=True,
                )
                raise typer.Exit(code=1)
            if r.off != off + size:
                logger.warning(f"Device resumed at {r.off}, this client was at {off} + {size}")
            off = r.off
            progress.update(task, completed=off)


@app.command()
def upload(
    ctx: typer.Context,
    file: Annotated[Path, typer.Argument(help="SB container file, for example update.sb3")],
    fresh: Annotated[
        bool,
        typer.Option("--fresh", help="Erase the staging area before uploading"),
    ] = False,
) -> None:
    """Stage a container in the staging partition of the device."""

    try:
        data = file.read_bytes()
    except OSError as e:
        typer.echo(f"Cannot read {file}: {e}", err=True)
        raise typer.Exit(code=1) from e

    if not data:
        typer.echo(f"{file} is empty.", err=True)
        raise typer.Exit(code=1)

    smpclient = _client(ctx)

    async def f() -> None:
        await connect_with_spinner(smpclient)
        st = await smpclient.request(StatusRead())
        if error(st):
            _die(st, "Status read failed")
        resume_from = 0
        # An interrupted upload is only continued when the device still holds a
        # session for a container of this size, with part of it staged. Any
        # other state (idle, error, committed, a container of another size, or
        # a complete one) starts over, so the offsets cannot disagree.
        can_resume = st.state == "uploading" and st.exp == len(data) and 0 < st.off < len(data)
        if can_resume and not fresh:
            typer.echo(
                f"Device already holds {st.off} of {len(data)} bytes; "
                "continuing there (use --fresh to start over)."
            )
            resume_from = st.off
        else:
            if st.off and not fresh:
                typer.echo(
                    f"Device holds {st.off} bytes in state '{st.state}' that do not belong to "
                    "this container; erasing and starting over."
                )
            r = await smpclient.request(EraseWrite())
            if error(r):
                _die(r, "Erase failed")
            logger.info("Staging area erased before the upload")

        await _upload(smpclient, data, resume_from)

        st = await smpclient.request(StatusRead())
        if error(st):
            _die(st, "Status read failed")
        typer.echo(
            f"Staged {st.off} of {st.exp} bytes, state '{st.state}'. "
            "Run 'nxp-sb commit' to hand the container to the boot loader."
        )

    asyncio.run(f())


@app.command()
def erase(
    ctx: typer.Context,
    length: Annotated[
        int | None,
        typer.Option("--len", help="Erase only this many bytes of the staging area"),
    ] = None,
) -> None:
    """Erase the staging area and reset the upload session."""

    smpclient = _client(ctx)

    async def f() -> None:
        await connect_with_spinner(smpclient)
        r = await smp_request(smpclient, EraseWrite(len=length), "Erasing the staging area")
        if error(r):
            _die(r, "Erase failed")
        typer.echo(f"Staging area erased, staged bytes now {r.off}.")

    asyncio.run(f())


@app.command()
def commit(
    ctx: typer.Context,
    reset: Annotated[
        bool,
        typer.Option(
            "--reset",
            help="Reset the device with the MCUmgr os group once the commit is answered",
        ),
    ] = False,
) -> None:
    """Commit the staged container; the application owns the reset that applies it."""

    smpclient = _client(ctx)

    async def f() -> None:
        await connect_with_spinner(smpclient)
        r = await smp_request(smpclient, CommitWrite(), "Committing the container")
        if error(r):
            _die(r, "Commit failed")
        typer.echo(f"Container of {r.off} bytes committed to the boot loader.")
        typer.echo(
            "The device does not reset by itself: the application decides when to reboot. "
            "Use --reset here, 'smpmgr ... os reset', or 'kernel reboot cold' on the board "
            "console, then read the outcome with 'nxp-sb result'."
        )

        if not reset:
            return

        # The os group is standard MCUmgr (CONFIG_MCUMGR_GRP_OS); its reset handler
        # sends the response before rebooting, so this request still comes back.
        r = await smp_request(smpclient, ResetWrite(), "Resetting the device")
        if error(r):
            _die(r, "Reset failed")
        typer.echo(
            "Reset requested; the boot loader runs the container before the "
            "application starts again."
        )

    asyncio.run(f())


@app.command()
def result(
    ctx: typer.Context,
    clear: Annotated[
        bool,
        typer.Option("--clear", help="Withdraw the update request and its result before reading"),
    ] = False,
) -> None:
    """Show, and optionally clear, the update result from the boot loader."""

    smpclient = _client(ctx)

    async def f() -> None:
        await connect_with_spinner(smpclient)
        request = ResultWrite(clear=True) if clear else ResultRead()
        description = "Clearing the result" if clear else "Reading the result"
        r = await smp_request(smpclient, request, description)
        if error(r):
            _die(r, "Result read failed")
        _print_result(r.res)
        if clear:
            typer.echo("Update request withdrawn; the result of this boot is gone as well.")
        elif _result_name(r.res) == "failure":
            typer.echo(
                "The device already discarded the request and its result at boot, so the "
                "rejected container is not run again; upload a new one."
            )

    asyncio.run(f())
