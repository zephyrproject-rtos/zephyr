# Copyright (c) 2026 The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

"""smpmgr plugin for the Zephyr Flash Image Management Group (group 241).

Usage:

    smpmgr --plugin-path=<dir containing this file> --port /dev/ttyACM0 flash-img --help

Commands:

    list       List the partitions
    write      Write a file to a partition (the server erases the pages it lands on)
    read       Read a partition (or part of it) to a file
    erase      Erase a partition (or part of it)
    selftest   Destructive erase / write / read-back / compare test of a partition

The commands of the image management mimic (CONFIG_MCUMGR_GRP_FLASH_IMG_MIMIC_IMG_MGMT, i.e.
`smpmgr image ...`) must not be used at the same time as the ones of this group.
"""

import asyncio
import hashlib
import json
import logging
import random
import sys
import time
from collections.abc import AsyncIterator, Awaitable, Callable
from enum import IntEnum, unique
from pathlib import Path
from typing import Final, cast

import typer
from pydantic import BaseModel, ConfigDict
from rich import get_console, print
from rich.console import Console
from rich.logging import RichHandler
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
from smp.exceptions import SMPBadStartDelimiter
from smpclient import SMPClient
from smpclient.generics import error, success
from typing_extensions import Annotated

from smpmgr.common import Options, connect_with_spinner, get_custom_smpclient

GROUP_ID: Final = 241

CMD_LIST: Final = 0
CMD_WRITE: Final = 1
CMD_READ: Final = 2
CMD_ERASE: Final = 3

logger = logging.getLogger(__name__)

################################################################################
# Messages
################################################################################


@unique
class FLASH_IMG_MGMT_ERR(IntEnum):
    """enum flash_img_mgmt_err_code_t"""

    OK = 0
    UNKNOWN = 1
    FLASH_OPEN_FAILED = 2
    FLASH_READ_FAILED = 3
    FLASH_WRITE_FAILED = 4
    FLASH_ERASE_FAILED = 5
    FLASH_AREA_DEVICE_NULL = 6
    INVALID_PAGE_OFFSET = 7
    INVALID_PARTITION = 8
    UNEXPECTED_PARTITION = 9
    READ_ONLY_PARTITION = 10
    INVALID_OFFSET = 11
    UNEXPECTED_OFFSET = 12
    INVALID_LENGTH = 13
    UNEXPECTED_LENGTH = 14
    INVALID_IMAGE_TOO_LARGE = 15
    INVALID_IMAGE_DATA_OVERRUN = 16
    NO_IMAGE_DATA = 17
    MISMATCH = 18
    INVALID_STATE = 19


class ErrorV1(smperror.ErrorV1):
    _GROUP_ID = GROUP_ID


class Err(BaseModel):
    model_config = ConfigDict(extra="forbid", frozen=True)

    group: int
    rc: int
    """Stays an int: "group" may be another group than this one, with its own codes."""


class ErrorV2(smpmsg.Response):
    """Not derived from the generic `smperror.ErrorV2`: parametrizing a pydantic generic needs
    the module to be in `sys.modules`, which is not the case of smpmgr plugins."""

    _GROUP_ID = GROUP_ID
    RESPONSE_TYPE = smpmsg.ResponseType.ERROR_V2

    err: Err


class _GroupBase:
    _ErrorV1 = ErrorV1
    _ErrorV2 = ErrorV2


class Partition(BaseModel):
    model_config = ConfigDict(extra="forbid", frozen=True)

    id: int
    label: str
    len: int
    off: int | None = None
    align: int | None = None
    align_erase: int | None = None


# List and read are read operations (OP 0 / 1), write and erase write operations (OP 2 / 3).


class ListPartitionsResponse(smpmsg.ReadResponse):
    _GROUP_ID = GROUP_ID
    _COMMAND_ID = CMD_LIST

    partitions: list[Partition]


class ListPartitions(smpmsg.ReadRequest, _GroupBase):
    _GROUP_ID = GROUP_ID
    _COMMAND_ID = CMD_LIST
    _Response = ListPartitionsResponse


class WriteImageResponse(smpmsg.WriteResponse):
    _GROUP_ID = GROUP_ID
    _COMMAND_ID = CMD_WRITE

    off: int | None = None


