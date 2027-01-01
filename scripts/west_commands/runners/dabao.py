# Copyright (c) 2026 Baochip contributors
#
# SPDX-License-Identifier: Apache-2.0

'''Runner for the boot1 serial flasher of the Baochip Dabao.'''

from pathlib import Path

from runners.core import RunnerCaps, ZephyrBinaryRunner


class DabaoBinaryRunner(ZephyrBinaryRunner):
    '''Runner front-end for dabao-serial-flash of the Dabao SDK tools.'''

    def __init__(self, cfg, port, dtr_port=None, flash_tool='dabao-serial-flash'):
        super().__init__(cfg)
        self.port = port
        self.dtr_port = dtr_port
        self.flash_tool = flash_tool

    @classmethod
    def name(cls):
        return 'dabao'

    @classmethod
    def capabilities(cls):
        return RunnerCaps(commands={'flash'}, file=True)

    @classmethod
    def do_add_parser(cls, parser):
        parser.add_argument(
            '--port',
            default='/dev/ttyACM0',
            help='USB serial port of boot1, default is /dev/ttyACM0',
        )
        parser.add_argument(
            '--dtr-port',
            help='''port of a serial adapter whose DTR output is wired to
                            the RUN pin, to reset the board into boot1 first''',
        )
        parser.add_argument(
            '--flash-tool',
            default='dabao-serial-flash',
            help='path to the flasher, default is dabao-serial-flash',
        )

    @classmethod
    def do_create(cls, cfg, args):
        return DabaoBinaryRunner(cfg, args.port, dtr_port=args.dtr_port, flash_tool=args.flash_tool)

    def signed_uf2(self):
        '''The image that boot1 accepts: the signed UF2 file next to the binary.'''
        if self.cfg.file is not None:
            return Path(self.cfg.file)
        if self.cfg.bin_file is None:
            raise ValueError('Cannot flash; no binary to find the signed UF2 file by')
        return Path(self.cfg.bin_file).with_suffix('.signed.uf2')

    def do_run(self, command, **kwargs):
        self.require(self.flash_tool)

        uf2 = self.signed_uf2()
        if not uf2.is_file():
            raise ValueError(
                f'Cannot flash; no signed UF2 file ({uf2}). The build signs the image '
                'when dabao-sign-and-uf2 of the Dabao SDK tools is installed.'
            )

        cmd = [self.flash_tool]
        if self.dtr_port is not None:
            cmd.extend(['--icsp', self.dtr_port])
        cmd.extend([self.port, str(uf2)])

        self.check_call(cmd)
