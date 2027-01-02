.. _west-zephyr-ext-cmds:

Additional Zephyr extension commands
####################################

This page documents miscellaneous Zephyr :ref:`extension commands <west-extensions>`.

.. _west-boards:

Listing boards: ``west boards``
*******************************

The ``boards`` command can be used to list the boards that are supported by
Zephyr without having to resort to additional sources of information.

It can be run by typing::

  west boards

This command lists all supported boards in a default format. If you prefer to
specify the display format yourself you can use the ``--format`` (or ``-f``)
flag::

  west boards -f "{arch}:{name}"

Additional help about the formatting options can be found by running::

  west boards -h

.. _west-completion:
.. _west-shell-completion:

Shell completion scripts: ``west completion``
*********************************************

The ``completion`` extension command outputs shell completion scripts that can
then be used directly to enable shell completion for the supported shells.

It currently supports the following shells:

- bash
- zsh
- fish
- powershell (board qualifiers only)

To enable shell completion, obtain the completion script for your shell and
have it sourced:

.. tabs::

  .. group-tab:: bash

    *One-time setup*:

    .. code-block:: bash

      source <(west completion bash)

    *Permanent setup*:

    .. code-block:: bash

      west completion bash > ~/west-completion.bash; printf '\n%s\n' "source ~/west-completion.bash" >> ~/.bashrc

  .. group-tab:: zsh

    *One-time setup*:

    .. code-block:: zsh

      source <(west completion zsh)

    *Permanent setup*:

    .. code-block:: zsh

      west completion zsh > "${fpath[1]}/_west"

  .. group-tab:: fish

    *One-time setup*:

    .. code-block:: fish

      west completion fish | source

    *Permanent setup*:

    .. code-block:: fish

      west completion fish > $HOME/.config/fish/completions/west.fish

  .. group-tab:: powershell

    *One-time setup*:

    .. code-block:: powershell

      west completion powershell | Out-String | Invoke-Expression

    *Permanent setup*:

    .. code-block:: powershell

      Set-ExecutionPolicy RemoteSigned -Scope CurrentUser
      New-item -type file -force $PROFILE
      west completion powershell > $HOME/west-completion.ps1
      (Add-Content -Path $PROFILE -Value ". '{$HOME/west-completion.ps1}'")

Additional instructions are available in the command's help::

  west help completion

.. _west-zephyr-export:

Installing CMake packages: ``west zephyr-export``
*************************************************

This command registers the current Zephyr installation as a CMake
config package in the CMake user package registry.

In Windows, the CMake user package registry is found in
``HKEY_CURRENT_USER\Software\Kitware\CMake\Packages``.

In Linux and MacOS, the CMake user package registry is found in.
:file:`~/.cmake/packages`.

You may run this command when setting up a Zephyr workspace. If you do,
application CMakeLists.txt files that are outside of your workspace will be
able to find the Zephyr repository with the following:

.. code-block:: cmake

   find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})

See :zephyr_file:`share/zephyr-package/cmake` for details.

.. _west-spdx:

Software bill of materials: ``west spdx``
*****************************************

This command generates a Software Bill of Materials (SBOM) for a Zephyr build as a set of `SPDX`_
documents. It records the source files that went into the build, the build artifacts they produced,
and the relationships between them. The license and copyright of every file are scanned and filled
into the documents, together with file hashes.

.. _west-spdx-versions:

Choosing an SPDX version
------------------------

``west spdx`` can emit either of the two major SPDX specification families. SPDX 2.3 is the default;
select another version with the ``--spdx-version`` option.

SPDX 2.3 is a superset of 2.2 and adds fields such as ``PrimaryPackagePurpose``. Pick SPDX 2.x for
compatibility with tooling that does not yet understand SPDX 3; pick SPDX 3.0 or above for the
richer, machine-readable build provenance described in :ref:`west-spdx-build-profile`. SPDX 3.1
also records the size of every file (``software_artifactSize``).

.. note::

   SPDX 3.1 support is experimental: the SPDX 3.1 specification is still in development.

Generating SPDX documents
-------------------------

#. Enable :kconfig:option:`CONFIG_BUILD_OUTPUT_META` in your project, so that the build
   records what ``west spdx`` needs.

