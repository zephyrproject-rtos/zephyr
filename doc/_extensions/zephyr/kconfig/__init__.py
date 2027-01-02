"""
Kconfig Extension
#################

Copyright (c) 2022 Nordic Semiconductor ASA
SPDX-License-Identifier: Apache-2.0

Introduction
============

This extension adds a new domain (``kconfig``) for the Kconfig language. Unlike
many other domains, the Kconfig options are not rendered by Sphinx directly but
on the client side using a database built by the extension. A special directive
``.. kconfig:search::`` can be inserted on any page to render a search box that
allows to browse the database. References to Kconfig options can be created by
using the ``:kconfig:option:`` role. Kconfig options behave as regular domain
objects, so they can also be referenced by other projects using Intersphinx.

Options
=======

- kconfig_generate_db: Set to True if you want to generate the Kconfig database.
  This is only required if you want to use the ``.. kconfig:search::``
  directive, not if you just need support for Kconfig domain (e.g. when using
  Intersphinx in another project). Defaults to False.
- kconfig_ext_paths: A list of base paths where to search for external modules
  Kconfig files when they use ``kconfig-ext: True``. The extension will look for
  ${BASE_PATH}/modules/${MODULE_NAME}/Kconfig.
- kconfig_gh_link_base_url: The base URL for the GitHub links. This is used to
  generate links to the Kconfig files on GitHub.
- kconfig_zephyr_version: The Zephyr version. This is used to generate links to
  the Kconfig files on GitHub.
"""

import argparse
import json
import os
import re
import sys
from collections.abc import Iterable
from itertools import chain
from pathlib import Path
from tempfile import TemporaryDirectory
from typing import Any

from docutils import nodes
from dotenv import load_dotenv
from sphinx.addnodes import pending_xref
from sphinx.application import Sphinx
from sphinx.builders import Builder
from sphinx.domains import Domain, ObjType
from sphinx.environment import BuildEnvironment
from sphinx.errors import ExtensionError
from sphinx.roles import XRefRole
from sphinx.util.display import progress_message
from sphinx.util.docutils import SphinxDirective
from sphinx.util.nodes import make_refnode

__version__ = "0.1.0"


sys.path.insert(0, str(Path(__file__).parents[4] / "scripts"))
sys.path.insert(0, str(Path(__file__).parents[4] / "scripts/kconfig"))

import kconfiglib
import list_boards
import list_hardware
import zephyr_module

RESOURCES_DIR = Path(__file__).parent / "static"
ZEPHYR_BASE = Path(__file__).parents[4]


