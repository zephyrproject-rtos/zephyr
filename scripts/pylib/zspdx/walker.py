# Copyright (c) 2020-2021 The Linux Foundation
#
# SPDX-License-Identifier: Apache-2.0

import logging
import os
import re
import subprocess
from dataclasses import dataclass
from urllib.parse import urlsplit, urlunsplit

import yaml
from west.util import WestNotFound, west_topdir

from zspdx.cmakecache import parse_cmake_cache_file
from zspdx.cmakefileapi import TargetType
from zspdx.cmakefileapijson import parse_reply, parse_toolchains_and_info
from zspdx.getincludes import get_c_includes
from zspdx.model import (
    BuildInfo,
    ComponentPurpose,
    ExternalReferenceType,
    RelationshipType,
    SBOMBuild,
    SBOMComponent,
    SBOMDocument,
    SBOMFile,
    SBOMGraph,
)
from zspdx.serializers.helpers import resolvable_revision

_logger = logging.getLogger(__name__)

# Organization credited as the SBOM author and as the supplier of Zephyr and its
# upstream-mirrored modules (all hosted under github.com/zephyrproject-rtos).
ZEPHYR_ORGANIZATION = "The Zephyr Project"

# Name of the tool recorded in the SPDX Creator field.
SPDX_TOOL_NAME = "Zephyr SPDX builder"

# GitHub namespace under which Zephyr mirrors its modules.
ZEPHYR_GITHUB_NAMESPACE = "zephyrproject-rtos"

# Fallback identity of the Zephyr sources when their git remote is unknown.
ZEPHYR_UPSTREAM_PURL = f"pkg:github/{ZEPHYR_GITHUB_NAMESPACE}/zephyr"

# CPE 2.3 part, vendor and product Zephyr advisories are registered under in NVD.
ZEPHYR_CPE_PREFIX = "cpe:2.3:o:zephyrproject:zephyr"

# Matches a Zephyr release tag, e.g. "v4.3.0" or "v4.4.0-rc3".
ZEPHYR_RELEASE_TAG_REGEX = r'v(?P<version>\d+\.\d+\.\d+(?:-[a-z0-9.\-]+)?)'

# Free-form notes emitted as package comments to clarify each package's role. The
# "-sources" and "-deps" packages are systematically emitted for every module, so
# the distinction (and why unused modules still appear) is spelled out here.
SOURCES_COMMENT = (
    "Source package: this component's source tree as checked out in the west "
    "workspace. Files that were compiled into the build are listed here; a "
    "component contributing no compiled files appears with no files."
)
DEPS_COMMENT = (
    "Reference-only dependency package: identifies an upstream Zephyr module "
    "(download location, and PURL/CPE where known) for supply-chain and "
    "vulnerability tracking. One is emitted for every module in the west "
    "manifest, whether or not its code is built, and it carries no files."
)
ZEPHYR_DEPS_COMMENT = (
    "Reference-only package for the Zephyr RTOS itself, the common dependency "
    "shared by every module dependency package; it carries no files."
)

# Matches a git repository URL of the form '<protocol><host>/<namespace>/<package>',
# capturing the host type (e.g. "github"), the namespace and the package name.
COMMON_GIT_URL_REGEX = (
    r'((git@|http(s)?:\/\/)(?P<type>[\w\.@]+)(\.\w+)(\/|:))'
    r'(?P<namespace>[\w,\-,\_\/]+)\/(?P<package>[\w,\-,\_]+)(.git){0,1}((\/){0,1})$'
)


def get_tool_version(tool_path):
    """Get a tool's version by running it with ``--version``.

    Used for the linker and archiver, which the CMake toolchains-v1 reply does
    not describe. Returns "" when the tool is missing or no version can be parsed.
    """
    if not tool_path or not os.path.isfile(tool_path):
        return ""

    try:
        result = subprocess.run(
            [tool_path, "--version"],
            capture_output=True,
            text=True,
            timeout=5,  # avoid hanging on a misbehaving tool
        )
        output = result.stdout or result.stderr
        if not output:
            return ""

        # parse the version from the first line of output, e.g.
        # "GNU ld (Zephyr SDK 0.17.4) 2.38" -> "2.38",
        # "cmake version 3.28.1" -> "3.28.1"
        first_line = output.strip().split('\n')[0]
        for pattern in (
            r'version\s+(\d+\.\d+(?:\.\d+)?)',
            r'\b(\d+\.\d+(?:\.\d+)?)\s*$',
            r'\b(\d+\.\d+(?:\.\d+)?)\b',
        ):
            match = re.search(pattern, first_line, re.IGNORECASE)
            if match:
                return match.group(1)
        return ""
    except (subprocess.SubprocessError, OSError) as e:
        _logger.debug(f"Could not get version for {tool_path}: {e}")
        return ""


# WalkerConfig contains configuration data for the Walker.
@dataclass(eq=True)
class WalkerConfig:
    # prefix for Document namespaces; should not end with "/"
    namespace_prefix: str = ""

    # location of build directory
    build_dir: str = ""

    # should also analyze for included header files?
    analyze_includes: bool = False

    # should also add an SPDX document for the SDK?
    include_sdk: bool = False

    # organization credited as the SBOM creator instead of The Zephyr Project,
    # and its contact details
    creator_name: str = ""
    creator_email: str = ""
    creator_url: str = ""

    # organization supplying the application and the build outputs; when empty it is
    # creator_name or, failing that, derived from the application's git remote, and
    # left unasserted if that fails too
    supplier: str = ""