#. Build your application:

   .. code-block:: bash

      west build -d BUILD_DIR [...]

#. Generate SPDX documents using this build directory:

   .. code-block:: bash

      west spdx -d BUILD_DIR

   This generates SPDX 2.3 tag-value documents by default. To generate SPDX 2.2,
   3.0 or 3.1 documents instead, pass ``--spdx-version``:

   .. code-block:: bash

      west spdx -d BUILD_DIR --spdx-version 3.0

.. note::

   When building with :ref:`sysbuild`, make sure you target the actual application
   which you want to generate the SBOM for. For example, if the application is
   named ``hello_world``:

   .. code-block:: bash

     west build --sysbuild -d BUILD_DIR
     west spdx -d BUILD_DIR/hello_world

Output documents
----------------

The documents are written to :file:`BUILD_DIR/spdx/` (override with ``-s``). The same set of
bill-of-materials (BOM) documents is produced regardless of the SPDX version; only the file
extension differs: ``.spdx`` for the SPDX 2.x tag-value format and ``.jsonld`` for the SPDX 3.0
JSON-LD format:

- ``app``: BOM for the application source files used for the build
- ``zephyr``: BOM for the specific Zephyr source code files used for the build
- ``build``: BOM for the built output files
- ``modules-deps``: BOM for modules dependencies. Check :ref:`modules
  <modules-vulnerability-monitoring>` for more details.

For SPDX 3.0, every document declares conformance to the Core, Software and Simple Licensing
profiles, and :file:`build.jsonld` additionally declares the :ref:`Build profile
<west-spdx-build-profile>` that captures how the artifacts were produced. Element IDs are full
IRIs under the namespace prefix (``-n``), so the documents of separate builds, such as the images
of a :ref:`sysbuild <sysbuild>` build, can be combined into one graph as long as each build has its
own prefix, which the default prefix guarantees. An element defined in one document and referenced
from another, such as a source file of the ``zephyr`` document used by the build, is imported
through an ``ExternalMap`` rather than copied.

Every document names its author, The Zephyr Project unless ``--creator-name`` says otherwise, and
the generating tool together with the Zephyr version it comes from (``Creator`` lines in SPDX 2.x,
``createdBy`` and ``createdUsing`` in SPDX 3). The author's contact details, given with
``--creator-email`` and ``--creator-url``, are recorded as external identifiers of the author in
SPDX 3; SPDX 2.x has room for the e-mail address only.

Every file in the bill-of-materials is scanned so that its hashes (SHA512, SHA256 and SHA1) can be
recorded, together with its license and copyright.

Both are resolved with the third-party :command:`reuse` tool from the REUSE group, so ``west spdx``
honours every way the `REUSE specification`_ allows them to be declared: an
``SPDX-License-Identifier`` and ``SPDX-FileCopyrightText`` comment in the file itself, a
:file:`.license` file sitting next to it, or a :file:`REUSE.toml` at the root of the repository
annotating whole sets of paths at once. That last form is the only way to license a file that
cannot hold a comment of its own, binary blobs in particular.

What is found is written out as ``LicenseInfoInFile``, ``LicenseConcluded`` and
``FileCopyrightText`` (SPDX 2.x), or as the element's license and copyright properties (SPDX 3.0).

.. note::
   Copyright extraction uses heuristics that may not capture complete notice text, so
   ``FileCopyrightText`` content is best-effort. This aligns with SPDX specification recommendations.

.. _west-spdx-package-id:

Package identification
----------------------

Every package records where it came from, so that the SBOM can be matched against vulnerability
databases:

- a **supplier**, the owner of the repository the sources were checked out from: The Zephyr
  Project for Zephyr and the modules hosted under ``zephyrproject-rtos``, the repository's
  namespace otherwise.

- a **PURL** (Package URL) built from the repository the sources were checked out from, pinned to
  the release tag when the checked-out revision is tagged and to the revision itself otherwise. It
  identifies the exact tree that was built, which for a fork is the fork's own repository.

- a **CPE** (Common Platform Enumeration) name, which identifies the product and version rather
  than the checkout, and so does not depend on which remote the sources came from.

