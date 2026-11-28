# Copyright (c) 2026 MASSDRIVER EI (massdriver.space)
#
# SPDX-License-Identifier: Apache-2.0

'''
Runner for smpmgr calls to support MCUmgr runners.
'''

import logging
import subprocess
from pathlib import Path
from types import SimpleNamespace

import zcmake
from build_helpers import load_domains
from runners.core import (
    BuildConfiguration,
    MissingProgram,
    RunnerCaps,
    SysbuildConfiguration,
    ZephyrBinaryRunner,
)

DEFAULT_EXECUTABLE = "smpmgr"
DEFAULT_PORT = "/dev/ttyACM1"
DEFAULT_SPEED = 115200
DEFAULT_ERASE_TIMEOUT = 60.0
DEFAULT_TIMEOUT = 16.0
DEFAULT_CHECK_TIMEOUT = 0.5
# Normal default, fits in 384 default mcumgr netbuf size
DEFAULT_LINE_BUFFER_CNT = 2
UART_LINE_BUFFER_SIZE = 128
MCUBOOT_DOMAIN_NAME = "mcuboot"
SLOT_IDENT_LABELS = {
    "slot0_ns_partition": 0,
    "slot0_partition": 0,
    "slot1_partition": 0,
    "slot2_partition": 1,
    "slot3_partition": 1,
    "slot4_partition": 2,
    "slot5_partition": 2,
    "slot6_partition": 3,
    "slot7_partition": 3,
    "slot8_partition": 4,
    "slot9_partition": 4,
    "slot10_partition": 5,
    "slot11_partition": 5,
    "slot12_partition": 6,
    "slot13_partition": 6,
    "slot14_partition": 7,
    "slot15_partition": 7,
}


# Get the UART configuration
def baudrate_from_build_conf(build_conf):
    edt = build_conf.edt
    shell_uart = edt.chosen_node('zephyr,shell-uart')
    console = edt.chosen_node('zephyr,console')
    uart_mcu_mgr = edt.chosen_node('zephyr,uart-mcumgr')
    if uart_mcu_mgr is not None:
        return uart_mcu_mgr.props["current-speed"].val
    if shell_uart is not None:
        return shell_uart.props["current-speed"].val
    if console is not None:
        return console.props["current-speed"].val
    raise RuntimeError("Unable to fetch expected UART transport speed")


# Determine how much data we can send at once
def line_buffer_cnt_from_build_conf(build_conf):
    netbuf_sz = build_conf.get("CONFIG_MCUMGR_TRANSPORT_NETBUF_SIZE", None)
    if netbuf_sz is None:
        netbuf_sz = build_conf.get("CONFIG_BOOT_SERIAL_MAX_RECEIVE_SIZE", None)
        if netbuf_sz is None:
            return DEFAULT_LINE_BUFFER_CNT
    return int(int(netbuf_sz - UART_LINE_BUFFER_SIZE) / UART_LINE_BUFFER_SIZE)


# Get domains, and our domain
def get_domains(cfg):
    # Check for 'SYSBUILD' var to determine if we can check other build's conf
    cache = zcmake.CMakeCache.from_build_dir(cfg.build_dir)
    if not cache.get('SYSBUILD', False):
        return None, None
    # Get the parent configuration domain
    top = Path(cache.get('SYSBUILD_CACHE')).parent
    domains = load_domains(top)
    # Somehow not sysbuild with SYSBUILD vars
    if domains is None:
        return None, None
    domain_dir = Path(cfg.build_dir).resolve()
    for domain in domains.get_domains():
        if Path(domain.build_dir).resolve() == domain_dir:
            return domains, domain
    return domains, None


# We only want to reset on the last MCUmgr domain, determine if that's the current one
def is_last_domain(domains, domain):
    ordered_domains = domains.get_domains(default_flash_order=True)
    if ordered_domains is None:
        return False
    return Path(ordered_domains[-1].build_dir).resolve() == Path(domain.build_dir).resolve()


# Find a sysbuild domain by name, Domains.get_domain() exits instead of failing
def find_domain(domains, name):
    return next((d for d in domains.get_domains() if d.name == name), None)


