# SPDX-FileCopyrightText: Måns Ansgariusson <mansgariusson@gmail.com>
# SPDX-License-Identifier: Apache-2.0

from pathlib import Path

from docutils.statemachine import StringList
from release_fragments import DOCUMENTS, load_config, load_fragments, render
from sphinx.util.docutils import SphinxDirective, switch_source_input
from sphinx.util.parsing import nested_parse_to_nodes


def run_release_fragments(directive):
    env = directive.env
    document = directive.arguments[0]
    if document not in DOCUMENTS:
        raise directive.error(f"unknown document {document!r}, expected one of {tuple(DOCUMENTS)}")

    env.note_reread()
    source = Path(env.doc2path(env.docname))
    try:
        grouped = load_fragments(source.parent / "fragments", *load_config())
    except (OSError, ValueError) as err:
        raise directive.error(str(err)) from err

    content = StringList()
    for text, line_source, lineno in render(grouped, document, source.parent.name):
        if line_source is None:
            line_source, lineno = source, directive.lineno
        content.append(text, str(line_source), max(lineno - 1, 0))

    with switch_source_input(directive.state, content):
        return nested_parse_to_nodes(directive.state, content, allow_section_headings=True)


class ReleaseFragmentsDirective(SphinxDirective):
    required_arguments = 1
    run = run_release_fragments


def setup(app):
    app.add_directive("release-fragments", ReleaseFragmentsDirective)

    return {
        "version": "0.3",
        "parallel_read_safe": True,
        "parallel_write_safe": True,
    }
