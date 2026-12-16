"""
Zephyr Extension
################

Copyright (c) 2023-2025 The Linux Foundation
SPDX-License-Identifier: Apache-2.0

This extension adds a new ``zephyr`` domain for handling the documentation of various entities
specific to the Zephyr RTOS project (ex. code samples).

Directives
----------

- ``zephyr:code-sample::`` - Defines a code sample.
- ``zephyr:code-sample-category::`` - Defines a category for grouping code samples.
- ``zephyr:code-sample-listing::`` - Shows a listing of code samples found in a given category.
- ``zephyr:board-catalog::`` - Shows a listing of boards supported by Zephyr.
- ``zephyr:board::`` - Flags a document as being the documentation page for a board.
- ``zephyr:board-supported-hw::`` - Shows a table of supported hardware features for all the targets
  of the board documented in the current page.
- ``zephyr:board-supported-runners::`` - Shows a table of supported runners for the board documented
  in the current page.
- ``zephyr:subsys::`` - Flags a document as being the documentation page for a subsystem.
- ``zephyr:driver::`` - Flags a document as being the documentation page for a device driver.
- ``zephyr:interface-ops::`` - Shows the operations of a device driver class and whether each is
  mandatory.
- ``zephyr:kconfig-options::`` - Lists Kconfig options, each with an optional explanation.

Roles
-----

- ``:zephyr:code-sample:`` - References a code sample.
- ``:zephyr:code-sample-category:`` - References a code sample category.
- ``:zephyr:board:`` - References a board.
- ``:zephyr:board-catalog:`` - References the board catalog page, optionally with filter parameters.
- ``:zephyr:board-count:`` - Shows the number of boards found in the tree.
- ``:zephyr:subsys:`` - References a subsystem.
- ``:zephyr:driver:`` - References the documentation page of a device driver by compatible.

"""

import json
import os
import re
import sys
from collections.abc import Iterable, Iterator
from functools import cache
from os import path
from pathlib import Path
from typing import Any
from urllib.parse import quote, urlencode

from anytree import ChildResolverError, Node, PreOrderIter, Resolver, search
from docutils import nodes
from docutils.parsers.rst import directives, roles
from docutils.statemachine import StringList
from sphinx import addnodes
from sphinx.application import Sphinx
from sphinx.domains import Domain, ObjType
from sphinx.environment import BuildEnvironment
from sphinx.roles import XRefRole
from sphinx.transforms import SphinxTransform
from sphinx.transforms.post_transforms import SphinxPostTransform
from sphinx.util import logging
from sphinx.util.docutils import SphinxDirective, SphinxRole, switch_source_input
from sphinx.util.nodes import NodeMatcher, make_refnode
from sphinx.util.parsing import nested_parse_to_nodes
from sphinx.util.template import SphinxRenderer

from zephyr.doxybridge import DoxygenGroupDirective
from zephyr.gh_utils import get_page_prefix, gh_link_get_url

__version__ = "0.2.0"


sys.path.insert(0, str(Path(__file__).parents[4] / "scripts/dts/python-devicetree/src"))
sys.path.insert(0, str(Path(__file__).parents[4] / "scripts/west_commands"))
sys.path.insert(0, str(Path(__file__).parents[3] / "_scripts"))
sys.path.insert(0, str(Path(__file__).parents[4] / "scripts/ci"))

import dts_binding_types
import gen_catalogs
from gen_boards_catalog import get_catalog
from get_maintainer import Maintainers

ZEPHYR_BASE = Path(__file__).parents[4]
TEMPLATES_DIR = Path(__file__).parent / "templates"
RESOURCES_DIR = Path(__file__).parent / "static"


@cache
def _maintainers() -> Maintainers:
    return Maintainers(filename=ZEPHYR_BASE / "MAINTAINERS.yml")


def _maintainer_areas(rel_path: Path) -> list[dict[str, Any]]:
    """Return the non-meta MAINTAINERS.yml areas covering a path relative to ZEPHYR_BASE."""

    # path2areas() only matches paths when the current directory is inside the tree
    original_cwd = os.getcwd()
    try:
        os.chdir(ZEPHYR_BASE)
        areas = _maintainers().path2areas(rel_path)
    finally:
        os.chdir(original_cwd)

    return [
        {
            "name": area.name,
            "status": area.status,
            "maintainers": area.maintainers,
            "labels": area.labels,
        }
        for area in areas
        if not area.meta
    ]


@cache
def _api_groups() -> dict[str, dict[str, str]]:
    """The ``@version`` and ``@since`` tags of the Doxygen groups of the public headers."""
    groups = {}
    for header in sorted((ZEPHYR_BASE / "include").rglob("*.h")):
        text = header.read_text(errors="replace")
        for m in re.finditer(r"@defgroup\s+(\w+)(.*?)\*/", text, re.S):
            groups[m.group(1)] = dict(re.findall(r"@(version|since)\s+(\S+)", m.group(2)))
    return groups


def _xref(refdomain: str, reftype: str, target: str) -> addnodes.pending_xref:
    xref = addnodes.pending_xref(
        "",
        refdomain=refdomain,
        reftype=reftype,
        reftarget=target,
        refexplicit=True,
        refwarn=True,
    )
    # long names such as Kconfig options wrap after an underscore, not in the middle of a word
    literal = nodes.literal()
    *parts, last = target.split("_")
    for part in parts:
        literal += [nodes.Text(f"{part}_"), nodes.raw("", "<wbr>", format="html")]
    literal += nodes.Text(last)
    xref += literal
    return xref


def _kconfig_regex_xref(options: list[str], content: nodes.Node) -> addnodes.pending_xref:
    """A link to the Kconfig options whose names start with one of `options`."""
    # the Kconfig search page lists every option matching a regex given after "#!"
    regex = f"^({'|'.join(options)})" if len(options) > 1 else f"^{options[0]}"
    xref = addnodes.pending_xref(
        "", refdomain="kconfig", reftype="option-regex", reftarget=regex, refexplicit=True
    )
    xref += content
    return xref


def _joined(items: Iterable[nodes.Node], separator: str = ", ") -> list[nodes.Node]:
    joined = []
    for item in items:
        if joined:
            joined.append(nodes.Text(separator))
        joined.append(item)
    return joined


def _card(title: str, fields: list[tuple[str, list[nodes.Node]]]) -> nodes.sidebar:
    """A card in the margin listing facts, styled like the overview card of board pages."""
    card = nodes.sidebar(classes=["zephyr-overview"])
    card += nodes.title(text=title)
    field_list = nodes.field_list()
    for name, value in fields:
        body = nodes.field_body("", nodes.paragraph("", "", *value))
        field_list += nodes.field("", nodes.field_name(text=name), body)
    card += field_list
    return card


def _area_fields(app: Sphinx, areas: list[dict[str, Any]]) -> list[tuple[str, list[nodes.Node]]]:
    """The maintainers and open issues of MAINTAINERS.yml areas, and their status unless it is
    "maintained"."""
    fields = []

    statuses = dict.fromkeys(
        area["status"].capitalize() for area in areas if area["status"] not in (None, "maintained")
    )
    if statuses:
        fields.append(("Status", [nodes.Text(", ".join(statuses))]))

    people = dict.fromkeys(person for area in areas for person in area["maintainers"])
    if people:
        links = (nodes.reference("", f"@{p}", refuri=f"https://github.com/{p}") for p in people)
        fields.append(("Maintainers", _joined(links)))

    labels = dict.fromkeys(area["labels"][0] for area in areas if area["labels"])
    if labels:
        links = (
            nodes.reference(
                "",
                label,
                refuri=f"{app.config.gh_link_base_url}/issues?q="
                + quote(f'is:issue is:open label:"{label}"'),
            )
            for label in labels
        )
        fields.append(("Issues", _joined(links)))

    return fields


def _api_stability(version: str) -> str:
    """The API lifecycle stage of a Doxygen group ``@version`` (doc/develop/api/overview.rst)."""
    major, minor = (int(n) for n in version.split(".")[:2])
    if major >= 1:
        return "stable"
    return "experimental" if minor <= 1 else "unstable"


def _implementer_page(env: BuildEnvironment) -> str | None:
    """The ``implementing`` page next to the ``index`` page being read, if any."""
    directory, _, name = env.docname.rpartition("/")
    page = f"{directory}/implementing"
    return page if name == "index" and page in env.found_docs else None


def _placed_under_subsystem(docname: str) -> bool:
    """Whether a subsystem page places the document in its toctree."""
    return docname.endswith("/implementing") or docname.startswith("drivers/")


def _hidden_toctree(env: BuildEnvironment, pages: list[str]) -> nodes.compound:
    toctree = addnodes.toctree(
        parent=env.docname,
        entries=[(None, page) for page in pages],
        includefiles=pages,
        maxdepth=1,
        hidden=True,
        glob=False,
        caption=None,
        titlesonly=False,
        numbered=0,
        includehidden=False,
    )
    return nodes.compound("", toctree, classes=["toctree-wrapper"])


def _replace_with_section(node: nodes.Element, section: nodes.section) -> None:
    """Replace a directive node by a section holding every sibling node that follows it."""
    parent = node.parent
    siblings = parent.children[parent.index(node) + 1 :]
    section.extend(siblings)
    node.replace_self(section)
    for sibling in siblings:
        parent.remove(sibling)

    if node["description"]:
        meta_description = nodes.meta()
        meta_description["name"] = "description"
        meta_description["content"] = node["description"]
        node.document += meta_description


