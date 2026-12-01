#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
#
# SPDX-License-Identifier: Apache-2.0
"""Tests for the supplier and version the walker gives the application and build targets."""

import subprocess
from types import SimpleNamespace

import pytest
from conftest import NAMESPACE
from zspdx.model import ExternalReferenceType
from zspdx.walker import Walker, WalkerConfig

APP_REMOTE = "https://github.com/example-org/example-app"


@pytest.fixture
def app_tree(tmp_path):
    """Factory for an application directory, optionally with a VERSION file and a git remote."""

    def _tree(version=None, remote=None):
        tree = tmp_path / "app"
        tree.mkdir()
        if version:
            major, minor, patchlevel = version.split(".")
            (tree / "VERSION").write_text(
                f"VERSION_MAJOR = {major}\nVERSION_MINOR = {minor}\n"
                f"PATCHLEVEL = {patchlevel}\nVERSION_TWEAK = 0\nEXTRAVERSION =\n"
            )
        if remote:
            git = ["git", "-C", str(tree), "-c", "user.name=t", "-c", "user.email=t@t"]
            subprocess.run([*git, "init", "-q"], check=True)
            subprocess.run([*git, "remote", "add", "origin", remote], check=True)
            subprocess.run([*git, "commit", "-q", "--allow-empty", "-m", "init"], check=True)
        return tree

    return _tree


@pytest.fixture
def walker_for(tmp_path):
    """Factory for a walker whose application sources are ``app_dir``."""

    def _walker(app_dir, supplier=""):
        config = WalkerConfig()
        config.namespace_prefix = NAMESPACE
        config.build_dir = str(tmp_path / "build")
        config.supplier = supplier
        walker = Walker(config)
        walker.cm = SimpleNamespace(paths_source=str(app_dir), paths_build=config.build_dir)
        walker.setup_documents()
        walker.setup_app_component()
        return walker

    return _walker


class TestApplicationIdentity:
    def test_supplier_option_and_version_file(self, app_tree, walker_for):
        """--supplier wins over the git remote, and the VERSION file gives the version."""
        walker = walker_for(app_tree(version="1.2.3", remote=APP_REMOTE), supplier="Example Corp")
        app = walker.component_app
        assert app.supplier == "Example Corp"
        assert app.version == "1.2.3"
        assert len(app.revision) == 40
        assert [
            ref.locator
            for ref in app.external_references
            if ref.reference_type is ExternalReferenceType.PURL
        ] == [f"pkg:github/example-org/example-app@{app.revision}"]

    def test_identity_from_git(self, app_tree, walker_for):
        """Without --supplier or a VERSION file, git supplies both."""
        app = walker_for(app_tree(remote=APP_REMOTE)).component_app
        assert app.supplier == "example-org"
        assert app.version == ""
        assert len(app.revision) == 40

    def test_no_identity(self, app_tree, walker_for):
        """An application outside git without --supplier has no supplier to record."""
        app = walker_for(app_tree()).component_app
        assert app.supplier == ""
        assert app.version == ""

    def test_build_targets_inherit_app_identity(self, app_tree, walker_for):
        """Build outputs are supplied and versioned like the application that produced them."""
        walker = walker_for(app_tree(version="1.2.3", remote=APP_REMOTE), supplier="Example Corp")
        target = walker.init_config_target_component(SimpleNamespace(name="kernel"))
        app = walker.component_app
        assert (target.supplier, target.version, target.revision) == (
            app.supplier,
            app.version,
            app.revision,
        )