# Determine which sysbuild domain we will talk to so we can autoconfigure things
def get_smpmgr_domain(domains):
    top_build_conf = SysbuildConfiguration(domains.get_top_build_dir())
    if top_build_conf.getboolean("SB_CONFIG_FLASH_LOADER_UNIVERSAL_FLASH_LOADER"):
        name = top_build_conf.get("SB_CONFIG_FLASH_LOADER_NAME")
    elif top_build_conf.getboolean("SB_CONFIG_FIRMWARE_LOADER_IMAGE_SMP_SVR"):
        name = top_build_conf.get("SB_CONFIG_FIRMWARE_LOADER_IMAGE_NAME")
    elif top_build_conf.getboolean("SB_CONFIG_BOOTLOADER_MCUBOOT"):
        name = MCUBOOT_DOMAIN_NAME
    else:
        # Nothing in the build to talk to, the caller keeps its defaults
        return None
    domain = find_domain(domains, name)
    if domain is None:
        raise RuntimeError(f'Sysbuild domain "{name}" to flash through not found')
    return domain


# Do we have the mcumgr OS echo command for handshaking?
def echo_from_build_conf(build_conf):
    # Standard OS group echo (Firmware Loader, Flash Loader and whatever else)
    has_echo = build_conf.getboolean("CONFIG_MCUMGR_GRP_OS_ECHO")
    if not has_echo:
        # MCUboot recovery echo
        has_echo = build_conf.getboolean("CONFIG_BOOT_MGMT_ECHO")
    return has_echo


# Do we have the mcumgr OS reset command?
def reset_from_build_conf(build_conf):
    if not build_conf.getboolean("CONFIG_REBOOT"):
        return False
    return build_conf.getboolean("CONFIG_MCUMGR_GRP_OS")


# Determine this domain's partition labels and offset in the storage media
def partition_from_build_conf(build_conf):
    part = build_conf.edt.chosen_node('zephyr,code-partition')
    if part is None:
        raise RuntimeError("Unable to fetch nvm partition")
    labels = set(part.labels)
    if 'label' in part.props:
        labels.add(part.props['label'].val)
    offset = None
    if build_conf.getboolean('CONFIG_FLASH_USES_MAPPED_PARTITION'):
        flash = build_conf.edt.chosen_node('zephyr,flash')
        offset = part.regs[0].addr - flash.regs[0].addr
    elif build_conf.getboolean('CONFIG_HAS_FLASH_LOAD_OFFSET'):
        offset = build_conf['CONFIG_FLASH_LOAD_OFFSET']
    else:
        raise RuntimeError("Unable to fetch flash offset")
    return labels, offset