def _source_link(
    app: Sphinx, source: str, text: str | None = None, line: int | None = None
) -> nodes.reference:
    """A link to a file on GitHub."""
    url = f"{app.config.gh_link_base_url}/blob/{app.config.gh_link_version}/{source}"
    if line:
        url += f"#L{line}"
    return nodes.reference("", text or source, refuri=url)


DRIVER_DIRECTIVE_RE = re.compile(r"^\.\.\s+zephyr:driver::[ \t]+(.+)$", re.M)


def _driver_pages(env: BuildEnvironment, api_class: str) -> dict[str, list[str]]:
    """The compatibles of each driver page whose compatibles are handled by a driver of a class.

    The pages are found by reading the sources of the documents under ``drivers/``, so that a
    subsystem page can place them in its toctree before they are read.
    """
    pages = {}
    for docname in sorted(env.found_docs):
        if not docname.startswith("drivers/"):
            continue
        m = DRIVER_DIRECTIVE_RE.search(Path(env.doc2path(docname)).read_text(errors="replace"))
        compatibles = m.group(1).split() if m else []
        if any(
            impl.api_class == api_class
            for compatible in compatibles
            for impl in gen_catalogs.drivers_by_compatible(compatible)
        ):
            pages[docname] = compatibles
    return pages


def _drivers_section(
    env: BuildEnvironment, subsys_id: str, pages: dict[str, list[str]]
) -> nodes.section:
    """A section listing the driver pages of a subsystem, placing them under it in the toctree."""
    section = nodes.section(ids=[f"{subsys_id}-drivers"])
    section += nodes.title(text="Drivers")
    rows = []
    for compatibles in pages.values():
        name = addnodes.pending_xref(
            "", refdomain="zephyr", reftype="driver", reftarget=compatibles[0], refwarn=True
        )
        name += nodes.inline(text=compatibles[0])
        rows.append(
            [
                [name],
                _joined(_xref("std", "dtcompatible", c) for c in compatibles),
                [DriverDescriptionNode(compatible=compatibles[0])],
            ]
        )
    section += _table(["Driver", "Compatible", "Description"], rows)
    section += _hidden_toctree(env, list(pages))
    return section


def _table(headers: list[str], rows: list[list[nodes.Node | str]]) -> nodes.table:
    """A table whose cells are strings or lists of inline nodes."""
    table = nodes.table(classes=["colwidths-auto"])
    tgroup = nodes.tgroup(cols=len(headers))
    table += tgroup
    tgroup.extend(nodes.colspec() for _ in headers)
    tgroup += nodes.thead(
        "", nodes.row("", *(nodes.entry("", nodes.paragraph(text=h)) for h in headers))
    )
    tbody = nodes.tbody()
    for cells in rows:
        row = nodes.row()
        for cell in cells:
            para = (
                nodes.paragraph(text=cell)
                if isinstance(cell, str)
                else nodes.paragraph("", "", *cell)
            )
            row += nodes.entry("", para)
        tbody += row
    tgroup += tbody
    return table


# Load and parse binding types from text file
def _build_docutils_node_from_chunks(chunks) -> nodes.inline:
    result = nodes.inline()
    for chunk in chunks:
        if chunk["type"] == "text":
            result += nodes.Text(chunk["content"])
        elif chunk["type"] == "acronym":
            result += nodes.abbreviation(
                chunk["abbr"], chunk["abbr"], explanation=chunk["explanation"]
            )
    return result


BINDING_TYPE_TO_DOCUTILS_NODE = {
    k: _build_docutils_node_from_chunks(v)
    for k, v in dts_binding_types.load_binding_types().items()
}

logger = logging.getLogger(__name__)


def _format_board_memory_bytes(size):
    """Human-readable binary size for Devicetree memory (bytes from reg), or a placeholder."""
    if size is None:
        return "N/A"
    for unit_bytes, suffix in (
        (1024**3, "GiB"),
        (1024**2, "MiB"),
        (1024, "KiB"),
    ):
        if size >= unit_bytes and size % unit_bytes == 0:
            return f"{size // unit_bytes} {suffix}"
    return f"{size} B"


def _board_target_memory_block(
    board_id: str, target: str, ram_sz: int | None, flash_sz: int | None
) -> nodes.container:
    """One-sentence summary of on-device RAM and flash for one board build target."""

    ram = _format_board_memory_bytes(ram_sz)
    flash = _format_board_memory_bytes(flash_sz)
    para = nodes.paragraph()
    para += nodes.Text(f"On-target memory for this board target: {ram} of RAM, {flash} of Flash.")
    block = nodes.container(ids=[f"{board_id}-{target}-hw-features-memory"])
    block += para
    return block


def _board_catalog_xref(params: dict[str, str], *children: nodes.Node) -> addnodes.pending_xref:
    """Cross-reference to the board catalog with URL hash filters (see board-catalog.js)."""
    xref = addnodes.pending_xref(
        "",
        refdomain="zephyr",
        reftype="board-catalog",
        reftarget=f"#{urlencode(params)}",
        refexplicit=True,
        refwarn=False,
    )
    for child in children:
        xref += child
    return xref


class CodeSampleNode(nodes.Element):
    pass


class RelatedCodeSamplesNode(nodes.Element):
    pass


class CodeSampleCategoryNode(nodes.Element):
    pass


class CodeSampleListingNode(nodes.Element):
    pass


class BoardNode(nodes.Element):
    pass


class SubsystemNode(nodes.Element):
    pass


class SubsystemImplementerLinkNode(nodes.Element):
    pass


class DriverNode(nodes.Element):
    pass


class DriverDescriptionNode(nodes.Element):
    pass


class ConvertCodeSampleNode(SphinxTransform):
    default_priority = 100

    def apply(self):
        matcher = NodeMatcher(CodeSampleNode)
        for node in self.document.traverse(matcher):
            self.convert_node(node)

    def convert_node(self, node):
        """
        Transforms a `CodeSampleNode` into a `nodes.section` named after the code sample name.

        Moves all sibling nodes that are after the `CodeSampleNode` in the document under this new
        section.

        Adds a "See Also" section at the end with links to all relevant APIs as per the samples's
        `relevant-api` attribute.
        """
        parent = node.parent
        siblings_to_move = []
        if parent is not None:
            index = parent.index(node)
            siblings_to_move = parent.children[index + 1 :]

            # Create a new section
            new_section = nodes.section(ids=[node["id"]])
            new_section += nodes.title(text=node["name"])

            gh_link = gh_link_get_url(self.app, self.env.docname)
            gh_link_button = nodes.raw(
                "",
                f"""
                <a href="{gh_link}/.." class="btn btn-info fa fa-github"
                    target="_blank" style="text-align: center;">
                    Browse source code on GitHub
                </a>
                """,
                format="html",
            )
            new_section += nodes.paragraph("", "", gh_link_button)

            # Move the sibling nodes under the new section
            new_section.extend(siblings_to_move)

            # Replace the custom node with the new section
            node.replace_self(new_section)

            # Remove the moved siblings from their original parent
            for sibling in siblings_to_move:
                parent.remove(sibling)

            # Add a "See Also" section at the end with links to relevant APIs
            if node["relevant-api"]:
                see_also_section = nodes.section(ids=["see-also"])
                see_also_section += nodes.title(text="See also")

                for api in node["relevant-api"]:
                    desc_node = addnodes.desc()
                    desc_node["domain"] = "c"
                    desc_node["objtype"] = "group"

                    title_signode = addnodes.desc_signature()
                    api_xref = addnodes.pending_xref(
                        "",
                        refdomain="c",
                        reftype="group",
                        reftarget=api,
                        refwarn=True,
                    )
                    api_xref += nodes.Text(api)
                    title_signode += api_xref
                    desc_node += title_signode
                    see_also_section += desc_node

                new_section += see_also_section

            # Set sample description as the meta description of the document for improved SEO
            meta_description = nodes.meta()
            meta_description["name"] = "description"
            meta_description["content"] = node.children[0].astext()
            node.document += meta_description

            # Similarly, add a node with JSON-LD markup (only renders in HTML output) describing
            # the code sample.
            json_ld = nodes.raw(
                "",
                f"""<script type="application/ld+json">
                {
                    json.dumps(
                        {
                            "@context": "http://schema.org",
                            "@type": "SoftwareSourceCode",
                            "name": node['name'],
                            "description": node.children[0].astext(),
                            "codeSampleType": "full",
                            "codeRepository": gh_link_get_url(self.app, self.env.docname),
                        }
                    )
                }
                </script>""",
                format="html",
            )
            node.document += json_ld


class ConvertCodeSampleCategoryNode(SphinxTransform):
    default_priority = 100

    def apply(self):
        matcher = NodeMatcher(CodeSampleCategoryNode)
        for node in self.document.traverse(matcher):
            self.convert_node(node)

    def convert_node(self, node):
        # move all the siblings of the category node underneath the section it contains
        parent = node.parent
        siblings_to_move = []
        if parent is not None:
            index = parent.index(node)
            siblings_to_move = parent.children[index + 1 :]

            node.children[0].extend(siblings_to_move)
            for sibling in siblings_to_move:
                parent.remove(sibling)

        # note document as needing toc patching
        self.document["needs_toc_patch"] = True

        # finally, replace the category node with the section it contains
        node.replace_self(node.children[0])