def kconfig_load(app: Sphinx) -> tuple[kconfiglib.Kconfig, kconfiglib.Kconfig, dict[str, str]]:
    """Load Kconfig"""
    with TemporaryDirectory() as td:
        modules = zephyr_module.parse_modules(ZEPHYR_BASE)

        # generate Kconfig.modules file
        kconfig_module_dirs = ""
        kconfig = ""
        sysbuild_kconfig = ""
        for module in modules:
            kconfig_module_dirs += zephyr_module.process_kconfig_module_dir(
                module.project, module.meta, False
            )
            kconfig += zephyr_module.process_kconfig(module.project, module.meta)
            sysbuild_kconfig += zephyr_module.process_sysbuildkconfig(module.project, module.meta)

        with open(Path(td) / "kconfig_module_dirs.env", "w") as f:
            f.write(kconfig_module_dirs)

        with open(Path(td) / "Kconfig.modules", "w") as f:
            f.write(kconfig)

        with open(Path(td) / "Kconfig.sysbuild.modules", "w") as f:
            f.write(sysbuild_kconfig)

        # generate dummy Kconfig.dts file
        kconfig = ""

        with open(Path(td) / "Kconfig.dts", "w") as f:
            f.write(kconfig)

        (Path(td) / 'soc').mkdir(exist_ok=True)
        root_args = argparse.Namespace(**{'soc_roots': [Path(ZEPHYR_BASE)]})
        v2_systems = list_hardware.find_v2_systems(root_args)

        soc_folders = {soc.folder[0] for soc in v2_systems.get_socs()}
        with open(Path(td) / "soc" / "Kconfig.defconfig", "w") as f:
            f.write('')

        with open(Path(td) / "soc" / "Kconfig.soc", "w") as f:
            for folder in soc_folders:
                f.write('source "' + (Path(folder) / 'Kconfig.soc').as_posix() + '"\n')

        with open(Path(td) / "soc" / "Kconfig", "w") as f:
            for folder in soc_folders:
                f.write('osource "' + (Path(folder) / 'Kconfig').as_posix() + '"\n')

        (Path(td) / 'arch').mkdir(exist_ok=True)
        root_args = argparse.Namespace(**{'arch_roots': [Path(ZEPHYR_BASE)], 'arch': None})
        v2_archs = list_hardware.find_v2_archs(root_args)
        kconfig = ""
        for arch in v2_archs['archs']:
            kconfig += 'source "' + (Path(arch['path']) / 'Kconfig').as_posix() + '"\n'
        with open(Path(td) / "arch" / "Kconfig", "w") as f:
            f.write(kconfig)

        (Path(td) / 'boards').mkdir(exist_ok=True)
        root_args = argparse.Namespace(
            **{
                'board_roots': [Path(ZEPHYR_BASE)],
                'soc_roots': [Path(ZEPHYR_BASE)],
                'board': None,
                'board_dir': [],
            }
        )
        v2_boards = list_boards.find_v2_boards(root_args).values()

        with open(Path(td) / "boards" / "Kconfig.boards", "w") as f:
            for board in v2_boards:
                board_str = 'BOARD_' + re.sub(r"[^a-zA-Z0-9_]", "_", board.name).upper()
                f.write('config  ' + board_str + '\n')
                f.write('\t bool\n')
                for qualifier in list_boards.board_v2_qualifiers(board):
                    board_str = 'BOARD_' + re.sub(r"[^a-zA-Z0-9_]", "_", qualifier).upper()
                    f.write('config  ' + board_str + '\n')
                    f.write('\t bool\n')
                f.write('source "' + (board.dir / ('Kconfig.' + board.name)).as_posix() + '"\n\n')

        # base environment
        os.environ["ZEPHYR_BASE"] = str(ZEPHYR_BASE)
        os.environ["srctree"] = str(ZEPHYR_BASE)  # noqa: SIM112
        os.environ["KCONFIG_DOC_MODE"] = "1"
        os.environ["KCONFIG_BINARY_DIR"] = td

        # include all archs and boards
        os.environ["ARCH_DIR"] = "arch"
        os.environ["ARCH"] = "[!v][!2]*"
        os.environ["HWM_SCHEME"] = "v2"

        os.environ["BOARD"] = "boards"
        os.environ["KCONFIG_BOARD_DIR"] = str(Path(td) / "boards")
        load_dotenv(str(Path(td) / "kconfig_module_dirs.env"))

        # Sysbuild runs first
        os.environ["CONFIG_"] = "SB_CONFIG_"
        sysbuild_output = kconfiglib.Kconfig(ZEPHYR_BASE / "share" / "sysbuild" / "Kconfig")

        # Normal Kconfig runs second
        os.environ["CONFIG_"] = "CONFIG_"

        # insert external Kconfigs to the environment
        module_paths = dict()
        for module in modules:
            name = module.meta["name"]
            name_var = module.meta["name-sanitized"].upper()
            module_paths[name] = module.project

            build_conf = module.meta.get("build")
            if not build_conf:
                continue

            # Module Kconfig file has already been specified
            if f"ZEPHYR_{name_var}_KCONFIG" in os.environ:
                continue

            if build_conf.get("kconfig"):
                kconfig = Path(module.project) / build_conf["kconfig"]
                os.environ[f"ZEPHYR_{name_var}_KCONFIG"] = str(kconfig)
            elif build_conf.get("kconfig-ext"):
                for path in app.config.kconfig_ext_paths:
                    # Assume that the kconfig file exists at this path.
                    # Technically the cmake variable can be constructed arbitrarily
                    # by "{ext_path}/modules/modules.cmake"
                    kconfig = Path(path) / "modules" / name / "Kconfig"
                    if kconfig.exists():
                        os.environ[f"ZEPHYR_{name_var}_KCONFIG"] = str(kconfig)

        return kconfiglib.Kconfig(ZEPHYR_BASE / "Kconfig"), sysbuild_output, module_paths


class KconfigSearchNode(nodes.Element):
    @staticmethod
    def html():
        return '<div id="__kconfig-search"></div>'


def kconfig_search_visit_html(self, node: nodes.Node) -> None:
    self.body.append(node.html())
    raise nodes.SkipNode


def kconfig_search_visit_latex(self, node: nodes.Node) -> None:
    self.body.append("Kconfig search is only available on HTML output")
    raise nodes.SkipNode


