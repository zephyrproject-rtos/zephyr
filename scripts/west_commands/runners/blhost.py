# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-FileCopyrightText: Copyright (c) 2026 Mecha Systems
# SPDX-License-Identifier: Apache-2.0

'''Runner for flashing with blhost, through the ROM bootloader of NXP MCUs.'''

import argparse
import json
import shlex
import subprocess
import time
from pathlib import Path

from runners.core import BuildConfiguration, FileType, RunnerCaps, ZephyrBinaryRunner

# blhost get-property tags
PROPERTY_CURRENT_VERSION = '1'
PROPERTY_FLASH_SECTOR_SIZE = '5'

DEFAULT_BOOTLOADER_TIMEOUT = 30.0  # seconds


class BlhostBinaryRunner(ZephyrBinaryRunner):
    '''Runner front-end for blhost, from NXP's SPSDK.'''

    def __init__(
        self,
        cfg,
        dev_id=None,
        port=None,
        baud_rate=None,
        flash_addr=0x0,
        erase=False,
        recover=False,
        reset=True,
        blhost='blhost',
        tool_opt=None,
        bootloader_timeout=DEFAULT_BOOTLOADER_TIMEOUT,
        dry_run=False,
    ):
        super().__init__(cfg)
        if port and dev_id:
            self.logger.warning('--port is given, so --dev-id is ignored')
        if baud_rate and not port:
            self.logger.warning('--baud-rate is only used with --port, so it is ignored')
        if port:
            self.interface = ['--port', f'{port},{baud_rate}' if baud_rate else port]
        elif dev_id:
            self.interface = ['--usb', dev_id]
        else:
            self.interface = None
        self.flash_addr = flash_addr
        self.erase = erase
        self.recover = recover
        self.reset = reset
        self.blhost = blhost
        self.tool_opt = [opt for opts in tool_opt or [] for opt in shlex.split(opts)]
        self.bootloader_timeout = bootloader_timeout
        self.dry_run = dry_run

    @classmethod
    def name(cls):
        return 'blhost'

    @classmethod
    def capabilities(cls):
        return RunnerCaps(
            commands={'flash'},
            dev_id=True,
            flash_addr=True,
            erase=True,
            reset=True,
            baud_rate=True,
            dry_run=True,
            file=True,
            tool_opt=True,
        )

    @classmethod
    def dev_id_help(cls) -> str:
        return (
            'USB VID:PID, device path or device name of the bootloader; '
            'nxpdevscan lists connected devices.'
        )

    @classmethod
    def tool_opt_help(cls) -> str:
        return "Additional options for blhost, e.g. '--timeout 10000'"

    @classmethod
    def do_add_parser(cls, parser):
        parser.add_argument('--pid', dest='dev_id', help=cls.dev_id_help())
        parser.add_argument(
            '--port', help='serial port of the bootloader, used instead of USB; see --baud-rate'
        )
        parser.add_argument(
            '--blhost', default='blhost', help='blhost executable; defaults to "blhost"'
        )
        parser.add_argument(
            '--recover',
            action=argparse.BooleanOptionalAction,
            default=False,
            help='erase all of the flash and disable flash security before flashing '
            '(blhost flash-erase-all-unsecure)',
        )
        parser.add_argument(
            '--bootloader-timeout',
            type=float,
            default=DEFAULT_BOOTLOADER_TIMEOUT,
            help=f'seconds to wait for the bootloader (default: {DEFAULT_BOOTLOADER_TIMEOUT})',
        )
        parser.set_defaults(reset=True)

    @classmethod
    def do_create(cls, cfg, args):
        flash_addr = 0x0
        if args.dt_flash:
            flash_addr = cls.get_flash_address(args, BuildConfiguration(cfg.build_dir))
        return BlhostBinaryRunner(
            cfg,
            dev_id=args.dev_id,
            port=args.port,
            baud_rate=args.baud_rate,
            flash_addr=flash_addr,
            erase=args.erase,
            recover=args.recover,
            reset=args.reset,
            blhost=args.blhost,
            tool_opt=args.tool_opt,
            bootloader_timeout=args.bootloader_timeout,
            dry_run=args.dry_run,
        )

    def _cmd(self, *args, use_json=False):
        json_opt = ['--json'] if use_json else []
        return [self.blhost, *self.interface, *self.tool_opt, *json_opt, '--', *args]

    def _query(self, *args):
        output = self.check_output(self._cmd(*args, use_json=True), stderr=subprocess.PIPE)
        return json.loads(output)['response']

    def _wait_for_bootloader(self):
        deadline = time.monotonic() + self.bootloader_timeout
        waiting = False
        while True:
            try:
                self._query('get-property', PROPERTY_CURRENT_VERSION)
                return
            except subprocess.CalledProcessError as e:
                error = (e.stderr or b'').decode(errors='replace').strip()
            except (ValueError, KeyError) as e:
                error = f'unexpected blhost output: {e}'
            if time.monotonic() >= deadline:
                raise RuntimeError(
                    f'No bootloader found within {self.bootloader_timeout:g} s. '
                    f'Last blhost error: {error}'
                )
            if not waiting:
                print('Waiting for the bootloader; start it on the board...')
                waiting = True
            time.sleep(0.5)

    def _flash_sector_size(self):
        try:
            sector = self._query('get-property', PROPERTY_FLASH_SECTOR_SIZE, '0')[0]
        except subprocess.CalledProcessError as e:
            error = (e.stderr or b'').decode(errors='replace').strip()
            raise RuntimeError(f'Cannot read the flash sector size: {error}') from None
        except (ValueError, KeyError, IndexError) as e:
            raise RuntimeError(f'Cannot read the flash sector size: {e}') from None
        if not isinstance(sector, int) or sector <= 0:
            raise RuntimeError(f'Invalid flash sector size from the bootloader: {sector!r}')
        return sector

    def do_run(self, command, **kwargs):
        if self.interface is None:
            raise RuntimeError(
                'Please specify the bootloader with the -i/--dev-id or --pid (USB VID:PID) or '
                'the --port command-line switch.'
            )
        self.blhost = self.require(self.blhost)
        if self.cfg.file:
            if self.cfg.file_type != FileType.BIN:
                raise ValueError('Cannot flash; blhost runner only supports bin type')
            bin_file = self.cfg.file
        else:
            self.ensure_output('bin')
            bin_file = self.cfg.bin_file

        if not self.dry_run:
            self._wait_for_bootloader()

        if self.recover:
            self.check_call(self._cmd('flash-erase-all-unsecure'))
        elif self.erase:
            self.check_call(self._cmd('flash-erase-all'))
        else:
            # Erase only what the image needs, so data stored behind it is kept. A dry run has
            # no device to ask for its sector size, so it shows the image size as is.
            sector = 1 if self.dry_run else self._flash_sector_size()
            length = -(-Path(bin_file).stat().st_size // sector) * sector
            self.check_call(self._cmd('flash-erase-region', hex(self.flash_addr), str(length)))

        self.check_call(self._cmd('write-memory', hex(self.flash_addr), bin_file))

        if self.reset:
            self.check_call(self._cmd('reset'))