class ConvertBoardNode(SphinxTransform):
    default_priority = 100

    def apply(self):
        matcher = NodeMatcher(BoardNode)
        for node in self.document.traverse(matcher):
            self.convert_node(node)

    @staticmethod
    def _comma_catalog_xrefs(param_key: str, values: Iterable[str]) -> list[nodes.Node]:
        parts: list[nodes.Node] = []
        for i, value in enumerate(values):
            if i:
                parts.append(nodes.Text(", "))
            parts.append(_board_catalog_xref({param_key: value}, nodes.Text(value)))
        return parts

    def convert_node(self, node):
        parent = node.parent
        siblings_to_move = []
        if parent is not None:
            index = parent.index(node)
            siblings_to_move = parent.children[index + 1 :]

            new_section = nodes.section(ids=[node["id"]])
            new_section += nodes.title(text=node["full_name"])

            # create a sidebar with all the board details
            sidebar = nodes.sidebar(classes=["board-overview"])
            new_section += sidebar
            sidebar += nodes.title(text="Board Overview")

            if node["image"] is not None:
                figure = nodes.figure()
                # set a scale of 100% to indicate we want a link to the full-size image
                figure += nodes.image(uri=f"/{node['image']}", scale=100)
                figure += nodes.caption(text=node["full_name"])
                sidebar += figure

            field_list = nodes.field_list()
            sidebar += field_list

            status_para = nodes.paragraph()
            if node.get("maintained", False):
                status_para += nodes.abbreviation(
                    "Maintained",
                    "Maintained",
                    explanation="At least one active maintainer is looking after this board",
                )
            else:
                status_para += nodes.abbreviation(
                    "Not actively maintained",
                    "Not actively maintained",
                    explanation="No active maintainer on file, but contributions are welcome",
                )

            vendor_value = nodes.paragraph(
                "",
                "",
                _board_catalog_xref({"vendor": node["vendor_id"]}, nodes.Text(node["vendor"])),
            )

            arch_para = nodes.paragraph("", "", *self._comma_catalog_xrefs("arch", node["archs"]))
            soc_para = nodes.paragraph("", "", *self._comma_catalog_xrefs("soc", node["socs"]))

            details = [
                ("Name", nodes.literal(text=node["id"])),
                ("Vendor", vendor_value),
                ("Status", status_para),
                ("Architecture", arch_para),
                ("SoC", soc_para),
            ]

            for property_name, value in details:
                field = nodes.field()
                field_name = nodes.field_name(text=property_name)
                field_body = nodes.field_body()
                if isinstance(value, nodes.Node):
                    field_body += value
                else:
                    field_body += nodes.paragraph(text=value)
                field += field_name
                field += field_body
                field_list += field

            gh_link = gh_link_get_url(self.app, self.env.docname)
            gh_link_button = nodes.raw(
                "",
                f"""
                <div id="board-github-link">
                    <a href="{gh_link}/../.." class="btn btn-info fa fa-github"
                        target="_blank">
                        Browse board sources
                    </a>
                </div>
                """,
                format="html",
            )
            sidebar += gh_link_button

            # Move the sibling nodes under the new section
            new_section.extend(siblings_to_move)

            # Replace the custom node with the new section
            node.replace_self(new_section)

            # Remove the moved siblings from their original parent
            for sibling in siblings_to_move:
                parent.remove(sibling)


class ConvertSubsystemNode(SphinxTransform):
    default_priority = 100

    def apply(self):
        for node in list(self.document.findall(SubsystemNode)):
            if node.parent is not None:
                self.convert_node(node)

    def convert_node(self, node):
        """
        Transforms a `SubsystemNode` into a `nodes.section` named after the subsystem, starting with
        a link to the implementer page and a card of facts found in the tree.

        Moves all sibling nodes that are after the `SubsystemNode` in the document under this new
        section, and places the implementer page of the subsystem under it in the toctree.
        """
        section = nodes.section(ids=[node["id"]], classes=["subsys"])
        section += nodes.title(text=node["name"])
        groups = node["relevant-api"]
        implementer_page = _implementer_page(self.env)

        fields = []
        if options := node["kconfig"]:
            all_options = _kconfig_regex_xref(options, nodes.inline(text="all options"))
            value = _joined(_xref("kconfig", "option", option) for option in options)
            value += [nodes.Text(" ("), all_options, nodes.Text(")")]
            fields.append(("Kconfig", value))
        for group in groups:
            api = [_xref("c", "group", group)]
            if version := _api_groups().get(group, {}).get("version"):
                stage = _api_stability(version)
                lifecycle = addnodes.pending_xref(
                    "",
                    refdomain="std",
                    reftype="ref",
                    reftarget=f"api_lifecycle_{stage}",
                    refexplicit=True,
                    refwarn=True,
                )
                lifecycle += nodes.inline(text=stage)
                api += [nodes.Text(f" v{version} ("), lifecycle, nodes.Text(")")]
            fields.append(("API doc", api))
        fields += _area_fields(self.app, node["areas"])

        # first, as the button of code sample pages, so that it comes before the card on mobile
        if implementer_page:
            section += nodes.paragraph(
                "", "", SubsystemImplementerLinkNode(docname=implementer_page)
            )
        if fields:
            section += _card("Subsystem Overview", fields)

        _replace_with_section(node, section)

        if node["device-api"] and (drivers := _driver_pages(self.env, node["device-api"])):
            drivers_section = _drivers_section(self.env, node["id"], drivers)
            # before the API reference ending the page, if any
            api_reference = next(
                (
                    child
                    for child in section.children
                    if isinstance(child, nodes.section) and "api-reference" in child["ids"]
                ),
                None,
            )
            if api_reference is None:
                section += drivers_section
            else:
                section.insert(section.index(api_reference), drivers_section)

        pages = [implementer_page] if implementer_page else []
        if pages:
            section += _hidden_toctree(self.env, pages)


class ConvertDriverNode(SphinxTransform):
    default_priority = 100

    def apply(self):
        for node in list(self.document.findall(DriverNode)):
            if node.parent is not None:
                self.convert_node(node)

    def convert_node(self, node):
        """
        Transforms a `DriverNode` into a `nodes.section` named after the driver, starting with a
        card of facts found in the tree.
        """
        section = nodes.section(ids=[node["anchor"]], classes=["driver"])
        compatibles = _joined(nodes.literal(text=c) for c in node["compatibles"])
        if node["name"] in node["compatibles"]:
            section += nodes.title("", "", *compatibles)
        else:
            section += nodes.title(
                "", "", nodes.Text(f"{node['name']} ("), *compatibles, nodes.Text(")")
            )

        sources = node["sources"]
        options = node["kconfig"]

        fields = [
            (
                "Compatible",
                _joined(_xref("std", "dtcompatible", c) for c in node["compatibles"]),
            )
        ]
        if options:
            fields.append(("Kconfig", _joined(_xref("kconfig", "option", o) for o in options)))
        if sources:
            links = (_source_link(self.app, s, Path(s).name, line) for s, line in sources.items())
            fields.append(("Source", _joined(links)))
        areas = {area["name"]: area for s in sources for area in _maintainer_areas(Path(s))}
        fields += _area_fields(self.app, list(areas.values()))
        section += _card("Driver Overview", fields)

        _replace_with_section(node, section)


class CodeSampleCategoriesTocPatching(SphinxPostTransform):
    default_priority = 5  # needs to run *before* ReferencesResolver

    def output_sample_categories_list_items(self, tree, container: nodes.Node):
        list_item = nodes.list_item()
        compact_paragraph = addnodes.compact_paragraph()
        # find docname for tree.category["id"]
        docname = self.env.domaindata["zephyr"]["code-samples-categories"][tree.category["id"]][
            "docname"
        ]
        reference = nodes.reference(
            "",
            "",
            *[nodes.Text(tree.category["name"])],
            internal=True,
            refuri=docname,
            anchorname="",
            classes=["category-link"],
        )
        compact_paragraph += reference
        list_item += compact_paragraph

        sorted_children = sorted(tree.children, key=lambda x: x.category["name"])

        # add bullet list for children (if there are any, i.e. there are subcategories or at least
        # one code sample in the category)
        if sorted_children or any(
            code_sample.get("category") == tree.category["id"]
            for code_sample in self.env.domaindata["zephyr"]["code-samples"].values()
        ):
            bullet_list = nodes.bullet_list()
            for child in sorted_children:
                self.output_sample_categories_list_items(child, bullet_list)

            for code_sample in sorted(
                [
                    code_sample
                    for code_sample in self.env.domaindata["zephyr"]["code-samples"].values()
                    if code_sample.get("category") == tree.category["id"]
                ],
                key=lambda x: x["name"].casefold(),
            ):
                li = nodes.list_item()
                sample_xref = nodes.reference(
                    "",
                    "",
                    *[nodes.Text(code_sample["name"])],
                    internal=True,
                    refuri=code_sample["docname"],
                    anchorname="",
                    classes=["code-sample-link"],
                )
                sample_xref["reftitle"] = code_sample["description"].astext()
                compact_paragraph = addnodes.compact_paragraph()
                compact_paragraph += sample_xref
                li += compact_paragraph
                bullet_list += li

            list_item += bullet_list

        container += list_item

    def run(self, **kwargs: Any) -> None:
        if not self.document.get("needs_toc_patch"):
            return

        code_samples_categories_tree = self.env.domaindata["zephyr"]["code-samples-categories-tree"]

        category = search.find(
            code_samples_categories_tree,
            lambda node: hasattr(node, "category") and node.category["docname"] == self.env.docname,
        )

        bullet_list = nodes.bullet_list()
        self.output_sample_categories_list_items(category, bullet_list)

        self.env.tocs[self.env.docname] = bullet_list


