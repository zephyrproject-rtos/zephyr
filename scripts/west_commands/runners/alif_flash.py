# Copyright 2025 AlifSemiconductor.
# SPDX-License-Identifier: Apache-2.0
"""
Runner for Alif binary image burner.
"""

import os
import shlex
import sys
from pathlib import Path

from runners.core import MissingProgram, RunnerCaps, ZephyrBinaryRunner
from zephyr_ext_common import ZEPHYR_BASE

GEN_TOC_SCRIPT = Path(ZEPHYR_BASE) / 'soc' / 'alif' / 'common' / 'alif_gen_toc' / 'alif_gen_toc.py'


class AlifImageBinaryRunner(ZephyrBinaryRunner):
    """Runner front-end for Alif Image Flasher."""

    mram_base_addr = int('0x80000000', 0)

    isp_cfg_file = Path('isp_config_data.cfg')

    def __init__(
        self,
        cfg,
        device,
        tools_dir=None,
        port=None,
        tool_opt=None,
        bl32_bin=None,
        bl32_base=None,
    ):
        super().__init__(cfg)

        if tools_dir is None or not tools_dir.is_dir():
            raise ValueError('Alif SE tools not found, set ALIF_SE_TOOLS_DIR or --tools-dir')

        self.tools_dir = tools_dir
        self.port = port
        self.write_toc = 'app-write-mram'
        self.device = device

        self.tool_opt = []
        if tool_opt is not None:
            for opts in [shlex.split(opt) for opt in tool_opt]:
                self.tool_opt += opts
        self.bl32_bin = bl32_bin
        self.bl32_base = bl32_base

    @classmethod
    def name(cls):
        return 'alif_flash'

    @classmethod
    def capabilities(cls):
        return RunnerCaps(commands={'flash'}, tool_opt=True)

    @classmethod
    def tool_opt_help(cls) -> str:
        return "Additional options for app-write-mram, e.g. '-b 55000'"

    @classmethod
    def do_add_parser(cls, parser):
        # Required:
        parser.add_argument('--device', required=True, help='device name')

        # Optional:
        parser.add_argument(
            '--tools-dir',
            type=Path,
            default=os.environ.get('ALIF_SE_TOOLS_DIR') or None,
            help='Alif SE tools directory, default: $ALIF_SE_TOOLS_DIR',
        )
        parser.add_argument(
            '--port',
            help='SE-UART serial port, e.g. /dev/ttyACM0; saved to the SETOOLS ISP '
            'configuration, so it can be omitted on later runs',
        )
        parser.add_argument(
            '--bl32-bin', type=Path, help='specifies the BL32 binary needed to boot the APSS core'
        )
        parser.add_argument(
            '--bl32-base',
            type=lambda x: int(x, 0),
            help='specifies the base address of the BL32 binary',
            default=cls.mram_base_addr + 0x2000,
        )

    @classmethod
    def do_create(cls, cfg, args):
        return AlifImageBinaryRunner(
            cfg,
            device=args.device,
            tools_dir=args.tools_dir,
            port=args.port,
            tool_opt=args.tool_opt,
            bl32_bin=args.bl32_bin,
            bl32_base=args.bl32_base,
        )

    def flash(self, **kwargs):
        """Flash the binary using Alif SE tools."""

        self.ensure_output('bin')

        # The ATOC must boot MCUboot, not an application slot
        if self.build_conf.getboolean('CONFIG_BOOTLOADER_MCUBOOT'):
            raise ValueError(
                'MCUboot application images cannot be booted from the ATOC; '
                'flash MCUboot with alif_flash and the application with -r jlink'
            )

        # Resolve tool filename (binary preferred over .py)
        write_toc = self._require_tool(self.write_toc)

        fls_addr = self.flash_address_from_build_conf(self.build_conf)
        fls_size = self.build_conf.get('CONFIG_FLASH_SIZE')

        self.logger.info("Binary address %s and size %s KB", hex(fls_addr), fls_size)

        if self.build_conf.getboolean('CONFIG_SOC_FAMILY_ENSEMBLE_RTSS_HP'):
            self.logger.info("..build for HighPerformance Core")
            core = 'rtss_hp'
        elif self.build_conf.getboolean('CONFIG_SOC_FAMILY_ENSEMBLE_RTSS_HE'):
            self.logger.info("..build for HighEfficency Core")
            core = 'rtss_he'
        elif self.build_conf.getboolean('CONFIG_SOC_FAMILY_ENSEMBLE_APSS'):
            self.logger.info("..build for APSS Core")
            core = 'apss'
        else:
            raise ValueError("Unknown build core")

        # Generate ToC.
        gen_toc_cmd = [
            sys.executable,
            str(GEN_TOC_SCRIPT),
            '--tools-dir',
            str(self.tools_dir),
            '--bin',
            self.cfg.bin_file,
            '--device',
            self.device,
            '--core',
            core,
            '--address',
            hex(fls_addr),
            '--flash-size',
            str(fls_size),
            '--bl32-base',
            hex(self.bl32_base),
        ]
        if self.bl32_bin:
            gen_toc_cmd += ['--bl32-bin', str(self.bl32_bin)]
        self.check_call(gen_toc_cmd, **kwargs)

        # Write ToC.
        self.check_call([str(write_toc), '-p'] + self.tool_opt, cwd=self.tools_dir, **kwargs)

    def do_run(self, command, **kwargs):
        """Entry point for west runner commands."""
        # Update SE communication port.
        if self.port:
            self.update_se_port()

        # Flash : Write to MRAM with Alif SE Tools.
        self.flash(**kwargs)

    def update_se_port(self):
        """Update the Secure Enclave communication port in the configuration file."""
        isp_cfg_path = self.tools_dir / self.isp_cfg_file
        lines = isp_cfg_path.read_text(encoding="utf-8").splitlines(keepends=True)

        # update comport
        if sys.platform.startswith("win") or self.port.startswith("/dev/"):
            lines[0] = f"comport {self.port}\n"
        else:
            lines[0] = f"comport /dev/tty{self.port}\n"

        with isp_cfg_path.open("w", encoding="utf-8", newline="\n") as f:
            f.writelines(lines)

    def _require_tool(self, tool_name: str) -> Path:
        """
        Find a tool in the SE tools directory, either as a native executable
        or as a <tool_name>.py script.
        """
        try:
            tool = self.require(tool_name, path=str(self.tools_dir))
        except MissingProgram:
            tool = self.require(f'{tool_name}.py', path=str(self.tools_dir))

        self.logger.info("Using tool: %s", Path(tool).name)
        return Path(tool)
