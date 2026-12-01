# Copyright (c) 2020, 2021 The Linux Foundation
#
# SPDX-License-Identifier: Apache-2.0

import hashlib
import logging
import os
import tempfile
import uuid
from dataclasses import dataclass
from datetime import datetime

from packaging.version import Version

from zspdx.scanner import ScannerConfig, scan_sbom_graph
from zspdx.version import SPDX_VERSION_2_3
from zspdx.walker import Walker, WalkerConfig

_logger = logging.getLogger(__name__)

# Base of the default document namespaces. It is intentionally _not_ an actual
# URL where the documents will be stored.
DEFAULT_NAMESPACE_BASE = "http://spdx.org/spdxdocs/zephyr"


# SBOMConfig contains settings that will be passed along to the various
# SBOM maker subcomponents.
@dataclass(eq=True)
class SBOMConfig:
    # prefix for Document namespaces; should not end with "/"; a default one
    # is generated if empty
    namespace_prefix: str = ""

    # location of build directory
    build_dir: str = ""

    # location of SPDX document output directory
    spdx_dir: str = ""

    # SPDX specification version to use
    spdx_version: Version = SPDX_VERSION_2_3

    # should also analyze for included header files?
    analyze_includes: bool = False

    # should also add an SPDX document for the SDK?
    include_sdk: bool = False

    # organization credited as the SBOM creator instead of The Zephyr Project,
    # and its contact details
    creator_name: str = ""
    creator_email: str = ""
    creator_url: str = ""

    # creation time to record in the documents; the current time if None
    created: datetime | None = None

    # organization supplying the application and the build outputs
    supplier: str = ""


# create Cmake file-based API directories and query file
# Arguments:
#   1) build_dir: build directory
def setup_cmake_query(build_dir):
    # check that query dir exists as a directory, or else create it
    cmake_api_dir_path = os.path.join(build_dir, ".cmake", "api", "v1", "query")
    if os.path.exists(cmake_api_dir_path):
        if not os.path.isdir(cmake_api_dir_path):
            _logger.error(
                "cmake api query directory %s exists and is not a directory", cmake_api_dir_path
            )
            return False
        # directory exists, we're good
    else:
        # create the directory
        os.makedirs(cmake_api_dir_path, exist_ok=False)

    # request the codemodel (targets/sources) and toolchains-v1 (compiler ids and versions, used by
    # the SPDX 3.0 Build profile) file-based API objects by creating an empty query file for each
    for query_object in ("codemodel-v2", "toolchains-v1"):
        query_file_path = os.path.join(cmake_api_dir_path, query_object)
        if os.path.exists(query_file_path):
            if not os.path.isfile(query_file_path):
                _logger.error("cmake api query file %s exists and is not a file", query_file_path)
                return False
            # file exists, we're good
            continue
        # file doesn't exist, let's create an empty file
        with open(query_file_path, "w"):
            pass

    return True


def serialize(sbom_graph, spdx_version, output_dir):
    """
    Write the documents of an SBOM graph.

    Arguments:
        - sbom_graph: scanned SBOMGraph to serialize.
        - spdx_version: SPDX specification version to write.
        - output_dir: existing directory the documents are written to.
    Returns: True on success, False otherwise.
    """
    if spdx_version.major == 2:
        from zspdx.serializers.spdx2 import SPDX2Serializer

        serializer = SPDX2Serializer(sbom_graph, spdx_version)
    elif spdx_version.major == 3:
        from zspdx.serializers.spdx3 import SPDX3Serializer

        serializer = SPDX3Serializer(sbom_graph, spdx_version)
    else:
        _logger.error("Unsupported SPDX version: %s", spdx_version)
        return False

    return serializer.serialize(output_dir)


def default_namespace_prefix(sbom_graph, spdx_version, reproducible=False):
    """
    Return a namespace prefix for documents that were given none.

    Arguments:
        - sbom_graph: scanned SBOMGraph the documents are serialized from.
        - spdx_version: SPDX specification version of the documents.
        - reproducible: derive the prefix from the documents instead of
          picking a random one.
    Returns: prefix with a random UUID when reproducible is False. Otherwise,
             the UUID is derived from the documents serialized with a fixed
             placeholder prefix, so identical documents always get the same
             prefix and documents that differ in any way do not share one.
             None if the documents cannot be serialized.
    """
    if not reproducible:
        return f"{DEFAULT_NAMESPACE_BASE}-{uuid.uuid4()}"

    digest = hashlib.sha256()
    saved_prefix = sbom_graph.namespace_prefix
    sbom_graph.namespace_prefix = DEFAULT_NAMESPACE_BASE
    try:
        with tempfile.TemporaryDirectory() as tmp_dir:
            if not serialize(sbom_graph, spdx_version, tmp_dir):
                return None
            for name in sorted(os.listdir(tmp_dir)):
                with open(os.path.join(tmp_dir, name), "rb") as f:
                    data = f.read()
                digest.update(f"{name}\0{len(data)}\0".encode())
                digest.update(data)
    finally:
        sbom_graph.namespace_prefix = saved_prefix

    namespace = uuid.uuid5(uuid.NAMESPACE_URL, DEFAULT_NAMESPACE_BASE)
    return f"{DEFAULT_NAMESPACE_BASE}-{uuid.uuid5(namespace, digest.hexdigest())}"


# main entry point for SBOM maker
# Arguments:
#   1) cfg: SBOMConfig
def make_spdx(cfg):
    # report any odd configuration settings
    if cfg.analyze_includes and not cfg.include_sdk:
        _logger.warning(
            "config: requested to analyze includes but not to generate SDK SPDX document;"
        )
        _logger.warning(
            "config: will proceed but will discard detected includes for SDK header files"
        )

    # set up walker configuration
    walker_cfg = WalkerConfig()
    walker_cfg.namespace_prefix = cfg.namespace_prefix
    walker_cfg.build_dir = cfg.build_dir
    walker_cfg.analyze_includes = cfg.analyze_includes
    walker_cfg.include_sdk = cfg.include_sdk
    walker_cfg.creator_name = cfg.creator_name
    walker_cfg.creator_email = cfg.creator_email
    walker_cfg.creator_url = cfg.creator_url
    walker_cfg.supplier = cfg.supplier

    # make and run the walker
    w = Walker(walker_cfg)
    sbom_graph = w.collect_sbom_graph()
    if not sbom_graph:
        _logger.error("SPDX walker failed; bailing")
        return False
    if cfg.created is not None:
        sbom_graph.created = cfg.created

    # set up scanner configuration
    scanner_cfg = ScannerConfig()

    # scan SBOM graph
    scan_sbom_graph(scanner_cfg, sbom_graph)

    if not sbom_graph.namespace_prefix:
        sbom_graph.namespace_prefix = default_namespace_prefix(
            sbom_graph, cfg.spdx_version, cfg.created is not None
        )
        if not sbom_graph.namespace_prefix:
            _logger.error("unable to derive the namespace prefix; bailing")
            return False

    return serialize(sbom_graph, cfg.spdx_version, cfg.spdx_dir)