class ProcessCodeSampleListingNode(SphinxPostTransform):
    default_priority = 5  # needs to run *before* ReferencesResolver

    def output_sample_categories_sections(self, tree, container: nodes.Node, show_titles=False):
        if show_titles:
            section = nodes.section(ids=[tree.category["id"]])

            link = make_refnode(
                self.env.app.builder,
                self.env.docname,
                tree.category["docname"],
                targetid=None,
                child=nodes.Text(tree.category["name"]),
            )
            title = nodes.title("", "", link)
            section += title
            container += section
        else:
            section = container

        # list samples from this category
        list = create_code_sample_list(
            [
                code_sample
                for code_sample in self.env.domaindata["zephyr"]["code-samples"].values()
                if code_sample.get("category") == tree.category["id"]
            ]
        )
        section += list

        sorted_children = sorted(tree.children, key=lambda x: x.name)
        for child in sorted_children:
            self.output_sample_categories_sections(child, section, show_titles=True)

    def run(self, **kwargs: Any) -> None:
        matcher = NodeMatcher(CodeSampleListingNode)

        for node in self.document.traverse(matcher):
            self.env.domaindata["zephyr"]["has_code_sample_listing"][self.env.docname] = True

            code_samples_categories = self.env.domaindata["zephyr"]["code-samples-categories"]
            code_samples_categories_tree = self.env.domaindata["zephyr"][
                "code-samples-categories-tree"
            ]

            container = nodes.container()
            container["classes"].append("code-sample-listing")

            if self.env.app.builder.format == "html" and node["live-search"]:
                search_input = nodes.raw(
                    "",
                    """
                    <div class="cs-search-bar">
                      <input type="text" class="cs-search-input"
                             placeholder="Filter code samples..." onkeyup="filterSamples(this)">
                      <i class="fa fa-search"></i>
                    </div>
                    """,
                    format="html",
                )
                container += search_input

            for category in node["categories"]:
                if category not in code_samples_categories:
                    logger.error(
                        f"Category {category} not found in code samples categories",
                        location=(self.env.docname, node.line),
                    )
                    continue

                category_node = search.find(
                    code_samples_categories_tree,
                    lambda node, category=category: hasattr(node, "category")
                    and node.category["id"] == category,
                )
                self.output_sample_categories_sections(category_node, container)

            node.replace_self(container)


def create_code_sample_list(code_samples):
    """
    Creates a bullet list (`nodes.bullet_list`) of code samples from a list of code samples.

    The list is alphabetically sorted (case-insensitive) by the code sample name.
    """

    ul = nodes.bullet_list(classes=["code-sample-list"])

    for code_sample in sorted(code_samples, key=lambda x: x["name"].casefold()):
        li = nodes.list_item()

        sample_xref = addnodes.pending_xref(
            "",
            refdomain="zephyr",
            reftype="code-sample",
            reftarget=code_sample["id"],
            refwarn=True,
        )
        sample_xref += nodes.Text(code_sample["name"])
        li += nodes.inline("", "", sample_xref, classes=["code-sample-name"])

        li += nodes.inline(
            text=code_sample["description"].astext(),
            classes=["code-sample-description"],
        )

        ul += li

    return ul


class ProcessRelatedCodeSamplesNode(SphinxPostTransform):
    default_priority = 5  # before ReferencesResolver

    def run(self, **kwargs: Any) -> None:
        matcher = NodeMatcher(RelatedCodeSamplesNode)
        for node in self.document.traverse(matcher):
            id = node["id"]  # the ID of the node is the name of the doxygen group for which we
            # want to list related code samples

            code_samples = self.env.domaindata["zephyr"]["code-samples"].values()
            # Filter out code samples that don't reference this doxygen group
            code_samples = [
                code_sample for code_sample in code_samples if id in code_sample["relevant-api"]
            ]

            if len(code_samples) > 0:
                admonition = nodes.admonition()
                admonition += nodes.title(text="Related code samples")
                admonition["classes"].append("related-code-samples")
                admonition["classes"].append("dropdown")  # used by sphinx-togglebutton extension
                admonition["classes"].append("toggle-shown")  # show the content by default

                sample_list = create_code_sample_list(code_samples)
                admonition += sample_list

                # replace node with the newly created admonition
                node.replace_self(admonition)
            else:
                # remove node if there are no code samples
                node.replace_self([])


class ProcessSubsystemNodes(SphinxPostTransform):
    default_priority = 20  # after DoxygenReferencer and ReferencesResolver

    def run(self, **kwargs: Any) -> None:
        # a card has no room for the "Doxygen" badge of the links to Doxygen groups
        for card in self.document.findall(nodes.sidebar):
            if "zephyr-overview" in card["classes"]:
                for ref in card.findall(nodes.reference):
                    if "doxygroup" in ref["classes"]:
                        ref["classes"].remove("doxygroup")

        for node in list(self.document.findall(SubsystemImplementerLinkNode)):
            # a button of the theme, like the Previous and Next links of the page footer
            link = nodes.reference(
                "",
                "",
                internal=True,
                refuri=self.app.builder.get_relative_uri(self.env.docname, node["docname"]),
                classes=["btn", "btn-neutral"],
            )
            link += nodes.inline(classes=["fa", "fa-code"])
            link += nodes.Text(" " + self.env.titles[node["docname"]].astext())
            node.replace_self(link)

        for node in list(self.document.findall(DriverDescriptionNode)):
            driver = self.env.domaindata["zephyr"]["drivers"].get(node["compatible"], {})
            node.replace_self(nodes.Text(driver.get("description", "")))


class CodeSampleDirective(SphinxDirective):
    """
    A directive for creating a code sample node in the Zephyr documentation.
    """

    required_arguments = 1  # ID
    optional_arguments = 0
    option_spec = {"name": directives.unchanged, "relevant-api": directives.unchanged}
    has_content = True

    def run(self):
        code_sample_id = self.arguments[0]
        env = self.state.document.settings.env
        code_samples = env.domaindata["zephyr"]["code-samples"]

        if code_sample_id in code_samples:
            logger.warning(
                f"Code sample {code_sample_id} already exists. "
                f"Other instance in {code_samples[code_sample_id]['docname']}",
                location=(env.docname, self.lineno),
            )

        name = self.options.get("name", code_sample_id)
        relevant_api_list = self.options.get("relevant-api", "").split()

        # Create a node for description and populate it with parsed content
        description_node = nodes.container(ids=[f"{code_sample_id}-description"])
        self.state.nested_parse(self.content, self.content_offset, description_node)

        code_sample = {
            "id": code_sample_id,
            "name": name,
            "description": description_node,
            "relevant-api": relevant_api_list,
            "docname": env.docname,
        }

        domain = env.get_domain("zephyr")
        domain.add_code_sample(code_sample)

        # Create an instance of the custom node
        code_sample_node = CodeSampleNode()
        code_sample_node["id"] = code_sample_id
        code_sample_node["name"] = name
        code_sample_node["relevant-api"] = relevant_api_list
        code_sample_node += description_node

        return [code_sample_node]


class CodeSampleCategoryDirective(SphinxDirective):
    required_arguments = 1  # Category ID
    optional_arguments = 0
    option_spec = {
        "name": directives.unchanged,
        "show-listing": directives.flag,
        "live-search": directives.flag,
        "glob": directives.unchanged,
    }
    has_content = True  # Category description
    final_argument_whitespace = True

    def run(self):
        env = self.state.document.settings.env
        id = self.arguments[0]
        name = self.options.get("name", id)

        category_node = CodeSampleCategoryNode()
        category_node["id"] = id
        category_node["name"] = name
        category_node["docname"] = env.docname

        description_node = self.parse_content_to_nodes()
        category_node["description"] = description_node

        code_sample_category = {
            "docname": env.docname,
            "id": id,
            "name": name,
        }

        # Add the category to the domain
        domain = env.get_domain("zephyr")
        domain.add_code_sample_category(code_sample_category)

        # Fake a toctree directive to ensure the code-sample-category directive implicitly acts as
        # a toctree and correctly mounts whatever relevant documents under it in the global toc
        lines = [
            name,
            "#" * len(name),
            "",
            ".. toctree::",
            "   :titlesonly:",
            "   :glob:",
            "   :hidden:",
            "   :maxdepth: 1",
            "",
            f"   {self.options['glob']}" if "glob" in self.options else "   */*",
            "",
        ]
        stringlist = StringList(lines, source=env.docname)

        with switch_source_input(self.state, stringlist):
            parsed_section = nested_parse_to_nodes(self.state, stringlist)[0]

        category_node += parsed_section

        parsed_section += description_node

        if "show-listing" in self.options:
            listing_node = CodeSampleListingNode()
            listing_node["categories"] = [id]
            listing_node["live-search"] = "live-search" in self.options
            parsed_section += listing_node

        return [category_node]


