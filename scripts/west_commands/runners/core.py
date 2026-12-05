#! /usr/bin/env python3

# Copyright (c) 2017 Linaro Limited.
# Copyright (c) 2017 Open Source Foundries Limited.
#
# SPDX-License-Identifier: Apache-2.0

"""Zephyr binary runner core interfaces

This provides the core ZephyrBinaryRunner class meant for public use,
as well as some other helpers for concrete runner classes.
"""

import abc
import argparse
import contextlib
import errno
import logging
import os
import pathlib
import pickle
import platform
import re
import selectors
import shlex
import shutil
import signal
import socket
import subprocess
import sys
import threading
from dataclasses import dataclass, field
from enum import Enum
from functools import partial
from inspect import isabstract
from typing import NamedTuple, NoReturn

try:
    from elftools.elf.elffile import ELFFile
    from elftools.elf.sections import SymbolTableSection
    ELFTOOLS_MISSING = False
except ImportError:
    ELFTOOLS_MISSING = True

from zephyr_ext_common import ZEPHYR_SCRIPTS

# Turn on to enable just logging the commands that would be run (at
# info rather than debug level), without actually running them. This
# can break runners that are expecting output or if one command
# depends on another, so it's just for debugging.
_DRY_RUN = False

_logger = logging.getLogger('runners')

# FIXME: I assume this code belongs somewhere else, but i couldn't figure out
# a good location for it, so i put it here for now
# We could potentially search for RTT blocks in hex or bin files as well,
# but since the magic string is "SEGGER RTT", i thought it might be better
# to avoid, at the risk of false positives.
def find_rtt_block(elf_file: str) -> int | None:
    if ELFTOOLS_MISSING:
        raise RuntimeError('the Python dependency elftools was missing; '
                           'see the getting started guide for details on '
                           'how to fix')

    with open(elf_file, 'rb') as f:
        elffile = ELFFile(f)
        for sect in elffile.iter_sections('SHT_SYMTAB'):
            if not isinstance(sect, SymbolTableSection):
                continue
            symbols = sect.get_symbol_by_name('_SEGGER_RTT')
            if symbols is None:
                continue
            for s in symbols:
                return s.entry.get('st_value')
    return None


def elf_entry_point(elf_file: str) -> int:
    '''Return the entry point address (e_entry) of an ELF file.'''
    if ELFTOOLS_MISSING:
        raise RuntimeError('the Python dependency elftools was missing; '
                           'see the getting started guide for details on '
                           'how to fix')

    with open(elf_file, 'rb') as f:
        return ELFFile(f).header['e_entry']


class _DebugDummyPopen:

    def terminate(self):
        pass

    def wait(self):
        pass


MAX_PORT = 49151


class NetworkPortHelper:
    '''Helper class for dealing with local IP network ports.'''

    def get_unused_ports(self, starting_from):
        '''Find unused network ports, starting at given values.

        starting_from is an iterable of ports the caller would like to use.

        The return value is an iterable of ports, in the same order, using
        the given values if they were unused, or the next sequentially
        available unused port otherwise.

        Ports may be bound between this call's check and actual usage, so
        callers still need to handle errors involving returned ports.'''
        start = list(starting_from)
        used = self._used_now()
        ret = []

        for desired in start:
            port = desired
            while port in used:
                port += 1
                if port > MAX_PORT:
                    msg = "ports above {} are in use"
                    raise ValueError(msg.format(desired))
            used.add(port)
            ret.append(port)

        return ret

    def _used_now(self):
        handlers = {
            'Windows': self._used_now_windows,
            'Linux': self._used_now_linux,
            'Darwin': self._used_now_darwin,
        }
        handler = handlers[platform.system()]
        return handler()

    def _used_now_windows(self):
        cmd = ['netstat', '-a', '-n', '-p', 'tcp']
        return self._parser_windows(cmd)

    def _used_now_linux(self):
        cmd = ['ss', '-a', '-n', '-t']
        return self._parser_linux(cmd)

    def _used_now_darwin(self):
        cmd = ['netstat', '-a', '-n', '-p', 'tcp']
        return self._parser_darwin(cmd)

    @staticmethod
    def _parser_windows(cmd):
        out = subprocess.check_output(cmd).split(b'\r\n')
        used_bytes = [x.split()[1].rsplit(b':', 1)[1] for x in out
                      if x.startswith(b'  TCP')]
        return {int(b) for b in used_bytes}

    @staticmethod
    def _parser_linux(cmd):
        out = subprocess.check_output(cmd).splitlines()[1:]
        used_bytes = [s.split()[3].rsplit(b':', 1)[1] for s in out]
        return {int(b) for b in used_bytes}

    @staticmethod
    def _parser_darwin(cmd):
        out = subprocess.check_output(cmd).split(b'\n')
        used_bytes = [x.split()[3].rsplit(b':', 1)[1] for x in out
                      if x.startswith(b'tcp')]
        return {int(b) for b in used_bytes}


