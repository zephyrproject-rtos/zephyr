# Copyright (c) 2026 The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

"""Minimal smpmgr plugin for the Settings Management Group (group 3).

Usage:

    smpmgr --plugin-path=<dir> --port /dev/ttyACM0 settings write <name> <value> [--hex] [--save]
    smpmgr --plugin-path=<dir> --port /dev/ttyACM0 settings read <name>
"""

import asyncio
from typing import Final, cast

import typer
from rich import print
from rich.console import Console
from smpclient import SMPClient
from smpclient.generics import SMPRequest, error, success
from smpclient.requests.settings_management import ReadSetting, SaveSettings, WriteSetting
from typing_extensions import Annotated

from smpmgr.common import Options, connect_with_spinner, get_smpclient, smp_request

app = typer.Typer(name="settings", help="The SMP Settings Management Group.")


async def _request(client: SMPClient, request: SMPRequest, what: str):  # type: ignore
    r: Final = await smp_request(client, request, f"{what}...")
    if error(r):
        Console(stderr=True).print(f"[bold red]Error:[/bold red] {what}: {r}")
        raise typer.Exit(code=1)
    return r


@app.command()
def write(
    ctx: typer.Context,
    name: Annotated[str, typer.Argument(help="Name of the setting, e.g. my/setting")],
    value: Annotated[str, typer.Argument(help="Value: text, or hex digits with --hex")],
    hex: Annotated[bool, typer.Option("--hex", help="The value is raw bytes in hex")] = False,
    save: Annotated[
        bool, typer.Option("--save", help="Also request saving the settings to storage")
    ] = False,
) -> None:
    """Write a setting. The bytes are sent as is: no terminator, no integer conversion."""

    try:
        val: Final = bytes.fromhex(value) if hex else value.encode()
    except ValueError as e:
        raise typer.BadParameter(f"not hex: {e}")
    client: Final = get_smpclient(cast(Options, ctx.obj))

    async def f() -> None:
        await connect_with_spinner(client)
        await _request(client, WriteSetting(name=name, val=val), f"Writing {name}")
        if save:
            await _request(client, SaveSettings(), "Saving settings")
        print(f"{name} = {val.hex()} ({len(val)} bytes)" + (", saved" if save else ""))

    asyncio.run(f())


@app.command()
def read(
    ctx: typer.Context,
    name: Annotated[str, typer.Argument(help="Name of the setting, e.g. my/setting")],
) -> None:
    """Read a setting and print it as hex, and as text when it is printable."""

    client: Final = get_smpclient(cast(Options, ctx.obj))

    async def f() -> None:
        await connect_with_spinner(client)
        r: Final = await _request(client, ReadSetting(name=name), f"Reading {name}")
        if success(r):
            text: Final = r.val.decode(errors="replace")
            print(r.val.hex() + (f' "{text}"' if text.isprintable() and text else ""))

    asyncio.run(f())
