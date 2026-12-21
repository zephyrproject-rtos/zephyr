#!/usr/bin/env python3
# vim: set syntax=python ts=4 :
#
# Copyright (c) 2018-2022 Intel Corporation
# Copyright (c) 2024 Arm Limited (or its affiliates). All rights reserved.
#
# SPDX-License-Identifier: Apache-2.0

import copy
import logging
import os
import re
import shutil
from argparse import Namespace
from itertools import groupby

import list_boards
import list_hardware
import scl
import yaml
from twisterlib.constants import SUPPORTED_SIMS, ZEPHYR_BASE

logger = logging.getLogger('twister')

_PLATFORMS_CACHE: dict = {}
_CUSTOM_REVISION_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._+-]*$")


def _is_valid_custom_revision(revision: str) -> bool:
    """Validate a custom board revision string for safe path and CMake use."""
    return bool(revision) and ".." not in revision and bool(_CUSTOM_REVISION_RE.match(revision))


def split_board_revision(name: str) -> tuple[str, str] | None:
    """Split a board@revision[/qualifiers] target into (base_target, revision)."""
    board_part, sep, qual = name.partition("/")
    if board_part.count("@") != 1:
        return None
    board_name, revision = board_part.split("@", 1)
    if not board_name or not _is_valid_custom_revision(revision):
        return None
    return f"{board_name}{sep}{qual}", revision


class Simulator:
    """Class representing a simulator"""

    def __init__(self, data: dict[str, str]):
        assert "name" in data
        assert data["name"] in SUPPORTED_SIMS
        self.name = data["name"]
        self.exec = data.get("exec")

    def is_runnable(self) -> bool:
        if self.name == "simics":
            return shutil.which(self.exec, path=os.environ.get("SIMICS_PROJECT")) is not None

        return not bool(self.exec) or bool(shutil.which(self.exec))

    def __str__(self):
        return f"Simulator(name: {self.name}, exec: {self.exec})"

    def __eq__(self, other):
        if isinstance(other, Simulator):
            return self.name == other.name and self.exec == other.exec
        else:
            return False


