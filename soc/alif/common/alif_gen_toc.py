#!/usr/bin/env python3
# Copyright (c) 2025 Alif Semiconductor
# Copyright (c) 2026 Analog Devices, Inc.
# SPDX-License-Identifier: Apache-2.0
"""
Generate an Alif Application Table of Contents (ATOC) package for a Zephyr
image with the Alif Security Toolkit (SETOOLS) app-gen-toc tool.

The image is copied to the SETOOLS images directory, an app-gen-toc
configuration is derived from the SETOOLS CPU stubs configuration and
app-gen-toc is run from the SETOOLS directory. Optionally, every image
listed in the generated package (the images app-write-mram programs) is
merged into one Intel HEX file, for programming with a debug probe.
"""

import argparse
import contextlib
import json
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

from intelhex import AddressOverlapError, IntelHex

if os.name == 'nt':
    import msvcrt
else:
    import fcntl

MRAM_BASE_ADDR = 0x80000000

GLBL_CFG_FILE = Path('utils/global-cfg.db')
CFG_IP_FILE = Path('build/config/app-cpu-stubs.json')
CFG_OP_FILE = Path('build/config/tmp-cpu-stubs.json')
CFG_OP_LOCK_FILE = Path('build/config/tmp-cpu-stubs.json.lock')
IMAGES_DIR = Path('build/images')
DS_FILE = Path('bin/application_package.ds')

# Seconds to wait for another app-gen-toc run on the same SETOOLS directory
LOCK_TIMEOUT = 1.0
LOCK_POLL_INTERVAL = 0.05

TOC_ENTRIES = {
    'rtss_hp': 'HP_APP',
    'rtss_he': 'HE_APP',
    'apss': 'A32_APP',
}


class GenTocError(Exception):
    """Error raised when the ATOC package cannot be generated."""


def _try_lock(fd):
    """Try to take an exclusive lock on fd without blocking."""
    if os.name == 'nt':
        try:
            msvcrt.locking(fd, msvcrt.LK_NBLCK, 1)
        except OSError:
            return False
    else:
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            return False
    return True


def _unlock(fd):
    if os.name == 'nt':
        msvcrt.locking(fd, msvcrt.LK_UNLCK, 1)
    else:
        fcntl.flock(fd, fcntl.LOCK_UN)


@contextlib.contextmanager
def lock_file(path, timeout):
    """
    Hold an exclusive lock on path, waiting up to timeout seconds for another
    process to release it.
    """
    fd = os.open(path, os.O_RDWR | os.O_CREAT)
    try:
        deadline = time.monotonic() + timeout
        while not _try_lock(fd):
            if time.monotonic() >= deadline:
                raise GenTocError(f'Timed out waiting for another process to release {path}')
            time.sleep(LOCK_POLL_INTERVAL)
        try:
            yield
        finally:
            _unlock(fd)
    finally:
        os.close(fd)


def find_tool(tools_dir, tool_name):
    """
    Return the command for a SETOOLS tool, preferring the native executable
    over the <tool_name>.py script.
    """
    exe = shutil.which(tool_name, path=str(tools_dir))
    if exe is not None:
        return [exe]

    script = tools_dir / f'{tool_name}.py'
    if script.is_file():
        return [sys.executable, str(script)]

    raise GenTocError(f'{tool_name} not found in {tools_dir}')


def verify_tool_config(tools_dir, device):
    """Check the device SETOOLS is configured for against the target device."""
    glbl_cfg_path = tools_dir / GLBL_CFG_FILE
    json_data = json.loads(glbl_cfg_path.read_text(encoding='utf-8'))

    value = json_data.get('DEVICE', {}).get('Part#')
    if not value:
        raise GenTocError(f'No Part# in {glbl_cfg_path}')

    dev_val = re.search(r'\(([^)]+)\)', value)
    if not dev_val:
        raise GenTocError(f"No device in Part# '{value}' in {glbl_cfg_path}")

    cfg_dev = dev_val.group(1)
    print(f'SE Tool configured to {cfg_dev} and target {device}')
    # The device is <part number>_<core>
    if cfg_dev[:5] != device[:5]:
        raise GenTocError(
            f'SE tools configured for {cfg_dev}, target is {device}; '
            're-run tools-config in the Alif SE tools directory'
        )


def prepare_config(tools_dir, toc_entry, address, flash_size, bl32_base, with_bl32):
    """Write the app-gen-toc configuration for the image and return its path."""
    cfg_ip_path = tools_dir / CFG_IP_FILE
    cfg_op_path = tools_dir / CFG_OP_FILE

    json_data = json.loads(cfg_ip_path.read_text(encoding='utf-8'))
    cpu_node = json_data[toc_entry]

    cpu_node['binary'] = 'zephyr.bin'

    if not MRAM_BASE_ADDR <= address <= MRAM_BASE_ADDR + flash_size * 1024:
        raise GenTocError(f'Unsupported address base 0x{address:x} to write')

    cpu_node.pop('loadAddress', None)
    cpu_node['mramAddress'] = hex(address)
    cpu_node['flags'] = ['boot']

    if with_bl32:
        json_data['BOOTLOAD'] = {
            'binary': 'bl32.bin',
            'version': '1.0',
            'mramAddress': hex(bl32_base),
            'signed': True,
            'cpu_id': 'A32_0',
            'flags': ['boot'],
        }
        # TF-A boots the APSS core, not the SE
        cpu_node.pop('flags', None)

    cfg_op_path.write_text(json.dumps(json_data, indent=4), encoding='utf-8')
    return cfg_op_path