class WriteImage(smpmsg.WriteRequest, _GroupBase):
    _GROUP_ID = GROUP_ID
    _COMMAND_ID = CMD_WRITE
    _Response = WriteImageResponse

    id: int
    off: int
    data: bytes
    len: int | None = None


class ReadImageResponse(smpmsg.ReadResponse):
    _GROUP_ID = GROUP_ID
    _COMMAND_ID = CMD_READ

    off: int
    data: bytes


class ReadImage(smpmsg.ReadRequest, _GroupBase):
    _GROUP_ID = GROUP_ID
    _COMMAND_ID = CMD_READ
    _Response = ReadImageResponse

    id: int
    off: int


class ErasePartitionResponse(smpmsg.WriteResponse):
    _GROUP_ID = GROUP_ID
    _COMMAND_ID = CMD_ERASE


class ErasePartition(smpmsg.WriteRequest, _GroupBase):
    _GROUP_ID = GROUP_ID
    _COMMAND_ID = CMD_ERASE
    _Response = ErasePartitionResponse

    id: int
    off: int | None = None
    len: int | None = None


################################################################################
# Client
################################################################################


class FlashImgError(Exception):
    """An error response or a protocol violation from the SMP server."""

    def __init__(self, message: str, response: object = None) -> None:
        super().__init__(message)
        self.response = response

    @property
    def code(self) -> FLASH_IMG_MGMT_ERR | None:
        """The group error code, if the server answered with one."""
        return group_error_code(self.response)


def group_error_code(response: object) -> FLASH_IMG_MGMT_ERR | None:
    if isinstance(response, ErrorV2) and response.err.group == GROUP_ID:
        try:
            return FLASH_IMG_MGMT_ERR(int(response.err.rc))
        except ValueError:
            pass
    return None


def describe_error(response: object) -> str:
    """One line description of an ErrorV1 or ErrorV2."""
    if isinstance(response, smperror.ErrorV1):
        rsn: Final = f" ({response.rsn})" if response.rsn else ""
        return f"SMP error rc={response.rc.name} ({response.rc.value}){rsn}"
    if isinstance(response, ErrorV2):
        code: Final = group_error_code(response)
        name: Final = f"FLASH_IMG_MGMT_ERR_{code.name} " if code is not None else ""
        return f"{name}(group={int(response.err.group)} rc={int(response.err.rc)})"
    return repr(response)


class FlashImgClient(SMPClient):
    """`SMPClient` with the Zephyr Flash Image Management Group operations."""

    async def flash_img_list(self) -> list[Partition]:
        r: Final = await self.request(ListPartitions())
        if error(r):
            raise FlashImgError(f"list: {describe_error(r)}", r)
        return list(r.partitions)

    def _write_request(self, id: int, off: int, total: int | None, chunk: bytes) -> WriteImage:
        if total is None:
            return WriteImage(id=id, off=off, data=chunk)
        return WriteImage(id=id, off=off, len=total, data=chunk)

    async def flash_img_write(
        self,
        id: int,
        data: bytes,
        offset: int = 0,
        chunk_size: int | None = None,
        timeout_s: float | None = None,
    ) -> AsyncIterator[int]:
        """Write `data` at `offset` of partition `id`, yielding the count of bytes written.

        The server erases the pages the data lands on before writing.
        """
        end: Final = offset + len(data)
        off = offset
        while off < end:
            total = len(data) if off == offset else None
            _, max_data = self.get_max_cbor_and_data_size(self._write_request(id, off, total, b""))
            if chunk_size is not None:
                max_data = min(max_data, chunk_size)
            if max_data <= 0:
                raise FlashImgError("write: the transport MTU is too small to carry any data")
            chunk = data[off - offset : off - offset + max_data]

            r = await self.request(self._write_request(id, off, total, chunk), timeout_s)
            if error(r):
                raise FlashImgError(f"write at offset {off:#x}: {describe_error(r)}", r)
            if not success(r):
                raise FlashImgError("write: unreachable")

            next_off = off + len(chunk) if r.off is None else r.off
            if next_off <= off or next_off > end:
                raise FlashImgError(
                    f"write at offset {off:#x}: server expects next write at {next_off:#x}, "
                    f"outside of ({off:#x}, {end:#x}]"
                )
            if next_off != off + len(chunk):
                logger.warning(
                    f"write: sent {len(chunk)} bytes at {off:#x}, server wants {next_off:#x} next"
                )
            off = next_off
            yield off - offset

    async def flash_img_read(
        self, id: int, offset: int, length: int, timeout_s: float | None = None
    ) -> AsyncIterator[bytes]:
        """Read `length` bytes at `offset` of partition `id`, yielding the chunks.

        The request carries no length: the server decides the size of each chunk and the last one
        is truncated here if it goes further than what was asked.
        """
        end: Final = offset + length
        off = offset
        while off < end:
            r = await self.request(ReadImage(id=id, off=off), timeout_s)
            if error(r):
                raise FlashImgError(f"read at offset {off:#x}: {describe_error(r)}", r)
            if not success(r):
                raise FlashImgError("read: unreachable")
            if r.off != off:
                raise FlashImgError(f"read: asked for offset {off:#x}, got offset {r.off:#x}")
            if len(r.data) == 0:
                raise FlashImgError(f"read at offset {off:#x}: empty data, {end - off} bytes short")
            chunk = r.data[: end - off]
            off += len(chunk)
            yield chunk

    async def flash_img_erase(
        self,
        id: int,
        offset: int | None = None,
        length: int | None = None,
        timeout_s: float | None = None,
    ) -> None:
        kwargs: Final[dict[str, int]] = {}
        if offset is not None:
            kwargs["off"] = offset
        if length is not None:
            kwargs["len"] = length
        r: Final = await self.request(ErasePartition(id=id, **kwargs), timeout_s)
        if error(r):
            raise FlashImgError(f"erase: {describe_error(r)}", r)