For Zephyr itself, the CPE is ``cpe:2.3:o:zephyrproject:zephyr:<version>:<update>:*:*:*:*:*:*``,
built from the version reported by Zephyr's :zephyr_file:`VERSION` file. Any ``EXTRAVERSION``
becomes the CPE ``update`` field, so a release candidate is recorded as
``cpe:2.3:o:zephyrproject:zephyr:4.4.0:rc3:*:*:*:*:*:*`` and a final release as
``cpe:2.3:o:zephyrproject:zephyr:4.4.0:-:*:*:*:*:*:*``. Both the ``zephyr`` source package and the
Zephyr entry in ``modules-deps`` carry it.

Modules are identified the same way, and can additionally declare curated references (for instance
the upstream project's CPE, when the module is a fork) in their :file:`zephyr/module.yml`. See
:ref:`modules <modules-vulnerability-monitoring>`.

Each module, and Zephyr itself, appears as two packages:

- ``<module>-sources``, in the ``zephyr`` document, lists the files of the checked-out tree that
  went into the build.

- ``<module>-deps``, in ``modules-deps``, carries no files and identifies the upstream module for
  vulnerability tracking. One is emitted for every module of the west manifest, whether or not its
  code is built.

A ``VARIANT_OF`` relationship (``hasVariant`` in SPDX 3) ties the two together, and each package
carries a comment stating its role.

.. _west-spdx-blobs:

Prebuilt libraries and embedded files
-------------------------------------

Prebuilt libraries linked into the image, such as the :ref:`binary blobs <bin-blobs>` of a vendor
HAL, are listed although no build target produces them. ``west spdx`` reads them from each
target's link command, resolving ``-lNAME`` flags against the ``-L`` search directories as the
linker does, attributes each library to the module it comes from, and links it to the target's
output with a ``STATIC_LINK`` relationship (``hasStaticLink`` in SPDX 3).

Files embedded in the image with :cmake:command:`generate_inc_file_for_target`, such as the firmware
of a Wi-Fi chip, are listed under the module or application they come from. The output of the target
that embeds them has a ``GENERATED_FROM`` relationship to each (``hasInput`` in SPDX 3).

When the library or embedded file is a blob declared in the module's :file:`zephyr/module.yml` and
fetched with :ref:`west blobs <west-blobs>`, its file entry also records the blob's version and
download URL, plus its description in SPDX 3. ``west spdx`` warns when the file's SHA256 differs from
the one the module declares.

Relationships
-------------

SPDX relationships are created to indicate dependencies between CMake build targets, build targets
that are linked together, and source files that are compiled to generate the built library files.
CMake utility targets, such as ``menuconfig`` or ``ram_report``, produce no software and get no
package, but the source files they list are related to the targets that depend on them.

The two specification families express build provenance differently:

- In **SPDX 2.x**, each generated artifact carries file-level ``GENERATED_FROM`` relationships
  pointing back at the source (and, with ``--analyze-includes``, header) files it was built from.

- In **SPDX 3.0**, that provenance is carried by the :ref:`Build profile <west-spdx-build-profile>`
  instead, using ``hasInput``/``hasOutput``/``usesTool`` relationships scoped to the ``build``
  lifecycle. Each build target's package also points at the artifact it produces, such as a
  static library or the final image, with a ``hasDistributionArtifact`` relationship.

.. _west-spdx-build-profile:

Build profile (SPDX 3.0)
------------------------

When generating SPDX 3.0 documents, ``west spdx`` populates the `SPDX 3.0 Build profile`_ so the
SBOM records not just *what* was built but *how* it was built. The information is collected
automatically from the CMake file-API, and lives in :file:`build.jsonld`.

The profile adds a ``build_Build`` element describing the overall build: its build type, the CMake
generator and build configuration, and selected environment variables such as ``BOARD`` and
``ARCH``. The toolchain (CMake, the compilers, assembler, linker and archiver) is recorded as
``Tool`` elements, each with its path and version. Build-scoped relationships then link the build to
its inputs (the source packages and compiled files), its outputs (the final image) and the tools it
used.

Each intermediate target, such as a static library, also gets its own sub-build capturing the exact
sources, tools and compile flags that produced its artifact, so any output can be traced back to how
it was built.

.. _west-spdx-reproducible:

Reproducible output
-------------------

``west spdx`` honors the `SOURCE_DATE_EPOCH`_ environment variable defined by the Reproducible
Builds project. When it is set:

- the documents record that time as their creation time instead of the current time;
- the default namespace prefix is derived from a hash of the documents instead of being random.

Running ``west spdx`` again on the same build then gives identical documents. Two separate builds
give identical documents only if they use the same paths and tools and produce identical outputs.

An empty value is ignored. Any other value must be a whole number of seconds since the Unix epoch.

For example, to date the documents with the last commit of the application:

.. code-block:: console

   SOURCE_DATE_EPOCH=$(git -C <app> log -1 --format=%ct) west spdx -d build

Command-line options
--------------------

``west spdx`` accepts these additional options:

- ``-i``, ``--init``: create the CMake file-based API query in a build directory before it is
  configured. Deprecated, and to be removed in Zephyr 5.0: a build with
  :kconfig:option:`CONFIG_BUILD_OUTPUT_META` now requests the query itself.

- ``-n PREFIX``: a prefix for the Document Namespaces that will be included in
  the generated SPDX documents. See `SPDX specification clause 6`_ for
  details. If ``-n`` is omitted, a default namespace will be generated
  according to the default format described in section 2.5 using a random UUID,
  or a UUID derived from the documents when ``SOURCE_DATE_EPOCH`` is set (see
  :ref:`west-spdx-reproducible`).

- ``-s SPDX_DIR``: specifies an alternate directory where the SPDX documents
  should be written instead of :file:`BUILD_DIR/spdx/`.

- ``--spdx-version {2.2,2.3,3.0,3.1}``: specifies which SPDX specification version to use.
  Defaults to ``2.3``. See :ref:`west-spdx-versions` for the differences between
  the versions.

- ``--analyze-includes``: in addition to recording the compiled source code
  files (e.g. ``.c``, ``.S``) in the bills-of-materials, also attempt to
  determine the specific header files that are included for each ``.c`` file.

  This takes longer, as it performs a dry run using the C compiler for each
  ``.c`` file using the same arguments that were passed to it for the actual
  build.

- ``--include-sdk``: with ``--analyze-includes``, also create a fourth SPDX
  document, :file:`sdk.spdx` (or :file:`sdk.jsonld`), which lists header files
  included from the SDK.

- ``--creator-name NAME``: the organization named as the author of the SBOM documents instead of
  The Zephyr Project, typically the manufacturer of the product the build is part of.

- ``--creator-email EMAIL`` and ``--creator-url URL``: contact details of that organization. Both
  require ``--creator-name``.

.. warning::

   The generation of SBOM documents for the ``native_sim`` platform is currently not supported.

.. _SPDX: https://spdx.dev/

.. _REUSE specification: https://reuse.software/spec/

.. _SPDX 3.0 Build profile:
   https://spdx.github.io/spdx-spec/v3.0.1/model/Build/Build/

.. _SPDX specification clause 6:
   https://spdx.github.io/spdx-spec/v2.2.2/document-creation-information/

.. _SOURCE_DATE_EPOCH: https://reproducible-builds.org/specs/source-date-epoch/

.. _west-blobs:

Working with binary blobs: ``west blobs``
*****************************************

The ``blobs`` command allows users to interact with :ref:`binary blobs
<bin-blobs>` declared in one or more :ref:`modules <modules>` via their
:ref:`module.yml <module-yml>` file.

The ``blobs`` command has three sub-commands, used to list, fetch or clean (i.e.
delete) the binary blobs themselves.

You can list binary blobs while specifying the format of the output::

  west blobs list -f '{module}: {type} {path}'

For the full set of variables available in ``-f/--format`` run
``west blobs -h``.

Fetching blobs works in a similar manner::

  west blobs fetch

Note that, as described in :ref:`the modules section <modules-bin-blobs>`,
fetched blobs are stored in a :file:`zephyr/blobs/` folder relative to the root
of the corresponding module repository.

As does deleting them::

  west blobs clean

Additionally the tool allows you to specify the modules you want to list,
fetch or clean blobs for by typing the module names as a command-line
parameter.

The argument ``--allow-regex`` can be passed ``west blobs fetch`` to restrict
the specific blobs that are fetched, by passing a regular expression::

  # For example, only download esp32 blobs, skip the other variants
  west blobs fetch hal_espressif --allow-regex 'lib/esp32/.*'

An auto-cache directory can be provided via the ``--auto-cache`` cli argument
or via the ``blobs.auto-cache`` config option. When enabled, the auto-cache
directory is automatically populated whenever a blob is missing and downloaded.

One or more additional cache directories (separated by ``;``) can be provided
in ``--cache-dirs`` cli argument or ``blobs.cache-dirs`` config option.

``west blobs fetch`` searches all configured cache directories (including the
auto-cache) for a matching blob filename. Cached files may be stored either
under their original filename or with a SHA-256 suffix (``<filename>.<sha>``).
If found, the blob is copied from the cache to the blob path; otherwise
it is downloaded from its URL(s) to the blob path.

One or more download mirrors can be configured via the ``blobs.mirrors``
config option. Its value is a JSON object that contains one or more
key-value pairs, where each key is a remote URL prefix (a string) and each
value is either a single mirror URL prefix (a string) or a list of mirror
URL prefixes (an array of strings).

A single mirror for a remote URL prefix::

  west config blobs.mirrors '{"https://github.com/": "https://example.com/github-mirror/"}'

More than one mirror for the same remote URL prefix, tried in list order::

  west config blobs.mirrors '{
    "https://github.com/": [
      "https://example.com/github1-mirror/",
      "https://example.com/github2-mirror/"
    ]
  }'