class KconfigSearch(SphinxDirective):
    """Kconfig search directive"""

    has_content = False

    def run(self):
        if not self.config.kconfig_generate_db:
            raise ExtensionError("Kconfig search directive can not be used without database")

        if "kconfig_search_inserted" in self.env.temp_data:
            raise ExtensionError("Kconfig search directive can only be used once")

        self.env.temp_data["kconfig_search_inserted"] = True

        # register all options to the domain at this point, so that they all
        # resolve to the page where the kconfig:search directive is inserted
        domain = self.env.get_domain("kconfig")
        unique = set({option["name"] for option in self.env.kconfig_db})
        for option in unique:
            domain.add_option(option)

        return [KconfigSearchNode()]


class _FindKconfigSearchDirectiveVisitor(nodes.NodeVisitor):
    def __init__(self, document):
        super().__init__(document)
        self._found = False

    def unknown_visit(self, node: nodes.Node) -> None:
        if self._found:
            return

        self._found = isinstance(node, KconfigSearchNode)

    @property
    def found_kconfig_search_directive(self) -> bool:
        return self._found


class KconfigRegexRole(XRefRole):
    """Role for creating links to Kconfig regex searches."""

    def process_link(
        self,
        env: BuildEnvironment,
        refnode: nodes.Element,
        has_explicit_title: bool,
        title: str,
        target: str,
    ) -> tuple[str, str]:
        # render as "normal" text when explicit title is provided, literal otherwise
        if has_explicit_title:
            self.innernodeclass = nodes.inline
        else:
            self.innernodeclass = nodes.literal
        return title, target


class KconfigDomain(Domain):
    """Kconfig domain"""

    name = "kconfig"
    label = "Kconfig"
    object_types = {"option": ObjType("option", "option")}
    roles = {"option": XRefRole(), "option-regex": KconfigRegexRole()}
    directives = {"search": KconfigSearch}
    initial_data: dict[str, Any] = {"options": set()}

    def get_objects(self) -> Iterable[tuple[str, str, str, str, str, int]]:
        yield from self.data["options"]

    def merge_domaindata(self, docnames: list[str], otherdata: dict) -> None:
        self.data["options"].update(otherdata["options"])

    def resolve_xref(
        self,
        env: BuildEnvironment,
        fromdocname: str,
        builder: Builder,
        typ: str,
        target: str,
        node: pending_xref,
        contnode: nodes.Element,
    ) -> nodes.Element | None:
        if typ == "option-regex":
            # Handle regex search links
            search_docname = self._find_search_docname(env)
            if search_docname:
                # Create a reference to the search page with the regex as a fragment
                ref_uri = builder.get_relative_uri(fromdocname, search_docname) + f"#!{target}"
                ref_node = nodes.reference('', '', refuri=ref_uri, internal=True)
                ref_node.append(contnode)
                return ref_node
            else:
                # Fallback to plain text if no search page is found
                return contnode
        else:
            # Handle regular option links
            match = [
                (docname, anchor)
                for name, _, _, docname, anchor, _ in self.get_objects()
                if name == target
            ]

            if match:
                todocname, anchor = match[0]

                return make_refnode(builder, fromdocname, todocname, anchor, contnode, anchor)
            else:
                return None

    def _find_search_docname(self, env: BuildEnvironment) -> str | None:
        """Find the document containing the kconfig search directive."""
        # Cache the result to avoid repeated searches
        if hasattr(env, '_kconfig_search_docname'):
            return env._kconfig_search_docname

        for docname in env.all_docs:
            try:
                doctree = env.get_doctree(docname)
                visitor = _FindKconfigSearchDirectiveVisitor(doctree)
                doctree.walk(visitor)
                if visitor.found_kconfig_search_directive:
                    env._kconfig_search_docname = docname
                    return docname
            except Exception:
                # Skip documents that can't be loaded
                continue

        # No search directive found
        env._kconfig_search_docname = None
        return None

    def add_option(self, option):
        """Register a new Kconfig option to the domain."""

        self.data["options"].add((option, option, "option", self.env.docname, option, 1))


def sc_fmt(sc):
    prefix = os.environ["CONFIG_"]

    if isinstance(sc, kconfiglib.Symbol):
        if sc.nodes:
            return f'<a href="#{prefix}{sc.name}">{prefix}{sc.name}</a>'
    elif isinstance(sc, kconfiglib.Choice):
        if not sc.name:
            return "&ltchoice&gt"
        return f'&ltchoice <a href="#{prefix}{sc.name}">{prefix}{sc.name}</a>&gt'

    return kconfiglib.standard_sc_expr_str(sc)


