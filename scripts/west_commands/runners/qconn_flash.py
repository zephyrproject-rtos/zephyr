# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

"""Runner for the QConn Flash command-line tool."""

import shutil
import tempfile
from pathlib import Path

from runners.core import RunnerCaps, ZephyrBinaryRunner


class QConnFlashBinaryRunner(ZephyrBinaryRunner):
    """Write a complete boot image using QConn Flash."""

    def __init__(self, cfg, tool, chipname, port, baud_rate, erase):
        super().__init__(cfg)
        self.tool = tool
        self.chipname = chipname
        self.port = port
        self.baud_rate = baud_rate
        self.erase = erase

    @classmethod
    def name(cls):
        return 'qconn_flash'

    @classmethod
    def capabilities(cls):
        return RunnerCaps(commands={'flash'}, dev_id=True, erase=True, dry_run=True)

    @classmethod
    def do_add_parser(cls, parser):
        parser.set_defaults(dev_id='/dev/ttyUSB0')
        parser.add_argument('--qconn-flash', required=True, help='path to QConn Flash executable')
        parser.add_argument('--chipname', required=True, help='QConn Flash chip name')
        parser.add_argument('--baud-rate', default='2000000', help='serial port baud rate')

    @classmethod
    def do_create(cls, cfg, args):
        runner = cls(cfg, args.qconn_flash, args.chipname, args.dev_id, args.baud_rate, args.erase)
        runner.dry_run = runner.dry_run or args.dry_run
        return runner

    def do_run(self, command, **kwargs):
        tool = Path(self.require(self.tool))
        self.ensure_output('bin')
        image = Path(self.cfg.bin_file).resolve()
        if self.dry_run:
            self._flash(tool, image)
            return

        # QConn Flash writes configuration files next to the executable.
        with tempfile.TemporaryDirectory(prefix='qconn-flash-') as directory:
            work = Path(directory)
            executable = work / tool.name
            shutil.copy2(tool, executable)
            for name in ('chips', 'utils'):
                shutil.copytree(tool.parent / name, work / name)
            self._flash(executable, image, cwd=work)

    def _flash(self, tool, image, cwd=None):
        cmd = [
            str(tool),
            '--chipname',
            self.chipname,
            '--port',
            self.port,
            '--baudrate',
            self.baud_rate,
            '--flash',
        ]

        if self.erase:
            self.check_call([*cmd, '--erase', '--whole_chip'], cwd=cwd)

        self.check_call([*cmd, '--write', '--start', '0x0', '--file', str(image)], cwd=cwd)