################################################################################
# CLI
################################################################################

app = typer.Typer(name="flash-img", help=f"The Zephyr Flash Image Management Group ({GROUP_ID}).")

IdOption = Annotated[int, typer.Option("--id", help="The flash area partition ID, see `list`")]
ChunkOption = Annotated[
    int | None,
    typer.Option(help="Limit the data bytes per write request. Default: as much as the MTU fits"),
]
EraseTimeoutOption = Annotated[
    float, typer.Option(help="Timeout of the erase request in seconds; erasing can be slow")
]


def _int(value: str | None) -> int | None:
    """Accepts decimal, 0x..., 0o..., 0b... ."""
    return None if value is None else int(value, 0)


def _bail(message: str) -> typer.Exit:
    Console(stderr=True).print(f"[bold red]Error:[/bold red] {message}")
    return typer.Exit(code=1)


def _transfer_progress() -> Progress:
    return Progress(
        TextColumn("[bold blue]{task.description}", justify="right"),
        BarColumn(),
        "[progress.percentage]{task.percentage:>3.1f}%",
        "•",
        DownloadColumn(),
        "•",
        TransferSpeedColumn(),
        "•",
        TimeRemainingColumn(),
        console=get_console(),
    )


async def _write(
    client: FlashImgClient, id: int, data: bytes, offset: int, chunk_size: int | None, what: str
) -> None:
    with _transfer_progress() as progress:
        task = progress.add_task(what, total=len(data))
        async for written in client.flash_img_write(id, data, offset, chunk_size):
            progress.update(task, completed=written)


async def _read(client: FlashImgClient, id: int, offset: int, length: int, what: str) -> bytes:
    data: Final = bytearray()
    with _transfer_progress() as progress:
        task = progress.add_task(what, total=length)
        async for chunk in client.flash_img_read(id, offset, length):
            data.extend(chunk)
            progress.update(task, completed=len(data))
    return bytes(data)


def _partition(partitions: list[Partition], id: int) -> Partition:
    for partition in partitions:
        if partition.id == id:
            return partition
    raise _bail(f"no partition with ID {id}; known IDs: {[p.id for p in partitions]}")