def kconfig_build_resources(app: Sphinx) -> None:
    """Build the Kconfig database and install HTML resources."""

    if not app.config.kconfig_generate_db:
        # nothing was parsed, so no Kconfig reference can be resolved in this build
        app.env.kconfig_all_names = None  # type: ignore
        return

    with progress_message("Building Kconfig database..."):
        kconfig, sysbuild_kconfig, module_paths = kconfig_load(app)
        db = list()

        # titles of the menus generated for the modules (see zephyr_module.kconfig_snippet())
        module_menus = {
            f"{name} ({Path(path).as_posix()})": name for name, path in module_paths.items()
        }

        for kconfig_obj in [kconfig, sysbuild_kconfig]:
            os.environ["CONFIG_"] = kconfig_obj.config_prefix
            tree = "sysbuild" if kconfig_obj is sysbuild_kconfig else "application"
            for sc in sorted(
                chain(kconfig_obj.unique_defined_syms, kconfig_obj.unique_choices),
                key=lambda sc: sc.name if sc.name else "",
            ):
                # skip nameless symbols
                if not sc.name:
                    continue

                # store alternative defaults (from defconfig files)
                alt_defaults = list()
                for node in sc.nodes:
                    if "defconfig" not in str(node.filename):
                        continue

                    for value, cond in node.orig_defaults:
                        fmt = kconfiglib.expr_str(value, sc_fmt)
                        if cond is not sc.kconfig.y:
                            fmt += f" if {kconfiglib.expr_str(cond, sc_fmt)}"
                        alt_defaults.append([fmt, node.filename])

                # build list of symbols that select/imply the current one
                # note: all reverse dependencies are ORed together, and conditionals
                # (e.g. select/imply A if B) turns into A && B. So we first split
                # by OR to include all entries, and we split each one by AND to just
                # take the first entry.
                selected_by = list()
                if isinstance(sc, kconfiglib.Symbol) and sc.rev_dep != sc.kconfig.n:
                    for select in kconfiglib.split_expr(sc.rev_dep, kconfiglib.OR):
                        sym = kconfiglib.split_expr(select, kconfiglib.AND)[0]
                        selected_by.append(f"{kconfig_obj.config_prefix}{sym.name}")

                implied_by = list()
                if isinstance(sc, kconfiglib.Symbol) and sc.weak_rev_dep != sc.kconfig.n:
                    for select in kconfiglib.split_expr(sc.weak_rev_dep, kconfiglib.OR):
                        sym = kconfiglib.split_expr(select, kconfiglib.AND)[0]
                        implied_by.append(f"{kconfig_obj.config_prefix}{sym.name}")

                # only process nodes with prompt or help
                nodes = [node for node in sc.nodes if node.prompt or node.help]

                inserted_paths = list()
                for node in nodes:
                    # avoid duplicate symbols by forcing unique paths. this can
                    # happen due to dependencies on 0, a trick used by some modules
                    path = f"{node.filename}:{node.linenr}"
                    if path in inserted_paths:
                        continue
                    inserted_paths.append(path)

                    dependencies = None
                    if node.dep is not sc.kconfig.y:
                        dependencies = kconfiglib.expr_str(node.dep, sc_fmt)

                    defaults = list()
                    for value, cond in node.orig_defaults:
                        fmt = kconfiglib.expr_str(value, sc_fmt)
                        if cond is not sc.kconfig.y:
                            fmt += f" if {kconfiglib.expr_str(cond, sc_fmt)}"
                        defaults.append(fmt)

                    selects = list()
                    for value, cond in node.orig_selects:
                        fmt = kconfiglib.expr_str(value, sc_fmt)
                        if cond is not sc.kconfig.y:
                            fmt += f" if {kconfiglib.expr_str(cond, sc_fmt)}"
                        selects.append(fmt)

                    implies = list()
                    for value, cond in node.orig_implies:
                        fmt = kconfiglib.expr_str(value, sc_fmt)
                        if cond is not sc.kconfig.y:
                            fmt += f" if {kconfiglib.expr_str(cond, sc_fmt)}"
                        implies.append(fmt)

                    ranges = list()
                    for min, max, cond in node.orig_ranges:
                        fmt = (
                            f"[{kconfiglib.expr_str(min, sc_fmt)}, "
                            f"{kconfiglib.expr_str(max, sc_fmt)}]"
                        )
                        if cond is not sc.kconfig.y:
                            fmt += f" if {kconfiglib.expr_str(cond, sc_fmt)}"
                        ranges.append(fmt)

                    choices = list()
                    if isinstance(sc, kconfiglib.Choice):
                        for sym in sc.syms:
                            choices.append(kconfiglib.expr_str(sym, sc_fmt))

                    menupath = ""
                    module = None
                    iternode = node
                    while iternode.parent is not iternode.kconfig.top_node:
                        iternode = iternode.parent
                        if iternode.prompt:
                            title = iternode.prompt[0]
                        else:
                            title = kconfiglib.standard_sc_expr_str(iternode.item)
                        if iternode.item == kconfiglib.MENU and title in module_menus:
                            module = title = module_menus[title]
                        menupath = f" > {title}" + menupath

                    menupath = "(Top)" + menupath

                    filename = os.path.normpath(node.filename)
                    for name, path in module_paths.items():
                        path += "/"
                        if filename.startswith(path):
                            filename = filename.replace(path, f"<module:{name}>/")
                            module = name
                            break
                    else:
                        if Path(filename).is_relative_to(ZEPHYR_BASE):
                            filename = os.path.relpath(filename, ZEPHYR_BASE)

                        # integration code of a module, in modules/<name>/
                        parts = Path(filename).parts
                        if parts[0] == "modules" and parts[1] in module_paths:
                            module = parts[1]

                    db.append(
                        {
                            "name": f"{kconfig_obj.config_prefix}{sc.name}",
                            "prompt": node.prompt[0] if node.prompt else None,
                            "type": kconfiglib.TYPE_TO_STR[sc.type],
                            "help": node.help,
                            "dependencies": dependencies,
                            "defaults": defaults,
                            "alt_defaults": alt_defaults,
                            "selects": selects,
                            "selected_by": selected_by,
                            "implies": implies,
                            "implied_by": implied_by,
                            "ranges": ranges,
                            "choices": choices,
                            "filename": filename,
                            "linenr": node.linenr,
                            "menupath": menupath,
                            "module": module,
                            "tree": tree,
                        }
                    )

        app.env.kconfig_db = db  # type: ignore

        # the database above only holds documented symbols; keep every name too, so that a
        # reference to an undocumented option can be told apart from one to a nonexistent option
        app.env.kconfig_all_names = {  # type: ignore
            f"{kconfig_obj.config_prefix}{sc.name}"
            for kconfig_obj in (kconfig, sysbuild_kconfig)
            for sc in chain(kconfig_obj.unique_defined_syms, kconfig_obj.unique_choices)
            if sc.name
        }

        outdir = Path(app.outdir) / "kconfig"
        outdir.mkdir(exist_ok=True)

        kconfig_db_file = outdir / "kconfig.json"

        kconfig_db = {
            "gh_base_url": app.config.kconfig_gh_link_base_url,
            "zephyr_version": app.config.kconfig_zephyr_version,
            "symbols": db,
        }

        with open(kconfig_db_file, "w") as f:
            json.dump(kconfig_db, f)

    app.config.html_extra_path.append(kconfig_db_file.as_posix())
    app.config.html_static_path.append(RESOURCES_DIR.as_posix())


def kconfig_install(
    app: Sphinx,
    pagename: str,
    templatename: str,
    context: dict,
    doctree: nodes.Node | None,
) -> None:
    """Install the Kconfig library files on pages that require it."""
    if not app.config.kconfig_generate_db or app.builder.format != "html" or not doctree:
        return

    visitor = _FindKconfigSearchDirectiveVisitor(doctree)
    doctree.walk(visitor)
    if visitor.found_kconfig_search_directive:
        app.add_css_file("kconfig.css")
        app.add_js_file("kconfig.mjs", type="module")


def setup(app: Sphinx):
    app.add_config_value("kconfig_generate_db", False, "env")
    app.add_config_value("kconfig_ext_paths", [], "env")
    app.add_config_value("kconfig_gh_link_base_url", "", "")
    app.add_config_value("kconfig_zephyr_version", "", "")

    app.add_node(
        KconfigSearchNode,
        html=(kconfig_search_visit_html, None),
        latex=(kconfig_search_visit_latex, None),
    )

    app.add_domain(KconfigDomain)

    app.connect("builder-inited", kconfig_build_resources)
    app.connect("html-page-context", kconfig_install)

    return {
        "version": __version__,
        "parallel_read_safe": True,
        "parallel_write_safe": True,
    }