class BuildConfiguration:
    '''This helper class provides access to build-time configuration.

    Configuration options can be read as if the object were a dict,
    either object['CONFIG_FOO'] or object.get('CONFIG_FOO').

    Kconfig configuration values are available (parsed from .config).

    Devicetree configuration is available using the edtlib API as object.edt.'''

    config_prefix = 'CONFIG'

    def __init__(self, build_dir: str):
        self.build_dir = pathlib.Path(build_dir)
        self.options: dict[str, str | int] = {}
        self.path = self.build_dir / 'zephyr' / '.config'
        self._edt = None
        self._parse()

    def __contains__(self, item):
        return item in self.options

    def __getitem__(self, item):
        return self.options[item]

    def get(self, option, *args):
        return self.options.get(option, *args)

    def getboolean(self, option):
        '''If a boolean option is explicitly set to y or n,
        returns its value. Otherwise, falls back to False.
        '''
        return self.options.get(option, False)

    @property
    def edt(self):
        '''Get the EDT representing the devicetree. The EDT is lazily loaded on
        first access, and cached for subsequent accesses.'''
        if self._edt is not None:
            return self._edt

        edt_path = self.build_dir / 'zephyr' / 'edt.pickle'
        if not edt_path.exists():
            raise RuntimeError("Can't load devicetree from " + str(edt_path))

        edtlib_path = str(ZEPHYR_SCRIPTS / 'dts' / 'python-devicetree' / 'src')
        if edtlib_path not in sys.path:
            sys.path.insert(0, edtlib_path)

        with open(edt_path, 'rb') as f:
            self._edt = pickle.load(f)

        return self._edt

    def _parse(self):
        filename = self.path

        opt_value = re.compile(f'^(?P<option>{self.config_prefix}_[A-Za-z0-9_]+)=(?P<value>.*)$')
        not_set = re.compile(f'^# (?P<option>{self.config_prefix}_[A-Za-z0-9_]+) is not set$')

        with open(filename) as f:
            for line in f:
                match = opt_value.match(line)
                if match:
                    value = match.group('value').rstrip()
                    if value.startswith('"') and value.endswith('"'):
                        # A string literal should have the quotes stripped,
                        # but otherwise be left as is.
                        value = value[1:-1]
                    elif value == 'y':
                        # The character 'y' is a boolean option
                        # that is set to True.
                        value = True
                    else:
                        # Neither a string nor 'y', so try to parse it
                        # as an integer.
                        try:
                            base = 16 if value.startswith('0x') else 10
                            self.options[match.group('option')] = int(value, base=base)
                            continue
                        except ValueError:
                            pass

                    self.options[match.group('option')] = value
                    continue

                match = not_set.match(line)
                if match:
                    # '# CONFIG_FOO is not set' means a boolean option is false.
                    self.options[match.group('option')] = False

class SysbuildConfiguration(BuildConfiguration):
    '''This helper class provides access to sysbuild-time configuration.

    Configuration options can be read as if the object were a dict,
    either object['SB_CONFIG_FOO'] or object.get('SB_CONFIG_FOO').

    Kconfig configuration values are available (parsed from .config).'''

    config_prefix = 'SB_CONFIG'

    def _parse(self):
        # If the build does not use sysbuild, skip parsing the file.
        if not os.path.exists(self.path):
            return
        super()._parse()

class MissingProgram(FileNotFoundError):
    '''FileNotFoundError subclass for missing program dependencies.

    No significant changes from the parent FileNotFoundError; this is
    useful for explicitly signaling that the file in question is a
    program that some class requires to proceed.

    The filename attribute contains the missing program.'''

    def __init__(self, program):
        super().__init__(errno.ENOENT, os.strerror(errno.ENOENT), program)


_RUNNERCAPS_COMMANDS = {
    "flash",
    "debug",
    "debugserver",
    "attach",
    "simulate",
    "robot",
    "rtt",
    "reset",
    "load",
}


@dataclass
class RunnerCaps:
    '''This class represents a runner class's capabilities.

    Each capability is represented as an attribute with the same
    name. Flag attributes are True or False.

    Available capabilities:

    - commands: set of supported commands; default is every command in
      _RUNNERCAPS_COMMANDS.

    - dev_id: whether the runner supports device identifiers, in the form of an
      -i, --dev-id option. This is useful when the user has multiple debuggers
      connected to a single computer, in order to select which one will be used
      with the command provided.

    - mult_dev_ids: whether the runner supports multiple device identifiers
      for a single operation, allowing for bulk flashing of devices.

    - flash_addr: whether the runner supports flashing to an
      arbitrary address. Default is False. If true, the runner
      must honor the --dt-flash option.

    - erase: whether the runner supports an --erase option, which
      does a mass-erase of the entire addressable flash on the target
      before flashing. On multi-core SoCs, this may only erase portions of
      flash specific the actual target core. (This option can be useful for
      things like clearing out old settings values or other subsystem state
      that may affect the behavior of the zephyr image. It is also sometimes
      needed by SoCs which have flash-like areas that can't be sector
      erased by the underlying tool before flashing; UICR on nRF SoCs
      is one example.)

    - reset: whether the runner supports a --reset option, which
      resets the device after a flash operation is complete.

    - reset_types: whether the runner supports a --reset-type=x option,
      which specifies a runner specific value for selecting a specific type
      of reset to use when resetting the device.

    - reset_types_supported: a list of values allowed to be passed with the
      --reset-type option. If the list of supported reset types is
      dynamic/device specific, this should be omitted, allowing any value to
      be set and passed directly to the underlying tool. In addition to these,
      each runner implementation must always be ready to accept `None` in a
      runner-specific fashion. For user-friendliness, it is recommended to
      place first in the list the value which has the behavior identical or
      most similar to `None`.

    - extload: whether the runner supports a --extload option, which
      must be given one time and is passed on to the underlying tool
      that the runner wraps.

    - tool_opt: whether the runner supports a --tool-opt (-O) option, which
      can be given multiple times and is passed on to the underlying tool
      that the runner wraps.

    - gdb_init: whether the runner supports a --gdb-init option, which can be
      given multiple times and appends commands, in the order given, to the GDB
      client invocation, after the ones the runner issues itself.

    - file: whether the runner supports a --file option, which specifies
      exactly the file that should be used to flash, overriding any default
      discovered in the build directory.

    - hide_load_files: whether the elf/hex/bin file arguments should be hidden.

    - rtt: whether the runner supports SEGGER RTT. This adds a --rtt-address
      option.

    - skip_load: whether the runner supports the --load/--no-load option, which
      allows skipping the load of image on target before starting a debug session
      (this option only affects the 'debug' command)

    - baud_rate: whether the runner supports a --baud-rate option, which
      sets the serial speed used to talk to the target. Runners providing
      a default should do so with ``parser.set_defaults(baud_rate=...)``
      in their do_add_parser() implementation.
    '''

    commands: set[str] = field(default_factory=lambda: set(_RUNNERCAPS_COMMANDS))
    dev_id: bool = False
    mult_dev_ids: bool = False
    flash_addr: bool = False
    erase: bool = False
    reset: bool = False
    reset_types: bool = False
    reset_types_supported: list[str] | None = None
    extload: bool = False
    tool_opt: bool = False
    gdb_init: bool = False
    file: bool = False
    hide_load_files: bool = False
    rtt: bool = False  # This capability exists separately from the rtt command
                       # to allow other commands to use the rtt address
    dry_run: bool = False
    skip_load: bool = False
    baud_rate: bool = False
    batch_debug: bool = False # In batch mode, GDB exits with status 0 after loading;
                              # for automated debugging, add --batch with 'monitor go',
                              # 'disconnect', and 'quit' commands (named batch_debug in west),
                              # unlike interactive debug mode (default),
                              # which stops and waits for user input

    def __post_init__(self):
        if self.mult_dev_ids and not self.dev_id:
            raise RuntimeError('dev_id must be set along mult_dev_ids')
        if not self.commands.issubset(_RUNNERCAPS_COMMANDS):
            raise ValueError(f'{self.commands=} contains invalid command')