def _run(
    ctx: typer.Context, f: Callable[[FlashImgClient], Awaitable[None]], quiet: bool = False
) -> None:
    """`quiet` keeps stdout for the command's data: no spinner, and logs moved to stderr."""
    client: Final = get_custom_smpclient(cast(Options, ctx.obj), FlashImgClient)

    if quiet:
        for handler in logging.getLogger().handlers:
            if isinstance(handler, RichHandler):
                handler.console = Console(stderr=True)

    async def main() -> None:
        if quiet:
            try:
                await client.connect()
            except (asyncio.TimeoutError, OSError) as e:
                raise _bail(f"connection failed: {e.__class__.__name__} - {e}")
        else:
            await connect_with_spinner(client)
        try:
            await f(client)
        except FlashImgError as e:
            raise _bail(str(e))
        except asyncio.TimeoutError as e:
            raise _bail(f"timeout: {e}")
        except SMPBadStartDelimiter:
            raise _bail("got an unexpected response, is the device an SMP server?")
        except OSError as e:
            raise _bail(f"connection to device lost: {e.__class__.__name__} - {e}")

    asyncio.run(main())


def _partition_table(partitions: list[Partition]) -> Table:
    table: Final = Table(title="Flash partitions")
    table.add_column("ID", justify="right")
    table.add_column("Label")
    table.add_column("Length", justify="right")
    table.add_column("Offset", justify="right")
    table.add_column("Align", justify="right")
    table.add_column("Erase align", justify="right")
    for p in partitions:
        table.add_row(
            str(p.id),
            p.label,
            f"{p.len:#x} ({p.len})",
            "-" if p.off is None else f"{p.off:#x}",
            "-" if p.align is None else str(p.align),
            "-" if p.align_erase is None else f"{p.align_erase:#x}",
        )
    return table


@app.command("list")
def list_partitions(
    ctx: typer.Context,
    as_json: Annotated[
        bool, typer.Option("--json", help="Print a JSON array and nothing else to stdout")
    ] = False,
) -> None:
    """List the partitions."""

    async def f(client: FlashImgClient) -> None:
        partitions: Final = await client.flash_img_list()
        if as_json:
            json.dump([p.model_dump(exclude_none=True) for p in partitions], sys.stdout, indent=2)
            sys.stdout.write("\n")
        else:
            print(_partition_table(partitions))

    _run(ctx, f, quiet=as_json)


@app.command()
def write(
    ctx: typer.Context,
    file: Annotated[Path, typer.Argument(help="Path to the binary data to write")],
    id: IdOption,
    offset: Annotated[str, typer.Option(help="Offset in the partition to write at")] = "0",
    chunk_size: ChunkOption = None,
) -> None:
    """Write a file to a partition. The server first erases every page the file lands on."""

    data: Final = file.read_bytes()
    if len(data) == 0:
        raise _bail(f"{file} is empty")

    async def f(client: FlashImgClient) -> None:
        await _write(client, id, data, cast(int, _int(offset)), chunk_size, file.name)
        print(f"Wrote {len(data)} bytes, sha256 {hashlib.sha256(data).hexdigest()}")

    _run(ctx, f)


@app.command()
def read(
    ctx: typer.Context,
    file: Annotated[Path, typer.Argument(help="Path of the file to save the data to")],
    id: IdOption,
    offset: Annotated[str, typer.Option(help="Offset in the partition to read from")] = "0",
    length: Annotated[
        str | None, typer.Option(help="Bytes to read. Default: up to the end of the partition")
    ] = None,
) -> None:
    """Read a partition, or part of it, to a file."""

    async def f(client: FlashImgClient) -> None:
        off: Final = cast(int, _int(offset))
        count = _int(length)
        if count is None:
            count = _partition(await client.flash_img_list(), id).len - off
        if count <= 0:
            raise _bail(f"nothing to read at offset {off:#x}")
        data: Final = await _read(client, id, off, count, file.name)
        file.write_bytes(data)
        print(f"Read {len(data)} bytes, sha256 {hashlib.sha256(data).hexdigest()}")

    _run(ctx, f)


@app.command()
def erase(
    ctx: typer.Context,
    id: IdOption,
    offset: Annotated[str | None, typer.Option(help="Offset to erase at. Default: 0")] = None,
    length: Annotated[
        str | None, typer.Option(help="Bytes to erase. Default: up to the end of the partition")
    ] = None,
    erase_timeout: EraseTimeoutOption = 60.0,
    yes: Annotated[bool, typer.Option("--yes", "-y", help="Do not ask for confirmation")] = False,
) -> None:
    """Erase a partition, or part of it; offset and length must suit the erase alignment.

    The group ignores read-only properties by default!
    """

    if not yes:
        typer.confirm(f"Erase partition {id}?", abort=True)

    async def f(client: FlashImgClient) -> None:
        start: Final = time.monotonic()
        await client.flash_img_erase(id, _int(offset), _int(length), erase_timeout)
        print(f"Erased in {time.monotonic() - start:.1f}s")

    _run(ctx, f)


