#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
#
# SPDX-License-Identifier: Apache-2.0
"""Tests for what the zspdx serializers emit for a module dependency component."""

import pytest
from conftest import DEPS_DOCUMENT
from spdx_tools.spdx.validation.document_validator import validate_full_spdx_document
from zspdx.model import ExternalReference, ExternalReferenceType, SBOMFile
from zspdx.scanner import ScannerConfig, scan_sbom_graph

CPE = "cpe:2.3:a:vendor:product:1.2.3:*:*:*:*:*:*:*"
PURL = "pkg:github/vendor/product@1.2.3"


class TestExternalReference:
    """Tests for locator classification in the format-agnostic model."""

    @pytest.mark.parametrize(
        ("locator", "expected"),
        [
            pytest.param(CPE, ExternalReferenceType.CPE23, id="cpe"),
            pytest.param(PURL, ExternalReferenceType.PURL, id="purl"),
            pytest.param("https://example.com/product", ExternalReferenceType.OTHER, id="other"),
        ],
    )
    def test_from_locator(self, locator, expected):
        assert ExternalReference.from_locator(locator).reference_type is expected

    def test_empty_locator_rejected(self):
        with pytest.raises(ValueError):
            ExternalReference.from_locator("")


@pytest.fixture
def graph(make_graph, module_component):
    """A graph with one component carrying external references, and one without."""
    return make_graph(
        module_component("mymodule-deps", [CPE, PURL]),
        module_component("other-deps"),
    )


class TestSPDX2Serialization:
    """Tests for the SPDX 2.x tag-value output."""

    def test_document_is_valid(self, graph, spdx2_documents):
        _, documents = spdx2_documents(graph)
        assert validate_full_spdx_document(documents[DEPS_DOCUMENT]) == []

    def test_every_component_becomes_a_package(self, graph, spdx2_documents):
        """A component keeps its own name, whether or not it carries a CPE."""
        _, documents = spdx2_documents(graph)
        assert {p.name for p in documents[DEPS_DOCUMENT].packages} == {
            "mymodule-deps",
            "other-deps",
        }

    def test_external_references(self, graph, spdx2_documents):
        _, documents = spdx2_documents(graph)
        package = next(p for p in documents[DEPS_DOCUMENT].packages if p.name == "mymodule-deps")
        emitted = {
            (str(r.category.name), r.reference_type, r.locator) for r in package.external_references
        }
        assert emitted == {("SECURITY", "cpe23Type", CPE), ("PACKAGE_MANAGER", "purl", PURL)}

    def test_component_without_references(self, graph, spdx2_documents):
        _, documents = spdx2_documents(graph)
        package = next(p for p in documents[DEPS_DOCUMENT].packages if p.name == "other-deps")
        assert package.external_references == []

    def test_multiline_copyright_text_wrapped(self, make_graph, module_component, spdx2_documents):
        copyright_val = "Copyright 2026 Example A\nCopyright 2026 Example B"
        comp = module_component("copy-pkg")
        comp.copyright_text = copyright_val
        graph = make_graph(comp)
        graph.add_file(
            SBOMFile(path="/src/a.c", relative_path="a.c", copyright_text=copyright_val),
            comp,
        )
        _, documents = spdx2_documents(graph)
        doc = documents[DEPS_DOCUMENT]
        pkg = next(p for p in doc.packages if p.name == "copy-pkg")
        spdx_file = next(fl for fl in doc.files if fl.name.endswith("a.c"))
        assert "Copyright 2026 Example A" in str(pkg.copyright_text)
        assert "Copyright 2026 Example B" in str(pkg.copyright_text)
        assert "<text>" not in str(pkg.copyright_text)
        assert "Copyright 2026 Example A" in str(spdx_file.copyright_text)
        assert "<text>" not in str(spdx_file.copyright_text)


class TestSPDX3Serialization:
    """Tests for the SPDX 3.x JSON-LD output, at every supported version."""

    def test_every_component_becomes_a_package(self, graph, spdx3_documents):
        spdx, documents = spdx3_documents(graph)
        packages = [
            o for o in documents[DEPS_DOCUMENT].objects if isinstance(o, spdx.software_Package)
        ]
        assert sorted(p.name for p in packages) == ["mymodule-deps", "other-deps"]

    def test_external_identifiers(self, graph, spdx3_documents):
        spdx, documents = spdx3_documents(graph)
        package = next(
            o
            for o in documents[DEPS_DOCUMENT].objects
            if isinstance(o, spdx.software_Package) and o.name == "mymodule-deps"
        )
        emitted = {(i.externalIdentifierType, i.identifier) for i in package.externalIdentifier}
        assert emitted == {
            (spdx.ExternalIdentifierType.cpe23, CPE),
            (spdx.ExternalIdentifierType.packageUrl, PURL),
        }

    def test_component_without_references(self, graph, spdx3_documents):
        spdx, documents = spdx3_documents(graph)
        package = next(
            o
            for o in documents[DEPS_DOCUMENT].objects
            if isinstance(o, spdx.software_Package) and o.name == "other-deps"
        )
        assert package.externalIdentifier == []

    def test_copyright_text_has_no_spdx2_wrapper(
        self, make_graph, module_component, spdx3_documents
    ):
        copyright_val = "Copyright 2026 Example A\nCopyright 2026 Example B"
        comp = module_component("copy-pkg")
        comp.copyright_text = copyright_val
        graph = make_graph(comp)
        graph.add_file(
            SBOMFile(path="/src/a.c", relative_path="a.c", copyright_text=copyright_val),
            comp,
        )
        spdx, documents = spdx3_documents(graph)
        objs = documents[DEPS_DOCUMENT].objects
        pkg = next(o for o in objs if isinstance(o, spdx.software_Package) and o.name == "copy-pkg")
        file_elem = next(o for o in objs if isinstance(o, spdx.software_File) and o.name == "a.c")
        assert pkg.software_copyrightText == copyright_val
        assert file_elem.software_copyrightText == copyright_val
        assert "<text>" not in pkg.software_copyrightText
        assert "</text>" not in file_elem.software_copyrightText

    def test_scanned_copyright_has_no_spdx2_wrapper(
        self, tmp_path, monkeypatch, make_graph, module_component, spdx3_documents
    ):
        src = tmp_path / "a.c"
        src.write_text("int x;\n", encoding="utf-8")
        comp = module_component("scanned-pkg")
        comp.base_dir = str(tmp_path)
        graph = make_graph(comp)
        graph.add_file(SBOMFile(path=str(src)), comp)

        monkeypatch.setattr("zspdx.scanner.make_reuse_project", lambda *_args: None)
        monkeypatch.setattr(
            "zspdx.scanner.get_reuse_info",
            lambda *_args: ([], ["Copyright 2026 Example A", "Copyright 2026 Example B"]),
        )
        scan_sbom_graph(ScannerConfig(), graph)

        spdx, documents = spdx3_documents(graph)
        file_elem = next(
            o
            for o in documents[DEPS_DOCUMENT].objects
            if isinstance(o, spdx.software_File) and o.name == "a.c"
        )
        assert file_elem.software_copyrightText == (
            "Copyright 2026 Example A\nCopyright 2026 Example B"
        )