class CodeSampleListingDirective(SphinxDirective):
    has_content = False
    required_arguments = 0
    optional_arguments = 0
    option_spec = {
        "categories": directives.unchanged_required,
        "live-search": directives.flag,
    }

    def run(self):
        code_sample_listing_node = CodeSampleListingNode()
        code_sample_listing_node["categories"] = self.options.get("categories").split()
        code_sample_listing_node["live-search"] = "live-search" in self.options

        return [code_sample_listing_node]


class BoardDirective(SphinxDirective):
    has_content = False
    required_arguments = 1
    optional_arguments = 0

    def run(self):
        # board_name is passed as the directive argument
        board_name = self.arguments[0]

        boards = self.env.domaindata["zephyr"]["boards"]
        vendors = self.env.domaindata["zephyr"]["vendors"]

        if board_name not in boards:
            logger.warning(
                f"Board {board_name} does not seem to be a valid board name.",
                location=(self.env.docname, self.lineno),
            )
            return []
        elif "docname" in boards[board_name]:
            logger.warning(
                f"Board {board_name} is already documented in {boards[board_name]['docname']}.",
                location=(self.env.docname, self.lineno),
            )
            return []
        else:
            self.env.domaindata["zephyr"]["has_board"][self.env.docname] = True
            board = boards[board_name]
            # flag board in the domain data as now having a documentation page so that it can be
            # cross-referenced etc.
            board["docname"] = self.env.docname

            board_node = BoardNode(id=board_name)
            board_node["full_name"] = board["full_name"]
            board_node["vendor_id"] = board["vendor"]
            board_node["vendor"] = vendors.get(board["vendor"], board["vendor"])
            board_node["revision_default"] = board["revision_default"]
            board_node["supported_features"] = board["supported_features"]
            board_node["archs"] = board["archs"]
            board_node["socs"] = board["socs"]
            board_node["image"] = board["image"]
            board_node["supported_runners"] = board["supported_runners"]
            board_node["flash_runner"] = board["flash_runner"]
            board_node["debug_runner"] = board["debug_runner"]
            board_node["maintained"] = board.get("maintained", False)
            return [board_node]


class SubsystemDirective(SphinxDirective):
    """
    Flags a document as being the documentation page for a subsystem.
    """

    required_arguments = 1  # ID
    optional_arguments = 0
    option_spec = {
        "name": directives.unchanged,
        "kconfig": directives.unchanged,
        "relevant-api": directives.unchanged,
        "device-api": directives.unchanged,
    }
    has_content = True

    def run(self):
        subsys_id = self.arguments[0]
        subsystems = self.env.domaindata["zephyr"]["subsystems"]

        if subsys_id in subsystems:
            logger.warning(
                f"Subsystem {subsys_id} is already documented in "
                f"{subsystems[subsys_id]['docname']}.",
                location=(self.env.docname, self.lineno),
            )
            return []

        description = nodes.container()
        self.state.nested_parse(self.content, self.content_offset, description)

        page_prefix = get_page_prefix(self.env.app, self.env.docname)
        areas = []
        if page_prefix is not None:
            areas = _maintainer_areas(
                Path(page_prefix) / self.env.doc2path(self.env.docname, False)
            )

        node = SubsystemNode(
            id=subsys_id,
            name=self.options.get("name", subsys_id),
            description=description.astext(),
            kconfig=self.options.get("kconfig", "").split(),
            areas=areas,
        )
        node["relevant-api"] = self.options.get("relevant-api", "").split()
        node["device-api"] = self.options.get("device-api")
        self.set_source_info(node)

        self.env.get_domain("zephyr").add_subsystem(
            {
                "id": subsys_id,
                "name": node["name"],
                "description": node["description"],
                "docname": self.env.docname,
                "anchor": subsys_id,
                "device-api": node["device-api"],
                "kconfig": node["kconfig"],
            }
        )

        return [node]


class DriverDirective(SphinxDirective):
    """
    Flags a document as being the documentation page of the device driver handling one or more
    devicetree compatibles.

    The page is placed in the toctree of the subsystem page whose ``zephyr:subsys`` directive
    sets ``:device-api:`` to the class of the driver.
    """

    required_arguments = 1  # compatible
    optional_arguments = 10  # other compatibles handled by the same driver
    option_spec = {
        "name": directives.unchanged,
    }
    has_content = True

    def run(self):
        compatibles = list(self.arguments)
        drivers = self.env.domaindata["zephyr"]["drivers"]
        location = (self.env.docname, self.lineno)

        for compatible in compatibles:
            if compatible in drivers:
                logger.warning(
                    f"Driver for {compatible} is already documented in "
                    f"{drivers[compatible]['docname']}.",
                    location=location,
                )
                return []
            if not gen_catalogs.drivers_by_compatible(compatible):
                logger.warning(
                    f"No DEVICE_API() implementation handles compatible {compatible}",
                    location=location,
                )

        description = nodes.container()
        self.state.nested_parse(self.content, self.content_offset, description)

        impls = [impl for c in compatibles for impl in gen_catalogs.drivers_by_compatible(c)]
        sources = {impl.source: impl.line for impl in impls}
        options = dict.fromkeys(
            option for source in sources if (option := gen_catalogs.source_kconfig_option(source))
        )

        node = DriverNode(
            compatibles=compatibles,
            name=self.options.get("name", compatibles[0]),
            description=description.astext(),
            anchor=nodes.make_id(f"driver-{compatibles[0]}"),
            sources=sources,
            kconfig=list(options),
        )
        self.set_source_info(node)

        self.env.get_domain("zephyr").add_driver(
            {
                "compatibles": compatibles,
                "api-classes": sorted({impl.api_class for impl in impls}),
                "name": node["name"],
                "description": node["description"],
                "docname": self.env.docname,
                "anchor": node["anchor"],
                "kconfig": node["kconfig"],
            }
        )

        return [node]


class InterfaceOpsDirective(SphinxDirective):
    """
    Shows the operations of a device driver class and whether the API requires them.
    """

    required_arguments = 1  # DEVICE_API class
    optional_arguments = 0
    has_content = False

    def run(self):
        api_class = self.arguments[0]

        ops = gen_catalogs.driver_api_ops(api_class)
        if not ops:
            logger.warning(
                f"No __subsystem struct {api_class}_driver_api found", location=self.get_location()
            )
            return []

        status = {True: "Mandatory", False: "Optional", None: ""}
        rows = []
        for op in ops:
            # plain text when Doxygen does not document the struct
            xref = _xref("c", "member", f"{api_class}_driver_api.{op.name}")
            xref["refwarn"] = False
            xref[0] = nodes.literal(text=op.name)
            rows.append([[xref], status[op.mandatory]])
        return [_table(["Operation", "Status"], rows)]


class KconfigOptionsDirective(SphinxDirective):
    """
    Lists Kconfig options, each with the explanation indented under its name or else its prompt.

    On a subsystem or driver page, the list starts with the main Kconfig options of the page and
    is followed by a link to all the options whose names start with theirs.
    """

    has_content = True

    def run(self):
        data = self.env.domaindata["zephyr"]
        main = next(
            (
                obj["kconfig"]
                for obj in [*data["subsystems"].values(), *data["drivers"].values()]
                if obj["docname"] == self.env.docname
            ),
            [],
        )

        # option -> (explanation, its offset in the document)
        explanations: dict[str, tuple[StringList, int]] = {}
        for i, line in enumerate(self.content):
            if line and not line[0].isspace():
                option = line.strip()
                if option in explanations:
                    logger.warning(f"{option} is listed twice", location=self.get_location())
                explanations[option] = (StringList(), self.content_offset + i + 1)
            elif explanations:
                explanation = explanations[next(reversed(explanations))][0]
                explanation.append(line, *self.content.items[i])
            elif line.strip():
                logger.warning("Expected a Kconfig option name", location=self.get_location())

        prompts = {}
        for option in getattr(self.env, "kconfig_db", None) or []:
            if option["prompt"]:
                prompts.setdefault(option["name"], option["prompt"])

        # "compact" renders a simple list, whose terms the theme does not style as API entries
        items = nodes.definition_list(classes=["compact", "kconfig-options"])
        for option in dict.fromkeys([*main, *explanations]):
            definition = nodes.definition()
            explanation, offset = explanations.get(option, (StringList(), 0))
            if lines := [line for line in explanation if line.strip()]:
                explanation.trim_left(min(len(line) - len(line.lstrip()) for line in lines))
                definition += nested_parse_to_nodes(self.state, explanation, offset=offset)
            elif prompt := prompts.get(option):
                definition += nodes.paragraph(text=prompt)
            term = nodes.term("", "", _xref("kconfig", "option", option))
            items += nodes.definition_list_item("", term, definition)

        result = [items]
        if main:
            text = nodes.inline("", "All options starting with ")
            text += _joined((nodes.literal(text=option) for option in main), " or ")
            result.append(nodes.paragraph("", "", _kconfig_regex_xref(main, text)))
        return result