E = FLASH_IMG_MGMT_ERR


class _Report:
    def __init__(self) -> None:
        self.failed = 0
        self.warned = 0

    def step(self, name: str, ok: bool = True, detail: str = "") -> None:
        self.failed += 0 if ok else 1
        status: Final = "[bold green]PASS[/bold green]" if ok else "[bold red]FAIL[/bold red]"
        print(f"{status} {name}" + (f": {detail}" if detail else ""))

    def warn(self, name: str, detail: str) -> None:
        self.warned += 1
        print(f"[bold yellow]WARN[/bold yellow] {name}: {detail}")


def _first_mismatch(a: bytes, b: bytes) -> str:
    for i, (x, y) in enumerate(zip(a, b)):
        if x != y:
            return f"first mismatch at {i:#x}: expected {x:#04x}, got {y:#04x}"
    return f"length mismatch: expected {len(a)}, got {len(b)}"


async def _expect_error(
    report: _Report, name: str, operation: Awaitable[object], *expected: FLASH_IMG_MGMT_ERR
) -> None:
    """The operation must fail; another error code than the `expected` ones is only a warning."""
    try:
        await operation
    except FlashImgError as e:
        if e.response is None:
            report.step(name, False, str(e))
        elif e.code in expected or isinstance(e.response, smperror.ErrorV1):
            report.step(name, True, str(e))
        else:
            report.warn(name, f"{e}; expected {' or '.join(x.name for x in expected)}")
    else:
        report.step(name, False, "the server did not answer with an error")


async def _drain(iterator: AsyncIterator[object]) -> None:
    async for _ in iterator:
        pass


async def _raw_write(client: FlashImgClient, request: WriteImage) -> None:
    r: Final = await client.request(request)
    if error(r):
        raise FlashImgError(f"write: {describe_error(r)}", r)


