# Copyright 2025 NXP
# Copyright 2026 Mecha Systems
#
# SPDX-License-Identifier: Apache-2.0

'''Runner for flashing with SPSDK.'''

import argparse
import json
import logging
import os
import shlex
import subprocess
import time
from pathlib import Path

from runners.core import BuildConfiguration, FileType, RunnerCaps, ZephyrBinaryRunner

# blhost get-property tags
PROPERTY_CURRENT_VERSION = '1'
PROPERTY_FLASH_SECTOR_SIZE = '5'

DEFAULT_BOOTLOADER_TIMEOUT = 30.0  # seconds


class SPSDKBinaryRunner(ZephyrBinaryRunner):
    '''Runner front-end for SPSDK.'''

    def __init__(
        self,
        cfg,
        dev_id,
        bootdevice=None,
        family=None,
        bootloader=None,
        flashbin=None,
        containers=None,
        commander=None,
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
        self.dev_id = dev_id
        self.file = cfg.file
        self.file_type = cfg.file_type
        self.hex_name = cfg.hex_file
        self.bin_name = cfg.bin_file
        self.elf_name = cfg.elf_file

        self.bootdevice = bootdevice
        self.family = family
        self.bootloader = bootloader
        self.flashbin = flashbin
        self.containers = containers
        self.commander = commander

        # i.MX boards give the boot image arguments of nxpuuu. Other boards are flashed through
        # the ROM bootloader of the MCU with blhost. --family is not used to decide, as other
        # SPSDK tools take it too.
        self.use_blhost = not any((bootloader, flashbin, containers))
        if self.use_blhost:
            if family:
                self.logger.warning('--family is only used with nxpuuu, so it is ignored')
            if port and dev_id:
                self.logger.warning('--port is given, so --dev-id is ignored')
            if baud_rate and not port:
                self.logger.warning('--baud-rate is only used with --port, so it is ignored')
        else:
            blhost_only = {
                '--port': port,
                '--baud-rate': baud_rate,
                '--erase': erase,
                '--recover': recover,
                '--file': cfg.file,
                '--tool-opt': tool_opt,
            }
            ignored = [opt for opt, value in blhost_only.items() if value]
            if ignored:
                self.logger.warning(f'{", ".join(ignored)}: only used with blhost, so ignored')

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
        return 'spsdk'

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
            'nxpuuu: SPSDK serial number for the board. blhost: USB VID:PID, device path or '
            'device name of the bootloader; nxpdevscan lists connected devices.'
        )

    @classmethod
    def tool_opt_help(cls) -> str:
        return "Additional options for blhost, e.g. '--timeout 10000'"

    @classmethod
    def do_add_parser(cls, parser):
        parser.add_argument('--bootdevice', default='spl', help='boot device')
        parser.add_argument('--family', help='family')
        parser.add_argument('--bootloader', help='bootloader')
        parser.add_argument('--flashbin', help='nxp container image flash.bin')
        parser.add_argument('--containers', help='container count in flash.bin: one or two')
        parser.add_argument(
            '--commander',
            default='nxpuuu',
            help="SPSDK Commander, default is nxpuuu",
        )
        parser.add_argument('--pid', dest='dev_id', help='USB VID:PID of the bootloader (blhost)')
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
        return SPSDKBinaryRunner(
            cfg,
            bootdevice=args.bootdevice,
            family=args.family,
            bootloader=args.bootloader,
            flashbin=args.flashbin,
            containers=args.containers,
            commander=args.commander,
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

    def do_run(self, command, **kwargs):
        if self.use_blhost:
            self.flash_blhost()
            return

        nxpuuu_args = ('family', 'bootloader', 'flashbin', 'containers')
        missing = [f'--{arg}' for arg in nxpuuu_args if not getattr(self, arg)]
        if missing:
            raise RuntimeError(f'Missing nxpuuu arguments: {", ".join(missing)}')

        self.commander = os.fspath(Path(self.require(self.commander)).resolve())

        if command == 'flash':
            self.flash(**kwargs)

    def flash(self, **kwargs):
        self.logger.info(f"Flashing file: {self.flashbin}")

        kwargs = {}
        if not self.logger.isEnabledFor(logging.DEBUG):
            kwargs['stdout'] = subprocess.DEVNULL

        if self.dev_id:
            cmd_with_id = [self.commander] + [(f'-us={self.dev_id}' if self.dev_id else '')]
        else:
            cmd_with_id = [self.commander]
        if self.bootdevice == 'spl':
            if self.containers == 'one':
                cmd = cmd_with_id + ['run'] + [f"SDPS[-t 10000]: boot -f {self.flashbin}"]
                self.logger.info(f"Command: {cmd}")
                self.check_call(cmd, **kwargs)
            elif self.containers == 'two':
                cmd = cmd_with_id + ['run'] + [f"SDPS[-t 10000]: boot -f {self.flashbin}"]
                self.logger.info(f"Command: {cmd}")
                self.check_call(cmd, **kwargs)
                cmd = cmd_with_id + ['run'] + ["SDPV: delay 1000"]
                self.logger.info(f"Command: {cmd}")
                self.check_call(cmd, **kwargs)
                cmd = cmd_with_id + ['run'] + [f"SDPV: write -f {self.flashbin} -skipspl"]
                self.logger.info(f"Command: {cmd}")
                self.check_call(cmd, **kwargs)
                cmd = cmd_with_id + ['run'] + ["SDPV: jump"]
                self.logger.info(f"Command: {cmd}")
                self.check_call(cmd, **kwargs)
            else:
                raise ValueError(f"Invalid containers count: {self.containers}")
        else:
            cmd = (
                [self.commander]
                + ['write']
                + ['-b', f'{self.bootdevice}']
                + ['-f', f'{self.family}']
                + [f'{self.bootloader}']
                + [f'{self.flashbin}']
            )
            self.logger.info(f"Command: {cmd}")
            self.check_call(cmd, **kwargs)

    def _blhost_cmd(self, *args, use_json=False):
        json_opt = ['--json'] if use_json else []
        return [self.blhost, *self.interface, *self.tool_opt, *json_opt, '--', *args]

    def _blhost_query(self, *args):
        output = self.check_output(self._blhost_cmd(*args, use_json=True), stderr=subprocess.PIPE)
        return json.loads(output)['response']

    def _wait_for_bootloader(self):
        deadline = time.monotonic() + self.bootloader_timeout
        waiting = False
        while True:
            try:
                self._blhost_query('get-property', PROPERTY_CURRENT_VERSION)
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
            self.logger.debug(f'No bootloader yet ({error}), retrying')
            if not waiting:
                print('Waiting for the bootloader; start it on the board...')
                waiting = True
            time.sleep(0.5)

    def _flash_sector_size(self):
        try:
            sector = self._blhost_query('get-property', PROPERTY_FLASH_SECTOR_SIZE, '0')[0]
        except subprocess.CalledProcessError as e:
            error = (e.stderr or b'').decode(errors='replace').strip()
            raise RuntimeError(f'Cannot read the flash sector size: {error}') from None
        except (ValueError, KeyError, IndexError) as e:
            raise RuntimeError(f'Cannot read the flash sector size: {e}') from None
        if not isinstance(sector, int) or sector <= 0:
            raise RuntimeError(f'Invalid flash sector size from the bootloader: {sector!r}')
        return sector

    def flash_blhost(self):
        if self.interface is None:
            raise RuntimeError(
                'Please specify the bootloader with the -i/--dev-id or --pid (USB VID:PID) or '
                'the --port command-line switch, or give the nxpuuu arguments of an i.MX board '
                '(--family, --bootloader, --flashbin and --containers).'
            )
        self.blhost = self.require(self.blhost)
        if self.cfg.file:
            if self.cfg.file_type != FileType.BIN:
                raise ValueError('Cannot flash; blhost only supports bin type')
            bin_file = self.cfg.file
        else:
            self.ensure_output('bin')
            bin_file = self.cfg.bin_file

        if not self.dry_run:
            self._wait_for_bootloader()

        if self.recover:
            self.check_call(self._blhost_cmd('flash-erase-all-unsecure'))
        elif self.erase:
            self.check_call(self._blhost_cmd('flash-erase-all'))
        else:
            # Erase only what the image needs, so data stored behind it is kept. A dry run has
            # no device to ask for its sector size, so it shows the image size as is.
            sector = 1 if self.dry_run else self._flash_sector_size()
            length = -(-Path(bin_file).stat().st_size // sector) * sector
            self.check_call(
                self._blhost_cmd('flash-erase-region', hex(self.flash_addr), str(length))
            )

        self.check_call(self._blhost_cmd('write-memory', hex(self.flash_addr), bin_file))

        if self.reset:
            self.check_call(self._blhost_cmd('reset'))