class BoardCatalogDirective(SphinxDirective):
    has_content = False
    required_arguments = 0
    optional_arguments = 0

    def run(self):
        if self.env.app.builder.format == "html":
            domain_data = self.env.domaindata["zephyr"]

            # Check if a board catalog already exists
            existing_catalog = domain_data["board_catalog_docname"]
            if existing_catalog is not None:
                logger.error(
                    f"Only one board catalog is allowed per documentation build. "
                    f"Found in both {existing_catalog} and {self.env.docname}.",
                    location=(self.env.docname, self.lineno),
                )
                return []

            # Cache the docname containing the board catalog
            domain_data["board_catalog_docname"] = self.env.docname

            renderer = SphinxRenderer([TEMPLATES_DIR])
            rendered = renderer.render(
                "board-catalog.html",
                {
                    "boards": domain_data["boards"],
                    "shields": domain_data["shields"],
                    "vendors": domain_data["vendors"],
                    "socs": domain_data["socs"],
                    "archs": domain_data["archs"],
                    "hw_features_present": self.env.app.config.zephyr_generate_hw_features,
                },
            )
            return [nodes.raw("", rendered, format="html")]
        else:
            return [nodes.paragraph(text="Board catalog is only available in HTML.")]


class BoardSupportedHardwareDirective(SphinxDirective):
    """A directive for showing the supported hardware features of a board."""

    has_content = False
    required_arguments = 0
    optional_arguments = 0

    def run(self):
        env = self.env
        docname = env.docname

        matcher = NodeMatcher(BoardNode)
        board_nodes = list(self.state.document.traverse(matcher))
        if not board_nodes:
            logger.warning(
                "board-supported-hw directive must be used in a board documentation page.",
                location=(docname, self.lineno),
            )
            return []

        board_node = board_nodes[0]
        supported_features = board_node["supported_features"]
        result_nodes = []

        paragraph = nodes.paragraph()
        paragraph += nodes.Text("The ")
        paragraph += nodes.literal(text=board_node["id"])
        paragraph += nodes.Text(" board supports the hardware features listed below.")
        result_nodes.append(paragraph)

        if not env.app.config.zephyr_generate_hw_features:
            note = nodes.admonition()
            note += nodes.title(text="Note")
            note["classes"].append("warning")
            note += nodes.paragraph(
                text="The list of supported hardware features was not generated. Run a full "
                "documentation build for the required metadata to be available."
            )
            result_nodes.append(note)
            return result_nodes

        html_contents = """<div class="legend admonition">
  <dl class="supported-hardware field-list">
    <dt>
      <span class="location-chip onchip">on-chip</span> /
      <span class="location-chip onboard">on-board</span>
    </dt>
    <dd>
      Feature integrated in the SoC / present on the board.
    </dd>
    <dt>
      <span class="count okay-count">2</span> /
      <span class="count disabled-count">2</span>
    </dt>
    <dd>
      Number of instances that are enabled / disabled. <br/>
      Click on the label to see the first instance of this feature in the board/SoC DTS files.
    </dd>
    <dt>
      <code class="docutils literal notranslate"><span class="pre">vnd,foo</span></code>
    </dt>
    <dd>
      Compatible string for the Devicetree binding matching the feature. <br/>
      Click on the link to view the binding documentation.
    </dd>
  </dl>
</div>"""
        result_nodes.append(nodes.raw("", html_contents, format="html"))

        tables_container = nodes.container(ids=[f"{board_node['id']}-hw-features"])
        result_nodes.append(tables_container)

        board_json = json.dumps(
            {
                "board_name": board_node["id"],
                "revision_default": board_node["revision_default"],
                "targets": list(supported_features.keys()),
            }
        )
        result_nodes.append(
            nodes.raw(
                "",
                f"""<script>board_data = {board_json}</script>""",
                format="html",
            )
        )

        for target, target_payload in sorted(supported_features.items()):
            features = target_payload["features"]
            ram_sz = target_payload.get("ram_size")
            flash_sz = target_payload.get("flash_size")
            has_memory = ram_sz is not None or flash_sz is not None
            if not features and not has_memory:
                continue

            target_heading = nodes.section(ids=[f"{board_node['id']}-{target}-hw-features-section"])
            heading = nodes.title()
            heading += nodes.literal(text=target)
            heading += nodes.Text(" target")
            target_heading += heading
            tables_container += target_heading

            # Per-target panel: memory block sits directly above the hardware-features table so
            # board.js can toggle one container in updateDisplayedTarget().
            target_panel = nodes.container(
                ids=[f"{board_node['id']}-{target}-hw-features-panel"],
                classes=["board-hw-features-target-panel"],
            )
            target_panel += _board_target_memory_block(board_node["id"], target, ram_sz, flash_sz)

            if not features:
                tables_container += target_panel
                continue

            table = nodes.table(
                classes=["colwidths-given", "hardware-features"],
                ids=[f"{board_node['id']}-{target}-hw-features-table"],
            )
            tgroup = nodes.tgroup(cols=4)

            tgroup += nodes.colspec(colwidth=15, classes=["type"])
            tgroup += nodes.colspec(colwidth=12, classes=["location"])
            tgroup += nodes.colspec(colwidth=53, classes=["description"])
            tgroup += nodes.colspec(colwidth=20, classes=["compatible"])

            thead = nodes.thead()
            row = nodes.row()
            headers = ["Type", "Location", "Description", "Compatible"]
            for header in headers:
                entry = nodes.entry(classes=[header.lower()])
                entry += nodes.paragraph(text=header)
                row += entry
            thead += row
            tgroup += thead

            tbody = nodes.tbody()

            def feature_sort_key(feature):
                # Put "CPU" first. Later updates might also give priority to features
                # like "sensor"s, for example.
                if feature == "cpu":
                    return (0, feature)
                return (1, feature)

            sorted_features = sorted(features.keys(), key=feature_sort_key)

            for feature in sorted_features:
                items = list(features[feature].items())
                num_items = len(items)

                for i, (key, value) in enumerate(items):
                    row = nodes.row()

                    # TYPE column
                    if i == 0:
                        type_entry = nodes.entry(morerows=num_items - 1, classes=["type"])
                        type_entry += nodes.paragraph(
                            "",
                            "",
                            BINDING_TYPE_TO_DOCUTILS_NODE.get(
                                feature, nodes.Text(feature)
                            ).deepcopy(),
                        )
                        row += type_entry

                    # LOCATION column
                    location_entry = nodes.entry(classes=["location"])
                    location_para = nodes.paragraph()

                    if "board" in value["locations"]:
                        location_chip = nodes.inline(
                            classes=["location-chip", "onboard"],
                            text="on-board",
                        )
                        location_para += location_chip
                    elif "soc" in value["locations"]:
                        location_chip = nodes.inline(
                            classes=["location-chip", "onchip"],
                            text="on-chip",
                        )
                        location_para += location_chip

                    location_entry += location_para
                    row += location_entry

                    # DESCRIPTION column
                    desc_entry = nodes.entry(classes=["description"])
                    desc_para = nodes.paragraph(classes=["status"])
                    if value["title"]:
                        desc_para += _build_docutils_node_from_chunks(
                            dts_binding_types.parse_text_with_acronyms(
                                value["title"], uppercase_only=True
                            )
                        )
                    else:
                        desc_para += nodes.Text(value["description"])

                    # Add count indicators for okay and not-okay instances
                    okay_nodes = value.get("okay_nodes", [])
                    disabled_nodes = value.get("disabled_nodes", [])

                    role_fn, _ = roles.role(
                        "zephyr_file", self.state_machine.language, self.lineno, self.state.reporter
                    )

                    def create_count_indicator(nodes_list, class_type, role_function=role_fn):
                        if not nodes_list:
                            return None

                        count = len(nodes_list)

                        if role_function is None:
                            return nodes.inline(
                                classes=["count", f"{class_type}-count"], text=str(count)
                            )

                        # Create a reference to the first node in the list
                        first_node = nodes_list[0]
                        file_ref = f"{count} <{first_node['filename']}#L{first_node['lineno']}>"

                        role_nodes, _ = role_function(
                            "zephyr_file", file_ref, file_ref, self.lineno, self.state.inliner
                        )

                        count_node = role_nodes[0]
                        count_node["classes"] = ["count", f"{class_type}-count"]

                        return count_node

                    desc_para += create_count_indicator(okay_nodes, "okay")
                    desc_para += create_count_indicator(disabled_nodes, "disabled")

                    desc_entry += desc_para
                    row += desc_entry

                    # COMPATIBLE column
                    compatible_entry = nodes.entry(classes=["compatible"])
                    xref = addnodes.pending_xref(
                        "",
                        refdomain="std",
                        reftype="dtcompatible",
                        reftarget=key,
                        refexplicit=False,
                        refwarn=(not value.get("custom_binding", False)),
                    )
                    xref += nodes.literal(text=key)
                    compatible_entry += nodes.paragraph("", "", xref)
                    row += compatible_entry

                    tbody += row

                    # Declare the dts and binding files as dependencies of the board doc page,
                    # ensuring that the page is rerendered if the files change.
                    for node in okay_nodes + disabled_nodes:
                        env.note_dependency(node["dts_path"])
                        env.note_dependency(node["binding_path"])

            tgroup += tbody
            table += tgroup
            target_panel += table
            tables_container += target_panel

        return result_nodes


