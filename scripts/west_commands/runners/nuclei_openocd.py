# Copyright (c) 2026 Chingbin Li <liqb365@163.com>
# SPDX-License-Identifier: Apache-2.0

from runners.core import RunnerCaps, ZephyrBinaryRunner


class NucleiOpenOcdBinaryRunner(ZephyrBinaryRunner):
    def __init__(self, cfg, openocd, board_cfg):
        super().__init__(cfg)
        self.openocd = openocd
        self.board_cfg = board_cfg

    @classmethod
    def name(cls):
        return "nuclei_openocd"

    @classmethod
    def capabilities(cls):
        return RunnerCaps(commands={"flash", "debug"})

    @classmethod
    def do_add_parser(cls, parser):
        parser.add_argument(
            "--nuclei-openocd",
            required=True,
            help="Path to Nuclei OpenOCD executable.",
        )
        parser.add_argument(
            "--board-cfg",
            required=True,
            help="Path to OpenOCD board configuration file.",
        )

    @classmethod
    def do_create(cls, cfg, args):
        return NucleiOpenOcdBinaryRunner(
            cfg,
            openocd=args.nuclei_openocd,
            board_cfg=args.board_cfg,
        )

    def do_run(self, command, **kwargs):
        if command not in ("flash", "debug"):
            raise ValueError(f"Unsupported command: {command}")

        base = [
            self.cfg.gdb,
            self.cfg.elf_file,
            "-ex",
            "set remotetimeout 240",
            "-ex",
            (f'target remote | {self.openocd} -c "gdb_port pipe" -f {self.board_cfg}'),
        ]

        if command == "flash":
            cmd = base + [
                "--batch",
                "-ex",
                "monitor reset halt",
                "-ex",
                "load",
                "-ex",
                "monitor resume",
                "-ex",
                "quit",
            ]
        else:
            cmd = base + [
                "-ex",
                "monitor reset halt",
                "-ex",
                "load",
            ]

        self.logger.info("Running GDB load (nuclei_openocd runner)")
        self.logger.debug("Command: %s", " ".join(cmd))

        self.check_call(cmd)