def _missing_cap(cls: type['ZephyrBinaryRunner'], option: str) -> NoReturn:
    # Helper function that's called when an option was given on the
    # command line that corresponds to a missing capability in the
    # runner class cls.

    raise ValueError(f"{cls.name()} doesn't support {option} option")


class FileType(Enum):
    OTHER = 0
    HEX = 1
    BIN = 2
    ELF = 3
    MOT = 4


class RunnerConfig(NamedTuple):
    '''Runner execution-time configuration.

    This is a common object shared by all runners. Individual runners
    can register specific configuration options using their
    do_add_parser() hooks.
    '''
    build_dir: str                  # application build directory
    board_dir: str                  # board definition directory
    elf_file: str | None         # zephyr.elf path, or None
    exe_file: str | None         # zephyr.exe path, or None
    hex_file: str | None         # zephyr.hex path, or None
    bin_file: str | None         # zephyr.bin path, or None
    uf2_file: str | None         # zephyr.uf2 path, or None
    mot_file: str | None         # zephyr.mot path
    file: str | None             # binary file path (provided by the user), or None
    file_type: FileType | None = FileType.OTHER  # binary file type
    gdb: str | None = None       # path to a usable gdb
    openocd: str | None = None   # path to a usable openocd
    openocd_search: list[str] = []  # add these paths to the openocd search path
    rtt_address: int | None = None # address of the rtt control block


_YN_CHOICES = ['Y', 'y', 'N', 'n', 'yes', 'no', 'YES', 'NO']


class _DTFlashAction(argparse.Action):

    def __call__(self, parser, namespace, values, option_string=None):
        if values.lower().startswith('y'):
            namespace.dt_flash = True
        else:
            namespace.dt_flash = False


class DeprecatedAction(argparse.Action):

    def __call__(self, parser, namespace, values, option_string=None):
        _logger.warning(f'Argument {self.option_strings[0]} is deprecated' +
                        (f' for your runner {self._cls.name()}'  if self._cls is not None else '') +
                        f', use {self._replacement} instead.')
        setattr(namespace, self.dest, values)

def depr_action(*args, cls=None, replacement=None, **kwargs):
    action = DeprecatedAction(*args, **kwargs)
    action._cls = cls
    action._replacement = replacement
    return action