class BoardSupportedRunnersDirective(SphinxDirective):
    """A directive for showing the supported runners of a board."""

    has_content = False
    required_arguments = 0
    optional_arguments = 0

    def run(self):
        env = self.env
        docname = env.docname

        matcher = NodeMatcher(BoardNode)
        board_nodes = list(self.state.document.traverse(matcher))
        if not board_nodes:
            logger.warning(
                "board-supported-runners directive must be used in a board documentation page.",
                location=(docname, self.lineno),
            )
            return []

        if not env.app.config.zephyr_generate_hw_features:
            note = nodes.admonition()
            note += nodes.title(text="Note")
            note["classes"].append("warning")
            note += nodes.paragraph(
                text="The list of supported runners was not generated. Run a full documentation "
                "build for the required metadata to be available."
            )
            return [note]

        board_node = board_nodes[0]
        runners = board_node["supported_runners"]
        flash_runner = board_node["flash_runner"]
        debug_runner = board_node["debug_runner"]

        result_nodes = []

        paragraph = nodes.paragraph()
        paragraph += nodes.Text("The ")
        paragraph += nodes.literal(text=board_node["id"])
        paragraph += nodes.Text(
            " board supports the runners and associated west commands listed below."
        )
        result_nodes.append(paragraph)

        env_runners = env.domaindata["zephyr"]["runners"]
        commands = ["flash", "debug"]
        for runner in env_runners:
            if runner in board_node["supported_runners"]:
                for cmd in env_runners[runner].get("commands", []):
                    if cmd not in commands:
                        commands.append(cmd)

        # create the table
        table = nodes.table(classes=["colwidths-given", "runners-table"])
        tgroup = nodes.tgroup(cols=len(commands) + 1)  # +1 for the Runner column

        # Add colspec for Runner column
        tgroup += nodes.colspec(colwidth=15, classes=["type"])
        # Add colspecs for command columns
        for _ in commands:
            tgroup += nodes.colspec(colwidth=15, classes=["type"])

        thead = nodes.thead()
        row = nodes.row()
        entry = nodes.entry()
        row += entry
        headers = [*commands]
        for header in headers:
            entry = nodes.entry(classes=[header.lower()])
            entry += addnodes.literal_strong(text=header, classes=["command"])
            row += entry
        thead += row
        tgroup += thead

        tbody = nodes.tbody()

        # add a row for each runner
        for runner in sorted(runners):
            row = nodes.row()
            # First column - Runner name
            entry = nodes.entry()

            xref = addnodes.pending_xref(
                "",
                refdomain="std",
                reftype="ref",
                reftarget=f"runner_{runner}",
                refexplicit=True,
                refwarn=False,
            )
            xref += nodes.Text(runner)
            entry += addnodes.literal_strong("", "", xref)
            row += entry

            # Add columns for each command
            for command in commands:
                entry = nodes.entry()
                if command in env_runners[runner].get("commands", []):
                    entry += nodes.Text("✅")
                    if (command == "flash" and runner == flash_runner) or (
                        command == "debug" and runner == debug_runner
                    ):
                        entry += nodes.Text(" (default)")
                row += entry
            tbody += row

        tgroup += tbody
        table += tgroup

        result_nodes.append(table)

        return result_nodes


class BoardCountRole(SphinxRole):
    """Number of boards in the tree, rounded down to a multiple of the role's content."""

    def run(self) -> tuple[list[nodes.Node], list[nodes.system_message]]:
        if not self.text.isdecimal() or int(self.text) == 0:
            msg = self.inliner.reporter.error(
                f'"{self.text}" is not a positive integer to round the board count to.',
                line=self.lineno,
            )
            return [self.inliner.problematic(self.rawtext, self.rawtext, msg)], [msg]

        step = int(self.text)
        count = len(self.env.domaindata["zephyr"]["boards"])
        text = f"{count // step * step:,}" + ("+" if step > 1 else "")

        # The count changes when boards are added, not when the page is edited.
        self.env.note_reread()

        return [nodes.inline(text, text, classes=["board-count"])], []


class ZephyrDomain(Domain):
    """Zephyr domain"""

    name = "zephyr"
    label = "Zephyr"

    roles = {
        "code-sample": XRefRole(innernodeclass=nodes.inline, warn_dangling=True),
        "code-sample-category": XRefRole(innernodeclass=nodes.inline, warn_dangling=True),
        "board": XRefRole(innernodeclass=nodes.inline, warn_dangling=True),
        "board-catalog": XRefRole(innernodeclass=nodes.inline, warn_dangling=False),
        "board-count": BoardCountRole(),
        "subsys": XRefRole(innernodeclass=nodes.inline, warn_dangling=True),
        "driver": XRefRole(innernodeclass=nodes.inline, warn_dangling=True),
    }

    directives = {
        "code-sample": CodeSampleDirective,
        "code-sample-listing": CodeSampleListingDirective,
        "code-sample-category": CodeSampleCategoryDirective,
        "board-catalog": BoardCatalogDirective,
        "board": BoardDirective,
        "board-supported-hw": BoardSupportedHardwareDirective,
        "board-supported-runners": BoardSupportedRunnersDirective,
        "subsys": SubsystemDirective,
        "driver": DriverDirective,
        "interface-ops": InterfaceOpsDirective,
        "kconfig-options": KconfigOptionsDirective,
    }

    object_types: dict[str, ObjType] = {
        "code-sample": ObjType("code sample", "code-sample"),
        "code-sample-category": ObjType("code sample category", "code-sample-category"),
        "board": ObjType("board", "board"),
        "subsys": ObjType("subsystem", "subsys"),
        "driver": ObjType("driver", "driver"),
    }

    # domain data of the subsystem documentation objects, per role
    subsys_data = {"subsys": "subsystems", "driver": "drivers"}

    initial_data: dict[str, Any] = {
        "code-samples": {},  # id -> code sample data
        "code-samples-categories": {},  # id -> code sample category data
        "code-samples-categories-tree": Node("samples"),
        "subsystems": {},  # id -> subsystem data
        "drivers": {},  # compatible -> driver page data
        # keep track of documents containing special directives
        "has_code_sample_listing": {},  # docname -> bool
        "board_catalog_docname": None,  # docname of the one page containing the board catalog
        "has_board": {},  # docname -> bool
        # board catalog data (populated by load_board_catalog_into_domain)
        "boards": {},
        "shields": {},
        "vendors": {},
        "socs": {},
        "archs": {},
        "runners": {},
    }

    def clear_doc(self, docname: str) -> None:
        self.data["code-samples"] = {
            sample_id: sample_data
            for sample_id, sample_data in self.data["code-samples"].items()
            if sample_data["docname"] != docname
        }

        self.data["code-samples-categories"] = {
            category_id: category_data
            for category_id, category_data in self.data["code-samples-categories"].items()
            if category_data["docname"] != docname
        }

        for key in self.subsys_data.values():
            self.data[key] = {
                obj_id: obj for obj_id, obj in self.data[key].items() if obj["docname"] != docname
            }

        # TODO clean up the anytree as well

        self.data["has_code_sample_listing"].pop(docname, None)
        if self.data["board_catalog_docname"] == docname:
            self.data["board_catalog_docname"] = None
        self.data["has_board"].pop(docname, None)

        # Clear board docnames for boards documented in this docname
        for board_data in self.data.get("boards", {}).values():
            if board_data.get("docname") == docname:
                board_data.pop("docname", None)

    def merge_domaindata(self, docnames: list[str], otherdata: dict) -> None:
        self.data["code-samples"].update(otherdata["code-samples"])
        self.data["code-samples-categories"].update(otherdata["code-samples-categories"])
        for key in self.subsys_data.values():
            self.data[key].update(otherdata[key])

        # self.data["boards"] contains all the boards right from builder-inited time, but it still
        # potentially needs merging since a board's docname property is set by BoardDirective to
        # indicate the board is documented in a specific document.
        for board_name, board in otherdata["boards"].items():
            if "docname" in board:
                self.data["boards"][board_name]["docname"] = board["docname"]

        # merge category trees by adding all the categories found in the "other" tree that to
        # self tree
        other_tree = otherdata["code-samples-categories-tree"]
        categories = [n for n in PreOrderIter(other_tree) if hasattr(n, "category")]
        for category in categories:
            category_path = f"/{'/'.join(n.name for n in category.path)}"
            self.add_category_to_tree(
                category_path,
                category.category["id"],
                category.category["name"],
                category.category["docname"],
            )

        for docname in docnames:
            self.data["has_code_sample_listing"][docname] = otherdata[
                "has_code_sample_listing"
            ].get(docname, False)
            self.data["has_board"][docname] = otherdata["has_board"].get(docname, False)

        # Merge board catalog docname - there should only be one
        if otherdata["board_catalog_docname"] is not None:
            self.data["board_catalog_docname"] = otherdata["board_catalog_docname"]

    def get_objects(self):
        for _, code_sample in self.data["code-samples"].items():
            yield (
                code_sample["id"],
                code_sample["name"],
                "code-sample",
                code_sample["docname"],
                code_sample["id"],
                1,
            )

        for _, code_sample_category in self.data["code-samples-categories"].items():
            yield (
                code_sample_category["id"],
                code_sample_category["name"],
                "code-sample-category",
                code_sample_category["docname"],
                code_sample_category["id"],
                1,
            )

        for _, board in self.data["boards"].items():
            # only boards that do have a documentation page are to be considered as valid objects
            if "docname" in board:
                yield (
                    board["name"],
                    board["full_name"],
                    "board",
                    board["docname"],
                    board["name"],
                    1,
                )

        for role, key in self.subsys_data.items():
            for obj_id, obj in self.data[key].items():
                yield (obj_id, obj["name"], role, obj["docname"], obj["anchor"], 1)

    # used by Sphinx Immaterial theme
    def get_object_synopses(self) -> Iterator[tuple[tuple[str, str], str]]:
        for _, code_sample in self.data["code-samples"].items():
            yield (
                (code_sample["docname"], code_sample["id"]),
                code_sample["description"].astext(),
            )

        for key in self.subsys_data.values():
            for obj in self.data[key].values():
                if obj.get("description"):
                    yield ((obj["docname"], obj["anchor"]), obj["description"])

    def resolve_xref(self, env, fromdocname, builder, type, target, node, contnode):
        if type == "code-sample":
            elem = self.data["code-samples"].get(target)
        elif type == "code-sample-category":
            elem = self.data["code-samples-categories"].get(target)
        elif type == "board":
            elem = self.data["boards"].get(target)
        elif type in self.subsys_data:
            elem = self.data[self.subsys_data[type]].get(target)
            if elem is None:
                return None
            if not node.get("refexplicit"):
                contnode = [nodes.Text(elem["name"])]
            return make_refnode(
                builder,
                fromdocname,
                elem["docname"],
                elem["anchor"],
                contnode,
                elem.get("description"),
            )
        elif type == "board-catalog":
            catalog_docname = self.data["board_catalog_docname"]
            if catalog_docname is None:
                return None

            anchor = target if target.startswith("#") else ""
            if not node.get("refexplicit"):
                contnode = [nodes.Text("Board Catalog")]

            return make_refnode(
                builder,
                fromdocname,
                catalog_docname,
                anchor.lstrip("#") if anchor else None,
                contnode,
                None,
            )
        else:
            return

        if elem and "docname" in elem:
            if not node.get("refexplicit"):
                contnode = [nodes.Text(elem["name"] if type != "board" else elem["full_name"])]

            return make_refnode(
                builder,
                fromdocname,
                elem["docname"],
                elem["id"] if type != "board" else elem["name"],
                contnode,
                elem["description"].astext() if type == "code-sample" else None,
            )

    def add_code_sample(self, code_sample):
        self.data["code-samples"][code_sample["id"]] = code_sample

    def add_subsystem(self, subsys):
        self.data["subsystems"][subsys["id"]] = subsys

    def add_driver(self, driver):
        for compatible in driver["compatibles"]:
            self.data["drivers"][compatible] = driver

    def add_code_sample_category(self, code_sample_category):
        self.data["code-samples-categories"][code_sample_category["id"]] = code_sample_category
        self.add_category_to_tree(
            path.dirname(code_sample_category["docname"]),
            code_sample_category["id"],
            code_sample_category["name"],
            code_sample_category["docname"],
        )

    def add_category_to_tree(
        self, category_path: str, category_id: str, category_name: str, docname: str
    ) -> Node:
        resolver = Resolver("name")
        tree = self.data["code-samples-categories-tree"]

        if not category_path.startswith("/"):
            category_path = "/" + category_path

        # node either already exists (and we update it to make it a category node), or we need to
        # create it
        try:
            node = resolver.get(tree, category_path)
            if hasattr(node, "category") and node.category["id"] != category_id:
                raise ValueError(
                    f"Can't add code sample category {category_id} as category "
                    f"{node.category['id']} is already defined in {node.category['docname']}. "
                    "You may only have one category per path."
                )
        except ChildResolverError as e:
            path_of_last_existing_node = f"/{'/'.join(n.name for n in e.node.path)}"
            common_path = path.commonpath([path_of_last_existing_node, category_path])
            remaining_path = path.relpath(category_path, common_path)

            # Add missing nodes under the last existing node
            for node_name in remaining_path.split("/"):
                e.node = Node(node_name, parent=e.node)

            node = e.node

        node.category = {"id": category_id, "name": category_name, "docname": docname}

        return tree