class Platform:
    """Class representing metadata for a particular platform

    Maps directly to BOARD when building"""

    platform_schema = scl.yaml_load(
        os.path.join(ZEPHYR_BASE, "scripts", "schemas", "twister", "platform-schema.yaml")
    )

    def __init__(self):
        """Constructor.

        """

        self.name = ""
        self.aliases = []
        self.normalized_name = ""
        # if sysbuild to be used by default on a given platform
        self.sysbuild = False
        self.twister = True
        # if no RAM size is specified by the board, take a default of 128K
        self.ram = 128

        self.timeout_multiplier = 1.0
        self.ignore_tags = []
        self.only_tags = []
        self.default = False
        self.flash_before = False
        # if no flash size is specified by the board, take a default of 512K
        self.flash = 512
        self.supported = set()
        self.binaries = []

        self.arch = None
        self.vendor = ""
        # SoC identification, as declared in the SoC's soc.yml file. Left empty
        # for platforms that do not resolve to a known SoC (e.g. legacy boards).
        self.soc = ""
        self.soc_series = ""
        self.soc_family = ""
        self.tier = -1
        self.type = "na"
        self.simulators: list[Simulator] = []
        self.simulation: str = "na"
        self.supported_toolchains = []
        self.preferred_toolchain = None
        # toolchains this platform should build every test with, one build each
        self.build_toolchains = []
        self.env = []
        self.env_satisfied = True
        self.filter_data = dict()
        self.uart = ""
        self.resc = ""
        self.revision_format: str | None = None

    def load(self, board, target, aliases, data, variant_data,
              soc_name="", soc_series="", soc_family=""):
        """Load the platform data from the board data and target data
        board: the board object as per the zephyr build system
        target: the target name of the board as per the zephyr build system
        aliases: list of aliases for the target
        data: the default data from the twister.yaml file for the board
        variant_data: the target-specific data to replace the default data
        soc_name: the name of the SoC backing this target, as declared in soc.yml
        soc_series: the SoC series soc_name belongs to, as declared in soc.yml
        soc_family: the SoC family soc_name belongs to, as declared in soc.yml
        """
        self.name = target
        self.aliases = aliases
        self.revision_format = board.revision_format

        self.normalized_name = self.name.replace("/", "_")
        self.sysbuild = variant_data.get("sysbuild", data.get("sysbuild", self.sysbuild))
        self.twister = variant_data.get("twister", data.get("twister", self.twister))

        # if no RAM size is specified by the board, take a default of 128K
        self.ram = variant_data.get("ram", data.get("ram", self.ram))
        # if no flash size is specified by the board, take a default of 512K
        self.flash = variant_data.get("flash", data.get("flash", self.flash))

        testing = data.get("testing", {})
        self.ignore_tags = testing.get("ignore_tags", [])
        self.only_tags = testing.get("only_tags", [])
        self.default = testing.get("default", self.default)
        self.binaries = testing.get("binaries", [])
        self.timeout_multiplier = testing.get("timeout_multiplier", self.timeout_multiplier)
        self.flash_before = testing.get("flash_before", self.flash_before)

        # testing data for variant
        testing_var = variant_data.get("testing", data.get("testing", {}))
        self.timeout_multiplier = testing_var.get("timeout_multiplier", self.timeout_multiplier)
        self.ignore_tags = testing_var.get("ignore_tags", self.ignore_tags)
        self.only_tags = testing_var.get("only_tags", self.only_tags)
        self.default = testing_var.get("default", self.default)
        self.binaries = testing_var.get("binaries", self.binaries)
        self.flash_before = testing_var.get("flash_before", self.flash_before)
        renode = testing_var.get("renode", testing.get("renode", {}))
        self.uart = renode.get("uart", "")
        self.resc = renode.get("resc", "")

        self.supported = set()
        for supp_feature in variant_data.get("supported", data.get("supported", [])):
            for item in supp_feature.split(":"):
                self.supported.add(item)

        self.arch = variant_data.get('arch', data.get('arch', self.arch))
        self.vendor = board.vendor
        self.soc = soc_name
        self.soc_series = soc_series
        self.soc_family = soc_family
        self.tier = variant_data.get("tier", data.get("tier", self.tier))
        self.type = variant_data.get('type', data.get('type', self.type))

        self.simulators = [
            Simulator(data) for data in variant_data.get(
                'simulation',
                data.get('simulation', self.simulators)
            )
        ]
        default_sim = self.simulator_by_name(None)
        if default_sim:
            self.simulation = default_sim.name

        self.supported_toolchains = variant_data.get("toolchain", data.get("toolchain", []))
        if self.supported_toolchains is None:
            self.supported_toolchains = []

        self.preferred_toolchain = variant_data.get("preferred_toolchain",
                                                    data.get("preferred_toolchain",
                                                             None))

        self.build_toolchains = variant_data.get("build_toolchains",
                                                 data.get("build_toolchains",
                                                          self.build_toolchains)) or []

        support_toolchain_variants = {
          # we don't provide defaults for 'arc' intentionally: some targets can't be built with GNU
          # toolchain ("zephyr", "cross-compile" options) and for some targets we haven't provided
          # MWDT compiler / linker options in corresponding SoC file in Zephyr, so these targets
          # can't be built with ARC MWDT toolchain ("arcmwdt" option) by Zephyr build system Instead
          # for 'arc' we rely on 'toolchain' option in board yaml configuration.
          "arm": ["zephyr", "gnuarmemb", "armclang", "llvm"],
          "arm64": ["zephyr", "cross-compile"],
          "mips": ["zephyr"],
          "openrisc": ["zephyr"],
          "riscv": ["zephyr", "cross-compile"],
          "posix": ["host", "llvm"],
          "sparc": ["zephyr"],
          "x86": ["zephyr", "llvm"],
          # Xtensa is not listed on purpose, since there is no single toolchain
          # that is supported on all board targets for xtensa.
        }

        if self.arch in support_toolchain_variants:
            for toolchain in support_toolchain_variants[self.arch]:
                if toolchain not in self.supported_toolchains:
                    self.supported_toolchains.append(toolchain)

        self.env = variant_data.get("env", data.get("env", []))
        self.env_satisfied = True
        for env in self.env:
            if not os.environ.get(env, None):
                self.env_satisfied = False

    def simulator_by_name(self, sim_name: str | None) -> Simulator | None:
        if sim_name:
            return next(filter(lambda s: s.name == sim_name, iter(self.simulators)), None)
        else:
            return next(iter(self.simulators), None)

    def with_revision(self, revision: str) -> "Platform":
        """Return a cloned Platform targeting an explicit custom board revision."""
        if self.revision_format != "custom":
            raise ValueError(
                f"Platform '{self.name}' does not use custom revision format"
            )
        if not _is_valid_custom_revision(revision):
            raise ValueError(f"Invalid custom board revision: '{revision}'")

        cloned = copy.deepcopy(self)
        board_part, sep, qual = self.name.partition("/")
        board_name = board_part.split("@", 1)[0]
        cloned.name = f"{board_name}@{revision}{sep}{qual}"
        cloned.normalized_name = cloned.name.replace("/", "_")
        cloned.aliases = [cloned.name]
        short_alias = f"{board_name}@{revision}"
        if short_alias != cloned.name and any("/" not in alias for alias in self.aliases):
            cloned.aliases.append(short_alias)
        return cloned

    def __repr__(self):
        return f"<{self.name} on {self.arch}>"


