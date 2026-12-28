# Copyright (c) 2019 Nordic Semiconductor ASA
#
# SPDX-License-Identifier: Apache-2.0

import argparse
import os
import re
import sys
import textwrap
from pathlib import Path

from west.commands import WestCommand

from zephyr_ext_common import ZEPHYR_BASE

sys.path.append(os.fspath(Path(__file__).parent.parent))
import list_boards
import zephyr_module


def get_board_roots(manifest):
    """Return the board, SoC and architecture roots for this workspace."""
    roots = {key: [ZEPHYR_BASE] for key in ('arch_root', 'board_root', 'soc_root')}
    for module in zephyr_module.parse_modules(ZEPHYR_BASE, manifest):
        settings = module.meta.get('build', {}).get('settings', {})
        for key, paths in roots.items():
            if (root := settings.get(key)) is not None:
                paths.append(Path(module.project) / root)
    return roots


class Boards(WestCommand):

    def __init__(self):
        super().__init__(
            'boards',
            '',
            description='Display information about boards',
            accepts_unknown_args=False)

    def do_add_parser(self, parser_adder):
        default_fmt = '{name}'
        parser = parser_adder.add_parser(
            self.name,
            formatter_class=argparse.RawDescriptionHelpFormatter,
            description=self.description,
            epilog=textwrap.dedent(f'''\
            FORMAT STRINGS
            --------------

            Boards are listed using a Python 3 format string. Arguments
            to the format string are accessed by name.

            The default format string is:

            "{default_fmt}"

            The following arguments are available:

            - name: board name
            - full_name: board full name (typically, its commercial name)
            - revision_default: board default revision
            - revisions: list of board revisions
            - qualifiers: board qualifiers (will be empty for legacy boards)
            - dir: directory that contains the board definition
            - vendor: board vendor
            '''))

        # Remember to update west-completion.bash if you add or remove
        # flags
        parser.add_argument('-f', '--format', default=default_fmt,
                            help='''Format string to use to list each board;
                                    see FORMAT STRINGS below.''')
        parser.add_argument('-n', '--name', dest='name_re',
                            help='''a regular expression; only boards whose
                            names match NAME_RE will be listed''')
        parser.add_argument('-a', '--all-targets', action='store_true',
                            help='''Output all valid combinations of {name},
                            {revisions}, and {qualifiers} that can be used as a board
                            target''')
        list_boards.add_args(parser)

        return parser

    def do_run(self, args, _):
        if args.name_re is not None:
            name_re = re.compile(args.name_re)
        else:
            name_re = None

        module_settings = get_board_roots(self.manifest)
        args.arch_roots += module_settings['arch_root']
        args.board_roots += module_settings['board_root']
        args.soc_roots += module_settings['soc_root']

        all_targets: list[str] = []
        for board in list_boards.find_v2_boards(args).values():
            if name_re is not None and not name_re.search(board.name):
                continue

            if args.all_targets:
                all_targets += [f"{board.name}/{qualifier}"
                                for qualifier in list_boards.board_v2_qualifiers(board)]
                if board.revisions:
                    all_targets += [f"{board.name}@{revision.name}/{qualifier}"
                                    for qualifier in list_boards.board_v2_qualifiers(board)
                                    for revision in board.revisions]
            else:
                if board.revisions:
                    revisions_list = ','.join([rev.name for rev in board.revisions])
                else:
                    revisions_list = 'None'

                self.inf(
                    args.format.format(
                        name=board.name,
                        full_name=board.full_name,
                        revision_default=board.revision_default,
                        revisions=revisions_list,
                        dir=board.dir,
                        hwm=board.hwm,
                        vendor=board.vendor,
                        qualifiers=list_boards.board_v2_qualifiers_csv(board),
                    )
                )

        if args.all_targets:
            self.inf(os.linesep.join(all_targets))
