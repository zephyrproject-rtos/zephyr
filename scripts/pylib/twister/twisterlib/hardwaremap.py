#!/usr/bin/env python3
# vim: set syntax=python ts=4 :
#
# Copyright (c) 2022 Intel Corporation
# SPDX-License-Identifier: Apache-2.0
# pylint: disable=unexpected-keyword-arg
from __future__ import annotations

import argparse
import logging
import os
import platform
import re
import warnings
from dataclasses import dataclass
from multiprocessing import Lock, Value
from pathlib import Path
from typing import Any

import scl
import yaml
from natsort import natsorted
from twisterlib import ZEPHYR_BASE
from twisterlib.hardwaredata import HardwareData

try:
    # Use the C LibYAML parser if available, rather than the Python parser.
    # It's much faster.
    from yaml import CDumper as Dumper
    from yaml import CSafeLoader as SafeLoader
except ImportError:
    from yaml import Dumper, SafeLoader

try:
    from tabulate import tabulate
except ImportError:
    print("Install tabulate python module with pip to use --device-testing option.")

logger = logging.getLogger('twister')


@dataclass
class DUT(HardwareData):
    """Device Under Test with runtime data."""

    def __post_init__(self):
        """Initialize non-serializable objects after dataclass initialization."""
        # These are not dataclass fields, so they won't be serialized by asdict()
        self._counter = Value("i", 0)
        self._available = Value("i", 1)
        self._failures = Value("i", 0)
        self.lock = Lock()

        # Ensure serial_baud has a default value
        self.serial_baud = self.serial_baud or 115200


    @property
    def available(self):
        with self._available.get_lock():
            return self._available.value

    @available.setter
    def available(self, value):
        with self._available.get_lock():
            self._available.value = value

    @property
    def counter(self):
        with self._counter.get_lock():
            return self._counter.value

    @counter.setter
    def counter(self, value):
        with self._counter.get_lock():
            self._counter.value = value

    def counter_increment(self, value=1):
        with self._counter.get_lock():
            self._counter.value += value

    @property
    def failures(self):
        with self._failures.get_lock():
            return self._failures.value

    @failures.setter
    def failures(self, value):
        with self._failures.get_lock():
            self._failures.value = value

    def failures_increment(self, value=1):
        with self._failures.get_lock():
            self._failures.value += value

    def __repr__(self):
        return f"<{self.platform} ({self.product}) on {self.serial}>"