def generate_platforms(board_roots, soc_roots, arch_roots):
    """Initialize and yield all Platform instances.

    Using the provided board/soc/arch roots, determine the available
    platform names and load the test platform description files.

    An exception is raised if not all platform files are valid YAML,
    or if not all platform names are unique.
    """
    cache_key = (
        tuple(sorted(str(r) for r in board_roots)),
        tuple(sorted(str(r) for r in soc_roots)),
        tuple(sorted(str(r) for r in arch_roots)),
    )
    if cache_key in _PLATFORMS_CACHE:
        yield from _PLATFORMS_CACHE[cache_key]
        return

    platforms = list(_generate_platforms(board_roots, soc_roots, arch_roots))
    _PLATFORMS_CACHE[cache_key] = platforms
    yield from platforms


def _soc_for_qualifier(board, qual):
    """Return the name of the SoC (as declared in the board's 'socs' list) that a
    given board qualifier belongs to, or None if it can't be resolved (e.g. a
    qualifier introduced by a board-level, rather than SoC-level, variant).
    """
    return next(
        (soc.name for soc in board.socs if qual == soc.name or qual.startswith(soc.name + '/')),
        None
    )


def _soc_series_and_family(systems):
    """Build a soc name -> (series, family) mapping from Zephyr SoC metadata.
    """
    return {
        soc.name: (soc.series or "", soc.family or "")
        for soc in systems.get_socs()
    }


def _board_yml_declaring_dir(board_dir, board_name):
    # Board/Variant objects lose their declaring directory once merged by
    # extend_v2_boards(), so re-read this directory's own board.yml.
    quals = []
    board_yml = board_dir / list_boards.BOARD_YML
    if not board_yml.is_file():
        return quals
    with board_yml.open('r', encoding='utf-8') as f:
        b = yaml.safe_load(f.read()) or {}
    for entry in b.get('boards', [b.get('board')]):
        if not entry:
            continue
        if entry.get('name', entry.get('extend')) != board_name:
            continue
        for v in entry.get('variants', []):
            quals.append(f"{v['qualifier']}/{v['name']}")
    return quals


def _revision_targets(board, qual):
    # Target names `qual` resolves to on `board`: unqualified if `board`
    # has no revisions, one target per revision otherwise, plus the
    # unqualified alias for the default revision.
    if not board.revisions:
        return [f"{board.name}/{qual}"]

    targets = []
    for rev in board.revisions:
        if not rev.name:
            targets.append(f"{board.name}/{qual}")
            continue
        targets.append(f"{board.name}@{rev.name}/{qual}")
        if rev.name == board.revision_default:
            targets.append(f"{board.name}/{qual}")
    return targets