class CustomDoxygenGroupDirective(DoxygenGroupDirective):
    """Monkey patch for Breathe's DoxygenGroupDirective."""

    def run(self) -> list[Node]:
        nodes = super().run()

        if self.config.zephyr_breathe_insert_related_samples:
            return [*nodes, RelatedCodeSamplesNode(id=self.arguments[0])]
        else:
            return nodes


def compute_sample_categories_hierarchy(app: Sphinx, env: BuildEnvironment) -> None:
    domain = env.get_domain("zephyr")
    code_samples = domain.data["code-samples"]

    category_tree = env.domaindata["zephyr"]["code-samples-categories-tree"]
    resolver = Resolver("name")
    for code_sample in code_samples.values():
        try:
            # Try to get the node at the specified path
            node = resolver.get(category_tree, "/" + path.dirname(code_sample["docname"]))
        except ChildResolverError as e:
            # starting with e.node and up, find the first node that has a category
            node = e.node
            while not hasattr(node, "category"):
                node = node.parent
            code_sample["category"] = node.category["id"]


def install_static_assets_as_needed(
    app: Sphinx, pagename: str, templatename: str, context: dict[str, Any], doctree: nodes.Node
) -> None:
    if app.env.domaindata["zephyr"]["has_code_sample_listing"].get(pagename, False):
        app.add_css_file("css/codesample-livesearch.css")
        app.add_js_file("js/codesample-livesearch.js")

    if app.env.domaindata["zephyr"]["board_catalog_docname"] == pagename:
        # Board catalog memory sliders use vendored noUiSlider (MIT); load before board-catalog.js.
        app.add_css_file("css/nouislider.min.css")
        app.add_css_file("css/board-catalog.css")
        app.add_js_file("js/nouislider.min.js", priority=400)
        app.add_js_file("js/board-catalog.js", priority=450)

    if app.env.domaindata["zephyr"]["has_board"].get(pagename, False):
        app.add_css_file("css/board.css")
        app.add_js_file("js/board.js")


def outdated_subsystem_pages(
    app: Sphinx, env: BuildEnvironment, added: set[str], changed: set[str], removed: set[str]
) -> list[str]:
    """Read the subsystem pages again when a page they place in their toctree changes."""
    if not any(_placed_under_subsystem(docname) for docname in added | changed | removed):
        return []
    return [subsys["docname"] for subsys in env.domaindata["zephyr"]["subsystems"].values()]


def check_driver_pages(app: Sphinx, env: BuildEnvironment) -> None:
    data = env.domaindata["zephyr"]
    classes = {subsys["device-api"] for subsys in data["subsystems"].values()}
    for driver in {driver["docname"]: driver for driver in data["drivers"].values()}.values():
        if driver["api-classes"] and not classes & set(driver["api-classes"]):
            logger.warning(
                f"Driver page of {driver['compatibles'][0]} has no subsystem page: no "
                f"zephyr:subsys sets :device-api: to {' or '.join(driver['api-classes'])}",
                location=driver["docname"],
            )


def load_board_catalog_into_domain(app: Sphinx) -> None:
    board_catalog = get_catalog(
        generate_hw_features=(
            app.builder.format == "html" and app.config.zephyr_generate_hw_features
        ),
        hw_features_vendor_filter=app.config.zephyr_hw_features_vendor_filter,
        extra_twister_flags=app.config.zephyr_hw_features_twister_extra_flags,
    )

    # Preserve existing docnames when reloading the catalog
    existing_boards = app.env.domaindata.get("zephyr", {}).get("boards", {})
    new_boards = board_catalog["boards"]
    for board_name, board_data in new_boards.items():
        if board_name in existing_boards and "docname" in existing_boards[board_name]:
            board_data["docname"] = existing_boards[board_name]["docname"]

    app.env.domaindata["zephyr"]["boards"] = new_boards
    app.env.domaindata["zephyr"]["shields"] = board_catalog["shields"]
    app.env.domaindata["zephyr"]["vendors"] = board_catalog["vendors"]
    app.env.domaindata["zephyr"]["socs"] = board_catalog["socs"]
    app.env.domaindata["zephyr"]["archs"] = board_catalog["archs"]
    app.env.domaindata["zephyr"]["runners"] = board_catalog["runners"]


def setup(app):
    app.add_config_value("zephyr_breathe_insert_related_samples", False, "env")
    app.add_config_value("zephyr_generate_hw_features", False, "env")
    app.add_config_value("zephyr_hw_features_vendor_filter", [], "env", types=[list[str]])
    app.add_config_value("zephyr_hw_features_twister_extra_flags", [], "env", types=[list[str]])

    app.add_domain(ZephyrDomain)

    app.add_transform(ConvertCodeSampleNode)
    app.add_transform(ConvertCodeSampleCategoryNode)
    app.add_transform(ConvertBoardNode)
    app.add_transform(ConvertSubsystemNode)
    app.add_transform(ConvertDriverNode)

    app.add_post_transform(ProcessCodeSampleListingNode)
    app.add_post_transform(CodeSampleCategoriesTocPatching)
    app.add_post_transform(ProcessRelatedCodeSamplesNode)
    app.add_post_transform(ProcessSubsystemNodes)

    app.connect(
        "builder-inited",
        (lambda app: app.config.html_static_path.append(RESOURCES_DIR.as_posix())),
    )
    app.connect("builder-inited", load_board_catalog_into_domain)

    app.connect("html-page-context", install_static_assets_as_needed)
    app.connect("env-updated", compute_sample_categories_hierarchy)
    app.connect("env-get-outdated", outdated_subsystem_pages)
    app.connect("env-check-consistency", check_driver_pages)

    # monkey-patching of the DoxygenGroupDirective
    app.add_directive("doxygengroup", CustomDoxygenGroupDirective, override=True)

    return {
        "version": __version__,
        "parallel_read_safe": True,
        "parallel_write_safe": True,
    }
