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


def git(tree, *args):
    identity = ["-c", "user.name=t", "-c", "user.email=t@t", "-c", "commit.gpgsign=false"]
    subprocess.run(["git", "-C", str(tree), *identity, *args], check=True)


@pytest.fixture
def app_tree(tmp_path):
    """Factory for an application directory, optionally with a VERSION file and a git remote."""

    def _tree(version=None, remote=None, tweak=0):
        tree = tmp_path / "app"
        tree.mkdir()
        if version:
            major, minor, patchlevel = version.split(".")
            (tree / "VERSION").write_text(
                f"VERSION_MAJOR = {major}\nVERSION_MINOR = {minor}\n"
                f"PATCHLEVEL = {patchlevel}\nVERSION_TWEAK = {tweak}\nEXTRAVERSION =\n"
            )
        if remote:
            (tree / "main.c").write_text("int main(void) { return 0; }\n")
            git(tree, "init", "-q")
            git(tree, "remote", "add", "origin", remote)
            git(tree, "add", ".")
            git(tree, "commit", "-q", "-m", "init")
        return tree

    return _tree


@pytest.fixture
def walker_for(tmp_path):
    """Factory for a walker whose application sources are ``app_dir``."""

    def _walker(app_dir, supplier="", creator_name=""):
        config = WalkerConfig()
        config.namespace_prefix = NAMESPACE
        config.build_dir = str(tmp_path / "build")
        config.supplier = supplier
        config.creator_name = creator_name
        walker = Walker(config)
        walker.cm = SimpleNamespace(paths_source=str(app_dir), paths_build=config.build_dir)
        walker.setup_documents()
        walker.setup_app_component()
        return walker

    return _walker


class TestApplicationIdentity:
    def test_supplier_option_and_version_file(self, app_tree, walker_for):
        """--supplier wins over every other source, and the VERSION file gives the version."""
        app = walker_for(
            app_tree(version="1.2.3", remote=APP_REMOTE),
            supplier="Example Corp",
            creator_name="Example Lab",
        ).component_app
        assert app.supplier == "Example Corp"
        assert app.version == "1.2.3"
        assert len(app.revision) == 40
        assert [
            ref.locator
            for ref in app.external_references
            if ref.reference_type is ExternalReferenceType.PURL
        ] == [f"pkg:github/example-org/example-app@{app.revision}"]

    def test_supplier_from_creator_name(self, app_tree, walker_for):
        """Without --supplier, --creator-name wins over the git remote."""
        app = walker_for(app_tree(remote=APP_REMOTE), creator_name="Example Corp").component_app
        assert app.supplier == "Example Corp"

    def test_identity_from_git(self, app_tree, walker_for):
        """Without --supplier, --creator-name or a VERSION file, git supplies both."""
        app = walker_for(app_tree(remote=APP_REMOTE)).component_app
        assert app.supplier == "example-org"
        assert app.version == ""
        assert len(app.revision) == 40

    def test_no_identity(self, app_tree, walker_for):
        """An application outside git, with no name passed, has no supplier to record."""
        app = walker_for(app_tree()).component_app
        assert app.supplier == ""
        assert app.version == ""

    @pytest.mark.parametrize(
        ("remote", "url"),
        [
            pytest.param(
                "https://ci:SECRET@git.example.com/org/app.git",
                "https://git.example.com/org/app.git",
                id="credentials",
            ),
            pytest.param(
                "ssh://git:SECRET@git.example.com:2222/org/app.git",
                "ssh://git@git.example.com:2222/org/app.git",
                id="ssh-password",
            ),
            pytest.param(
                "git@git.example.com:org/app.git", "git@git.example.com:org/app.git", id="scp"
            ),
            pytest.param("/srv/git/app.git", "", id="local-path"),
            pytest.param("file:///srv/git/app.git", "", id="file-url"),
            pytest.param("https://[git.example.com/org/app.git", "", id="malformed"),
        ],
    )
    def test_recorded_url(self, app_tree, walker_for, remote, url):
        """Neither credentials nor local paths in the git remote reach the document."""
        assert walker_for(app_tree(remote=remote)).component_app.url == url

    def test_remote_without_origin(self, app_tree, walker_for):
        """A sole remote is used whatever its name, but none is picked among several."""
        tree = app_tree(remote=APP_REMOTE)
        git(tree, "remote", "rename", "origin", "company")
        assert walker_for(tree).component_app.supplier == "example-org"
        git(tree, "remote", "add", "alice", "https://github.com/alice/example-app")
        assert walker_for(tree).component_app.supplier == ""

    def test_modified_tree(self, app_tree, walker_for):
        """A modified tree is not passed off as the commit it is based on."""
        tree = app_tree(remote=APP_REMOTE)
        (tree / "main.c").write_text("int main(void) { return 1; }\n")
        app = walker_for(tree).component_app
        assert app.revision.endswith("-dirty")
        assert [ref.locator for ref in app.external_references] == [
            f"pkg:github/example-org/example-app@{app.revision.removesuffix('-dirty')}"
        ]

    def test_version_tweak(self, app_tree, walker_for):
        assert walker_for(app_tree(version="1.2.3", tweak=4)).component_app.version == "1.2.3+4"

    def test_version_file_not_utf8(self, app_tree, walker_for):
        tree = app_tree(version="1.2.3")
        version_file = tree / "VERSION"
        version_file.write_bytes(b"# \xa9 Example\n" + version_file.read_bytes())
        assert walker_for(tree).component_app.version == "1.2.3"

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
