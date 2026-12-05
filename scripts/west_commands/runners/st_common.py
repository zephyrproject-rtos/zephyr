# Copyright (c) 2026 STMicroelectronics
#
# SPDX-License-Identifier: Apache-2.0

"""Common code shared by the STMicroelectronics runners
(stlink_gdbserver, stm32cubeprogrammer)
"""

import json
import shutil
import subprocess
import yaml
from logging import Logger
from pathlib import Path
from west.manifest import Manifest
from west.configuration import Configuration

HAL_STM32_MODULE_NAME = "hal_stm32"

def find_hal_stm32_module(build_dir: Path) -> Path | None:
    build_info_file = Path(build_dir) / "build_info.yml"
    if not build_info_file.exists():
        return None

    with open(build_info_file) as f:
        build_info: dict = yaml.safe_load(f)

    west_topdir: str | None = build_info.get("west", {}).get("topdir")
    if west_topdir is None:
        return None

    west_cfg = Configuration(west_topdir)
    manifest = Manifest.from_topdir(west_topdir, config=west_cfg)

    if (projects := manifest.projects) is None:
        return None

    hal_stm32_prj = next((p for p in projects if p.name == HAL_STM32_MODULE_NAME), None)
    if hal_stm32_prj is None:
        return None

    if hal_stm32_prj.abspath is None:
        return None

    return Path(hal_stm32_prj.abspath)


class STM32CubeCLI:
    @staticmethod
    def getTool(logger: Logger, build_dir: str) -> "STM32CubeCLI|None":
        exe_loc = shutil.which("cube")
        if exe_loc is None:
            return None

        hal_stm32_module = find_hal_stm32_module(Path(build_dir))

        return STM32CubeCLI(exe_loc, hal_stm32_module, logger) if exe_loc else None

    def __init__(self, exe: str, hal_module_dir: Path | None, logger: Logger) -> None:
        assert exe is not None, "Valid executable path is required"
        self._exe = Path(exe)
        self.logger = logger

        # Set STM32CubeCLI working directory to the current directory then call the tool
        # to check if that directory is part of a Cube project.
        # If yes, keep it as working directory to ensure we use that project's manifest.
        # Otherwise, use HAL module directory (which should contain a manifest) as
        # working directory if the module was found.
        self._working_directory = None
        res = self._call_exe("bundle", "show", "--project")
        if res.returncode != 0:
            # Non-zero status code (i.e., 1) indicates error: no project found.
            # Use HAL module directory as working directory if available.
            self._working_directory = hal_module_dir

    def _call_exe(self, *args) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [self._exe, "--json", *args],
            capture_output=True,
            text=True,
            encoding="utf-8",
            cwd=self._working_directory,
        )

    def search_tool(self, tool_name: str) -> Path | None:
        self.logger.debug(f"Querying STM32CubeCLI in search of tool '{tool_name}'")
        res = self._call_exe("--resolve", tool_name)

        # If resolution fails, the tool will return a non-zero exit code.
        # This happens if the requested tool is not installed, so log the
        # event at a low severity. Processing must be stopped immediately
        # because stdout/stderr will contain non-JSON messages; parsing
        # below would fail catastrophically if we continued.
        if res.returncode != 0:
            self.logger.info(f"STM32CubeCLI resolve failed (exit code {res.returncode})")
            return None

        data = json.loads(res.stdout.strip())

        # STM32CubeCLI is still in beta, so the JSON schema might change.
        # Process the tool's output in a safe manner and merely log an error if parsing
        # fails instead of letting the exception propagate. This ensures the presence of
        # an unsupported version of STM32CubeCLI (which uses a schema we don't recognize)
        # doesn't prevent usage of the ST runners entirely.
        try:
            command: list = data["command"]
            return Path(command[0])
        except (KeyError, IndexError, TypeError):
            self.logger.error(
                f"Failed to process STM32CubeCLI resolve output while searching for '{tool_name}'",
                exc_info=True,
            )
            self.logger.debug("(Has the STM32CubeCLI schema changed?)")
            self.logger.debug(f"Raw output JSON:\n{data}")
            return None
