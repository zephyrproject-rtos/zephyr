.. SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
.. SPDX-License-Identifier: Apache-2.0

Vulnerabilities
***************

The following CVEs are addressed by this release:

* :cve:`2026-8718` Under embargo until 2026-08-08

* :cve:`2026-9263` Under embargo until 2026-06-28

Hardening changes
*****************

* The :ref:`hardening tool <hardening>` (``west build -t hardenconfig``) takes its
  recommendations from a validated YAML database. Each recommendation carries a rationale and may
  reference CWE and CVE entries, and recommendations are grouped into the ``base`` and ``strict``
  profiles. (:github:`116673`)

* Secure Storage reports an entry that fails authentication or is malformed with
  ``PSA_ERROR_INVALID_SIGNATURE`` or ``PSA_ERROR_DATA_CORRUPT`` instead of
  ``PSA_ERROR_GENERIC_ERROR``, and serializes the ITS operations that modify an entry.
  (:github:`118718`)

* Mbed TLS is updated to version 4.1.1 and TF-PSA-Crypto to version 1.1.1. (:github:`113047`)

Recommended actions
*******************

* Run ``west build -t hardenconfig`` on your application. ``CONFIG_DEBUG_COREDUMP`` is now
  checked and may be reported as a new finding.

* Enable :kconfig:option:`CONFIG_HW_STACK_PROTECTION` and let the architecture pick the stack
  guard mechanism; ``CONFIG_MPU_STACK_GUARD`` and ``CONFIG_BUILTIN_STACK_GUARD`` are no longer
  recommended individually.

* Handle the new ``psa_its_get*()`` error codes where ``PSA_ERROR_GENERIC_ERROR`` was checked
  before.
