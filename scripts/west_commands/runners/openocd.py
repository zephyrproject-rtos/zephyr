# Copyright (c) 2017 Linaro Limited.
# Copyright (c) 2024 Tenstorrent AI ULC
#
# SPDX-License-Identifier: Apache-2.0
#
# pylint: disable=duplicate-code

'''Runner for openocd.'''

import argparse
import logging
import re
import subprocess
from os import name as os_name
from os import path
from pathlib import Path

from zephyr_ext_common import ZEPHYR_BASE

if os_name != "nt":
    import sys
    import termios

from runners.core import FileType, RunnerCaps, ZephyrBinaryRunner, elf_entry_point

_logger = logging.getLogger('runners')

DEFAULT_OPENOCD_TCL_PORT = 6333
DEFAULT_OPENOCD_TELNET_PORT = 4444
DEFAULT_OPENOCD_GDB_PORT = 3333
DEFAULT_OPENOCD_RTT_PORT = 5555
DEFAULT_OPENOCD_RESET_HALT_CMD = 'reset init'
DEFAULT_OPENOCD_RESET_RUN_CMD = 'reset run'
DEFAULT_OPENOCD_TARGET_HANDLE = "_TARGETNAME"

def to_num(number):
    dev_match = re.search(r"^\d*\+dev", number)
    dev_version = dev_match is not None

    num_match = re.search(r"^\d*", number)
    num = int(num_match.group(0))

    if dev_version:
        num += 1

    return num

