# Copyright (c) 2026 Analog Devices, Inc.
#
# SPDX-License-Identifier: Apache-2.0

'''Runner (flash only) that copies the image to a directory.'''

import os
from pathlib import Path
from shutil import copyfileobj

from runners.core import RunnerCaps, ZephyrBinaryRunner


class CopyBinaryRunner(ZephyrBinaryRunner):
    '''Runner front-end for copying an image to a directory, e.g. a mounted SD card.'''

    def __init__(self, cfg, dest_dir, dest_name=None, dry_run=False):
        super().__init__(cfg)
        self.dest_dir = dest_dir
        self.dest_name = dest_name
        self.dry_run = dry_run

    @classmethod
    def name(cls):
        return 'copy'

    @classmethod
    def capabilities(cls):
        return RunnerCaps(commands={'flash'}, file=True, dry_run=True, hide_load_files=True)

    @classmethod
    def do_add_parser(cls, parser):
        parser.add_argument('--dest-dir', required=True, help='directory to copy the image to')
        parser.add_argument(
            '--dest-name', help='file name in the destination (default: name of the image)'
        )

    @classmethod
    def do_create(cls, cfg, args):
        return CopyBinaryRunner(
            cfg,
            args.dest_dir,
            dest_name=args.dest_name,
            dry_run=args.dry_run,
        )

    def do_run(self, command, **kwargs):
        if not os.path.isdir(self.dest_dir):
            raise RuntimeError(f"'{self.dest_dir}' is not a directory")

        if self.cfg.file:
            src = self.cfg.file
        else:
            self.ensure_output('bin')
            src = self.cfg.bin_file

        dest = Path(self.dest_dir) / (self.dest_name or Path(src).name)
        self.logger.info("Copying '%s' to '%s'", src, dest)
        if self.dry_run:
            return

        with open(src, 'rb') as fsrc, open(dest, 'wb') as fdst:
            copyfileobj(fsrc, fdst)
            fdst.flush()
            os.fsync(fdst.fileno())
        self.logger.info("Copied to '%s'", dest)
