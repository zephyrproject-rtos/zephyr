# Copyright (c) 2026 MASSDRIVER EI (massdriver.space)
#
# SPDX-License-Identifier: Apache-2.0

'''Runner for the Bouffalolab RAM loader tool (bflb_ram_loader)'''

import logging

from runners.core import BuildConfiguration, MissingProgram, RunnerCaps, ZephyrBinaryRunner
from runners.smpmgr import get_domains

DEFAULT_EXECUTABLE = "bflb_ram_loader"


class BFLBRAMLoaderBinaryRunner(ZephyrBinaryRunner):
    '''Runner front-end for bflb_ram_loader.'''

    def __init__(
        self,
        cfg,
        dev_id=None,
        baud_rate=None,
        chip=None,
        load_addr=None,
        tool_opt=None,
        reset=False,
    ):
        super().__init__(cfg)
        if cfg.file is not None:
            self.file = cfg.file
        else:
            self.file = cfg.bin_file
        self.dev_id = dev_id
        self.baud_rate = baud_rate
        self.chip = chip
        self.load_addr = load_addr
        self.tool_opt = tool_opt
        self.reset = reset

    @classmethod
    def name(cls):
        return 'bflb_ram_loader'

    @classmethod
    def capabilities(cls):
        return RunnerCaps(
            commands={'flash'},
            dev_id=True,
            file=True,
            baud_rate=True,
            tool_opt=True,
            reset=True,
        )

    @classmethod
    def do_add_parser(cls, parser):
        parser.add_argument(
            '-ch',
            '--chip',
            required=False,
            default=None,
            help="chip model, optional",
        )
        parser.add_argument(
            '--load-addr',
            type=lambda addr: int(addr, 0),
            default=None,
            help="RAM address to load and start at (default: chosen by the tool for the chip)",
        )

    @classmethod
    def do_create(cls, cfg, args):
        logger = logging.getLogger(f'runners.{cls.name()}')
        build_conf = BuildConfiguration(cfg.build_dir)
        sysbuild = False

        if build_conf.getboolean('CONFIG_XIP'):
            raise ValueError('bflb_ram_loader can only load images linked in RAM (CONFIG_XIP=n)')

        try:
            domains, domain = get_domains(cfg)
            if domain is not None:
                sysbuild = True
        except (OSError, TypeError) as e:
            # It's expected to fail here when not doing sysbuild
            logger.debug(e)

        return BFLBRAMLoaderBinaryRunner(
            cfg,
            dev_id=args.dev_id,
            baud_rate=args.baud_rate,
            chip=args.chip,
            load_addr=args.load_addr,
            tool_opt=args.tool_opt,
            # We are never the last step in sysbuild, and disabling reset would break flashing
            reset=args.reset if not sysbuild else True,
        )

    def do_run(self, command, **kwargs):
        try:
            self.require(DEFAULT_EXECUTABLE)
        except MissingProgram as err:
            self.logger.error(
                f"You may use `pip install {str(DEFAULT_EXECUTABLE)} "
                f"to install {str(DEFAULT_EXECUTABLE)}"
            )
            raise err

        self.ensure_output('bin')

        cmd = [DEFAULT_EXECUTABLE, '--ram']
        # Explicit load address instead of default
        if self.load_addr is not None:
            cmd = cmd + [hex(self.load_addr)]
        cmd = cmd + [self.file]
        if self.reset:
            cmd = cmd + ['--start']
            # And explicit start address instead of default here
            if self.load_addr is not None:
                cmd = cmd + [hex(self.load_addr)]
        if self.dev_id is not None:
            cmd = cmd + ['--dev-id', self.dev_id]
        if self.baud_rate is not None:
            cmd = cmd + ['--baud-rate', self.baud_rate]
        if self.chip is not None:
            cmd = cmd + ['--chip', self.chip]
        if self.tool_opt is not None:
            cmd = cmd + self.tool_opt

        self.check_call(cmd)