class SimpleManagementProtocolManagerBinaryRunner(ZephyrBinaryRunner):
    '''Runner front-end for smpmgr'''

    # Image upload erases the slot as it goes, so commands need the erase timeout
    DEFAULT_COMMAND_TIMEOUT = DEFAULT_ERASE_TIMEOUT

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
        super().__init__(cfg)
        self.exe = exe
        if cfg.file is not None:
            self.file = cfg.file
        else:
            self.file = cfg.bin_file
        self.port = port
        self.baud_rate = baud_rate
        self.expected_baud_rate = expected_baud_rate
        self.flash_addr = flash_addr
        self.flash_labels = flash_labels
        self.erase = bool(erase)
        self.line_buffer_cnt = line_buffer_cnt
        self.reset = reset
        self.erase_timeout = erase_timeout
        self.timeout = timeout
        self.check_timeout = check_timeout
        self.has_os_echo = has_os_echo
        self.has_os_reset = has_os_reset

    @classmethod
    def name(cls):
        return 'smpmgr'

    @classmethod
    def capabilities(cls):
        return RunnerCaps(
            commands={'flash'},
            erase=True,
            dev_id=True,
            flash_addr=True,
            file=True,
            baud_rate=True,
            reset=True,
        )

    @classmethod
    def do_add_parser(cls, parser):
        parser.set_defaults(dev_id=DEFAULT_PORT, baud_rate=DEFAULT_SPEED)
        parser.add_argument(
            '--erase-timeout',
            type=float,
            default=DEFAULT_ERASE_TIMEOUT,
            help=f'''Default erase timeout in seconds
                            (default: {DEFAULT_ERASE_TIMEOUT})''',
        )
        parser.add_argument(
            '--timeout',
            type=float,
            default=cls.DEFAULT_COMMAND_TIMEOUT,
            help=f'''Default command timeout in seconds
                            (default: {cls.DEFAULT_COMMAND_TIMEOUT})''',
        )
        parser.add_argument(
            '--check-timeout',
            type=float,
            default=DEFAULT_CHECK_TIMEOUT,
            help=f'''Default handshake timeout in seconds
                            (default: {DEFAULT_CHECK_TIMEOUT})''',
        )

    # Process arguments for this class
    @classmethod
    def smpmgr_create_args(cls, cfg, args):
        logger = logging.getLogger(f'runners.{cls.name()}')
        build_conf = BuildConfiguration(cfg.build_dir)
        # These assume the loader is built with mostly the same dts as the application
        expected_baud_rate = baudrate_from_build_conf(build_conf)
        partition_labels, partition_addr = partition_from_build_conf(build_conf)

        line_buffer_cnt = DEFAULT_LINE_BUFFER_CNT
        reset = False if args.reset is None else args.reset
        sysbuild = False
        has_os_echo = False
        has_os_reset = False

        try:
            domains, domain = get_domains(cfg)
            if domain is not None:
                sysbuild = True
        except (OSError, TypeError) as e:
            # It's expected to fail here when not doing sysbuild
            logger.debug(e)

        if sysbuild:
            logger.debug(f"Sysbuild build with domain {domain.name}")
            # Explicit domain not passed means we check sysbuild order before reset
            if args.domain is None:
                is_the_last_domain = is_last_domain(domains, domain)
                reset = reset and is_the_last_domain
                if is_the_last_domain:
                    logger.debug("This is the last sysbuild domain")
            # Any failure past this point is a broken sysbuild setup, let it propagate
            smpmgr_domain = get_smpmgr_domain(domains)
            if smpmgr_domain is None:
                logger.debug("No flash loader, firmware loader or MCUboot domain, using defaults")
            else:
                logger.debug(f"{smpmgr_domain.name} is the expected interfacing domain")
                smpmgr_conf = BuildConfiguration(smpmgr_domain.build_dir)
                has_os_echo = echo_from_build_conf(smpmgr_conf)
                has_os_reset = reset_from_build_conf(smpmgr_conf)
                logger.debug(f"OS Echo: {has_os_echo} OS Reset: {has_os_reset}")
                line_buffer_cnt = line_buffer_cnt_from_build_conf(smpmgr_conf)
                logger.debug(f"Line buffers: {line_buffer_cnt}")
        else:
            logger.debug("Not a sysbuild build")

        return SimpleNamespace(
            **{
                "build_conf": build_conf,
                "line_buffer_cnt": line_buffer_cnt,
                "reset": reset,
                "expected_baud_rate": expected_baud_rate,
                "partition_labels": partition_labels,
                "partition_addr": partition_addr,
                "has_os_echo": has_os_echo,
                "has_os_reset": has_os_reset,
            }
        )

    @classmethod
    def do_create(cls, cfg, args):
        smpmgr_props = cls.smpmgr_create_args(cfg, args)

        return SimpleManagementProtocolManagerBinaryRunner(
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

    def check_call_silent(self, cmd: list[str], **kwargs):
        self.check_call(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, **kwargs)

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

        if self.has_os_echo:
            self.logger.info("Handshaking...")

            cmd_check = common_cmd + ["--timeout", str(self.check_timeout), "os", "echo", "test"]

            self.check_call_silent(cmd_check)

        target_part = None
        for label in self.flash_labels:
            if label in SLOT_IDENT_LABELS:
                target_part = SLOT_IDENT_LABELS[label]
                break
        if target_part is None:
            raise ValueError("The code partition is not an image slot")

        self.logger.info("Erasing...")
        if self.erase:
            cmd_erase = common_cmd + [
                "--timeout",
                str(self.erase_timeout),
                "image",
                "erase",
                str(target_part),
            ]
            self.check_call(cmd_erase)

        self.logger.info("Flashing...")
        cmd_flash = common_cmd + ["image", "upload", "--slot", str(target_part), self.file]
        self.check_call(cmd_flash)

        if self.reset and self.has_os_reset:
            self.logger.info("Resetting...")
            cmd_reset = common_cmd + ["os", "reset"]
            self.check_call_silent(cmd_reset)