For each blob URL, every mirror whose remote URL prefix matches is tried,
ordered so that the *longest* (most specific) matching remote URL prefix is
tried first (like git's ``insteadOf``); mirrors for shorter, less specific
matches are tried afterward. Mirrors configured for the same remote URL
prefix are tried in the order they are listed. The original URL is tried
last, as a fallback if every mirror fails.

.. _west-twister:

Twister wrapper: ``west twister``
*********************************
This command is a wrapper for :ref:`twister <twister_script>`.

Twister can then be invoked via west as follows::

  west twister -help
  west twister -T tests/ztest/base

.. _west-bindesc:

Working with binary descriptors: ``west bindesc``
*************************************************

The ``bindesc`` command allows users to read :ref:`binary descriptors<binary_descriptors>`
of executable files. It currently supports ``.bin``, ``.hex``, ``.elf`` and ``.uf2`` files
as input.

You can search for a specific descriptor in an image, for example::

   west bindesc search KERNEL_VERSION_STRING build/zephyr/zephyr.bin

You can search for a custom descriptor by type and ID, for example::

   west bindesc custom_search STR 0x200 build/zephyr/zephyr.bin

You can dump all of the descriptors in an image using::

   west bindesc dump build/zephyr/zephyr.bin

You can extract the descriptor data area of the image to a file using::

   west bindesc extract

You can list all known standard descriptor names using::

   west bindesc list

You can print the offset of the descriptors inside the image using::

   west bindesc get_offset

Indexing the sources with GNU Global: ``west gtags``
****************************************************

.. important:: You must install the ``gtags`` and ``global`` programs provided
               by `GNU Global`_ to use this command.

The ``west gtags`` command lets you create a GNU Global tags file for the entire
west workspace::

  west gtags

.. _GNU Global: https://www.gnu.org/software/global/

This will create a tags file named ``GTAGS`` in the workspace :ref:`topdir
<west-workspace>` (it will also create other Global-related metadata files
named ``GPATH`` and ``GRTAGS`` in the same place).

You can then run the ``global`` command anywhere inside the
workspace to search for symbol locations using this tags file.

For example, to search for definitions of the ``arch_system_halt()`` function,
starting from the ``zephyr/drivers`` directory::

  $ cd zephyr/drivers
  $ global -x arch_system_halt
  arch_system_halt   65 ../arch/arc/core/fatal.c FUNC_NORETURN void arch_system_halt(unsigned int reason)
  arch_system_halt  455 ../arch/arm64/core/fatal.c FUNC_NORETURN void arch_system_halt(unsigned int reason)
  arch_system_halt  137 ../arch/nios2/core/fatal.c FUNC_NORETURN void arch_system_halt(unsigned int reason)
  arch_system_halt   18 ../arch/posix/core/fatal.c FUNC_NORETURN void arch_system_halt(unsigned int reason)
  arch_system_halt   17 ../arch/x86/core/fatal.c FUNC_NORETURN void arch_system_halt(unsigned int reason)
  arch_system_halt  126 ../arch/xtensa/core/fatal.c FUNC_NORETURN void arch_system_halt(unsigned int reason)
  arch_system_halt   21 ../kernel/fatal.c FUNC_NORETURN __weak void arch_system_halt(unsigned int reason)

This prints the search symbol, the line it is defined on, a relative path to
the file it is defined in, and the line itself, for all places where the symbol
is defined.

Additional tips:

- This can also be useful to search for vendor HAL function definitions.

- See the ``global`` command's manual page for more information on how to use
  this tool.

- You should run ``global``, **not** ``west global``. There is no need for a
  separate ``west global`` command since ``global`` already searches for the
  ``GTAGS`` file starting from your current working directory. This is why you
  need to run ``global`` from inside the workspace.

.. _west-patch:

Working with patches: ``west patch``
************************************

The ``patch`` command allows users to apply patches to Zephyr or Zephyr modules
in a controlled manner that makes automation and tracking easier for external applications that
use the :ref:`T2 star topology <west-t2>`. The :ref:`patches.yml <patches-yml>` file stores
metadata about patch files and fills-in the gaps between official Zephyr releases, so that users
can easily see the status of any upstreaming efforts, and determine which patches to drop before
upgrading to the next Zephyr release.

There are several sub-commands available to manage patches for Zephyr or other modules in the
workspace:

* ``apply``: apply patches listed in ``patches.yml``
* ``reverse``: reverse patches listed in ``patches.yml`` that have been previously applied
* ``clean``: remove all patches that have been applied, and reset to the manifest checkout state
* ``list``: list all patches in ``patches.yml``
* ``gh-fetch``: fetch patches from a GitHub pull request

.. code-block:: none

    west-workspace/
    └── application/
       ...
       ├── west.yml
       └── zephyr
           ├── module.yml
           ├── patches
           │   ├── bootloader
           │   │   └── mcuboot
           │   │       └── my-tweak-for-mcuboot.patch
           │   └── zephyr
           │       └── my-zephyr-change.patch
           └── patches.yml

In this example, the :ref:`west manifest <west-manifests>` file, ``west.yml``, would pin to a
specific Zephyr revision (e.g. ``v4.1.0``) and apply patches against that revision of Zephyr and
the specific revisions of other modules used in the application. However, this application needs
two changes in order to meet requirements; one for Zephyr and another for MCUBoot.

.. _patches-yml:

.. code-block:: yaml

    patches:
      - path: zephyr/my-zephyr-change.patch
        sha256sum: c676cd376a4d19dc95ac4e44e179c253853d422b758688a583bb55c3c9137035
        module: zephyr
        author: Obi-Wan Kenobi
        email: obiwan@jedi.org
        date: 2025-05-04
        upstreamable: false
        comments: |
          An application-specific change we need for Zephyr.
      - path: bootloader/mcuboot/my-tweak-for-mcuboot.patch
        sha256sum: e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855
        module: mcuboot
        author: Darth Sidious
        email: sidious@sith.org
        date: 2025-05-04
        merge-pr: https://github.com/zephyrproject-rtos/zephyr/pull/<pr-number>
        issue: https://github.com/zephyrproject-rtos/zephyr/issues/<issue-number>
        merge-status: true
        merge-commit: 1234567890abcdef1234567890abcdef12345678
        merge-date: 2025-05-06
        apply-command: git apply
        comments: |
          A change to mcuboot that has been merged already. We can remove this
          patch when we are ready to upgrade to the next Zephyr release.

In ``west patch``, a *module* is the directory where a patch is applied. It is one of:

* a path relative to the west workspace, e.g. ``bootloader/mcuboot``
* an absolute path inside the west workspace
* the name of a :ref:`Zephyr module <modules>`, e.g. ``mcuboot``

Paths are tried first. A path does not need to be a Zephyr module or a west project. But the
default commands use git, so it must be in a git repository.

Patches can easily be applied in an automated manner. For example:

.. code-block:: bash

    west init -m <manifest repo> <workspace>
    cd <workspace>
    west update
    west patch apply

When it is time to update to a newer version of Zephyr, the ``west.yml`` file can be updated to
point at the next Zephyr release, e.g. ``v4.2.0``. Patches that are no longer needed, like
``my-tweak-for-mcuboot.patch`` in the example above, can be removed from ``patches.yml`` and from
the external application repository, and then the following commands can be run.

.. code-block:: bash

    west patch clean
    west update
    west patch apply --roll-back # roll-back all patches if one does not apply cleanly

Optionally, patches can be reversed rather than cleaning all modules. This leaves non-conflicting,
unrelated edits to modules in place, but removes only the changes made by patches. This is useful
when developing patches and testing them in an application, but not wanting to clean all patches
and lose any manual edits made to the module.

.. code-block:: bash

    west patch reverse

If a patch needs to be reworked, remember to update the ``patches.yml`` file with the new SHA256
checksum.

.. code-block:: bash

    sha256sum zephyr/patches/zephyr/my-zephyr-change.patch
    7d57ca78d5214f422172cc47fed9d0faa6d97a0796c02485bff0bf29455765e9

Applying patches from every west project
----------------------------------------

By default, ``west patch`` only uses the ``patches.yml`` of the manifest repository. Use ``--all``
to use the ``zephyr/patches.yml`` of every west project:

.. code-block:: bash

    west patch apply --all
    west patch apply --all --roll-back
    west patch reverse --all

How it works:

* ``apply --all`` goes through the west projects in reverse manifest order, so the manifest
  repository goes last. ``reverse --all`` goes the other way.
* West projects that are inactive, not cloned, or have no ``patches.yml`` are skipped.
* A west project can patch any module, as set by ``module``.
* Patches for modules that are not found are skipped, with a warning.
* Only the manifest repository can patch itself. Patches for it from other west projects are
  skipped, with a warning.
* With ``--roll-back``, a failed patch cleans all modules patched so far, by all west projects.
* ``--all`` cannot be used with ``--src-module``.

It is also possible to use ``west patch gh-fetch`` to fetch patches from a GitHub pull request and
automatically create or update the ``patches.yml`` file. This can be useful when the author already
has a number of changes captured in existing upstream pull requests.

.. code-block:: bash

    west patch gh-fetch --owner zephyrproject-rtos --repo zephyr --pull-request <pr-number> \
      --module zephyr --split-commits

The above command will create the directory and file structure below, which includes patches for
each individual commit associated with the given pull request.

.. code-block:: none

    zephyr
    ├── patches
    │   ├── first-commit-from-pr.patch
    │   ├── second-commit-from-pr.patch
    │   └── third-commit-from-pr.patch
    └── patches.yml

Working with the Zephyr SDK: ``west sdk``
*****************************************

The ``west sdk`` command is a Zephyr-specific west command used to list
and install the Zephyr SDK and its toolchains.

Listing SDKs and toolchains
---------------------------

To list installed Zephyr SDKs as well as available SDK releases and
toolchains, run:

.. code-block:: console

   west sdk list

This command shows:

- Installed SDK versions
- Available SDK releases
- Toolchains included in each SDK

Installing the Zephyr SDK
-------------------------

To install the Zephyr SDK, run:

.. code-block:: console

   west sdk install

This command may run in interactive mode and prompt for SDK or
toolchain selection. When specific toolchains are provided via
``--gnu-toolchains``, the command runs non-interactively, which is
recommended for automation.

To install specific toolchains only, use the ``--gnu-toolchains`` option:

.. code-block:: console

   west sdk install --gnu-toolchains arm-zephyr-eabi riscv64-zephyr-elf

If you are unsure which toolchains you need, run ``west sdk list`` first
to see the available options and avoid downloading unnecessary
toolchains, which can save gigabytes of disk space and download time.