# Walker is the main analysis class: it walks through the CMake codemodel,
# build files, and corresponding source and SDK files, and gathers the
# information needed to build the SBOM data.
class Walker:
    # initialize with WalkerConfig
    def __init__(self, cfg):
        super().__init__()

        # configuration - WalkerConfig
        self.cfg = cfg

        # SBOM graph container
        self.sbom_graph = SBOMGraph(namespace_prefix=cfg.namespace_prefix, build_dir=cfg.build_dir)

        # Component references for easy access
        self.component_app = None
        self.component_zephyr = None
        self.component_sdk = None
        self.component_build_targets = {}  # target_name -> SBOMComponent
        self.component_zephyr_modules = {}  # module_name -> SBOMComponent
        self.component_modules_deps = {}  # module_name -> SBOMComponent

        # Document references for easy access
        self.doc_app = None
        self.doc_zephyr = None
        self.doc_sdk = None
        self.doc_build = None
        self.doc_modules_deps = None

        # queue of pending source file paths to create, process and assign
        self.pending_sources = []

        # blob declarations from the modules' module.yml files, keyed by the
        # blob's absolute path; used to enrich matching Files with the blob's
        # provenance metadata (url, version, sha256, ...)
        self.module_blobs = {}

        # queue of pending relationship data to create, process and assign
        # Format: (from_type, from_identifier, to_type, to_identifier, relationship_type)
        # Types: "component", "file"
        self.pending_relationships = []

        # parsed CMake codemodel
        self.cm = None

        # parsed CMake toolchains-v1 reply (compiler ids and versions)
        self.toolchains = None

        # parsed CMake info (generator and version) from the file API index
        self.cmake_info = None

        # parsed CMake cache dict
        self.cmake_cache = {}

        # C compiler path from parsed CMake cache
        self.compiler_path = ""

        # SDK install path from parsed CMake cache
        self.sdk_path = ""

        # Meta file path
        self.meta_file = ""

    @staticmethod
    def _parse_git_url(url):
        """Parse a git repository URL into (host_type, namespace, package).

        Returns ``None`` when the URL does not match the common
        '<protocol><host>/<namespace>/<package>' pattern.
        """
        if not url:
            return None
        match = re.fullmatch(COMMON_GIT_URL_REGEX, url)
        if not match:
            return None
        return match.group("type"), match.group("namespace"), match.group("package")

    def _build_purl(self, url, version=None):
        parsed = self._parse_git_url(url)
        if not parsed:
            return None

        host_type, namespace, package = parsed
        purl = f'pkg:{host_type}/{namespace}/{package}'
        if version:
            # A purl version is meant to be resolved, so it carries the commit
            # rather than west's "this is not the manifest revision" suffix.
            purl += f'@{resolvable_revision(version)}'

        return purl

    def _supplier_from_url(self, url):
        """Derive an SPDX supplier organization name from a git repository URL.

        Modules mirrored under github.com/zephyrproject-rtos are supplied by the
        Zephyr Project; for any other host namespace the namespace itself is used.
        Returns "" when no supplier can be derived.
        """
        parsed = self._parse_git_url(url)
        if not parsed:
            return ""
        _host_type, namespace, _package = parsed
        if namespace == ZEPHYR_GITHUB_NAMESPACE:
            return ZEPHYR_ORGANIZATION
        return namespace

    def _apply_scm_identity(self, component, url, revision):
        """Attach supplier and a package URL derived from a module's SCM location.

        Sets ``component.supplier`` from the repository namespace when not already
        set, and adds a revision-pinned purl unless the component already carries
        one (e.g. a curated purl from the module's security metadata).
        """
        if not url:
            return
        if not component.supplier:
            supplier = self._supplier_from_url(url)
            if supplier:
                component.supplier = supplier
        has_purl = any(
            ref.reference_type == ExternalReferenceType.PURL
            for ref in component.external_references
        )
        if not has_purl:
            purl = self._build_purl(url, revision)
            if purl:
                component.add_external_reference(purl)

    @staticmethod
    def _git_output(path, *args):
        """Run a git command in ``path`` and return its stripped stdout, or "" on failure."""
        if not path or not os.path.isdir(path):
            return ""
        try:
            result = subprocess.run(
                ["git", *args],
                capture_output=True,
                text=True,
                timeout=5,  # avoid hanging on a slow or wedged repository
                cwd=path,
            )
        except (subprocess.SubprocessError, OSError) as e:
            _logger.debug(f"git {' '.join(args)} in {path} failed: {e}")
            return ""
        if result.returncode != 0:
            return ""
        return result.stdout.strip()

    @staticmethod
    def _shareable_url(url):
        """Strip from a git remote URL what must not end up in a published document.

        Drops credentials, which CI systems commonly put in the remote URL. Returns ""
        for a remote that is not a network location, e.g. a local path.
        """
        try:
            parts = urlsplit(url)
        except ValueError:  # malformed, e.g. unbalanced brackets in the host
            return ""
        if parts.scheme in ("http", "https", "ssh", "git") and parts.hostname:
            host = parts.netloc.rpartition("@")[2]
            if parts.scheme == "ssh" and parts.username:
                # the login name is part of the address, e.g. ssh://git@github.com/
                host = f"{parts.username}@{host}"
            return urlunsplit((parts.scheme, host, parts.path, "", ""))
        # scp-like form, e.g. git@github.com:zephyrproject-rtos/zephyr
        if re.match(r"[\w.-]+@[\w.-]+:", url):
            return url
        return ""

    def _scm_identity_of_tree(self, path):
        """Get the (url, revision) of the git checkout containing ``path``.

        The application is not necessarily a west project, so its provenance has to come
        from git directly. The revision ends in "-dirty" when tracked files have been
        modified. Either value is "" when it is not known.
        """
        revision = self._git_output(path, "rev-parse", "HEAD")
        if revision and self._git_output(path, "status", "--porcelain", "--untracked-files=no"):
            revision += "-dirty"

        # Without an "origin", only a sole remote says where the tree comes from.
        remotes = self._git_output(path, "remote").split()
        if "origin" in remotes:
            remote = "origin"
        elif len(remotes) == 1:
            remote = remotes[0]
        else:
            return "", revision
        return self._shareable_url(self._git_output(path, "remote", "get-url", remote)), revision

    @staticmethod
    def _read_version_file(path, with_tweak=False):
        """Read a version (e.g. "4.4.99") from the VERSION file in ``path``.

        Zephyr and Zephyr applications both describe their version with a VERSION file
        in this format, so the same reader serves the Zephyr repo and the application.
        ``with_tweak`` appends a non-zero VERSION_TWEAK, e.g. "1.2.3+4".

        Returns "" when the path is missing or the file cannot be parsed.
        """
        if not path:
            return ""
        version_file = os.path.join(path, "VERSION")
        values = {}
        try:
            with open(version_file, encoding="utf-8", errors="replace") as f:
                for line in f:
                    key, sep, val = line.partition("=")
                    if sep:
                        values[key.strip()] = val.strip()
        except OSError:
            return ""

        try:
            version = (
                f"{int(values['VERSION_MAJOR'])}"
                f".{int(values['VERSION_MINOR'])}"
                f".{int(values['PATCHLEVEL'])}"
            )
        except (KeyError, ValueError):
            return ""

        extra = values.get("EXTRAVERSION", "")
        if extra:
            version += f"-{extra}"
        tweak = values.get("VERSION_TWEAK", "")
        if with_tweak and tweak.isdecimal() and int(tweak) != 0:
            version += f"+{int(tweak)}"
        return version

    @staticmethod
    def _zephyr_cpe(version):
        """Build the CPE 2.3 name for a Zephyr version.

        CPE keeps a pre-release qualifier in its own ``update`` field, so
        "4.4.0-rc3" becomes ``...:zephyr:4.4.0:rc3:*`` and "4.3.0" keeps the
        "no update" marker, ``...:zephyr:4.3.0:-:*``. Returns "" when no version
        is known.
        """
        if not version:
            return ""
        release, _, update = version.partition("-")
        return f"{ZEPHYR_CPE_PREFIX}:{release}:{update or '-'}:*:*:*:*:*:*"

    def _zephyr_version(self, zephyr):
        """Determine the version of the Zephyr tree described by ``zephyr`` meta.

        A release tag pointing at the checked-out revision is authoritative; any
        other build is versioned by the repository's own VERSION file. Returns ""
        when neither is available.
        """
        for tag in zephyr.get("tags") or []:
            match = re.fullmatch(ZEPHYR_RELEASE_TAG_REGEX, tag)
            if match:
                return match.group("version")

        return self._read_version_file(zephyr.get("path", ""))

    def _apply_zephyr_identity(self, component, zephyr):
        """Attach the version, package URLs and CPE identifying Zephyr itself.

        The purl follows the tree's own git remote, pinned to a release tag when
        the checked-out revision carries one, and falls back to the upstream
        repository when no remote is known. The CPE identifies the product and
        version instead, and so is recorded whichever remote the sources came from.
        """
        url = zephyr.get("remote") or zephyr.get("url", "")
        if url:
            component.url = url
        if zephyr.get("revision"):
            component.revision = zephyr.get("revision")

        component.version = self._zephyr_version(zephyr)

        tags = [
            tag for tag in zephyr.get("tags") or [] if re.fullmatch(ZEPHYR_RELEASE_TAG_REGEX, tag)
        ]
        purls = [self._build_purl(url, tag) for tag in tags]
        if not purls:
            purls = [self._build_purl(url, component.revision)]
        if not any(purls):
            pin = (
                next(iter(tags), "") or resolvable_revision(component.revision) or component.version
            )
            purls = [f"{ZEPHYR_UPSTREAM_PURL}@{pin}" if pin else ZEPHYR_UPSTREAM_PURL]

        for purl in purls:
            if purl:
                component.add_external_reference(purl)

        cpe = self._zephyr_cpe(component.version)
        if cpe:
            component.add_external_reference(cpe)

    def _set_creation_metadata(self, zephyr):
        """Record SBOM creator provenance (author organization and tool version).

        Serializers read these from the graph metadata to emit the SPDX Creator
        fields, so the SBOM advertises a human/organization author alongside the
        versioned generation tool.
        """
        self.sbom_graph.metadata["creator_organization"] = (
            self.cfg.creator_name or ZEPHYR_ORGANIZATION
        )
        self.sbom_graph.metadata["creator_email"] = self.cfg.creator_email
        self.sbom_graph.metadata["creator_url"] = self.cfg.creator_url
        self.sbom_graph.metadata["tool_name"] = SPDX_TOOL_NAME
        self.sbom_graph.metadata["tool_version"] = self._read_version_file(
            (zephyr or {}).get("path", "")
        )

    # primary entry point
    def collect_sbom_graph(self):
        """
        Collect the SBOM graph from CMake codemodel and build artifacts.
        Returns SBOMGraph object containing all collected information.
        """
        # parse CMake cache file and get compiler path
        _logger.info("parsing CMake Cache file")
        self.get_cache_file()

        # check if meta file is generated
        if not self.meta_file:
            _logger.error(
                "CONFIG_BUILD_OUTPUT_META must be enabled to generate spdx files; bailing"
            )
            return None

        # parse codemodel from CMake file-based API
        _logger.info("parsing CMake file-based API codemodel")
        self.cm = self.get_codemodel()
        if not self.cm:
            _logger.error("could not parse codemodel from CMake API reply; bailing")
            return None

        # extract Build profile info; non-fatal, the profile is omitted if absent
        _logger.info("extracting build information from CMake file-based API")
        self.get_toolchains_and_info()
        self.extract_build_info()

        # set up components
        _logger.info("setting up SBOM components")
        retval = self.setup_components()
        if not retval:
            return None

        # walk through targets in codemodel to gather information
        _logger.info("walking through targets")
        self.walk_targets()

        # walk through pending sources and create corresponding files
        _logger.info("walking through pending sources files")
        self.walk_pending_sources()

        # walk through pending relationship data and create relationships
        _logger.info("walking through pending relationships")
        self.walk_relationships()

        return self.sbom_graph

    # parse cache file and pull out relevant data
    def get_cache_file(self):
        cache_file_path = os.path.join(self.cfg.build_dir, "CMakeCache.txt")
        self.cmake_cache = parse_cmake_cache_file(cache_file_path)
        if self.cmake_cache:
            self.compiler_path = self.cmake_cache.get("CMAKE_C_COMPILER", "")
            self.sdk_path = self.cmake_cache.get("ZEPHYR_SDK_INSTALL_DIR", "")
            self.meta_file = self.cmake_cache.get("KERNEL_META_PATH", "")

    # locate the CMake file-based API reply index file within the build dir
    def get_reply_index_path(self):
        cmake_reply_dir_path = os.path.join(self.cfg.build_dir, ".cmake", "api", "v1", "reply")
        if not os.path.exists(cmake_reply_dir_path):
            _logger.error(f'cmake api reply directory {cmake_reply_dir_path} does not exist')
            _logger.error(
                're-run CMake with CONFIG_BUILD_OUTPUT_META enabled so the build '
                'requests the file-based API reply'
            )
            return None
        if not os.path.isdir(cmake_reply_dir_path):
            _logger.error(
                f'cmake api reply directory {cmake_reply_dir_path} exists but is not a directory'
            )
            return None

        # find file with "index" prefix; there should only be one
        for f in os.listdir(cmake_reply_dir_path):
            if f.startswith("index"):
                return os.path.join(cmake_reply_dir_path, f)

        _logger.error(f'cmake api reply index file not found in {cmake_reply_dir_path}')
        return None

    # determine path from build dir to CMake file-based API index file, then
    # parse it and return the Codemodel
    def get_codemodel(self):
        _logger.debug("getting codemodel from CMake API reply files")

        index_file_path = self.get_reply_index_path()
        if not index_file_path:
            return None

        # parse it
        return parse_reply(index_file_path)

    # parse the toolchains-v1 reply and CMake info from the file-based API index
    def get_toolchains_and_info(self):
        _logger.debug("getting toolchains and CMake info from CMake API reply files")

        index_file_path = self.get_reply_index_path()
        if not index_file_path:
            return

        self.cmake_info, self.toolchains = parse_toolchains_and_info(index_file_path)

    def extract_build_info(self):
        """Collect global build information for the SPDX 3.0 Build profile.

        Stores the details on the graph's ``SBOMBuild`` (its ``id``, ``build_type`` and
        the detailed ``metadata`` mapping); serializers without a build vocabulary ignore
        them.
        """
        if not self.cmake_cache:
            _logger.debug("no CMake cache parsed; skipping build info extraction")
            return

        build_info: BuildInfo = {}

        # compiler paths, ids and versions: prefer toolchains-v1, fall back to cache
        if self.toolchains and self.toolchains.by_language:
            for lang, key in (("C", "c"), ("CXX", "cxx"), ("ASM", "asm")):
                build_info[f"cmake_{key}_compiler"] = self.toolchains.get_compiler_path(lang)
                build_info[f"{key}_compiler_version"] = self.toolchains.get_compiler_version(lang)
                build_info[f"{key}_compiler_id"] = self.toolchains.get_compiler_id(lang)
            # generic compiler-path key, set to the C compiler
            build_info["cmake_compiler"] = build_info.get("cmake_c_compiler", "")
        else:
            build_info["cmake_compiler"] = self.cmake_cache.get("CMAKE_C_COMPILER", "")
            build_info["cmake_cxx_compiler"] = self.cmake_cache.get("CMAKE_CXX_COMPILER", "")
            build_info["cmake_asm_compiler"] = self.cmake_cache.get("CMAKE_ASM_COMPILER", "")

        # linker, archiver, build type and target system always come from the cache
        build_info["cmake_linker"] = self.cmake_cache.get("CMAKE_LINKER", "")
        build_info["cmake_ar"] = self.cmake_cache.get("CMAKE_AR", "")
        build_info["cmake_build_type"] = self.cmake_cache.get("CMAKE_BUILD_TYPE", "")
        build_info["cmake_system_name"] = self.cmake_cache.get("CMAKE_SYSTEM_NAME", "")
        build_info["cmake_system_processor"] = self.cmake_cache.get("CMAKE_SYSTEM_PROCESSOR", "")

        # CMake generator and version from the file-API index
        if self.cmake_info:
            build_info["cmake_generator"] = self.cmake_info.generator_name
            build_info["cmake_version"] = self.cmake_info.version_string

        # build environment: Zephyr config inputs surfaced as build_environment
        environment = {}
        for var in (
            "BOARD",
            "ARCH",
            "ZEPHYR_TOOLCHAIN_VARIANT",
            "ZEPHYR_SDK_INSTALL_DIR",
            "CMAKE_BUILD_TYPE",
        ):
            value = self.cmake_cache.get(var, "")
            if value:
                environment[var] = value
        build_info["environment"] = environment

        # linker and archiver versions are not in toolchains-v1; query the tools
        for version_key, path in (
            ("linker_version", build_info["cmake_linker"]),
            ("ar_version", build_info["cmake_ar"]),
        ):
            version = get_tool_version(path)
            if version:
                build_info[version_key] = version

        # drop empty entries to keep the build_parameter output tidy
        build_info = {k: v for k, v in build_info.items() if v}
        if not build_info:
            _logger.debug("no build information available; skipping Build profile inputs")
            return

        # summarise as an SBOMBuild; build timestamps are omitted to keep builds reproducible
        self.sbom_graph.build = SBOMBuild(
            build_type=build_info.get("cmake_build_type", ""),
            metadata=build_info,
        )

    def _create_document(self, name: str, title: str = "") -> SBOMDocument:
        """Create a document with the given name and register it with SBOM data.

        ``name`` is the identifier used for the output filename, namespace and
        cross-document reference ID; ``title`` is the human-readable SPDX
        ``DocumentName`` and defaults to ``name`` when not given.
        """
        doc = SBOMDocument(name=name, title=title)
        self.sbom_graph.add_document(doc)
        return doc

    def setup_documents(self):
        """Set up all SBOM documents."""
        _logger.debug("setting up SBOM documents")

        # Create core documents. The app and zephyr documents historically carry a
        # "-sources" suffix in their DocumentName while keeping the unsuffixed
        # identifier for filename/namespace/reference purposes.
        self.doc_app = self._create_document("app", "app-sources")
        self.doc_zephyr = self._create_document("zephyr", "zephyr-sources")
        self.doc_build = self._create_document("build")
        self.doc_modules_deps = self._create_document("modules-deps")

        # SDK document is optional
        if self.cfg.include_sdk:
            self.doc_sdk = self._create_document("sdk")

    def setup_components(self):
        """Set up all SBOM components from meta file and configuration."""
        _logger.debug("setting up SBOM components")

        # First set up documents
        self.setup_documents()

        try:
            with open(self.meta_file) as file:
                content = yaml.load(file.read(), yaml.SafeLoader)
                self._set_creation_metadata(content.get("zephyr"))
                if not self.setup_zephyr_component(content["zephyr"], content["modules"]):
                    return False
        except (FileNotFoundError, yaml.YAMLError):
            _logger.error("cannot find a valid zephyr.meta required for SPDX generation; bailing")
            return False

        self.setup_app_component()

        if self.cfg.include_sdk:
            self.setup_sdk_component()

        self.setup_modules_deps_component(content["modules"], content["zephyr"])

        return True

    def setup_app_component(self):
        """Set up app sources component.

        The application is the one component ``west spdx`` cannot look up in the west
        manifest, yet a name, version and supplier for it are exactly what an SBOM
        consumer needs. Its version comes from the application's own VERSION file (the
        file Zephyr's application versioning already reads) or, failing that, from its
        git revision; its supplier comes from ``--supplier``, from ``--creator-name`` or
        from the git remote, in that order.
        """
        app_dir = self.cm.paths_source
        component = SBOMComponent(
            name="app-sources",
            purpose=ComponentPurpose.SOURCE,
            base_dir=app_dir,
        )

        app_url, app_revision = self._scm_identity_of_tree(app_dir)
        component.version = self._read_version_file(app_dir, with_tweak=True)
        if app_revision:
            component.revision = app_revision
        if app_url:
            component.url = app_url

        # An explicit --supplier always wins: only whoever runs the build knows which
        # organization is shipping the resulting firmware. That is usually the SBOM
        # creator, whose name says more than the namespace of a git remote. The remote
        # still gives the application its purl, and a supplier when no name was passed.
        component.supplier = self.cfg.supplier or self.cfg.creator_name
        self._apply_scm_identity(component, app_url, app_revision)

        if not component.supplier:
            _logger.info("no supplier for the application; pass --supplier to record one")

        self.sbom_graph.add_component(component, "app")
        self.doc_app.add_described_component(component)
        self.component_app = component

    def setup_zephyr_component(self, zephyr, modules):
        """Set up zephyr sources component and module components."""
        # relativeBaseDir is Zephyr sources topdir
        try:
            relative_base_dir = west_topdir(self.cm.paths_source)
        except WestNotFound:
            _logger.error(
                "cannot find west_topdir for CMake Codemodel sources path "
                f"{self.cm.paths_source}; bailing"
            )
            return False

        # set up zephyr sources component
        component = SBOMComponent(
            name="zephyr-sources",
            purpose=ComponentPurpose.SOURCE,
            base_dir=relative_base_dir,
        )

        # Zephyr itself is always supplied by the Zephyr Project.
        component.supplier = ZEPHYR_ORGANIZATION
        component.comment = SOURCES_COMMENT

        self._apply_zephyr_identity(component, zephyr)

        self.sbom_graph.add_component(component, "zephyr")
        self.doc_zephyr.add_described_component(component)
        self.component_zephyr = component

        # set up a source component for each module, living in the zephyr document
        for module in modules:
            module_name = module.get("name", None)
            module_path = module.get("path", None)
            # west may record the module remote as either "remote" or "url"
            module_url = module.get("remote") or module.get("url")
            module_revision = module.get("revision", None)

            if not module_name:
                _logger.error("cannot find module name in meta file; bailing")
                return False

            module_component = SBOMComponent(
                name=module_name + "-sources",
                purpose=ComponentPurpose.SOURCE,
                base_dir=module_path,
                comment=SOURCES_COMMENT,
            )

            if module_revision:
                module_component.revision = module_revision

            if module_url:
                module_component.url = module_url
                self._apply_scm_identity(module_component, module_url, module_revision)

            self.sbom_graph.add_component(module_component, "zephyr")
            self.doc_zephyr.add_described_component(module_component)
            self.component_zephyr_modules[module_name] = module_component

            self.collect_module_blobs(module_path)

        return True

    # load a module's blob declarations from its module.yml, keyed by the
    # blob's absolute path (blobs live under <module>/zephyr/blobs/, see the
    # "Binary Blobs" section of the modules documentation)
    def collect_module_blobs(self, module_path):
        for module_yml in ("module.yml", "module.yaml"):
            module_yml_path = os.path.join(module_path, "zephyr", module_yml)
            if os.path.isfile(module_yml_path):
                break
        else:
            return

        try:
            with open(module_yml_path) as f:
                meta = yaml.safe_load(f)
        except (OSError, yaml.YAMLError):
            _logger.warning(f"failed to load module metadata from {module_yml_path}", exc_info=True)
            return

        for blob in (meta or {}).get("blobs", []):
            blob_abspath = os.path.normpath(
                os.path.join(module_path, "zephyr", "blobs", blob.get("path", ""))
            )
            self.module_blobs[blob_abspath] = blob

    def setup_sdk_component(self):
        """Set up SDK sources component."""
        component = SBOMComponent(
            name="sdk-sources",
            purpose=ComponentPurpose.SOURCE,
            base_dir=self.sdk_path,
        )

        self.sbom_graph.add_component(component, "sdk")
        self.doc_sdk.add_described_component(component)
        self.component_sdk = component

    def _setup_zephyr_deps_component(self, zephyr):
        """Set up the zephyr dependency component in the modules-deps document.

        Returns the created component, or ``None`` when no zephyr metadata is
        available.
        """
        if zephyr is None:
            return None

        # no PrimaryPackagePurpose: this is a reference-only dependency package with no files
        component = SBOMComponent(name="zephyr-deps", comment=ZEPHYR_DEPS_COMMENT)
        component.supplier = ZEPHYR_ORGANIZATION
        self._apply_zephyr_identity(component, zephyr)

        self.sbom_graph.add_component(component, "modules-deps")
        self.doc_modules_deps.add_described_component(component)

        # link this dependency package to the Zephyr source package (same relation
        # the module dependency packages have with their -sources counterparts)
        self.pending_relationships.append(
            ("component", "zephyr-sources", "component", component.name, "VARIANT_OF")
        )
        return component

    def setup_modules_deps_component(self, modules, zephyr=None):
        """Set up module dependency components."""
        # the zephyr dependency component, which every module depends on
        zephyr_deps = self._setup_zephyr_deps_component(zephyr)

        for module in modules:
            module_name = module.get("name", None)
            module_security = module.get("security", None)
            module_url = module.get("remote") or module.get("url")
            module_revision = module.get("revision", None)

            if not module_name:
                _logger.error("cannot find module name in meta file; bailing")
                return False

            module_ext_ref = []
            if module_security:
                module_ext_ref = module_security.get("external-references", [])

            # set up module deps component (reference-only, no files; no purpose)
            component = SBOMComponent(name=module_name + "-deps", comment=DEPS_COMMENT)

            if module_url:
                component.url = module_url
            if module_revision:
                component.revision = module_revision

            # curated security references (CPE/purl) take precedence; the SCM
            # identity then fills in a supplier and a purl when none was provided.
            for ref in module_ext_ref:
                component.add_external_reference(ref)
            if module_url:
                self._apply_scm_identity(component, module_url, module_revision)

            self.sbom_graph.add_component(component, "modules-deps")
            self.component_modules_deps[module_name] = component

            # link this dependency package to the module's source package: the
            # checked-out sources are Zephyr's variant of the upstream dependency
            self.pending_relationships.append(
                (
                    "component",
                    module_name + "-sources",
                    "component",
                    component.name,
                    "VARIANT_OF",
                )
            )

            # each module is a dependency of the zephyr dependency component
            if zephyr_deps is not None:
                self.pending_relationships.append(
                    ("component", component.name, "component", zephyr_deps.name, "DEPENDENCY_OF")
                )

        return True

    # walk through targets and gather information
    def walk_targets(self):
        _logger.debug("walking targets from codemodel")

        # assuming just one configuration; consider whether this is incorrect
        cfg_targets = self.cm.configurations[0].config_targets
        targets_by_id = {ct.id: ct for ct in cfg_targets}
        for cfg_target in cfg_targets:
            # Skip CMake UTILITY targets (menuconfig, ram_report, run/flash/debug,
            # code-generation helpers, ...). These are phony build-system convenience
            # targets, not software components: they produce no build artifacts and
            # only add noise to the SBOM. Generated sources that end up in the
            # firmware are still captured via the artifact-producing targets that
            # compile them, and the sources of a UTILITY target via the targets
            # that depend on it.
            if cfg_target.target.type == TargetType.UTILITY:
                _logger.debug(f"  - skipping UTILITY target {cfg_target.name}")
                continue

            # build the Component for this target
            component = self.init_config_target_component(cfg_target)

            # see whether this target has any build artifacts at all
            if len(cfg_target.target.artifacts) > 0:
                # add its build file
                bf = self.add_build_file(cfg_target, component)
                if component.name == "zephyr_final":
                    component.purpose = ComponentPurpose.APPLICATION
                    # the build document's primary subject is the final image
                    self.doc_build.add_described_component(component)
                else:
                    component.purpose = ComponentPurpose.LIBRARY

                self.capture_build_metadata(cfg_target, component)

                # get its source files if build file is found
                if bf:
                    self.collect_pending_source_files(cfg_target, component, bf)
                    self.collect_linked_libraries(cfg_target, component, bf)
                    self.collect_utility_dependency_sources(
                        targets_by_id, cfg_target, component, bf
                    )
            else:
                _logger.debug(f"  - target {cfg_target.name} has no build artifacts")

            # get its target dependencies
            self.collect_target_dependencies(cfg_targets, cfg_target, component)

    # capture the per-target metadata the SPDX 3.0 Build profile needs to attribute a compiler/
    # archiver to each artifact: target type, compiled languages and per-language compile flags
    def capture_build_metadata(self, cfg_target, component):
        target = cfg_target.target
        component.metadata["target_type"] = target.type.name

        languages = set()
        compile_flags = {}
        compile_defines = {}
        for cg in target.compile_groups:
            if not cg.language:
                continue
            languages.add(cg.language)
            flags = [frag for frag in (cg.compile_command_fragments or []) if frag]
            if flags:
                compile_flags.setdefault(cg.language, []).extend(flags)
            defines = [f"-D{d.define}" for d in (cg.defines or []) if d.define]
            if defines:
                compile_defines.setdefault(cg.language, []).extend(defines)

        if languages:
            component.metadata["compile_languages"] = sorted(languages)
        if compile_flags:
            component.metadata["compile_flags"] = {
                lang: " ".join(flags) for lang, flags in compile_flags.items()
            }
        if compile_defines:
            component.metadata["compile_defines"] = {
                lang: " ".join(defs) for lang, defs in compile_defines.items()
            }

    # build a Component for the given ConfigTarget
    def init_config_target_component(self, cfg_target):
        _logger.debug(f"  - initializing Component for target: {cfg_target.name}")

        # create target Component
        component = SBOMComponent(
            name=cfg_target.name,
            base_dir=self.cm.paths_build,
        )

        # Build outputs did not exist before this build: they are supplied and versioned
        # by whoever ran it, which is what the application component already records.
        if self.component_app:
            component.supplier = self.component_app.supplier
            component.version = self.component_app.version
            component.revision = self.component_app.revision

        # add Component to SBOM data and build document
        self.sbom_graph.add_component(component, "build")
        self.component_build_targets[cfg_target.name] = component
        return component

    # create a target's build product File and add it to its Component
    # call with:
    #   1) ConfigTarget
    #   2) Component for that target
    # returns: SBOMFile
    def add_build_file(self, cfg_target, component):
        # assumes only one artifact in each target
        artifact_path = os.path.normpath(
            os.path.join(component.base_dir, cfg_target.target.artifacts[0])
        )
        _logger.debug(f"  - adding File {artifact_path}")
        _logger.debug(f"    - base_dir: {component.base_dir}")
        _logger.debug(f"    - artifacts[0]: {cfg_target.target.artifacts[0]}")

        # don't create build File if artifact path points to nonexistent file
        if not os.path.exists(artifact_path):
            _logger.debug(
                f"  - target {cfg_target.name} lists build artifact {artifact_path} "
                "but file not found after build; skipping"
            )
            return None

        # create build File
        bf = SBOMFile(path=artifact_path, relative_path=cfg_target.target.artifacts[0])
        self.sbom_graph.add_file(bf, component)

        # also set this file as the target component's build product file
        component.target_build_file = bf

        return bf

    # collect a target's source files, add to pending sources queue, and
    # create pending relationship data entry
    # call with:
    #   1) ConfigTarget
    #   2) Component for that target
    #   3) build File for that target
    def collect_pending_source_files(self, cfg_target, component, bf):
        _logger.debug("  - collecting source files and adding to pending queue")

        target_includes_set = set()

        # walk through target's sources
        for src in cfg_target.target.sources:
            _logger.debug(f"    - add pending source file and relationship for {src.path}")
            # get absolute, normalized path if we don't have it
            src_abspath = src.path
            if not os.path.isabs(src.path):
                src_abspath = os.path.join(self.cm.paths_source, src.path)
            src_abspath = os.path.normpath(src_abspath)

            # check whether it even exists
            if not (os.path.exists(src_abspath) and os.path.isfile(src_abspath)):
                _logger.debug(
                    f"  - {src_abspath} does not exist but is referenced in sources for "
                    f"target {component.name}; skipping"
                )
                continue

            # add it to pending source files queue, remembering the build
            # target that referenced it (used to assign generated/build-dir
            # files to the correct build component)
            self.pending_sources.append((src_abspath, component))

            # create relationship data: build file GENERATED_FROM source file
            self.pending_relationships.append(
                ("file", bf.path, "file", src_abspath, "GENERATED_FROM")
            )

            # collect this source file's includes
            if self.cfg.analyze_includes and self.compiler_path:
                includes = self.collect_includes(cfg_target, component, bf, src)
                for inc in includes:
                    target_includes_set.add(os.path.normpath(inc))

        # make relationships for the overall included files,
        # avoiding duplicates for multiple source files including
        # the same headers
        target_includes_list = list(target_includes_set)
        target_includes_list.sort()
        for inc in target_includes_list:
            # add it to pending source files queue, remembering the build
            # target that referenced it
            self.pending_sources.append((inc, component))

            # create relationship data: build file GENERATED_FROM include file
            self.pending_relationships.append(("file", bf.path, "file", inc, "GENERATED_FROM"))

    # collect the include files corresponding to this source file
    # call with:
    #   1) ConfigTarget
    #   2) Component for this target
    #   3) build File for this target
    #   4) TargetSource entry for this source file
    # returns: sorted list of include files for this source file
    def collect_includes(self, cfg_target, component, bf, src):
        # get the right compile group for this source file
        if len(cfg_target.target.compile_groups) < (src.compile_group_index + 1):
            _logger.debug(
                f"    - {cfg_target.target.name} has compile_group_index {src.compile_group_index} "
                f"but only {len(cfg_target.target.compile_groups)} found; "
                "skipping included files search"
            )
            return []
        cg = cfg_target.target.compile_groups[src.compile_group_index]

        # currently only doing C includes
        if cg.language != "C":
            _logger.debug(
                f"    - {cfg_target.target.name} has compile group language {cg.language} "
                "but currently only searching includes for C files; "
                "skipping included files search"
            )
            return []

        src_abspath = src.path
        if not os.path.isabs(src.path):
            src_abspath = os.path.join(self.cm.paths_source, src.path)
        return get_c_includes(self.compiler_path, os.path.normpath(src_abspath), cg)

    # collect prebuilt libraries (e.g. vendor blobs) linked into this target,
    # from the target's link command fragments. The codemodel only expresses
    # libraries built by other targets as dependencies; prebuilt libraries only
    # show up on the link command line, either as a path (libraries linked as
    # imported targets, the way hal_stm32 links most of its binary blobs) or as
    # an -lNAME / -l:FILENAME flag to be resolved against -L search directories
    # (the way hal_espressif and hal_stm32's STM32WB0 BLE stack link theirs).
    # call with:
    #   1) ConfigTarget
    #   2) Component for that target
    #   3) build File for that target
    def collect_linked_libraries(self, cfg_target, component, bf):
        lib_dirs = []
        lib_names = []
        lib_paths = []

        for fragment in cfg_target.target.link_command_fragments:
            frag = fragment.fragment.strip().strip('"')
            if not frag:
                continue
            if frag.startswith("-L"):
                # a search path; -L flags are also found in "libraries" role
                # fragments when passed through zephyr_link_libraries()
                lib_dirs.append(frag[2:].strip().strip('"'))
            elif fragment.role != "libraries":
                continue
            elif frag.startswith("-l"):
                lib_names.append(frag[2:].strip())
            elif not frag.startswith("-"):
                lib_paths.append(frag)

        candidates = []
        for path in lib_paths:
            if not os.path.isabs(path):
                path = os.path.join(self.cm.paths_build, path)
            candidates.append(os.path.normpath(path))

        # resolve -lNAME against the search directories, like the linker would;
        # names only found in the toolchain's own implicit directories (e.g.
        # -lgcc) are left out
        for name in lib_names:
            # GNU ld's -l:FILENAME form names the file verbatim, while plain
            # -lNAME expands to libNAME.a
            filename = name[1:] if name.startswith(":") else f"lib{name}.a"
            for lib_dir in lib_dirs:
                if not os.path.isabs(lib_dir):
                    lib_dir = os.path.join(self.cm.paths_build, lib_dir)
                candidate = os.path.normpath(os.path.join(lib_dir, filename))
                if os.path.isfile(candidate):
                    candidates.append(candidate)
                    break

        seen = set()
        for lib_abspath in candidates:
            if lib_abspath in seen:
                continue
            seen.add(lib_abspath)

            # libraries built by this build are already covered by the
            # target dependency relationships
            if self._is_within(lib_abspath, self.cm.paths_build):
                continue
            if not os.path.isfile(lib_abspath):
                continue

            _logger.debug(f"    - add pending linked library {lib_abspath}")
            self.pending_sources.append((lib_abspath, component))
            self.pending_relationships.append(("file", bf.path, "file", lib_abspath, "STATIC_LINK"))

    # collect the non-generated source files of the UTILITY targets this target
    # depends on, e.g. a blob embedded with generate_inc_file_for_target()
    # call with:
    #   1) all ConfigTargets from CodeModel, by ID
    #   2) this particular ConfigTarget
    #   3) Component for that target
    #   4) build File for that target
    def collect_utility_dependency_sources(self, targets_by_id, cfg_target, component, bf):
        # a file can be embedded more than once, e.g. as is and compressed
        seen = set()
        for dep in cfg_target.target.dependencies:
            dep_target = targets_by_id.get(dep.id)
            if dep_target is None or dep_target.target.type != TargetType.UTILITY:
                continue

            for src in dep_target.target.sources:
                if src.is_generated:
                    continue

                src_abspath = src.path
                if not os.path.isabs(src_abspath):
                    src_abspath = os.path.join(self.cm.paths_source, src_abspath)
                src_abspath = os.path.normpath(src_abspath)

                if src_abspath in seen:
                    continue
                seen.add(src_abspath)

                if self._is_within(src_abspath, self.cm.paths_build):
                    continue
                if not os.path.isfile(src_abspath):
                    continue

                _logger.debug(f"    - add pending source {src_abspath} of {dep_target.name}")
                self.pending_sources.append((src_abspath, component))
                self.pending_relationships.append(
                    ("file", bf.path, "file", src_abspath, "GENERATED_FROM")
                )

    # collect relationships for dependencies of this target Component
    # call with:
    #   1) all ConfigTargets from CodeModel
    #   2) this particular ConfigTarget
    #   3) Component for this Target
    def collect_target_dependencies(self, cfg_targets, cfg_target, component):
        _logger.debug(f"  - collecting target dependencies for {component.name}")

        # walk through target's dependencies
        for dep in cfg_target.target.dependencies:
            # extract dep name from its id
            dep_fragments = dep.id.split(":")
            dep_name = dep_fragments[0]
            _logger.debug(f"    - adding pending relationship for {dep_name}")

            # create relationship data between dependency components
            self.pending_relationships.append(
                ("component", component.name, "component", dep_name, "HAS_PREREQUISITE")
            )

            # if this is a target with any build artifacts (e.g. non-UTILITY),
            # also create STATIC_LINK relationship for dependency build files,
            # together with this Component's own target build file
            if len(cfg_target.target.artifacts) == 0:
                continue

            # find the filename for the dependency's build product, using the
            # codemodel (since we might not have created this dependency's
            # Component or File yet)
            dep_abspath = ""
            for ct in cfg_targets:
                if ct.name == dep_name:
                    # skip utility targets
                    if len(ct.target.artifacts) == 0:
                        continue
                    # all targets use the same base_dir, so this works
                    dep_abspath = os.path.normpath(
                        os.path.join(component.base_dir, ct.target.artifacts[0])
                    )
                    break
            if dep_abspath == "":
                continue

            # create relationship data between build files
            if component.target_build_file:
                self.pending_relationships.append(
                    ("file", component.target_build_file.path, "file", dep_abspath, "STATIC_LINK")
                )

    # walk through pending sources and create corresponding files,
    # assigning them to the appropriate Component
    def walk_pending_sources(self):
        _logger.debug("walking pending sources")

        for src_abspath, collecting_component in self.pending_sources:
            # check whether we've already seen it
            if src_abspath in self.sbom_graph.files:
                _logger.debug(f"  - {src_abspath}: already seen")
                continue

            # not yet assigned; figure out which component should own it
            owning_component = self.find_owning_component(src_abspath, collecting_component)
            if not owning_component:
                _logger.debug(
                    f"  - {src_abspath}: can't determine which component should own; skipping"
                )
                continue

            # create File and assign it to the Component
            sbom_file = SBOMFile(path=src_abspath)

            # if this file is a blob declared by its module, carry the blob's
            # provenance metadata along
            blob = self.module_blobs.get(src_abspath)
            if blob:
                sbom_file.metadata["blob"] = blob

            self.sbom_graph.add_file(sbom_file, owning_component)

    # figure out which Component should own the given file based on path
    def _is_within(self, src_abspath, base_dir):
        """True if src_abspath lives under base_dir (same common ancestor)."""
        if not base_dir:
            return False
        try:
            # Normalize both paths before commonpath: CMake can use forward
            # slashes on Windows, and paths may contain parent components.
            source = os.path.normcase(os.path.normpath(src_abspath))
            base = os.path.normcase(os.path.normpath(base_dir))
            return os.path.commonpath([source, base]) == base
        except ValueError:
            # Paths don't share a common ancestor (e.g. different drives)
            return False

    def find_owning_component(self, src_abspath, collecting_component=None):
        # Generated files live under the build directory. Every build-target
        # component shares the build directory as its base_dir, so a plain path
        # search cannot tell them apart and would assign every such file to whichever
        # build target happens to be first (e.g. "app"). Prefer the build target that
        # actually referenced this file as a source.
        if (
            collecting_component is not None
            and collecting_component.name in self.component_build_targets
            and self._is_within(src_abspath, collecting_component.base_dir)
        ):
            return collecting_component

        # Check build targets first (most specific)
        for component in self.component_build_targets.values():
            if self._is_within(src_abspath, component.base_dir):
                return component

        # Check SDK
        if (
            self.cfg.include_sdk
            and self.component_sdk
            and self._is_within(src_abspath, self.component_sdk.base_dir)
        ):
            return self.component_sdk

        # Check app sources, zephyr sources and module sources together,
        # preferring the deepest (most specific) matching base_dir. A module can
        # be nested under the application's source directory or under the zephyr
        # west topdir, so an ordered check that returned the app (or the
        # top-level zephyr) component first would misattribute a module's files.
        # Selecting the deepest base_dir instead assigns each file to its true
        # owner.
        candidates = list(self.component_zephyr_modules.values())
        if self.component_zephyr:
            candidates.append(self.component_zephyr)
        if self.component_app:
            candidates.append(self.component_app)

        best_match = None
        for component in candidates:
            if self._is_within(src_abspath, component.base_dir) and (
                best_match is None or len(component.base_dir) > len(best_match.base_dir)
            ):
                best_match = component

        return best_match

    # walk through pending relationship data and create relationships
    def walk_relationships(self):
        _logger.debug("walking pending relationships")

        for from_type, from_id, to_type, to_id, rln_type in self.pending_relationships:
            # Get from element
            from_elem = None
            if from_type == "component":
                from_elem = self.sbom_graph.get_component(from_id)
            elif from_type == "file":
                from_elem = self.sbom_graph.get_file(from_id)

            if not from_elem:
                _logger.debug(f"  - skipping relationship: {from_type}:{from_id} not found")
                continue

            # Get to element(s)
            to_elem = None
            if to_type == "component":
                to_elem = self.sbom_graph.get_component(to_id)
            elif to_type == "file":
                to_elem = self.sbom_graph.get_file(to_id)

            if not to_elem:
                _logger.debug(f"  - skipping relationship: {to_type}:{to_id} not found")
                continue

            self.sbom_graph.add_relationship(
                from_elem, to_elem, RelationshipType.from_value(rln_type)
            )

            _logger.debug(
                f"  - added relationship: {from_type}:{from_id} {rln_type} {to_type}:{to_id}"
            )
