# SPDX-FileCopyrightText: Copyright (c) 2026 Filip Stojanovic <filipembedded@gmail.com>
# SPDX-License-Identifier: Apache-2.0

"""Runner that programs an external flash with a loader running in RAM.

The part of the image in the external flash goes to the loader, which GDB
loads and controls. The rest goes to another flash runner of the board.
"""

import contextlib
import os
import re
import signal
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

from intelhex import IntelHex

from runners.core import BuildConfiguration, RunnerCaps, ZephyrBinaryRunner

CMD_INFO = 1
CMD_ERASE = 2
CMD_WRITE = 3
CMD_CRC = 5
CMD_FINISH = 6

ERASE_BLOCK_SIZE = 4096
MIN_SPEED = 10 * 1024  # bytes per second, for the timeout only


def run_gdb(gdb, elf_path, commands, timeout=60):
    with tempfile.TemporaryDirectory() as tmp:
        script = Path(tmp) / 'commands.gdb'
        script.write_text('\n'.join(commands) + '\n')
        result = subprocess.run(
            [gdb, '-nx', '-batch', '-x', script, elf_path],
            capture_output=True,
            text=True,
            timeout=timeout,
        )

    if result.returncode != 0:
        raise RuntimeError(f'GDB failed:\n{result.stdout}\n{result.stderr}')

    return result.stdout


def buffer_size(gdb, elf_path):
    # GDB takes the size from the debug info in the ELF, without the board
    output = run_gdb(gdb, elf_path, [r'printf "RESULT size=%d\n", sizeof(mailbox.buf)'])
    return int(re.search(r'RESULT size=(\d+)', output)[1])


def start_commands(port):
    return [
        f'target remote :{port}',
        'load',
        'break loader_ready',
        'continue',
    ]


def loader_command(cmd):
    return [
        'set var mailbox.status = -1',
        f'set var mailbox.cmd = {cmd}',
        'continue',
        'if mailbox.status != 0',
        f'  printf "loader command {cmd} failed: %d\\n", mailbox.status',
        '  quit 1',
        'end',
    ]


def info_commands():
    return loader_command(CMD_INFO) + [
        r'printf "RESULT flash_size=0x%x\n", mailbox.flash_size',
        r'printf "RESULT jedec_id=0x%x\n", mailbox.jedec_id',
    ]


def flash_region(build_dir):
    """Return where the CPU sees the ext-nor0 flash, and the sizes of
    that window and of the chip."""
    flash = BuildConfiguration(str(build_dir)).edt.get_node('ext-nor0')
    regs = flash.parent.regs
    if len(regs) < 2:
        raise RuntimeError(f'{flash.parent.path} has no memory-mapped region')

    window = regs[1]
    chip_size = window.size
    if 'size' in flash.props:
        chip_size = flash.props['size'].val // 8  # the property is in bits

    return window.addr, window.size, chip_size


def split_image(image, base, window_size, chip_size):
    """Return the image without the external flash part, and the (start, end)
    addresses of the segments in the external flash."""
    internal = IntelHex()
    external = []
    for start, end in image.segments():
        if end <= base or start >= base + window_size:
            internal.puts(start, image.tobinstr(start=start, end=end - 1))
        elif start < base or end > base + chip_size:
            raise RuntimeError(f'{start:#x}-{end:#x} does not fit in the flash chip')
        else:
            external.append((start, end))

    return internal, external


def erase_commands(start, end):
    # Only whole blocks can be erased: round start down and end up
    start = start // ERASE_BLOCK_SIZE * ERASE_BLOCK_SIZE
    end = (end + ERASE_BLOCK_SIZE - 1) // ERASE_BLOCK_SIZE * ERASE_BLOCK_SIZE

    return [
        f'set var mailbox.addr = {start:#x}',
        f'set var mailbox.len = {end - start}',
    ] + loader_command(CMD_ERASE)


def write_commands(tmp, addr, data, buf_size):
    commands = []

    for i in range(0, len(data), buf_size):
        chunk = data[i : i + buf_size]
        file = tmp / f'{addr + i:x}.bin'
        file.write_bytes(chunk)
        commands += [
            f'restore {file} binary &mailbox.buf',
            f'set var mailbox.addr = {addr + i:#x}',
            f'set var mailbox.len = {len(chunk)}',
        ] + loader_command(CMD_WRITE)

    return commands


def crc_commands(name, addr, length):
    return (
        [
            f'set var mailbox.addr = {addr:#x}',
            f'set var mailbox.len = {length}',
        ]
        + loader_command(CMD_CRC)
        + [
            f'printf "RESULT {name}=0x%x\\n", mailbox.crc',
        ]
    )