def _generate_platforms(board_roots, soc_roots, arch_roots):
    alias2target = {}
    target2board = {}
    target2soc = {}
    target2data = {}
    dir2data = {}
    legacy_files = []
    declaring_dir = {}

    lb_args = Namespace(board_roots=board_roots, soc_roots=soc_roots, arch_roots=arch_roots,
                        board=None, board_dir=None)
    systems = list_hardware.find_v2_systems(lb_args)
    soc2seriesfamily = _soc_series_and_family(systems)

    for board in list_boards.find_v2_boards(lb_args, systems).values():
        for board_dir in board.directories:
            for qual in _board_yml_declaring_dir(board_dir, board.name):
                for target in _revision_targets(board, qual):
                    declaring_dir[target] = str(board_dir)

            if board_dir in dir2data:
                # don't load the same board data twice
                continue
            data = None

            for entry in os.scandir(board_dir):
                if not entry.is_file():
                    continue

                if entry.name == "twister.yaml":
                    data = scl.yaml_load_verify(entry.path, Platform.platform_schema)
                elif entry.name.endswith(".yaml"):
                    legacy_files.append(entry.path)

            dir2data[board_dir] = data

        for qual in list_boards.board_v2_qualifiers(board):
            soc_name = _soc_for_qualifier(board, qual)
            if board.revisions:
                for rev in board.revisions:
                    if rev.name:
                        target = f"{board.name}@{rev.name}/{qual}"
                        alias2target[target] = target
                        if rev.name == board.revision_default:
                            alias2target[f"{board.name}/{qual}"] = target
                        if '/' not in qual and len(board.socs) == 1:
                            if rev.name == board.revision_default:
                                alias2target[f"{board.name}"] = target
                            alias2target[f"{board.name}@{rev.name}"] = target
                    else:
                        target = f"{board.name}/{qual}"
                        alias2target[target] = target
                        if '/' not in qual and len(board.socs) == 1 \
                                and rev.name == board.revision_default:
                            alias2target[f"{board.name}"] = target

                    target2board[target] = board
                    target2soc[target] = soc_name
            else:
                target = f"{board.name}/{qual}"
                alias2target[target] = target
                if '/' not in qual and len(board.socs) == 1:
                    alias2target[board.name] = target
                target2board[target] = board
                target2soc[target] = soc_name

    for board_dir, data in dir2data.items():
        if data is None:
            continue
        # Separate the default and variant information in the loaded board data.
        # The default (top-level) data can be shared by multiple board targets;
        # it will be overlaid by the variant data (if present) for each target.
        variant_data = data.pop("variants", {})
        for variant in variant_data:
            target = alias2target.get(variant)
            if target is None:
                continue
            if target in target2data:
                logger.error(f"Duplicate platform {target} in {board_dir}")
                raise Exception(f"Duplicate platform identifier {target} found")
            target2data[target] = variant_data[variant]

    legacy_target_data = {}
    for file in legacy_files:
        data = scl.yaml_load_verify(file, Platform.platform_schema)
        target = alias2target.get(data.get("identifier"))
        if target is None:
            continue
        if target in target2data or target in legacy_target_data:
            logger.error(f"Duplicate platform {target} in {os.path.dirname(file)}")
            raise Exception(f"Duplicate platform identifier {target} found")
        board = target2board[target]
        if target in declaring_dir:
            if declaring_dir[target] != os.path.dirname(file):
                logger.error(f"Duplicate platform {target} in {os.path.dirname(file)}")
                raise Exception(f"Duplicate platform identifier {target} found")
        elif dir2data[board.dir] is not None:
            logger.error(f"Duplicate platform {target} in {os.path.dirname(file)}")
            raise Exception(f"Duplicate platform identifier {target} found")
        legacy_target_data[target] = (file, data)

    # note: this inverse mapping will only be used for loading legacy files
    target2aliases = {}

    for target, aliases in groupby(alias2target, alias2target.get):
        aliases = list(aliases)
        board = target2board[target]
        target2aliases[target] = aliases

        if target in legacy_target_data:
            # Loaded separately below, overlaid on board.dir's shared
            # defaults like any other variant.
            continue

        # Default board data always comes from the primary 'board.dir'.
        # Other 'board.directories' can only supply variant data.
        data = dir2data[board.dir]
        if data is not None:
            variant_data = target2data.get(target, {})
            soc_series, soc_family = soc2seriesfamily.get(target2soc.get(target), ("", ""))

            platform = Platform()
            platform.load(board, target, aliases, data, variant_data,
                           target2soc.get(target) or "", soc_series, soc_family)
            yield platform

    for target, (_file, legacy_data) in legacy_target_data.items():
        board = target2board[target]
        data = dir2data[board.dir] or {}
        soc_series, soc_family = soc2seriesfamily.get(target2soc.get(target), ("", ""))

        platform = Platform()
        platform.load(board, target, target2aliases[target], data, variant_data=legacy_data,
                       soc_name=target2soc.get(target) or "", soc_series=soc_series,
                       soc_family=soc_family)
        yield platform
