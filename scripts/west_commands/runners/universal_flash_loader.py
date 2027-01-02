# Copyright (c) 2026 MASSDRIVER EI (massdriver.space)
#
# SPDX-License-Identifier: Apache-2.0

'''
Runner for the MCUmgr-based Universal Flash Loader.
It uses the smpmgr tool with a plugin to support the flash image management group.
'''

import json
import subprocess
from pathlib import Path

import runners.smpmgr
from runners.core import MissingProgram

DEFAULT_EXECUTABLE = "smpmgr-flash-img"
DEFAULT_CHECK_TIMEOUT = runners.smpmgr.DEFAULT_CHECK_TIMEOUT
DEFAULT_PORT = runners.smpmgr.DEFAULT_PORT
DEFAULT_SPEED = 2000000
DEFAULT_ERASE_TIMEOUT = runners.smpmgr.DEFAULT_ERASE_TIMEOUT
DEFAULT_TIMEOUT = runners.smpmgr.DEFAULT_TIMEOUT
DEFAULT_LINE_BUFFER_CNT = runners.smpmgr.DEFAULT_LINE_BUFFER_CNT


class UniversalFlashLoaderBinaryRunner(runners.smpmgr.SimpleManagementProtocolManagerBinaryRunner):
    '''Runner front-end for smpmgr-flash-img'''

    # Erase is a separate command here (--erase-timeout), the others are short
    DEFAULT_COMMAND_TIMEOUT = DEFAULT_TIMEOUT

    def __init__(
        self,
        cfg,
        exe=DEFAULT_EXECUTABLE,
        port=DEFAULT_PORT,
        baud_rate=DEFAULT_SPEED,
        expected_baud_rate=DEFAULT_SPEED,
        flash_addr=None,
        flash_labels=None,
        erase=False,
        line_buffer_cnt=DEFAULT_LINE_BUFFER_CNT,
        reset=False,
        erase_timeout=DEFAULT_ERASE_TIMEOUT,
        timeout=DEFAULT_TIMEOUT,
        check_timeout=DEFAULT_CHECK_TIMEOUT,
        has_os_echo=False,
        has_os_reset=False,
    ):
        super().__init__(
            cfg,
            exe=exe,
            port=port,
            baud_rate=baud_rate,
            expected_baud_rate=expected_baud_rate,
            flash_addr=flash_addr,
            flash_labels=flash_labels,
            erase=erase,
            line_buffer_cnt=line_buffer_cnt,
            reset=reset,
            erase_timeout=erase_timeout,
            timeout=timeout,
            check_timeout=check_timeout,
            has_os_echo=has_os_echo,
            has_os_reset=has_os_reset,
        )

    @classmethod
    def name(cls):
        return 'universal_flash_loader'

    @classmethod
    def do_add_parser(cls, parser):
        super().do_add_parser(parser)
        parser.set_defaults(dev_id=DEFAULT_PORT, baud_rate=DEFAULT_SPEED)

    @classmethod
    def do_create(cls, cfg, args):
        smpmgr_props = cls.smpmgr_create_args(cfg, args)

        return UniversalFlashLoaderBinaryRunner(
            cfg,
            exe=DEFAULT_EXECUTABLE,
            port=args.dev_id,
            baud_rate=int(args.baud_rate),
            expected_baud_rate=smpmgr_props.expected_baud_rate,
            flash_addr=smpmgr_props.partition_addr,
            flash_labels=smpmgr_props.partition_labels,
            erase=args.erase,
            line_buffer_cnt=smpmgr_props.line_buffer_cnt,
            reset=smpmgr_props.reset,
            erase_timeout=args.erase_timeout,
            timeout=args.timeout,
            check_timeout=args.check_timeout,
            has_os_echo=smpmgr_props.has_os_echo,
            has_os_reset=smpmgr_props.has_os_reset,
        )

    def do_run(self, command, **kwargs):
        try:
            self.require(self.exe)
        except MissingProgram as err:
            self.logger.error(
                f"You may use `pip install {str(self.exe)} to install {str(self.exe)}"
            )
            raise err
        self.ensure_output('bin')

        common_cmd = [
            self.exe,
            '--port',
            self.port,
            '--baudrate',
            str(self.baud_rate),
            '--timeout',
            str(self.timeout),
            '--loglevel',
            "CRITICAL",
            '--line-buffers',
            str(self.line_buffer_cnt),
        ]

        self.logger.info("Handshaking...")

        try:
            cmd_init_common = [
                self.exe,
                '--port',
                self.port,
                '--baudrate',
                str(self.expected_baud_rate),
            ]
            cmd_check_speed = cmd_init_common + [
                "--timeout",
                str(self.check_timeout),
                "os",
                "echo",
                "test",
            ]
            self.check_call_silent(cmd_check_speed)
            cmd_set_speed = cmd_init_common + [
                "settings",
                "write",
                "uart/current-speed",
                self.baud_rate.to_bytes(4, "little").hex(),
                "--hex",
            ]
            self.check_call_silent(cmd_set_speed)
        except subprocess.CalledProcessError:
            try:
                cmd_check_speed = [
                    self.exe,
                    '--port',
                    self.port,
                    '--baudrate',
                    str(self.baud_rate),
                    "--timeout",
                    str(self.check_timeout),
                    "os",
                    "echo",
                    "test",
                ]
                self.check_call_silent(cmd_check_speed)
            except subprocess.CalledProcessError as err:
                raise RuntimeError("Unable to handshake") from err

        self.logger.info("Listing...")
        cmd_list = common_cmd + ["flash-img", "list", "--json"]

        listing = self.check_output(cmd_list)
        list_json = json.loads(listing)

        target_part = None
        for part in list_json:
            if part["label"] in self.flash_labels:
                if part["off"] != self.flash_addr:
                    self.logger.error(
                        f"Code partition offset does not match: expected {self.flash_addr:#x}, "
                        f"got {part['off']:#x}. Trusting the label."
                    )
                target_part = part
                break
        if target_part is None:
            raise ValueError("No partition matches the targeted partition")

        self.logger.info("Erasing...")
        if self.erase:
            cmd_erase = common_cmd + [
                "--timeout",
                str(self.erase_timeout),
                "flash-img",
                "erase",
                "--id",
                str(target_part["id"]),
                "-y",
            ]
            self.check_call(cmd_erase)
        else:
            # Erase first to avoid a timeout when flashing
            file_size = Path(self.file).stat().st_size
            if "align_erase" in target_part:
                file_size = -(-file_size // target_part["align_erase"]) * target_part["align_erase"]
            cmd_erase = common_cmd + [
                "--timeout",
                str(self.erase_timeout),
                "flash-img",
                "erase",
                "--id",
                str(target_part["id"]),
                "--offset",
                "0",
                "-y",
            ]
            if file_size < target_part["len"]:
                cmd_erase = cmd_erase + ["--length", str(file_size)]
            self.check_call(cmd_erase)

        self.logger.info("Flashing...")
        cmd_flash = common_cmd + ["flash-img", "write", "--id", str(target_part["id"]), self.file]
        self.check_call(cmd_flash)

        if self.reset:
            self.logger.info("Resetting...")
            cmd_reset = common_cmd + ["os", "reset"]
            self.check_call_silent(cmd_reset)
