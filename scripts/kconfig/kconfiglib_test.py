# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

"""Tests for the Kconfig parser."""

from kconfiglib import Kconfig


def test_template_help(tmp_path, monkeypatch):
    monkeypatch.setenv("LITERAL", "environment value")
    (tmp_path / "Kconfig.template").write_text(
        """\
config $(module)_QUEUE
    bool "Queue for $(module-str)"
    help
      Enable the $(module-str) queue.

        See $(module)_SIZE. Keep $(LITERAL) and $(shell,echo example).
"""
    )
    config = tmp_path / "Kconfig"
    config.write_text(
        """\
module-str = $(module) driver
module := A
rsource "Kconfig.template"
module := B
rsource "Kconfig.template"
"""
    )
    kconf = Kconfig(str(config))

    for module in ("A", "B"):
        node = kconf.syms[f"{module}_QUEUE"].nodes[0]
        assert node.prompt[0] == f"Queue for {module} driver"
        assert node.help == (
            f"Enable the {module} driver queue.\n\n"
            f"  See {module}_SIZE. Keep $(LITERAL) and $(shell,echo example)."
        )