class ExtFlashLoaderBinaryRunner(ZephyrBinaryRunner):
    """Runner front-end for the external flash loader."""

    def __init__(self, cfg, loader_dir, flash_runner, gdb_port):
        super().__init__(cfg)
        self.loader_dir = Path(loader_dir).resolve() if loader_dir else None
        self.flash_runner = flash_runner
        self.gdb_port = gdb_port

    @classmethod
    def name(cls):
        return 'ext_flash_loader'

    @classmethod
    def capabilities(cls):
        return RunnerCaps(commands={'flash'})

    @classmethod
    def do_add_parser(cls, parser):
        parser.add_argument('--loader-dir', help='build directory of the loader')
        parser.add_argument(
            '--flash-runner', required=True, help='runner for everything outside the external flash'
        )
        parser.add_argument(
            '--gdb-port', type=int, default=61234, help='port of the GDB server, default 61234'
        )

    @classmethod
    def do_create(cls, cfg, args):
        return cls(cfg, args.loader_dir, args.flash_runner, args.gdb_port)

    def do_run(self, command, **kwargs):
        self.ensure_output('hex')
        if self.loader_dir is None:
            raise RuntimeError('no loader, use --loader-dir')

        image = IntelHex(self.cfg.hex_file)
        base, window_size, chip_size = flash_region(self.loader_dir)
        internal, external = split_image(image, base, window_size, chip_size)

        with tempfile.TemporaryDirectory() as tmp:
            # The internal part is the last one: its runner resets the board,
            # which starts the application.
            if external:
                self.flash_external(Path(tmp), image, external, base)
            if internal:
                self.flash_internal(Path(tmp), internal)
            else:
                self.logger.info('reset the board to start the application')

    def flash_internal(self, tmp, internal):
        file = tmp / 'internal.hex'
        internal.write_hex_file(str(file))
        self.check_call(
            self.west('flash', self.cfg.build_dir)
            + ['-r', self.flash_runner, '--hex-file', str(file)]
        )

    def flash_external(self, tmp, image, segments, base):
        elf_path = self.loader_dir / 'zephyr' / 'zephyr.elf'
        buf_size = buffer_size(self.cfg.gdb, elf_path)
        timeout = 60
        commands = start_commands(self.gdb_port) + info_commands()

        # Erase everything first: two segments can share an erase block
        for start, end in segments:
            commands += erase_commands(start - base, end - base)
        for start, end in segments:
            data = image.tobinstr(start=start, end=end - 1)
            commands += write_commands(tmp, start - base, data, buf_size)
            timeout += len(data) // MIN_SPEED
        for start, end in segments:
            commands += crc_commands(f'crc_{start:x}', start - base, end - start)
        commands += loader_command(CMD_FINISH)

        log = tmp / 'server.log'
        try:
            # GDB keeps trying to connect until the server is ready
            with self.debug_server(log):
                output = run_gdb(self.cfg.gdb, elf_path, commands, timeout)
        except (RuntimeError, subprocess.TimeoutExpired) as e:
            raise RuntimeError(f'{e}\nGDB server output:\n{log.read_text()}') from None

        results = dict(re.findall(r'RESULT (\w+)=(\S+)', output))
        for start, end in segments:
            expected = zlib.crc32(image.tobinstr(start=start, end=end - 1))
            if int(results[f'crc_{start:x}'], 0) != expected:
                raise RuntimeError(f'CRC mismatch at {start:#x}, expected {expected:#x}')
            self.logger.info(f'{start:#x}-{end:#x}: flash content matches the file')

    @staticmethod
    def west(command, build_dir):
        return [sys.executable, '-m', 'west', command, '--no-rebuild', '-d', str(build_dir)]

    @contextlib.contextmanager
    def debug_server(self, log):
        """Run the GDB server of the board while the "with" block is active."""
        with open(log, 'w') as f:
            server = self.popen_ignore_int(
                self.west('debugserver', self.loader_dir),
                stdin=subprocess.DEVNULL,
                stdout=f,
                stderr=subprocess.STDOUT,
            )
        try:
            yield
        finally:
            # west starts the server as its child: stop the whole group
            if server.poll() is None:
                if os.name == 'nt':
                    server.send_signal(signal.CTRL_BREAK_EVENT)
                else:
                    os.killpg(server.pid, signal.SIGINT)
            try:
                server.wait(timeout=5)  # pylint: disable=unexpected-keyword-arg
            except subprocess.TimeoutExpired:
                server.kill()
                server.wait()
