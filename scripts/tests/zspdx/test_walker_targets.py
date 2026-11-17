#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
#
# SPDX-License-Identifier: Apache-2.0
"""Tests for the files the walker collects from the CMake codemodel's targets.

The codemodel is built by hand, standing in for the CMake file-API reply of a build.
"""

import os

import pytest
from conftest import NAMESPACE
from zspdx.cmakefileapi import (
    Codemodel,
    Config,
    ConfigTarget,
    Target,
    TargetDependency,
    TargetSource,
    TargetType,
)
from zspdx.model import ComponentPurpose, RelationshipType, SBOMComponent
from zspdx.walker import SOURCES_COMMENT, Walker, WalkerConfig


def utility_target(name, sources):
    return ConfigTarget(
        name=name,
        id=f"{name}::@0",
        target=Target(name=name, id=f"{name}::@0", type=TargetType.UTILITY, sources=sources),
    )


@pytest.fixture
def tree(tmp_path):
    """A source tree with a module holding a blob, and a build directory."""
    source_dir = tmp_path / "app"
    module_dir = source_dir / "modules" / "mymodule"
    blob = module_dir / "zephyr" / "blobs" / "firmware.bin"
    blob.parent.mkdir(parents=True)
    blob.write_bytes(b"\x00\x01")

    build_dir = tmp_path / "build"
    (build_dir / "app").mkdir(parents=True)
    for lib in ("app", "driver"):
        (build_dir / "app" / f"lib{lib}.a").write_bytes(b"!<arch>\n")
    generated = build_dir / "app" / "firmware.bin.inc"
    generated.write_text("0x00, 0x01,\n")
    rule = build_dir / "CMakeFiles" / "app_firmware.bin.inc.rule"
    rule.parent.mkdir()
    rule.write_text("")
    configured = build_dir / "index.html"
    configured.write_text("<html></html>\n")

    return {
        "source_dir": str(source_dir),
        "build_dir": str(build_dir),
        "module_dir": str(module_dir),
        "blob": str(blob),
        "generated": str(generated),
        "rule": str(rule),
        "configured": str(configured),
    }


@pytest.fixture
def walk(tree):
    """Factory walking the given targets and returning the resulting SBOM graph."""

    def _walk(cfg_targets):
        config = WalkerConfig()
        config.namespace_prefix = NAMESPACE
        config.build_dir = tree["build_dir"]
        walker = Walker(config)
        walker.setup_documents()

        module = SBOMComponent(
            name="mymodule-sources",
            purpose=ComponentPurpose.SOURCE,
            base_dir=tree["module_dir"],
            comment=SOURCES_COMMENT,
        )
        walker.sbom_graph.add_component(module, "zephyr")
        walker.component_zephyr_modules["mymodule"] = module

        walker.cm = Codemodel(
            paths_source=tree["source_dir"],
            paths_build=tree["build_dir"],
            configurations=[Config(config_targets=cfg_targets)],
        )
        walker.walk_targets()
        walker.walk_pending_sources()
        walker.walk_relationships()
        return walker.sbom_graph

    return _walk


def generator_target(tree, name="app_firmware.bin.inc"):
    """The custom target generate_inc_file_for_target() creates for the blob."""
    return utility_target(
        name,
        [
            # CMake reports the files under the top-level source directory relative to it
            TargetSource(path=os.path.relpath(tree["blob"], tree["source_dir"])),
            TargetSource(path=tree["generated"], is_generated=True),
            TargetSource(path=tree["rule"], is_generated=True),
        ],
    )


def library_target(name, dependencies=(), sources=()):
    return ConfigTarget(
        name=name,
        id=f"{name}::@0",
        target=Target(
            name=name,
            id=f"{name}::@0",
            type=TargetType.STATIC_LIBRARY,
            artifacts=[f"app/lib{name}.a"],
            sources=list(sources),
            dependencies=[TargetDependency(id=dep.id) for dep in dependencies],
        ),
    )


def generated_from(graph, target_name):
    """Paths of the files the target's build file is GENERATED_FROM, one per relationship."""
    build_file = graph.get_component(target_name).target_build_file
    return [
        file.path
        for rel in build_file.relationships
        if rel.relationship_type == RelationshipType.GENERATED_FROM
        for file in rel.to_elements
    ]


class TestUtilityDependencySources:
    """Tests for the inputs of UTILITY targets that an artifact-producing target depends on."""

    def test_embedded_blob_is_recorded_under_its_module(self, tree, walk):
        generator = generator_target(tree)
        graph = walk([library_target("app", [generator]), generator])

        blob = graph.get_file(tree["blob"])
        assert blob is not None, "embedded blob missing from the SBOM"
        assert blob.component.name == "mymodule-sources"
        assert generated_from(graph, "app") == [tree["blob"]]

    def test_blob_embedded_twice_is_related_once(self, tree, walk):
        generators = [generator_target(tree, "raw"), generator_target(tree, "compressed")]
        graph = walk([library_target("app", generators), *generators])

        assert generated_from(graph, "app") == [tree["blob"]]

    def test_generated_sources_are_left_out(self, tree, walk):
        generator = generator_target(tree)
        graph = walk([library_target("app", [generator]), generator])

        assert graph.get_file(tree["generated"]) is None
        assert graph.get_file(tree["rule"]) is None

    def test_file_written_at_configure_time_is_left_out(self, tree, walk):
        # file(WRITE) output is in the build directory without being marked as generated
        generator = utility_target("index_html_inc", [TargetSource(path=tree["configured"])])
        graph = walk([library_target("app", [generator]), generator])

        assert graph.get_file(tree["configured"]) is None

    def test_sources_of_library_dependencies_are_left_out(self, tree, walk):
        driver = library_target("driver", sources=[TargetSource(path=tree["blob"])])
        graph = walk([library_target("app", [driver]), driver])

        assert generated_from(graph, "driver") == [tree["blob"]]
        assert generated_from(graph, "app") == []

    def test_utility_target_without_dependents_contributes_nothing(self, tree, walk):
        graph = walk([library_target("app"), generator_target(tree)])

        assert graph.get_file(tree["blob"]) is None
        assert graph.get_component("app_firmware.bin.inc") is None