def read_ds_image_list(tools_dir):
    """
    Return the (file, address) pairs app-gen-toc writes to
    bin/application_package.ds as
        set semihosting args <file> <addr> [<file> <addr> ...]
    with paths relative to bin/.
    """
    path = tools_dir / DS_FILE
    text = path.read_text(encoding='utf-8')

    start, end = text.find('args'), text.find('continue')
    if start == -1 or end == -1:
        raise GenTocError(f"{path} is malformed (no 'args' ... 'continue')")

    tokens = text[start + len('args') : end].split()
    if not tokens or len(tokens) % 2 != 0:
        raise GenTocError(f'{path} does not contain <file> <address> pairs')

    items = []
    for i in range(0, len(tokens), 2):
        file_path = (path.parent / tokens[i].replace('\\', '/')).resolve()
        items.append((file_path, int(tokens[i + 1], 16)))
    return items


def generate_hex(tools_dir, hex_path, started):
    """Merge the images listed in the generated package into one HEX file."""
    ds_path = tools_dir / DS_FILE
    # Do not pick up an image list left over from an earlier run
    if not ds_path.is_file() or ds_path.stat().st_mtime < started - 1:
        raise GenTocError(f'app-gen-toc did not update {ds_path}')

    merged = IntelHex()
    print('Intel HEX contents:')
    for file_path, addr in sorted(read_ds_image_list(tools_dir), key=lambda item: item[1]):
        data = file_path.read_bytes()
        image = IntelHex()
        image.frombytes(data, offset=addr)
        try:
            merged.merge(image, overlap='error')
        except AddressOverlapError as e:
            raise GenTocError(f'{file_path} overlaps a preceding image: {e}') from e
        print(f'  {addr:#010x}..{addr + len(data):#010x}  {file_path}')

    merged.write_hex_file(hex_path)
    print(f'Wrote {hex_path}')


def gen_toc(args):
    tools_dir = args.tools_dir.resolve()
    if not tools_dir.is_dir():
        raise GenTocError(f'Alif SE tools directory {tools_dir} not found')

    # SETOOLS use fixed paths for the configuration, images and package, so
    # only one app-gen-toc run per SETOOLS directory can be in progress
    with lock_file(tools_dir / CFG_OP_LOCK_FILE, LOCK_TIMEOUT):
        _gen_toc(args, tools_dir)


def _gen_toc(args, tools_dir):
    if args.device is not None:
        verify_tool_config(tools_dir, args.device)

    toc_entry = TOC_ENTRIES[args.core]
    with_bl32 = toc_entry == 'A32_APP'
    if with_bl32 and (args.bl32_bin is None or not args.bl32_bin.is_file()):
        raise GenTocError('BL32 binary is required for APSS core, supply with --bl32-bin')

    gen_toc_cmd = find_tool(tools_dir, 'app-gen-toc')

    shutil.copy(args.bin, tools_dir / IMAGES_DIR / 'zephyr.bin')
    if with_bl32:
        shutil.copy(args.bl32_bin, tools_dir / IMAGES_DIR / 'bl32.bin')

    cfg_path = prepare_config(
        tools_dir, toc_entry, args.address, args.flash_size, args.bl32_base, with_bl32
    )

    # SETOOLS resolve their files relative to the working directory
    started = time.time()
    subprocess.run(gen_toc_cmd + ['-f', str(cfg_path)], cwd=tools_dir, check=True)

    if args.hex is not None:
        generate_hex(tools_dir, args.hex.resolve(), started)


def parse_args(argv=None):
    parser = argparse.ArgumentParser(
        description='Generate an Alif ATOC package with SETOOLS app-gen-toc.',
        allow_abbrev=False,
    )
    parser.add_argument(
        '--tools-dir', type=Path, required=True, help='Alif SE tools (SETOOLS) directory'
    )
    parser.add_argument('--bin', type=Path, required=True, help='Zephyr binary image')
    parser.add_argument(
        '--device',
        help='target device as <part number>_<core>, e.g. AE822FA0E5597LS0_HP; '
        'the part number must match the part SETOOLS is configured for',
    )
    parser.add_argument(
        '--core', required=True, choices=sorted(TOC_ENTRIES), help='core the image runs on'
    )
    parser.add_argument(
        '--address', type=lambda x: int(x, 0), required=True, help='MRAM address of the image'
    )
    parser.add_argument(
        '--flash-size', type=lambda x: int(x, 0), required=True, help='MRAM size in KiB'
    )
    parser.add_argument('--bl32-bin', type=Path, help='BL32 binary, required for the APSS core')
    parser.add_argument(
        '--bl32-base',
        type=lambda x: int(x, 0),
        default=MRAM_BASE_ADDR + 0x2000,
        help='MRAM address of the BL32 binary',
    )
    parser.add_argument(
        '--hex',
        type=Path,
        help='write the merged hex of the ATOC package images into provided Intel HEX file',
    )
    return parser.parse_args(argv)


def main(argv=None):
    args = parse_args(argv)
    try:
        gen_toc(args)
    except (GenTocError, OSError, subprocess.CalledProcessError) as e:
        sys.exit(f'alif_gen_toc: error: {e}')


if __name__ == '__main__':
    main()