class HardwareMap:
    schema_path = os.path.join(ZEPHYR_BASE, "scripts", "schemas", "twister", "hwmap-schema.yaml")

    manufacturer = [
        'ARM',
        'SEGGER',
        'MBED',
        'STMicroelectronics',
        'Atmel Corp.',
        'Texas Instruments',
        'Silicon Labs',
        'NXP',
        'NXP Semiconductors',
        'Microchip Technology Inc.',
        'Microchip Technology Incorporated',
        'FTDI',
        'Digilent',
        'Microsoft',
        'Nuvoton',
        'Espressif',
        'SecuringHardware.com',
        'Cypress Semiconductor'
    ]

    runner_mapping = {
        'pyocd': [
            'DAPLink CMSIS-DAP',
            'MBED CMSIS-DAP'
        ],
        'jlink': [
            'J-Link',
            'J-Link OB'
        ],
        'openocd': [
            'STM32 STLink', '^XDS110.*', 'STLINK-V3', '^Tigard.*', 'KitProg3'
        ],
        'dediprog': [
            'TTL232R-3V3',
            'MCP2200 USB Serial Port Emulator'
        ],
        'mplab_ipe': [
            'MPLAB* PKoB 4',
            'MPLAB* PICKit 5',
            'MPLAB* PICKit Basic',
            'MPLAB* SNAP ICD',
            'MPLAB* ICD 5',
            'MPLAB* ICE',
        ]
    }

    def __init__(self, options: argparse.Namespace):
        self.duts: list[DUT] = []
        self.options = options

    def discover(self):

        if self.options.generate_hardware_map:
            detected = self.scan(persistent=self.options.persistent_hardware_map)
            self.save(self.options.generate_hardware_map, detected)
            return 0

        if not self.options.device_testing and self.options.hardware_map:
            self.load(self.options.hardware_map)
            logger.info("Available devices:")
            self.dump(connected_only=True)
            return 0

        if self.options.device_testing:
            if self.options.hardware_map:
                self.load(self.options.hardware_map)
                if not self.options.platform:
                    self.options.platform = []
                    for d in self.duts:
                        if d.connected and d.platform != 'unknown':
                            self.options.platform.append(d.platform)

            elif self.options.device_serial:
                self.add_device(self.options.device_serial[0],
                                self.options.platform[0],
                                self.options.pre_script,
                                False,
                                baud=self.options.device_serial_baud,
                                flash_timeout=self.options.device_flash_timeout,
                                flash_with_test=self.options.device_flash_with_test,
                                flash_before=self.options.flash_before,
                                )
                if len(self.options.device_serial) > 1:
                    for serial in self.options.device_serial[1:]:
                        self.add_device(serial,
                                        platform=None,
                                        pre_script=None,
                                        is_pty=False)

            elif self.options.device_serial_pty:
                self.add_device(self.options.device_serial_pty,
                                self.options.platform[0],
                                self.options.pre_script,
                                True,
                                flash_timeout=self.options.device_flash_timeout,
                                flash_with_test=self.options.device_flash_with_test,
                                flash_before=self.options.flash_before,
                                )

            # the fixtures given by twister command explicitly should be assigned to each DUT
            if self.options.fixture:
                for d in self.duts:
                    d.fixtures.extend(self.options.fixture)
        return 1


    def summary(self, selected_platforms):
        print("\nHardware distribution summary:\n")
        table = []
        header = ['Board', 'ID', 'Counter', 'Failures']
        for d in self.duts:
            if d.connected and d.platform in selected_platforms:
                row = [d.platform, d.id, d.counter, d.failures]
                table.append(row)
        print(tabulate(table, headers=header, tablefmt="github"))


    def add_device(
        self,
        serial,
        platform,
        pre_script,
        is_pty,
        baud=None,
        flash_timeout=60,
        flash_with_test=False,
        flash_before=False
    ):
        device = DUT(
            platform=platform,
            connected=True,
            hooks=self._prepare_hooks_from_scripts(pre_script=pre_script),
            serial_baud=baud,
            flash_timeout=flash_timeout,
            flash_with_test=flash_with_test,
            flash_before=flash_before
        )
        if is_pty:
            device.serial_pty = serial
        else:
            device.serial = serial

        self.duts.append(device)

    def _prepare_hooks_from_scripts(
        self,
        pre_script: str | None = None,
        post_script: str | None = None,
        post_flash_script: str | None = None,
        script_param: dict | None = None,
    ) -> dict[str, dict[str, Any]]:
        """Convert script parameters to hooks format for backward compatibility."""
        hooks: dict[str, dict[str, Any]] = {}
        if pre_script:
            hooks['pre'] = {
                'script': pre_script,
                'args': [],
                'timeout': script_param.get('pre_script_timeout', 60) if script_param else 60,
                'device_args': True,
            }
        if post_script:
            hooks['post'] = {
                'script': post_script,
                'args': [],
                'timeout': script_param.get('post_script_timeout', 60) if script_param else 60,
                'device_args': True,
            }
        if post_flash_script:
            hooks['post_flash'] = {
                'script': post_flash_script,
                'args': [],
                'timeout': script_param.get('post_flash_timeout', 60) if script_param else 60,
                'device_args': True,
            }
        return hooks

    @staticmethod
    def _resolve_hook_scripts(hooks, hwmap_dir):
        """Resolve relative hook script paths against the hardware map directory.

        Expands environment variables first, then resolves relative paths
        that contain a directory separator ('/' or os.sep).  Bare command
        names (no separator) are left for PATH lookup.
        """
        for hook_type, hook in hooks.items():
            if isinstance(hook, str):
                script = os.path.expandvars(hook)
                if not os.path.isabs(script) and ('/' in script or os.sep in script):
                    script = str(hwmap_dir / script)
                hooks[hook_type] = script
            elif isinstance(hook, dict) and 'script' in hook:
                script = os.path.expandvars(hook['script'])
                if not os.path.isabs(script) and ('/' in script or os.sep in script):
                    script = str(hwmap_dir / script)
                hook['script'] = script

    def load(self, map_file):
        hwm_schema = scl.yaml_load(self.schema_path)
        duts = scl.yaml_load_verify(map_file, hwm_schema)
        hwmap_dir = Path(map_file).resolve().parent
        for dut in duts:
            pre_script = dut.get('pre_script')
            script_param = dut.get('script_param')
            post_script = dut.get('post_script')
            post_flash_script = dut.get('post_flash_script')
            has_legacy = any([pre_script, post_script, post_flash_script, script_param])
            has_hooks = 'hooks' in dut

            if has_legacy and has_hooks:
                raise ValueError(
                    f"DUT '{dut.get('id', '?')}': cannot mix legacy script fields "
                    f"(pre_script, post_script, post_flash_script, script_param) "
                    f"with 'hooks'; use 'hooks' only"
                )

            if has_legacy:
                for field_name in ('pre_script', 'post_script',
                                   'post_flash_script', 'script_param'):
                    if dut.get(field_name):
                        warnings.warn(
                            f"DUT '{dut.get('id', '?')}': '{field_name}' is "
                            f"deprecated, use 'hooks' instead",
                            DeprecationWarning,
                            stacklevel=2,
                        )

            if has_hooks:
                hooks = dut['hooks']
                self._resolve_hook_scripts(hooks, hwmap_dir)
            elif has_legacy:
                hooks = self._prepare_hooks_from_scripts(
                    pre_script=pre_script,
                    post_script=post_script,
                    post_flash_script=post_flash_script,
                    script_param=script_param,
                )
            else:
                hooks = {}

            flash_timeout = dut.get('flash_timeout') or self.options.device_flash_timeout

            flash_with_test = dut.get('flash_with_test')
            if flash_with_test is None:
                flash_with_test = self.options.device_flash_with_test
            serial_pty = dut.get('serial_pty')
            flash_before = dut.get('flash_before')
            if flash_before is None:
                flash_before = self.options.flash_before and (not flash_with_test)
            platform = dut.get('platform')
            if isinstance(platform, str):
                platforms = platform.split()
            elif isinstance(platform, list):
                platforms = platform
            else:
                raise ValueError(f"Invalid platform value: {platform}")
            id = dut.get('id')
            probe_id = dut.get('probe_id')
            runner = dut.get('runner')
            base_params = dut.get('base_params')
            runner_params = dut.get('runner_params')
            serial = dut.get('serial')
            serial_baud = dut.get('serial_baud', None) or dut.get('baud', None)
            product = dut.get('product')
            fixtures = dut.get('fixtures', [])
            run_with_fixture_only = dut.get('run_with_fixture_only', False)
            connected = dut.get('connected') and ((serial or serial_pty) is not None)
            west_flash_cmd = dut.get('west_flash_cmd', "")
            if not connected:
                continue
            for plat in platforms:
                new_dut = DUT(platform=plat,
                              product=product,
                              runner=runner,
                              base_params=base_params,
                              runner_params=runner_params,
                              id=id,
                              probe_id=probe_id,
                              serial_pty=serial_pty,
                              serial=serial,
                              serial_baud=serial_baud,
                              connected=connected,
                              hooks=hooks,
                              flash_before=flash_before,
                              flash_timeout=flash_timeout,
                              flash_with_test=flash_with_test,
                              run_with_fixture_only=run_with_fixture_only,
                              west_flash_cmd=west_flash_cmd)
                new_dut.fixtures = fixtures
                new_dut.counter = 0
                self.duts.append(new_dut)

    def scan(self, persistent=False) -> list[DUT]:
        from serial.tools import list_ports

        detected: list[DUT] = []

        if persistent and platform.system() == 'Linux':
            # On Linux, /dev/serial/by-id provides symlinks to
            # '/dev/ttyACMx' nodes using names which are unique as
            # long as manufacturers fill out USB metadata nicely.
            #
            # This creates a map from '/dev/ttyACMx' device nodes
            # to '/dev/serial/by-id/usb-...' symlinks. The symlinks
            # go into the hardware map because they stay the same
            # even when the user unplugs / replugs the device.
            #
            # Some inexpensive USB/serial adapters don't result
            # in unique names here, though, so use of this feature
            # requires explicitly setting persistent=True.
            by_id = Path('/dev/serial/by-id')
            def readlink(link):
                return str((by_id / link).resolve())

            if by_id.exists():
                persistent_map = {readlink(link): str(link)
                                  for link in by_id.iterdir()}
            else:
                persistent_map = {}
        else:
            persistent_map = {}

        serial_devices = list_ports.comports()
        logger.info("Scanning connected hardware...")
        for d in serial_devices:
            if (
                d.manufacturer
                and d.manufacturer.casefold() in [m.casefold() for m in self.manufacturer]
            ):

                # TI XDS110 can have multiple serial devices for a single board
                # assume endpoint 0 is the serial, skip all others
                if d.manufacturer == 'Texas Instruments' and not d.location.endswith('0'):
                    continue

                # The Tigard multi-protocol debug tool provides multiple serial devices.
                # Assume endpoint 0 is the UART, skip all others.
                if d.manufacturer == 'SecuringHardware.com' and not d.location.endswith('0'):
                    continue

                if d.product is None:
                    d.product = 'unknown'

                if 'MPLAB' in d.product:
                    d.product = 'MPLAB-TOOL'

                s_dev = DUT(platform="unknown",
                                        id=d.serial_number,
                                        serial=persistent_map.get(d.device, d.device),
                                        product=d.product,
                                        runner='unknown',
                                        connected=True)

                for runner, _ in self.runner_mapping.items():
                    products = self.runner_mapping.get(runner)
                    if d.product in products:
                        s_dev.runner = runner
                        continue
                    # Try regex matching
                    for p in products:
                        if re.match(p, d.product):
                            s_dev.runner = runner

                s_dev.connected = True
                s_dev.lock = None
                detected.append(s_dev)
            else:
                logger.warning(f"Unsupported device ({d.manufacturer}): {d}")

        return detected

    def save(self, hwm_file, detected: list[DUT]):
        # list of board ids with boot-serial sequence
        boot_ids = []

        # use existing map
        detected = natsorted(detected, key=lambda x: x.serial or '')
        if os.path.exists(hwm_file):
            with open(hwm_file) as yaml_file:
                hwm = yaml.load(yaml_file, Loader=SafeLoader)
                if hwm:
                    hwm.sort(key=lambda x: x.get('id', ''))

                    # disconnect everything except boards with boot-serial sequence
                    for h in hwm:
                        if h['product'] != 'BOOT-SERIAL' :
                            h['connected'] = False
                            h.pop('serial', None)
                        else :
                            boot_ids.append(h['id'])

                    for _detected in detected:
                        for h in hwm:
                            if all([
                                _detected.id == h['id'],
                                _detected.product == h['product'],
                                _detected.match is False,
                                h['connected'] is False
                            ]):
                                h['connected'] = True
                                if _detected.serial:
                                    h['serial'] = _detected.serial
                                _detected.match = True
                                break

                new_duts = list(filter(lambda d: not d.match, detected))
                new = []
                for d in new_duts:
                    new.append(d.to_dict())

                if hwm:
                    hwm = hwm + new
                else:
                    hwm = new

            #remove duplicated devices with unknown platform names before saving the file
            for h in hwm :
                if h['id'] in boot_ids and h['platform'] == 'unknown':
                    hwm.remove(h)

            with open(hwm_file, 'w') as yaml_file:
                yaml.dump(hwm, yaml_file, Dumper=Dumper, default_flow_style=False)

            self.load(hwm_file)
            logger.info("Registered devices:")
            self.dump()

        else:
            # create new file
            dl = []
            for _connected in detected:
                platform  = _connected.platform
                id = _connected.id
                runner = _connected.runner
                product = _connected.product
                d = {
                    'platform': platform,
                    'id': id,
                    'runner': runner,
                    'product': product,
                    'connected': _connected.connected
                }
                if _connected.serial:
                    d['serial'] = _connected.serial
                dl.append(d)
            with open(hwm_file, 'w') as yaml_file:
                yaml.dump(dl, yaml_file, Dumper=Dumper, default_flow_style=False)
            logger.info("Detected devices:")
            self.dump(detected=detected)

    def dump(
        self, filtered=None, header=None, connected_only=False, detected: list[DUT] | None = None
    ):
        if filtered is None:
            filtered = []
        if header is None:
            header = []
        print("")
        table = []
        if detected:
            to_show = detected
        else:
            to_show = self.duts

        if not header:
            header = ["Platform", "ID", "Serial device"]
        for p in to_show:
            platform = p.platform
            connected = p.connected
            if filtered and platform not in filtered:
                continue

            if not connected_only or connected:
                table.append([platform, p.id, p.serial])

        print(tabulate(table, headers=header, tablefmt="github"))