class ZephyrBinaryRunner(abc.ABC):
    '''Abstract superclass for binary runners (flashers, debuggers).

    **Note**: this class's API has changed relatively rarely since it
    as added, but it is not considered a stable Zephyr API, and may change
    without notice.

    With some exceptions, boards supported by Zephyr must provide
    generic means to be flashed (have a Zephyr firmware binary
    permanently installed on the device for running) and debugged
    (have a breakpoint debugger and program loader on a host
    workstation attached to a running target).

    This is supported by four top-level commands managed by the
    Zephyr build system:

    - 'flash': flash a previously configured binary to the board,
      start execution on the target, then return.

    - 'debug': connect to the board via a debugging protocol, program
      the flash, then drop the user into a debugger interface with
      symbol tables loaded from the current binary, and block until it
      exits.

    - 'debugserver': connect via a board-specific debugging protocol,
      then reset and halt the target. Ensure the user is now able to
      connect to a debug server with symbol tables loaded from the
      binary.

    - 'attach': connect to the board via a debugging protocol, then drop
      the user into a debugger interface with symbol tables loaded from
      the current binary, and block until it exits. Unlike 'debug', this
      command does not program the flash.

    This class provides an API for these commands. Every subclass is
    called a 'runner' for short. Each runner has a name (like
    'pyocd'), and declares commands it can handle (like
    'flash'). Boards (like 'nrf52dk/nrf52832') declare which runner(s)
    are compatible with them to the Zephyr build system, along with
    information on how to configure the runner to work with the board.

    The build system will then place enough information in the build
    directory to create and use runners with this class's create()
    method, which provides a command line argument parsing API. You
    can also create runners by instantiating subclasses directly.

    In order to define your own runner, you need to:

    1. Define a ZephyrBinaryRunner subclass, and implement its
       abstract methods. You may need to override capabilities().

    2. Make sure the Python module defining your runner class is
       imported, e.g. by editing this package's __init__.py (otherwise,
       get_runners() won't work).

    3. Give your runner's name to the Zephyr build system in your
       board's board.cmake.

    Additional advice:

    - If you need to import any non-standard-library modules, make sure
      to catch ImportError and defer complaints about it to a RuntimeError
      if one is missing. This avoids affecting users that don't require your
      runner, while still making it clear what went wrong to users that do
      require it that don't have the necessary modules installed.

    - If you need to ask the user something (e.g. using input()), do it
      in your create() classmethod, not do_run(). That ensures your
      __init__() really has everything it needs to call do_run(), and also
      avoids calling input() when not instantiating within a command line
      application.

    - Use self.logger to log messages using the standard library's
      logging API; your logger is named "runner.<your-runner-name()>"

    For command-line invocation from the Zephyr build system, runners
    define their own argparse-based interface through the common
    add_parser() (and runner-specific do_add_parser() it delegates
    to), and provide a way to create instances of themselves from
    a RunnerConfig and parsed runner-specific arguments via create().

    Runners use a variety of host tools and configuration values, the
    user interface to which is abstracted by this class. Each runner
    subclass should take any values it needs to execute one of these
    commands in its constructor.  The actual command execution is
    handled in the run() method.'''

    def __init__(self, cfg: RunnerConfig):
        '''Initialize core runner state.'''

        self.cfg = cfg
        '''RunnerConfig for this instance.'''

        self.logger = logging.getLogger(f'runners.{self.name()}')
        '''logging.Logger for this instance.'''

        self.dry_run = _DRY_RUN
        '''log commands instead of executing them. Can be set by subclasses'''

    @staticmethod
    def get_runners() -> list[type['ZephyrBinaryRunner']]:
        '''Get a list of all currently defined runner classes.'''
        def inheritors(klass):
            subclasses = set()
            work = [klass]
            while work:
                parent = work.pop()
                for child in parent.__subclasses__():
                    if child not in subclasses:
                        if not isabstract(child):
                            subclasses.add(child)
                        work.append(child)
            return subclasses

        return inheritors(ZephyrBinaryRunner)

    @classmethod
    @abc.abstractmethod
    def name(cls) -> str:
        '''Return this runner's user-visible name.

        When choosing a name, pick something short and lowercase,
        based on the name of the tool (like openocd, jlink, etc.) or
        the target architecture/board (like xtensa etc.).'''

    @classmethod
    def capabilities(cls) -> RunnerCaps:
        '''Returns a RunnerCaps representing this runner's capabilities.

        This implementation returns the default capabilities.

        Subclasses should override appropriately if needed.'''
        return RunnerCaps()

    @classmethod
    def add_parser(cls, parser):
        '''Adds a sub-command parser for this runner.

        The given object, parser, is a sub-command parser from the
        argparse module. For more details, refer to the documentation
        for argparse.ArgumentParser.add_subparsers().

        The lone common optional argument is:

        * --dt-flash (if the runner capabilities includes flash_addr)

        Runner-specific options are added through the do_add_parser()
        hook.'''
        # Unfortunately, the parser argument's type is not documented
        # in typeshed, so we can't type annotate much here.

        # Common options that depend on runner capabilities. If a
        # capability is not supported, the option string or strings
        # are added anyway, to prevent an individual runner class from
        # using them to mean something else.
        caps = cls.capabilities()

        if caps.dev_id:
            action = 'append' if caps.mult_dev_ids else 'store'
            parser.add_argument('-i', '--dev-id',
                                action=action,
                                dest='dev_id',
                                help=cls.dev_id_help())
        else:
            parser.add_argument('-i', '--dev-id', help=argparse.SUPPRESS)

        if caps.flash_addr:
            parser.add_argument('--dt-flash', default=False, choices=_YN_CHOICES,
                                action=_DTFlashAction,
                                help='''If 'yes', try to use flash address
                                information from devicetree when flash
                                addresses are unknown (e.g. when flashing a .bin)''')
        else:
            parser.add_argument('--dt-flash', help=argparse.SUPPRESS)

        if caps.file:
            parser.add_argument('-f', '--file',
                                dest='file',
                                help="path to binary file")
            parser.add_argument('-t', '--file-type',
                                dest='file_type',
                                help="type of binary file. If --file is not given, "
                                     "selects the build artifact (hex, bin, elf)")
        else:
            parser.add_argument('-f', '--file', help=argparse.SUPPRESS)
            parser.add_argument('-t', '--file-type', help=argparse.SUPPRESS)

        if caps.hide_load_files:
            parser.add_argument('--elf-file', help=argparse.SUPPRESS)
            parser.add_argument('--hex-file', help=argparse.SUPPRESS)
            parser.add_argument('--bin-file', help=argparse.SUPPRESS)
            parser.add_argument('--mot-file', help=argparse.SUPPRESS)
        else:
            parser.add_argument('--elf-file',
                                metavar='FILE',
                                action=(partial(depr_action, cls=cls,
                                                replacement='-f/--file') if caps.file else None),
                                help='path to zephyr.elf'
                                if not caps.file else 'Deprecated, use -f/--file instead.')
            parser.add_argument('--hex-file',
                                metavar='FILE',
                                action=(partial(depr_action, cls=cls,
                                                replacement='-f/--file') if caps.file else None),
                                help='path to zephyr.hex'
                                if not caps.file else 'Deprecated, use -f/--file instead.')
            parser.add_argument('--bin-file',
                                metavar='FILE',
                                action=(partial(depr_action, cls=cls,
                                                replacement='-f/--file') if caps.file else None),
                                help='path to zephyr.bin'
                                if not caps.file else 'Deprecated, use -f/--file instead.')
            parser.add_argument('--mot-file',
                                metavar='FILE',
                                action=(partial(depr_action, cls=cls,
                                                replacement='-f/--file') if caps.file else None),
                                help='path to zephyr.mot'
                                if not caps.file else 'Deprecated, use -f/--file instead.')

        parser.add_argument('--erase', action=argparse.BooleanOptionalAction,
                            help=("mass erase flash before loading, or don't. "
                                  "Default action depends on each specific runner."
                                  if caps.erase else argparse.SUPPRESS))

        parser.add_argument('--reset', action=argparse.BooleanOptionalAction,
                            help=("reset device after flashing, or don't. "
                                  "Default action depends on each specific runner."
                                  if caps.reset else argparse.SUPPRESS))

        parser.add_argument('--reset-type', dest="reset_type", choices=caps.reset_types_supported,
                            help=("reset type to use for resetting the device. "
                                    "Default type depends on each specific runner and target."
                                    if caps.reset_types else argparse.SUPPRESS))

        parser.add_argument('--extload', dest='extload',
                            help=(cls.extload_help() if caps.extload
                                  else argparse.SUPPRESS))

        parser.add_argument('-O', '--tool-opt', dest='tool_opt',
                            default=[], action='append',
                            help=(cls.tool_opt_help() if caps.tool_opt
                                  else argparse.SUPPRESS))

        parser.add_argument('--gdb-init', dest='gdb_init',
                            default=[], action='append',
                            metavar='COMMAND',
                            help=('command to run in the GDB client, after the '
                                  'ones the runner issues itself; may be given '
                                  'multiple times, in order'
                                  if caps.gdb_init else argparse.SUPPRESS))

        if caps.rtt:
            parser.add_argument('--rtt-address', dest='rtt_address',
                                type=lambda x: int(x, 0),
                                help="""address of RTT control block. If not supplied,
                                it will be autodetected if possible""")
        else:
            parser.add_argument('--rtt-address', help=argparse.SUPPRESS)

        parser.add_argument('--baud-rate', dest='baud_rate',
                            help=("serial baud rate to use. "
                                  "Default value depends on each specific runner."
                                  if caps.baud_rate else argparse.SUPPRESS))

        parser.add_argument('--dry-run', action='store_true',
                            help=('''Print all the commands without actually
                            executing them''' if caps.dry_run else argparse.SUPPRESS))

        # by default, 'west debug' is expected to flash before starting the session
        parser.add_argument('--load', action=argparse.BooleanOptionalAction,
                            help=("load image on target before 'west debug' session"
                                  if caps.skip_load else argparse.SUPPRESS),
                            default=True)

        parser.add_argument('--batch', action=argparse.BooleanOptionalAction,
                            help="enable west debug batch mode"
                            if caps.batch_debug else argparse.SUPPRESS)

        # Runner-specific options.
        cls.do_add_parser(parser)

    @classmethod
    @abc.abstractmethod
    def do_add_parser(cls, parser):
        '''Hook for adding runner-specific options.'''

    @classmethod  # noqa: B027
    def args_from_previous_runner(cls, previous_runner,
                                  args: argparse.Namespace):
        '''Update arguments from a previously created runner.

        This is intended for propagating relevant user responses
        between multiple runs of the same runner, for example a
        JTAG serial number.'''

    @classmethod
    def create(cls, cfg: RunnerConfig,
               args: argparse.Namespace) -> 'ZephyrBinaryRunner':
        '''Create an instance from command-line arguments.

        - ``cfg``: runner configuration (pass to superclass __init__)
        - ``args``: arguments parsed from execution environment, as
          specified by ``add_parser()``.'''
        caps = cls.capabilities()
        if args.dev_id and not caps.dev_id:
            _missing_cap(cls, '--dev-id')
        if args.dt_flash and not caps.flash_addr:
            _missing_cap(cls, '--dt-flash')
        if args.erase and not caps.erase:
            _missing_cap(cls, '--erase')
        if args.reset and not caps.reset:
            _missing_cap(cls, '--reset')
        if args.extload and not caps.extload:
            _missing_cap(cls, '--extload')
        if args.tool_opt and not caps.tool_opt:
            _missing_cap(cls, '--tool-opt')
        if args.gdb_init and not caps.gdb_init:
            _missing_cap(cls, '--gdb-init')
        if args.file and not caps.file:
            _missing_cap(cls, '--file')
        if args.file_type and not caps.file:
            _missing_cap(cls, '--file-type')
        if args.rtt_address and not caps.rtt:
            _missing_cap(cls, '--rtt-address')
        if args.dry_run and not caps.dry_run:
            _missing_cap(cls, '--dry-run')
        if args.baud_rate and not caps.baud_rate:
            _missing_cap(cls, '--baud-rate')

        ret = cls.do_create(cfg, args)
        if args.erase:
            ret.logger.info('mass erase requested')
        if args.reset:
            ret.logger.info('reset after flashing requested')
        return ret

    @classmethod
    @abc.abstractmethod
    def do_create(cls, cfg: RunnerConfig,
                  args: argparse.Namespace) -> 'ZephyrBinaryRunner':
        '''Hook for instance creation from command line arguments.'''

    @staticmethod
    def get_flash_address(args: argparse.Namespace,
                          build_conf: BuildConfiguration,
                          default: int = 0x0) -> int:
        '''Helper method for extracting a flash address.

        If args.dt_flash is true, returns the address obtained from
        ZephyrBinaryRunner.flash_address_from_build_conf(build_conf).

        Otherwise (when args.dt_flash is False), the default value is
        returned.'''
        if args.dt_flash:
            return ZephyrBinaryRunner.flash_address_from_build_conf(build_conf)
        else:
            return default

    @staticmethod
    def flash_address_from_build_conf(build_conf: BuildConfiguration):
        '''If CONFIG_FLASH_USES_MAPPED_PARTITION is y in build_conf,
        return the reg address of the zephyr,code-partition devicetree
        node. Else, if CONFIG_HAS_FLASH_LOAD_OFFSET is n in build_conf,
        return the CONFIG_FLASH_BASE_ADDRESS value. Otherwise, return
        CONFIG_FLASH_BASE_ADDRESS + CONFIG_FLASH_LOAD_OFFSET.
        '''
        if build_conf.getboolean('CONFIG_FLASH_USES_MAPPED_PARTITION'):
            code_partition = build_conf.edt.chosen_node('zephyr,code-partition')
            return code_partition.regs[0].addr
        elif build_conf.getboolean('CONFIG_HAS_FLASH_LOAD_OFFSET'):
            return (build_conf['CONFIG_FLASH_BASE_ADDRESS'] +
                    build_conf['CONFIG_FLASH_LOAD_OFFSET'])
        else:
            return build_conf['CONFIG_FLASH_BASE_ADDRESS']

    @staticmethod
    def sram_address_from_build_conf(build_conf: BuildConfiguration):
        '''return SRAM address.
        '''
        if build_conf.getboolean('CONFIG_SRAM_DEPRECATED_KCONFIG_SET'):
            return build_conf['CONFIG_SRAM_BASE_ADDRESS']
        else:
            sram_node = build_conf.edt.chosen_node('zephyr,sram')
            if sram_node is None:
                raise ValueError('Required devicetree chosen node `zephyr,sram` is not set')
            return sram_node.regs[0].addr

    @staticmethod
    def normalize_chip(name: str) -> str:
        '''Normalize a chip name for case- and dash-insensitive matching.'''
        return name.lower().replace('-', '')

    @staticmethod
    def resolve_port_by_chip(detect_func, target, logger, priority_vids=None):
        '''Probe serial ports and return the first one whose connected chip
        matches the normalized target name.

        :param detect_func: callable taking a port device path and returning
                             the chip name reported by that port, or None if
                             no chip could be identified. It is responsible
                             for opening and closing the port.
        :param target:      normalized chip name to match against.
        :param logger:      Python logger for progress and diagnostics, see
                            ZephyrBinaryRunner class.
        :param priority_vids: optional list of USB VIDs whose ports are
                             probed first, to avoid resetting unrelated
                             serial adapters.

        Returns the matching port device path, or None when no match is
        found.'''
        try:
            import serial.tools.list_ports
        except ImportError as err:
            logger.error(f'serial port matching unavailable: {err}')
            return None

        priority_vids = priority_vids or []
        ports = sorted(serial.tools.list_ports.comports(),
                       key=lambda p: (p.vid not in priority_vids, p.device))

        for info in ports:
            port = info.device
            try:
                name = detect_func(port)
            except Exception as err:
                logger.debug(f'{port}: skipped ({err})')
                continue
            if name is not None and ZephyrBinaryRunner.normalize_chip(name) == target:
                logger.info(f'Auto-selected {port} for {target}')
                return port

        logger.debug(f'no port with a {target} chip found')
        return None

    def run(self, command: str, **kwargs):
        '''Runs command ('flash', 'debug', 'debugserver', 'attach').

        This is the main entry point to this runner.'''
        caps = self.capabilities()
        if command not in caps.commands:
            raise ValueError(f'runner {self.name()} does not implement command {command}')
        self.do_run(command, **kwargs)

    @abc.abstractmethod
    def do_run(self, command: str, **kwargs):
        '''Concrete runner; run() delegates to this. Implement in subclasses.

        In case of an unsupported command, raise a ValueError.'''

    @property
    def build_conf(self) -> BuildConfiguration:
        '''Get a BuildConfiguration for the build directory.'''
        if not hasattr(self, '_build_conf'):
            self._build_conf = BuildConfiguration(self.cfg.build_dir)
        return self._build_conf

    @property
    def sysbuild_conf(self) -> SysbuildConfiguration:
        '''Get a SysbuildConfiguration for the sysbuild directory.'''
        if not hasattr(self, '_sysbuild_conf'):
            self._sysbuild_conf = SysbuildConfiguration(os.path.dirname(self.cfg.build_dir))
        return self._sysbuild_conf

    @property
    def thread_info_enabled(self) -> bool:
        '''Returns True if self.build_conf has
        CONFIG_DEBUG_THREAD_INFO enabled.
        '''
        return self.build_conf.getboolean('CONFIG_DEBUG_THREAD_INFO')

    @classmethod
    def dev_id_help(cls) -> str:
        ''' Get the ArgParse help text for the --dev-id option.'''
        help = '''Device identifier. Use it to select
                  which debugger, device, node or instance to
                  target when multiple ones are available or
                  connected.'''
        addendum = '''\nThis option can be present multiple times.''' if \
                   cls.capabilities().mult_dev_ids else ''
        return help + addendum

    @classmethod
    def extload_help(cls) -> str:
        ''' Get the ArgParse help text for the --extload option.'''
        return '''External loader to be used by stm32cubeprogrammer
                  to program the targeted external memory.
                  The runner requires the external loader (*.stldr) filename.
                  This external loader (*.stldr) must be located within
                  STM32CubeProgrammer/bin/ExternalLoader directory.'''

    @classmethod
    def tool_opt_help(cls) -> str:
        ''' Get the ArgParse help text for the --tool-opt option.'''
        return '''Option to pass on to the underlying tool used
                  by this runner. This can be given multiple times;
                  the resulting arguments will be given to the tool
                  in the order they appear on the command line.'''

    @staticmethod
    def gdb_ex_args(commands: list[str] | None) -> list[str]:
        '''Turn GDB commands into '-ex', <command> pairs for a GDB argv.

        The commands are passed on verbatim.'''
        return [arg for command in (commands or []) for arg in ('-ex', command)]

    @staticmethod
    def require(program: str, path: str | None = None) -> str:
        '''Require that a program is installed before proceeding.

        :param program: name of the program that is required,
                        or path to a program binary.
        :param path:    PATH where to search for the program binary.
                        By default check on the system PATH.

        If ``program`` is an absolute path to an existing program
        binary, this call succeeds. Otherwise, try to find the program
        by name on the system PATH or in the given PATH, if provided.

        If the program can be found, its path is returned.
        Otherwise, raises MissingProgram.'''
        ret = shutil.which(program, path=path)
        if ret is None:
            raise MissingProgram(program)
        return ret

    def get_rtt_address(self) -> int | None:
        '''Helper method for extracting a the RTT control block address.

        If args.rtt_address was supplied, returns that.

        Otherwise, attempt to locate an rtt block in the elf file.
        If this is not found, None is returned'''
        if self.cfg.rtt_address is not None:
            return self.cfg.rtt_address
        elif self.cfg.elf_file is not None:
            return find_rtt_block(self.cfg.elf_file)
        return None

    def run_server_and_client(self, server, client, **kwargs):
        '''Run a server that ignores SIGINT, and a client that handles it.

        This routine portably:

        - creates a Popen object for the ``server`` command which ignores
          SIGINT
        - runs ``client`` in a subprocess while temporarily ignoring SIGINT
        - cleans up the server after the client exits.
        - the keyword arguments, if any, will be passed down to both server and
          client subprocess calls

        It's useful to e.g. open a GDB server and client.'''
        server_proc = self.popen_ignore_int(server, **kwargs)
        try:
            self.check_call_ignore_sigint(client, **kwargs)
        finally:
            server_proc.terminate()
            server_proc.wait()

    def check_call_ignore_sigint(self, client, **kwargs):
        '''Run a command that ignores SIGINT.'''
        previous = signal.signal(signal.SIGINT, signal.SIG_IGN)
        try:
            self.check_call(client, **kwargs)
        finally:
            signal.signal(signal.SIGINT, previous)

    def run_client(self, client, **kwargs):
        self.logger.warning('run_client is deprecated; use check_call_ignore_sigint instead')
        self.check_call_ignore_sigint(client, **kwargs)

    def _log_cmd(self, cmd: list[str]):
        escaped = ' '.join(shlex.quote(s) for s in cmd)
        if not self.dry_run:
            self.logger.debug(escaped)
        else:
            self.logger.info(escaped)

    def call(self, cmd: list[str], **kwargs) -> int:
        '''Subclass subprocess.call() wrapper.

        Subclasses should use this method to run command in a
        subprocess and get its return code, rather than
        using subprocess directly, to keep accurate debug logs.
        '''
        self._log_cmd(cmd)
        if self.dry_run:
            return 0
        return subprocess.call(cmd, **kwargs)

    def check_call(self, cmd: list[str], **kwargs):
        '''Subclass subprocess.check_call() wrapper.

        Subclasses should use this method to run command in a
        subprocess and check that it executed correctly, rather than
        using subprocess directly, to keep accurate debug logs.
        '''
        self._log_cmd(cmd)
        if self.dry_run:
            return
        subprocess.check_call(cmd, **kwargs)

    def check_output(self, cmd: list[str], **kwargs) -> bytes:
        '''Subclass subprocess.check_output() wrapper.

        Subclasses should use this method to run command in a
        subprocess and check that it executed correctly, rather than
        using subprocess directly, to keep accurate debug logs.
        '''
        self._log_cmd(cmd)
        if self.dry_run:
            return b''
        return subprocess.check_output(cmd, **kwargs)

    def popen_ignore_int(self, cmd: list[str], **kwargs) -> subprocess.Popen:
        '''Spawn a child command, ensuring it ignores SIGINT.

        The returned subprocess.Popen object must be manually terminated.'''
        cflags = 0
        preexec = None
        system = platform.system()

        if system == 'Windows':
            # We can't type check this line on Unix operating systems:
            # mypy thinks the subprocess module has no such attribute.
            cflags |= subprocess.CREATE_NEW_PROCESS_GROUP  # type: ignore
        elif system in {'Linux', 'Darwin'}:
            # We can't type check this on Windows for the same reason.
            preexec = os.setsid # type: ignore

        self._log_cmd(cmd)
        if self.dry_run:
            return _DebugDummyPopen()  # type: ignore

        return subprocess.Popen(cmd, creationflags=cflags, preexec_fn=preexec, **kwargs)

    def ensure_output(self, output_type: str) -> None:
        '''Ensure self.cfg has a particular output artifact.

        For example, ensure_output('bin') ensures that self.cfg.bin_file
        refers to an existing file. Errors out if it's missing or undefined.

        :param output_type: string naming the output type
        '''
        output_file = getattr(self.cfg, f'{output_type}_file', None)

        if output_file is None:
            err = f'{output_type} file location is unknown.'
        elif not os.path.isfile(output_file):
            err = f'{output_file} does not exist.'
        else:
            return

        if output_type in ('elf', 'hex', 'bin', 'uf2'):
            err += f' Try enabling CONFIG_BUILD_OUTPUT_{output_type.upper()}.'

        # RuntimeError avoids a stack trace saved in run_common.
        raise RuntimeError(err)

    def run_telnet_client(
        self, host: str, port: int, active_sock=None,
        send_on_connect: str | None = None,
    ) -> None:
        '''
        Run a telnet client for user interaction.

        :param send_on_connect: Send the given string right after connecting to
                                the given socket. If provided, it will result in
                                avoiding using `nc` as the client.
        '''
        # If the caller passed in an active socket, use that
        if active_sock is not None:
            sock = active_sock
        elif send_on_connect is None and shutil.which('nc') is not None:
            # If a `nc` command is available, run it, as it will provide the
            # best support for CONFIG_SHELL_VT100_COMMANDS etc.
            client_cmd = ['nc', host, str(port)]
            # Note: netcat (nc) does not handle sigint, so cannot use check_call_ignore_sigint()
            self.check_call(client_cmd)
            return
        else:
            # Start a new socket connection
            sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            sock.connect((host, port))

        if send_on_connect is not None:
            # Send the given string before entering the interactive mode
            sock.sendall(send_on_connect.encode('ascii'))

        if platform.system() == 'Windows':
            with self._windows_vt_console_mode():
                self._threaded_telnet_client(sock)
        else:
            with self._unix_stdin_cbreak_mode():
                self._threaded_telnet_client(sock)

    @contextlib.contextmanager
    def _unix_stdin_cbreak_mode(self):
        import termios
        import tty

        fd = sys.stdin.fileno()
        orig_attr = termios.tcgetattr(fd)  # type: ignore
        try:
            # Enable cbreak mode on the keyboard input, that way all shell editing
            # commands (arrow keys, backspace, etc.) work as expected.
            tty.setcbreak(fd)  # type: ignore
            yield
        finally:
            termios.tcsetattr(fd, termios.TCSADRAIN, orig_attr)  # type: ignore

    @contextlib.contextmanager
    def _windows_vt_console_mode(self):
        import ctypes
        from ctypes import byref, c_ulong

        kernel32 = ctypes.windll.kernel32  # type: ignore[attr-defined]

        # Console mode flag constants
        ENABLE_PROCESSED_INPUT             = 0x0001
        ENABLE_LINE_INPUT                  = 0x0002
        ENABLE_ECHO_INPUT                  = 0x0004
        ENABLE_VIRTUAL_TERMINAL_INPUT      = 0x0200
        ENABLE_PROCESSED_OUTPUT            = 0x0001
        ENABLE_VIRTUAL_TERMINAL_PROCESSING = 0x0004

        STD_INPUT_HANDLE  = -10
        STD_OUTPUT_HANDLE = -11

        stdin = kernel32.GetStdHandle(STD_INPUT_HANDLE)
        stdout = kernel32.GetStdHandle(STD_OUTPUT_HANDLE)

        old_in_mode = c_ulong(0)
        old_out_mode = c_ulong(0)
        kernel32.GetConsoleMode(stdin, byref(old_in_mode))
        kernel32.GetConsoleMode(stdout, byref(old_out_mode))

        # Enable raw VT input: turn on VT translation and PROCESSED_INPUT,
        # turn off LINE and ECHO so os.read() returns each character immediately.
        in_mode = (
            (old_in_mode.value | ENABLE_VIRTUAL_TERMINAL_INPUT | ENABLE_PROCESSED_INPUT)
            & ~ENABLE_LINE_INPUT
            & ~ENABLE_ECHO_INPUT
        )
        kernel32.SetConsoleMode(stdin, in_mode)

        # Enable VT output processing so ANSI sequences from the target render
        # correctly.
        out_mode = (
            old_out_mode.value
            | ENABLE_PROCESSED_OUTPUT
            | ENABLE_VIRTUAL_TERMINAL_PROCESSING
        )
        kernel32.SetConsoleMode(stdout, out_mode)

        try:
            yield
        finally:
            kernel32.SetConsoleMode(stdin, old_in_mode.value)
            kernel32.SetConsoleMode(stdout, old_out_mode.value)

    def _threaded_telnet_client(self, sock: socket.socket) -> None:

        stop_received = threading.Event()

        def send_keyboard_input(stop_received: threading.Event):
            stdin_fd = sys.stdin.fileno()

            try:
                while not stop_received.is_set():
                    data = os.read(stdin_fd, 2048)
                    if data and not stop_received.is_set():
                        sock.sendall(data)
            except OSError as e:
                print('\n\nCommunication was closed, reason:', e)
                stop_received.set()

        def print_rtt_output(sock: socket.socket, mask):
            _ = mask

            resp = sock.recv(2048)
            if resp:
                print(resp.decode(errors='replace'), end='', flush=True)
                return

            print('\n\nConnection closed by the remote host, exiting!')
            stop_received.set()

        sel = selectors.DefaultSelector()

        sel.register(sock, selectors.EVENT_READ, print_rtt_output)

        # Mark the keyboard thread as a daemon so it does not prevent the
        # process from exiting if it is still blocked in os.read() after the
        # socket has been closed.
        kb_thread = threading.Thread(target=send_keyboard_input,
                                     args=(stop_received,), daemon=True)
        kb_thread.start()

        try:
            while not stop_received.is_set():
                # Below select() waits for the sock to become ready. Once it is, the
                # callback (print_rtt_output) is called. The timeout is needed only on
                # Windows, where signals are processed only _after_ the syscall
                # finishes (on Linux signals interrupt the syscall). Here this is done
                # specifically, so that the Ctrl+C combination is quickly processed,
                # otherwise user would need to press another key (any one) for the
                # KeyboardInterrupt to be raised.
                events = sel.select(timeout=0.5)
                for key, mask in events:
                    callback = key.data
                    callback(key.fileobj, mask)
        except KeyboardInterrupt:
            stop_received.set()
        except OSError as e:
            print('\n\nCommunication was closed, reason:', e)
            stop_received.set()
        finally:
            with contextlib.suppress(Exception):
                sel.unregister(sock)
            with contextlib.suppress(OSError):
                sock.close()
            sel.close()