class OpenOcdBinaryRunner(ZephyrBinaryRunner):
    '''Runner front-end for openocd.'''

    def __init__(self, cfg, pre_init=None, pre_init_flash=None,
                 reset_halt_cmd=DEFAULT_OPENOCD_RESET_HALT_CMD,
                 pre_load=None, erase_cmd=None, load_cmd=None, verify_cmd=None,
                 post_verify=None, do_verify=False, do_verify_only=False, do_erase=False,
                 tui=None, config=None, serial=None, image_type=None,
                 flash_address=None, no_halt=False, no_init=False, no_targets=False,
                 tcl_port=DEFAULT_OPENOCD_TCL_PORT,
                 telnet_port=DEFAULT_OPENOCD_TELNET_PORT,
                 log_file=None,
                 gdb_port=DEFAULT_OPENOCD_GDB_PORT,
                 gdb_client_port=DEFAULT_OPENOCD_GDB_PORT,
                 gdb_init=None, load=True,
                 target_handle=DEFAULT_OPENOCD_TARGET_HANDLE,
                 rtt_port=DEFAULT_OPENOCD_RTT_PORT, rtt_server=False,
                 gdb_pre_debug=None, reset=True, reset_run_cmd=DEFAULT_OPENOCD_RESET_RUN_CMD):
        super().__init__(cfg)

        if not path.exists(cfg.board_dir):
            # try to find the board support in-tree
            cfg_board_path = path.normpath(cfg.board_dir)
            boards_parent = cfg_board_path.split('boards')[0]
            boards_and_below = path.relpath(cfg_board_path, boards_parent)
            support = path.join(ZEPHYR_BASE, boards_and_below, 'support')
        else:
            support = path.join(cfg.board_dir, 'support')


        if not config:
            default = path.join(support, 'openocd.cfg')
            if path.exists(default):
                config = [default]
        self.openocd_config = config

        search_args = []
        if path.exists(support):
            search_args.append('-s')
            search_args.append(support)

        if self.openocd_config is not None:
            for i in self.openocd_config:
                if path.exists(i) and not path.samefile(path.dirname(i), support):
                    search_args.append('-s')
                    search_args.append(path.dirname(i))

        if cfg.openocd_search is not None:
            for p in cfg.openocd_search:
                search_args.extend(['-s', p])
        self.openocd_cmd = [cfg.openocd or 'openocd'] + search_args
        # openocd doesn't cope with Windows path names, so convert
        # them to POSIX style just to be sure.
        self.file = Path(cfg.file).as_posix() if cfg.file else None
        self.elf_name = Path(cfg.elf_file).as_posix() if cfg.elf_file else None
        self.hex_name = Path(cfg.hex_file).as_posix() if cfg.hex_file else None
        self.bin_name = Path(cfg.bin_file).as_posix() if cfg.bin_file else None
        self.pre_init_flash = pre_init_flash or []
        self.pre_init = pre_init or []
        self.reset_halt_cmd = reset_halt_cmd
        self.pre_load = pre_load or []
        self.erase_cmd = erase_cmd
        self.load_cmd = load_cmd
        self.verify_cmd = verify_cmd
        self.post_verify = post_verify or []
        self.do_verify = do_verify or False
        self.do_verify_only = do_verify_only or False
        self.do_erase = do_erase or False
        self.tcl_port = tcl_port
        self.telnet_port = telnet_port
        self.gdb_port = gdb_port
        self.gdb_client_port = gdb_client_port
        self.gdb_cmd = [cfg.gdb] if cfg.gdb else None
        self.tui_arg = ['-tui'] if tui else []
        self.halt_arg = [] if no_halt else ['-c halt']
        self.init_arg = [] if no_init else ['-c init']
        self.targets_arg = [] if no_targets else ['-c targets']
        self.serial = ['-c set _ZEPHYR_BOARD_SERIAL ' + serial] if serial else []
        self.image_type = image_type
        self.flash_address = flash_address
        self.gdb_init = gdb_init or []
        self.load_arg = ['-ex', 'load'] if load else []
        self.target_handle = target_handle
        self.log_file = Path(log_file).as_posix() if log_file else None
        self.rtt_port = rtt_port
        self.rtt_server = rtt_server
        self.gdb_pre_debug = gdb_pre_debug or []
        self.reset = reset
        self.reset_run_cmd = reset_run_cmd

    @classmethod
    def name(cls):
        return 'openocd'

    @classmethod
    def capabilities(cls):
        return RunnerCaps(commands={'flash', 'debug', 'debugserver', 'attach', 'rtt', 'load'},
                          dev_id=True, rtt=True, erase=True, reset=True, skip_load=True,
                          file=True, gdb_init=True)

    @classmethod
    def dev_id_help(cls) -> str:
        return '''Selects the debug adapter by its serial number. The value is
                  passed to the OpenOCD config as _ZEPHYR_BOARD_SERIAL.'''

    @classmethod
    def do_add_parser(cls, parser):
        parser.add_argument('--config', action='append',
                            help='''if given, override default config file;
                            may be given multiple times''')
        parser.add_argument('--serial', dest='dev_id', default="",
                            help='''Deprecated: use -i/--dev-id instead. Selects the
                            debug adapter by its serial number.''')
        # Deprecated --use-* flags for backward compatibility
        parser.add_argument('--use-hex', action='store_const',
                            dest='use_image_type', const='hex',
                            help=argparse.SUPPRESS)
        parser.add_argument('--use-elf', action='store_const',
                            dest='use_image_type', const='elf',
                            help=argparse.SUPPRESS)
        parser.add_argument('--use-bin', action='store_const',
                            dest='use_image_type', const='bin',
                            help=argparse.SUPPRESS)
        parser.add_argument('--flash-address', default=None,
                            help='flash address to use when flashing BIN file')
        # Options for flashing:
        parser.add_argument('--cmd-pre-init', action='append',
                            help='''Command to run before calling init;
                            may be given multiple times''')
        parser.add_argument('--cmd-pre-init-flash', action='append',
                            help='''Command to run before calling init when performing a flash;
                            may be given multiple times;
                            When set, existing --cmd-pre-init will be ignored when flashing''')
        parser.add_argument('--cmd-reset-halt', default=DEFAULT_OPENOCD_RESET_HALT_CMD,
                            help=f'''Command to run for resetting and halting the target,
                            defaults to "{DEFAULT_OPENOCD_RESET_HALT_CMD}"''')
        parser.add_argument('--cmd-pre-load', action='append',
                            help='''Command to run before flashing;
                            may be given multiple times''')
        parser.add_argument('--cmd-erase', action='append',
                            help='''Command to erase device; may be given multiple times''')
        parser.add_argument('--cmd-load',
                            help='''Command to load/flash binary
                            (required when flashing)''')
        parser.add_argument('--cmd-verify',
                            help='''Command to verify flashed binary''')
        parser.add_argument('--cmd-post-verify', action='append',
                            help='''Command to run after verification;
                            may be given multiple times''')
        parser.add_argument('--cmd-reset-run', default=DEFAULT_OPENOCD_RESET_RUN_CMD,
                            help=f'''Command to run for resetting and running the target,
                            defaults to "{DEFAULT_OPENOCD_RESET_RUN_CMD}"''')
        parser.add_argument('--verify', action='store_true',
                            help='if given, verify after flash')
        parser.add_argument('--verify-only', action='store_true',
                            help='if given, do verify and verify only. No flashing')

        # Options for debugging:
        parser.add_argument('--tui', default=False, action='store_true',
                            help='if given, GDB uses -tui')
        parser.add_argument('--log-file',
                            default=None,
                            help='''Select the file to use as log output (overwritten) using
                            openocd --log_output option''')
        parser.add_argument('--tcl-port', default=DEFAULT_OPENOCD_TCL_PORT,
                            help='openocd TCL port, defaults to 6333')
        parser.add_argument('--telnet-port',
                            default=DEFAULT_OPENOCD_TELNET_PORT,
                            help='openocd telnet port, defaults to 4444')
        parser.add_argument('--gdb-port', default=DEFAULT_OPENOCD_GDB_PORT,
                            help='openocd gdb port, defaults to 3333')
        parser.add_argument('--gdb-client-port', default=DEFAULT_OPENOCD_GDB_PORT,
                            help='''openocd gdb client port if multiple ports come
                            up, defaults to 3333''')
        parser.add_argument('--no-halt', action='store_true',
                            help='if given, no halt issued in gdb server cmd')
        parser.add_argument('--no-init', action='store_true',
                            help='if given, no init issued in gdb server cmd')
        parser.add_argument('--no-targets', action='store_true',
                            help='if given, no target issued in gdb server cmd')
        parser.add_argument('--target-handle', default=DEFAULT_OPENOCD_TARGET_HANDLE,
                            help=f'''Internal handle used in openocd targets cfg
                            files, defaults to "{DEFAULT_OPENOCD_TARGET_HANDLE}".
                            ''')
        parser.add_argument('--rtt-port', default=DEFAULT_OPENOCD_RTT_PORT,
                            help='openocd rtt port, defaults to 5555')
        parser.add_argument('--rtt-server', default=False, action='store_true',
                            help='''start the RTT server while debugging.
                            To view the RTT log, connect to the rtt port using
                            a command like telnet.''')
        parser.add_argument('--gdb-pre-debug', action='append',
                            help='''if given, gdb command (-ex) to run
                            after loading the image during 'debug';
                            may be given multiple times''')

        parser.set_defaults(reset=True)


    @classmethod
    def do_create(cls, cfg, args):
        # Handle deprecated --use-* flags
        if args.use_image_type:
            _logger.warning('--use-hex/--use-elf/--use-bin are deprecated, '
                            'use --file-type instead')
            if cfg.file_type == FileType.OTHER or cfg.file_type is None:
                # Map deprecated string to FileType enum
                type_map = {'hex': FileType.HEX, 'elf': FileType.ELF, 'bin': FileType.BIN}
                image_type = type_map.get(args.use_image_type)
            else:
                image_type = cfg.file_type
        else:
            image_type = cfg.file_type

        return OpenOcdBinaryRunner(
            cfg,
            pre_init=args.cmd_pre_init, pre_init_flash=args.cmd_pre_init_flash,
            reset_halt_cmd=args.cmd_reset_halt,
            pre_load=args.cmd_pre_load, erase_cmd=args.cmd_erase, load_cmd=args.cmd_load,
            verify_cmd=args.cmd_verify, post_verify=args.cmd_post_verify,
            do_verify=args.verify, do_verify_only=args.verify_only, do_erase=args.erase,
            tui=args.tui, config=args.config, serial=args.dev_id,
            image_type=image_type,
            flash_address=args.flash_address, no_halt=args.no_halt, no_init=args.no_init,
            no_targets=args.no_targets, tcl_port=args.tcl_port,
            telnet_port=args.telnet_port, log_file=args.log_file, gdb_port=args.gdb_port,
            gdb_client_port=args.gdb_client_port, gdb_init=args.gdb_init,
            load=args.load, target_handle=args.target_handle,
            rtt_port=args.rtt_port, rtt_server=args.rtt_server,
            gdb_pre_debug=args.gdb_pre_debug, reset=args.reset,
            reset_run_cmd=args.cmd_reset_run)

    def print_gdbserver_message(self):
        if not self.thread_info_enabled:
            thread_msg = '; no thread info available'
        elif not self.target_supports_rtos():
            thread_msg = '; no thread info available (OpenOCD Zephyr RTOS ' \
                         'awareness is not supported on this architecture)'
        elif self.supports_thread_info():
            thread_msg = '; thread info enabled'
        else:
            thread_msg = '; update OpenOCD software for thread info'
        self.logger.info('OpenOCD GDB server running on port '
                         f'{self.gdb_port}{thread_msg}')

    def print_rttserver_message(self):
        self.logger.info(f'OpenOCD RTT server running on port {self.rtt_port}')

    def read_version(self):
        self.require(self.openocd_cmd[0])

        # OpenOCD prints in stderr, need redirect to get output
        out = self.check_output([self.openocd_cmd[0], '--version'],
                                stderr=subprocess.STDOUT).decode()

        # Account for version info format of ADI fork of OpenOCD as well
        version_match = re.search(r"Open On-Chip Debugger.* v?(\d+.\d+.\d+)", out)
        version = version_match.group(1).split('.')

        return [to_num(i) for i in version]

    def supports_thread_info(self):
        # Zephyr rtos was introduced after 0.11.0
        (major, minor, rev) = self.read_version()
        return (major, minor, rev) > (0, 11, 0)

    def target_supports_rtos(self):
        # OpenOCD's '-rtos Zephyr' awareness is only implemented for a
        # subset of target architectures (cortex_m, cortex_r4, hla_target
        # and arcv2). Appending it for any other architecture makes OpenOCD
        # abort with "Could not find target in Zephyr compatibility list",
        # which surfaces as a silent 'west debug' timeout. Gate on the arch
        # so unsupported targets degrade gracefully instead.
        return (self.build_conf.getboolean('CONFIG_CPU_CORTEX_M') or
                self.build_conf.getboolean('CONFIG_CPU_AARCH32_CORTEX_R') or
                self.build_conf.getboolean('CONFIG_ISA_ARCV2'))

    def do_run(self, command, **kwargs):
        self.require(self.openocd_cmd[0])

        self.cfg_cmd = []
        if self.openocd_config is not None:
            for i in self.openocd_config:
                self.cfg_cmd.append('-f')
                self.cfg_cmd.append(i)

        if self.log_file is not None:
            self.logger.info(f'OpenOCD log file: {self.log_file}')
            self.openocd_cmd += ['--log_output', self.log_file]

        if command == 'flash':
            self.do_flash(**kwargs)
        elif command in ('attach', 'debug', 'rtt'):
            self.do_attach_debug_rtt(command, **kwargs)
        elif command == 'load':
            self.do_load(**kwargs)
        else:
            self.do_debugserver(**kwargs)

    def _openocd_cmd(self, cmd_list):
        """Convert a list of commands to openocd -c arguments."""
        return [x for cmd in cmd_list for x in ("-c", cmd)]

    def do_flash(self, **kwargs):
        if self.file is not None:
            image_file = self.file
        elif self.image_type == FileType.ELF:
            if self.elf_name is None:
                raise ValueError('Cannot flash; no .elf specified')
            image_file = self.elf_name
        elif self.image_type == FileType.BIN:
            self.ensure_output('bin')
            image_file = self.bin_name
        else:
            self.ensure_output('hex')
            image_file = self.hex_name

        if self.image_type == FileType.BIN:
            if self.load_cmd is None:
                raise ValueError('Cannot flash; load command is missing')
            if self.flash_address is None:
                raise ValueError('Cannot flash; flash address is missing')
        elif self.image_type != FileType.ELF:
            if self.load_cmd is None:
                raise ValueError('Cannot flash; load command is missing')
            if self.verify_cmd is None:
                raise ValueError('Cannot flash; verify command is missing')

        self.logger.info(f'Flashing file: {image_file}')

        if self.image_type == FileType.ELF:
            epilogue = []
            if self.reset:
                if self.reset_run_cmd == DEFAULT_OPENOCD_RESET_RUN_CMD:
                    epilogue = ['-c', f'resume 0x{elf_entry_point(image_file):016x}']
                else:
                    epilogue = ['-c', self.reset_run_cmd]
            epilogue += ['-c', 'shutdown']

            tail = self._ram_load_args(image_file) + epilogue
        else:
            pre_load_cmd = self._openocd_cmd(self.pre_load)
            post_verify_cmd = self._openocd_cmd(self.post_verify)

            load_image = []
            if not self.do_verify_only:
                load_image = ['-c', self.reset_halt_cmd]
                if self.do_erase:
                    if self.erase_cmd is None:
                        self.logger.error('--erase not supported for target without --cmd-erase')
                        return
                    load_image += self._openocd_cmd(self.erase_cmd)
                    if self.image_type != FileType.BIN and self.load_cmd.endswith(' erase'):
                        self.load_cmd = self.load_cmd[:-6]

                if self.image_type == FileType.BIN:
                    load_image += ['-c', f'{self.load_cmd} {image_file} {self.flash_address}']
                else:
                    load_image += ['-c', f'{self.load_cmd} {image_file}']

            verify_image = []
            if self.do_verify or self.do_verify_only:
                if self.image_type == FileType.BIN:
                    if self.verify_cmd:
                        verify_cmd = f'{self.verify_cmd} {image_file} {self.flash_address}'
                        verify_image = ['-c', self.reset_halt_cmd, '-c', verify_cmd]
                else:
                    verify_image = ['-c', self.reset_halt_cmd,
                                    '-c', f'{self.verify_cmd} {image_file}']

            epilogue = []
            if self.reset:
                epilogue = ['-c', self.reset_run_cmd]
            epilogue += ['-c', 'shutdown']

            tail = (pre_load_cmd + load_image +
                    verify_image + post_verify_cmd +
                    epilogue)

        self.check_call(self._flash_head() + tail)

    def _flash_head(self):
        """openocd arguments up to and including 'init' and 'targets'."""
        pre_init = self.pre_init_flash if self.pre_init_flash else self.pre_init
        return (self.openocd_cmd + self.serial + self.cfg_cmd +
                self._openocd_cmd(pre_init) + self.init_arg + self.targets_arg)

    def _ram_load_args(self, elf_file):
        """-c arguments that reset or halt the target, write an ELF file into
        RAM and optionally verify it."""
        pre_load_cmd = []
        load_image = []
        if not self.do_verify_only:
            pre_load_cmd = self._openocd_cmd(self.pre_load)
            load_image = ['-c', self.reset_halt_cmd,
                          '-c', 'load_image ' + elf_file]

        verify_image = []
        post_verify_cmd = []
        if self.do_verify or self.do_verify_only:
            verify_image = ['-c', 'verify_image ' + elf_file]
            post_verify_cmd = self._openocd_cmd(self.post_verify)

        return (pre_load_cmd + load_image +
                verify_image + post_verify_cmd)

    def do_load(self, **kwargs):
        if self.file is not None:
            if self.image_type != FileType.ELF:
                raise ValueError('Cannot load; only an ELF file can be loaded '
                                 'into RAM (use --file-type=elf)')
            elf_file = self.file
        elif self.elf_name is not None:
            self.ensure_output('elf')
            elf_file = self.elf_name
        else:
            raise ValueError('Cannot load; no .elf specified')

        # The target is not reset after loading: RAM may be cleared by a
        # reset, and the reset vector most likely points at flash.
        self.logger.info(f'Loading {elf_file} into RAM')
        self.check_call(self._flash_head() + self._ram_load_args(elf_file) +
                        ['-c', f'resume 0x{elf_entry_point(elf_file):016x}',
                         '-c', 'shutdown'])

    def do_attach_debug_rtt(self, command, **kwargs):
        if self.gdb_cmd is None:
            raise ValueError('Cannot debug; no gdb specified')
        if self.elf_name is None:
            raise ValueError('Cannot debug; no .elf specified')

        pre_init_cmd = []
        for i in self.pre_init:
            pre_init_cmd.append("-c")
            pre_init_cmd.append(i)

        if (self.thread_info_enabled and self.supports_thread_info() and
                self.target_supports_rtos()):
            pre_init_cmd.append("-c")
            rtos_command = f'${self.target_handle} configure -rtos Zephyr'
            pre_init_cmd.append(rtos_command)

        server_cmd = (self.openocd_cmd + self.serial + self.cfg_cmd +
                      ['-c', f'tcl_port {self.tcl_port}',
                       '-c', f'telnet_port {self.telnet_port}',
                       '-c', f'gdb_port {self.gdb_port}'] +
                      pre_init_cmd + self.init_arg + self.targets_arg +
                      self.halt_arg)

        if self.rtt_server and command != 'rtt':
            rtt_address = self.get_rtt_address()
            if rtt_address is None:
                raise ValueError("RTT Control block not found")

            server_cmd = (
                server_cmd
                + ['-c', f'rtt setup 0x{rtt_address:x} 0x10 "SEGGER RTT"']
                + ['-c', 'rtt start']
                + ['-c', f'rtt server start {self.rtt_port} 0']
            )

        if command == 'rtt':
            # Run GDB in batch mode. This will disable pagination automatically
            gdb_args = ['--batch']
        else:
            gdb_args = []
        gdb_cmd = (self.gdb_cmd + gdb_args + self.tui_arg +
                   ['-ex', f'target extended-remote :{self.gdb_client_port}',
                    self.elf_name])
        if command == 'debug':
            gdb_cmd.extend(self.load_arg)
            for i in self.gdb_pre_debug:
                gdb_cmd.append("-ex")
                gdb_cmd.append(i)
        gdb_cmd.extend(self.gdb_ex_args(self.gdb_init))
        if command == 'rtt':
            rtt_address = self.get_rtt_address()
            if rtt_address is None:
                raise ValueError("RTT Control block not found")

            # start the internal openocd rtt service via gdb monitor commands
            gdb_cmd.extend(
                ['-ex', f'monitor rtt setup 0x{rtt_address:x} 0x10 "SEGGER RTT"'])
            gdb_cmd.extend(['-ex', 'monitor reset run'])
            gdb_cmd.extend(['-ex', 'monitor rtt start'])
            gdb_cmd.extend(
                ['-ex', f'monitor rtt server start {self.rtt_port} 0'])
            # detach from the target and quit the gdb client session
            gdb_cmd.extend(['-ex', 'detach', '-ex', 'quit'])

        self.require(gdb_cmd[0])
        self.print_gdbserver_message()

        server_proc = self.popen_ignore_int(server_cmd)

        if command in ('attach', 'debug'):
            try:
                self.check_call_ignore_sigint(gdb_cmd)
            finally:
                server_proc.terminate()
                server_proc.wait()
        elif command == 'rtt':
            self.print_rttserver_message()

            if os_name != 'nt':
                # Save the terminal settings
                fd = sys.stdin.fileno()
                new_term = termios.tcgetattr(fd)
                old_term = termios.tcgetattr(fd)

                # New terminal setting unbuffered
                new_term[3] = new_term[3] & ~termios.ICANON & ~termios.ECHO
                termios.tcsetattr(fd, termios.TCSAFLUSH, new_term)
            else:
                fd = None
                old_term = None

            try:
                # run the binary with gdb, set up the rtt server (runs to completion)
                subprocess.run(gdb_cmd)
                # run the rtt client in the foreground
                self.run_telnet_client('localhost', self.rtt_port)
            finally:
                if old_term is not None and fd is not None:
                    termios.tcsetattr(fd, termios.TCSAFLUSH, old_term)

                server_proc.terminate()
                server_proc.wait()

    def do_debugserver(self, **kwargs):
        pre_init_cmd = []
        for i in self.pre_init:
            pre_init_cmd.append("-c")
            pre_init_cmd.append(i)

        if (self.thread_info_enabled and self.supports_thread_info() and
                self.target_supports_rtos()):
            pre_init_cmd.append("-c")
            rtos_command = f'${self.target_handle} configure -rtos Zephyr'
            pre_init_cmd.append(rtos_command)

        cmd = (self.openocd_cmd + self.cfg_cmd +
               ['-c', f'tcl_port {self.tcl_port}',
                '-c', f'telnet_port {self.telnet_port}',
                '-c', f'gdb_port {self.gdb_port}'] +
               pre_init_cmd + self.init_arg + self.targets_arg +
               ['-c', self.reset_halt_cmd])

        if self.rtt_server:
            rtt_address = self.get_rtt_address()
            if rtt_address is None:
                raise ValueError("RTT Control block not found")

            cmd = (
                cmd
                + ['-c', f'rtt setup 0x{rtt_address:x} 0x10 "SEGGER RTT"']
                + ['-c', 'rtt start']
                + ['-c', f'rtt server start {self.rtt_port} 0']
            )

        self.print_gdbserver_message()
        self.check_call(cmd)