@app.command()
def selftest(
    ctx: typer.Context,
    id: IdOption,
    offset: Annotated[str, typer.Option(help="Offset in the partition to test at")] = "0",
    length: Annotated[
        str, typer.Option(help="Bytes written and read back, clamped to the partition")
    ] = "4096",
    chunk_size: ChunkOption = None,
    seed: Annotated[int | None, typer.Option(help="Seed of the random test patterns")] = None,
    negative: Annotated[
        bool, typer.Option(help="Also check that invalid requests are answered with errors")
    ] = True,
    erase_timeout: EraseTimeoutOption = 60.0,
    yes: Annotated[bool, typer.Option("--yes", "-y", help="Do not ask for confirmation")] = False,
) -> None:
    """DESTRUCTIVE: erase, write, read back, overwrite, read back, erase a partition.

    Erases and writes are extended to page boundaries around the tested area. Without
    "align_erase" in the listing, the explicit erases go from the offset to the end of the
    partition.
    """

    if not yes:
        typer.confirm(f"This destroys the content of partition {id}. Continue?", abort=True)

    async def f(client: FlashImgClient) -> None:
        report: Final = _Report()
        off: Final = cast(int, _int(offset))

        partitions: Final = await client.flash_img_list()
        print(_partition_table(partitions))
        ids: Final = [p.id for p in partitions]
        report.step("list: partition IDs are unique", len(set(ids)) == len(ids))
        report.step(
            "list: labels fit in 64 bytes", all(len(p.label.encode()) <= 64 for p in partitions)
        )
        report.step("list: lengths are not 0", all(p.len > 0 for p in partitions))
        partition: Final = _partition(partitions, id)

        count: Final = min(cast(int, _int(length)), partition.len - off)
        if count <= 0:
            raise _bail(f"offset {off:#x} is outside of the partition ({partition.len:#x} bytes)")
        if partition.align and (off % partition.align or count % partition.align):
            print(
                f"[yellow]Note:[/yellow] offset {off:#x} / length {count:#x} are not multiples"
                f" of the reported alignment ({partition.align})"
            )

        # "align_erase" is the one of the first page: assume uniform pages
        page: Final = partition.align_erase
        if page:
            erase_off = off - off % page
            erase_len: int | None = min(-(-(off + count) // page) * page, partition.len) - erase_off
        else:
            erase_off, erase_len = off, None

        the_seed: Final = seed if seed is not None else random.randrange(2**32)
        rng: Final = random.Random(the_seed)
        pattern: Final = rng.randbytes(count)
        pattern2: Final = rng.randbytes(count)
        print(f"Testing {count:#x} bytes at offset {off:#x} of '{partition.label}', seed {the_seed}")

        start = time.monotonic()
        await client.flash_img_erase(id, erase_off, erase_len, erase_timeout)
        report.step("erase", True, f"{time.monotonic() - start:.1f}s")

        erased: Final = await _read(client, id, off, count, "read erased")
        blank: Final = len(set(erased)) == 1
        report.step(
            "read after erase: uniform erased value",
            blank,
            f"{erased[0]:#04x}" if blank else f"{len(set(erased))} distinct byte values",
        )

        await _write(client, id, pattern, off, chunk_size, "write pattern")
        report.step("write")
        readback: Final = await _read(client, id, off, count, "read pattern")
        report.step(
            "read back matches what was written",
            readback == pattern,
            "" if readback == pattern else _first_mismatch(pattern, readback),
        )

        await _write(client, id, pattern2, off, chunk_size, "overwrite")
        report.step("write over existing data, without erase request")
        readback2: Final = await _read(client, id, off, count, "read pattern")
        report.step(
            "read back matches the overwrite (write erases first)",
            readback2 == pattern2,
            "" if readback2 == pattern2 else _first_mismatch(pattern2, readback2),
        )

        await client.flash_img_erase(id, erase_off, erase_len, erase_timeout)
        erased_again: Final = await _read(client, id, off, count, "read erased")
        report.step("erase removes the pattern", erased_again == erased and blank)

        if negative:
            bad_id: Final = max(ids) + 1
            ff: Final = b"\xff" * 8
            await _expect_error(report, f"unknown ID {bad_id}: read fails",
                                _drain(client.flash_img_read(bad_id, 0, 1)),
                                E.INVALID_PARTITION)  # fmt: skip
            await _expect_error(report, f"unknown ID {bad_id}: write fails",
                                _drain(client.flash_img_write(bad_id, ff)),
                                E.INVALID_PARTITION)  # fmt: skip
            await _expect_error(report, f"unknown ID {bad_id}: erase fails",
                                client.flash_img_erase(bad_id, None, None, erase_timeout),
                                E.INVALID_PARTITION)  # fmt: skip
            await _expect_error(report, "read at offset = partition length fails",
                                _drain(client.flash_img_read(id, partition.len, 1)),
                                E.INVALID_OFFSET, E.NO_IMAGE_DATA)  # fmt: skip
            await _expect_error(report, "erase at offset = partition length fails",
                                client.flash_img_erase(id, partition.len, None, erase_timeout),
                                E.INVALID_OFFSET)  # fmt: skip
            await _expect_error(report, "first write chunk without 'len' fails",
                                _raw_write(client, WriteImage(id=id, off=erase_off, data=ff)),
                                E.INVALID_LENGTH, E.INVALID_STATE)  # fmt: skip
            await _expect_error(report, "write with 'len' = 0 fails",
                                _raw_write(client, WriteImage(id=id, off=erase_off, len=0, data=ff)),
                                E.INVALID_LENGTH)  # fmt: skip
            await _expect_error(report, "write of an image larger than the partition fails",
                                _raw_write(client, WriteImage(id=id, off=erase_off,
                                                              len=partition.len + 1, data=ff)),
                                E.INVALID_IMAGE_TOO_LARGE)  # fmt: skip
            if page and page > 1:
                await _expect_error(report, "erase at an unaligned offset fails",
                                    client.flash_img_erase(id, erase_off + 1, page, erase_timeout),
                                    E.INVALID_OFFSET)  # fmt: skip
                await _expect_error(report, "erase of an unaligned length fails",
                                    client.flash_img_erase(id, erase_off, 1, erase_timeout),
                                    E.INVALID_LENGTH)  # fmt: skip

        if report.failed:
            raise _bail(f"{report.failed} check(s) failed, {report.warned} warning(s)")
        print(f"[bold green]All checks passed[/bold green], {report.warned} warning(s)")

    _run(ctx, f)
