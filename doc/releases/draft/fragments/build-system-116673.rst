::area:: Build system
::pr:: 116673

::release-notes::
The :ref:`hardening tool <hardening>` (``west build -t hardenconfig``) now sources its
recommendations from a schema-validated YAML database instead of a CSV file: profiles in
:file:`scripts/kconfig/hardening.yaml` and per-subsystem ``hardening.yaml`` fragments living
next to the Kconfig files they relate to. Every recommendation now carries a rationale,
displayed in the report, and may reference CWE/CVE entries; recommendations are grouped into
profiles (``base`` and ``strict``, selectable with ``-DHARDENCONFIG_PROFILE=``); integer
recommendations can express minimum/maximum constraints; JSON output and a failing exit code
are available for CI use; and out-of-tree databases can be layered with
``-DHARDENCONFIG_EXTRA_SOURCES=``. The database is validated in CI against the actual Kconfig
tree so entries can no longer go stale.

::migration-guide::
The hardening tool's data file :file:`scripts/kconfig/hardened.csv` has been replaced by a
YAML database: profiles in :file:`scripts/kconfig/hardening.yaml` and per-subsystem
``hardening.yaml`` fragments next to the Kconfig files they relate to. Downstream forks that
patched the CSV should migrate their entries to the new format (see :ref:`hardening`); out-of-tree
recommendations no longer require patching the in-tree file at all and can instead be provided
via ``-DHARDENCONFIG_EXTRA_SOURCES=``. Note that ``CONFIG_DEBUG_COREDUMP`` was listed in the
CSV with a syntax error and was silently skipped; it is now actually checked, so
``hardenconfig`` may report it as a new finding. Three CSV entries were dropped rather than
migrated: ``CONFIG_STACK_USAGE``, which only produces build-time :file:`.su` files and does not
affect the image, and ``CONFIG_MPU_STACK_GUARD`` and ``CONFIG_BUILTIN_STACK_GUARD``, which are
mutually exclusive mechanisms arbitrated by :kconfig:option:`CONFIG_HW_STACK_PROTECTION` —
recommending both flagged the wrong one on cores with stack pointer limit registers. Enabling
:kconfig:option:`CONFIG_HW_STACK_PROTECTION`, which is still recommended, lets the architecture
pick.
