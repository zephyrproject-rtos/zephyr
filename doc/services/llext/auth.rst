.. _llext_auth:

Authenticated loading
#####################

An extension is code the firmware did not ship with. Anyone who can put a file where
:c:func:`llext_load` reads it gets to run code with the full privileges of the firmware, whether
that file came in over an update channel, a file system, a network download or the debug shell.
Yes, the debug shell too.

Authenticated loading, enabled with :kconfig:option:`CONFIG_LLEXT_AUTH`, closes that door to
everyone except the parties you trust. It also lets the firmware decide, per party, what their
extensions are allowed to link against.

.. warning::

   This feature is experimental. Authentication decides which extensions may be loaded. It does
   not isolate them, and an accepted extension runs with the same privileges as the code that
   calls into it.

Overview
********

When to use it
==============

Ask yourself who can write to the place your extensions are loaded from. If the answer is "only
the firmware, and the firmware is covered by secure boot", you probably do not need this. If the
answer is longer, read on.

The typical cases look like this:

* Extensions arrive in the field, from a cloud service or an app store, and the delivery channel
  or the storage they land in could be tampered with.
* More than one party ships extensions. A device vendor, a couple of partners, maybe a
  third-party developer. Each should only ship under its own name and only use the slice of the
  firmware API it was given.
* An extension version turned out to be vulnerable, and it has to stay dead. A validly signed
  old image must not come back.

What it protects
================

.. list-table::
   :header-rows: 1
   :widths: 40 60

   * - Threat
     - Protection
   * - A modified or forged extension
     - The image signature is checked against the trust anchors built into the firmware before
       the ELF file is parsed.
   * - The storage is changed after the signature check
     - Every chunk of the ELF file is hashed during the signature check and hashed again while it
       is loaded.
   * - A partner signs an extension that claims to be another vendor's
     - Each trust anchor may only sign for the vendor names in its ``namespace``.
   * - An extension takes over a name the application looks up
     - Names can be pinned to one identity, and a loaded name is only shared with the same image.
   * - An extension links against firmware functions it was not granted
     - Linking is limited to the export groups of its trust anchor. Relocations against absolute
       symbols are refused.
   * - An extension links against another vendor's extension, or against an unverified one
     - Extensions only link against verified extensions of the allowed providers. A symbol
       exported by several of them fails the load.
   * - An older, vulnerable version is loaded again
     - The security counter of the image must reach the Security Floor, which can be raised
       persistently.

What it does not protect
========================

This part matters as much as the table above.

* **Isolation.** An accepted extension can read and write any memory the firmware can. If you
  need to confine it, that is a job for :ref:`userspace <usermode_api>`.
* **Confidentiality.** The ELF file sits unencrypted inside the signed image.
* **Firmware without the feature.** A signed image is just an ELF file behind an MCUboot header.
  A firmware built without :kconfig:option:`CONFIG_LLEXT_AUTH` rejects it as an invalid ELF
  file, but hand it the bytes after the header and it loads them without a single check. Only
  secure boot can make sure the firmware that enforces the checks is the one actually running.
* **Restoring old storage contents.** Security Floors live in PSA Internal Trusted Storage. Roll
  that storage back to an older copy and the older floors come back with it.

Concepts
********

The firmware and its extensions are built separately, often by different people at different
times. Four pieces of data tie them together.

Trust anchor
   A public key built into the firmware, plus the policy for everything it signs. Every party
   that signs extensions gets its own.

Identity
   The vendor and class UUIDs of an extension, derived by ``imgtool`` from ``--vid`` and
   ``--cid``. The vendor says who the extension belongs to. The class says what it is.

Security counter
   A number in the signed image, raised whenever a release fixes a vulnerability. The Security
   Floor of an identity is the lowest counter that may still be loaded.

ABI version
   The major and minor version of the firmware interface the extension was built against. The
   major version has to match the firmware's exactly, and the minor version may not be newer.

.. mermaid::
   :caption: Building the firmware and signing an extension
   :alt: The Policy File and the anchor public keys are compiled into the firmware. The extension
         ELF file is signed with an anchor private key into a signed image, which llext_load in
         the firmware checks against the compiled anchors.

   ---
   config:
     flowchart:
       useMaxWidth: false
   ---
   flowchart LR
       subgraph fw["Firmware build"]
           policy["Policy File<br/>(YAML)"] --> gen["gen_llext_auth_policy.py"]
           pub["Anchor public keys"] --> gen
           gen --> tables["Anchor and pin tables<br/>(read-only data)"]
       end
       subgraph ext["Extension build"]
           elf["answer.llext"] --> imgtool["imgtool sign"]
           priv["Anchor private key"] --> imgtool
           imgtool --> signed["answer.signed"]
       end
       signed --> load["llext_load()"]
       tables --> load

Deployment scenarios
====================

The Policy File is where you write down who may ship what. Most projects end up in one of these
four shapes, or a mix of them.

Single vendor
   The device vendor signs everything. One anchor with ``namespace: [vendor.example]`` and the
   export groups the extensions need will do. Pin the names the application looks up, otherwise
   a validly signed extension of one class can grab the name of another.

Vendor and partners
   Give each partner its own key and its own anchor, with the partner's vendor name in
   ``namespace`` and a narrower set of ``import_groups``. Keys leak. When a partner key does, the
   attacker can sign for that partner only, and link against that partner's Import Groups only.
   That limits what the extension can link against, not what it can reach. Code holding a
   function pointer it was handed, or an address it computed, can still call it. Remember the
   warning at the top of this page. Partner extensions tend to pick their own names, so their
   anchor usually sets ``claim_unpinned: true``.

Shared libraries
   An extension that exports symbols for others, say a codec used by several applications, is a
   provider. By default an extension only links against providers from its own namespace. To let
   partner extensions use a library signed by the device vendor, list the vendor in the
   partner anchor's ``linkable_providers``.

Retiring a vulnerable version
   Bump the security counter of the fixed release and set ``ratchet: commit`` on the anchor. Once
   the fixed version is loaded and known to work, the application calls
   :c:func:`llext_auth_commit`. From then on the vulnerable version is refused. If every device
   in the fleet has to refuse it from day one, raise ``min_counter`` in the Policy File of the
   next firmware release instead.

Getting started
***************

#. Pick the extension ABI version with :kconfig:option:`CONFIG_LLEXT_ABI_VERSION_MAJOR` and
   :kconfig:option:`CONFIG_LLEXT_ABI_VERSION_MINOR`. Adding to the firmware interface raises the
   minor version. Changing or removing anything raises the major one.

#. Write a Policy File and point :kconfig:option:`CONFIG_LLEXT_AUTH_POLICY_FILE` at it, relative
   to the application directory:

   .. code-block:: yaml

      production: true

      anchors:
        - name: vendor
          key: keys/vendor.pub.pem
          alg: ecdsa-p256-sha256
          policy:
            namespace: [vendor.example]
            import_groups: [UNASSIGNED]
            min_counter: 2
            ratchet: commit

      pins:
        answer:
          vid: vendor.example
          cid: answer

#. Build the extension as usual and sign the ELF file with ``imgtool``. The custom TLV, tagged
   :kconfig:option:`CONFIG_LLEXT_AUTH_ABI_TLV_TAG`, carries the ABI version as two little-endian
   16-bit values, major first. So ``0x01000000`` reads as version 1.0:

   .. code-block:: console

      imgtool sign --key vendor.pem --header-size 0x20 --pad-header --slot-size 0x100000 \
          --version 1.0.0 --security-counter 3 --non-bootable \
          --vid vendor.example --cid answer \
          --custom-tlv 0x00a0 0x01000000 \
          answer.llext answer.signed

   ``--vid``, ``--cid``, ``--security-counter`` and ``--non-bootable`` are mandatory. The
   ``NON_BOOTABLE`` flag keeps MCUboot from booting the image, but still sign extensions with a
   key of their own, not the firmware signing key. Leave ``--public-key-format`` at its default,
   ``hash``. The firmware picks the anchor by key hash and rejects an image that carries the full
   public key instead. The low byte of the ABI TLV tag must be ``0xa0`` or higher, and the build
   checks that for :kconfig:option:`CONFIG_LLEXT_AUTH_ABI_TLV_TAG`.

#. Load the signed image with any :c:struct:`llext_loader`, exactly as you would a plain ELF
   file. What to do with the error code is covered in `Handling a rejected load`_.

   .. code-block:: c

      struct llext_buf_loader buf_loader = LLEXT_BUF_LOADER(image, image_len);
      struct llext_load_param param = LLEXT_LOAD_PARAM_DEFAULT;
      struct llext *ext;
      int ret;

      ret = llext_load(&buf_loader.loader, "answer", &ext, &param);
      if (ret < 0) {
              LOG_ERR("answer rejected: %d", ret);
      }

How a load is checked
*********************

:c:func:`llext_load` runs every image through four stages. The ELF parser does not see a single
byte before the signature has been verified, and the extension only shows up in
:c:func:`llext_by_name` after all four have passed.

.. mermaid::
   :caption: Stages of an authenticated load
   :alt: Authenticate hashes the image and checks its signature, authorize applies the anchor
         policy, materialize loads and links the ELF file while comparing each chunk with the
         first pass, and publish makes the extension visible. Each stage can reject the load.

   ---
   config:
     flowchart:
       useMaxWidth: false
   ---
   flowchart TD
       img([Signed image]) --> auth
       auth["<b>Authenticate</b><br/>size limits, chunk hashes,<br/>anchor, signature"]
       authz["<b>Authorize</b><br/>namespace, Security Floor,<br/>ABI version, name rules"]
       mat["<b>Materialize</b><br/>load and re-hash chunks,<br/>link allowed symbols"]
       pub(["<b>Publish</b><br/>visible to llext_by_name()"])
       auth --> authz --> mat --> pub
       auth -- "damaged or untrusted image" --> rej([Rejected])
       authz -- "policy violation" --> rej
       mat -- "storage changed, link not allowed" --> rej

Authenticate
   Images with an ELF file larger than :kconfig:option:`CONFIG_LLEXT_AUTH_MAX_PAYLOAD_SIZE` are
   turned away before any hashing starts. The rest is hashed in chunks of
   :kconfig:option:`CONFIG_LLEXT_AUTH_CHUNK_SIZE` bytes, and each chunk hash is kept for later.
   The key hash in the image picks the anchor, and the signature has to verify with that
   anchor's key and algorithm. A protected TLV the firmware does not know fails the load. A field
   added by a newer signing tool should never be quietly ignored.

Authorize
   The vendor UUID must be in the anchor's ``namespace``, and the counter must reach the Security
   Floor. A pinned name takes only its pinned identity. An unpinned name needs
   ``claim_unpinned``. A name already in use is shared only with the very same image, and each
   identity is loaded at most once, so :c:func:`llext_by_identity` never has two answers.

Materialize
   The ELF file is loaded through a loader that hashes every chunk a second time and compares it
   with the first pass. Storage that changes in between fails the load. Undefined symbols resolve
   only to built-in symbols of the anchor's ``import_groups`` and to verified extensions of its
   ``linkable_providers``. A verified extension may not relocate against an absolute symbol at
   all.

Publish
   The extension joins the list of loaded extensions along with its authentication record, which
   :c:func:`llext_auth_info_get` hands back.

Configuration
*************

Development and production
==========================

.. list-table::
   :header-rows: 1
   :widths: 40 30 30

   * - Setting
     - Development
     - Production
   * - ``production`` in the Policy File
     - ``false``
     - ``true``
   * - :kconfig:option:`CONFIG_LLEXT_AUTH_PERMISSIVE`
     - Optional
     - Build error
   * - Anchor keys
     - MCUboot test keys allowed
     - Test keys are a build error
   * - :kconfig:option:`CONFIG_LLEXT_AUTH_SHELL_COMMIT`
     - Optional
     - Build warning

Permissive Mode
---------------

Nobody signs everything on day one. :kconfig:option:`CONFIG_LLEXT_AUTH_PERMISSIVE` exists for the
months in between.

Every check still runs and is logged. An extension that fails a trust or policy check, such as an
unknown key or a namespace violation, still loads, with the ``UNVERIFIED`` Trust State, and a
plain ELF file loads as unsigned. A damaged image, a changed chunk or a blown size limit still
fails, because there is no correct way to load those.

A plain ELF file goes straight to the ELF parser, with no hash, no size limit and no signature in
front of it. Permissive Mode gives no protection against a malformed one. The name rules still
apply. An unsigned image under a pinned name loads only by overriding ``NAME_DENIED``.
An unsigned image under a name that is already loaded is rejected with ``NAME_BOUND``, because
it cannot prove it is the same image.

Unverified extensions are kept away from anything that depends on trust. :c:func:`llext_by_identity`
does not find them, they cannot commit a Security Floor, and verified extensions will not link
against them. The firmware also prints a banner at boot for as long as the mode is on, which is
hard to miss and meant to be.

Choosing an algorithm
=====================

Enable the ``CONFIG_LLEXT_AUTH_ALG_*`` options for the algorithms your anchors use. ECDSA P-256
with SHA-256 is the default. It has the smallest keys and signatures, and on most devices it is
also the fastest to verify. Reach for P-384 when a security policy demands 192-bit strength, and
for RSA-PSS when the signing infrastructure only speaks RSA.

Some devices provision their trust anchors separately from the firmware. For those, an anchor
with ``psa_key_id`` verifies with a persistent key from the PSA key store instead of importing
one from the firmware image. The stored key still has to match the one in the Policy File.

Memory use
==========

Authentication keeps its state in static buffers. Only one load runs at a time, under the llext
lock, so there is one set of them.

* The chunk hashes of the image being loaded live in a table with one entry per
  :kconfig:option:`CONFIG_LLEXT_AUTH_CHUNK_SIZE` bytes of
  :kconfig:option:`CONFIG_LLEXT_AUTH_MAX_PAYLOAD_SIZE`. Each entry is 32 bytes, or 48 with P-384
  enabled. The defaults give 64 entries, 2 KiB in total.
* The read buffer holds one chunk, or the protected TLV area if that is larger. Its size is the
  larger of :kconfig:option:`CONFIG_LLEXT_AUTH_CHUNK_SIZE` and
  :kconfig:option:`CONFIG_LLEXT_AUTH_MAX_TLV_SIZE`, 1 KiB by default. Bigger chunks shrink the
  table and grow this buffer.
* The unprotected TLV area, with the key hash and the signature, has a buffer of its own of
  :kconfig:option:`CONFIG_LLEXT_AUTH_MAX_TLV_SIZE` bytes, 512 by default.

A signed image is never used in place. The checking loader declares
:c:enumerator:`LLEXT_STORAGE_TEMPORARY` storage and cannot peek, so every section is copied into
the llext heap, even when the image sits in a buffer that a plain load would use directly. Size
the heap for the whole extension.

Security Floors
***************

Without :kconfig:option:`CONFIG_LLEXT_AUTH_FLOOR`, the Security Floor of an identity is simply the
``min_counter`` of its anchor, and it moves only with a firmware update. With it, anchors that set
``ratchet: commit`` get a floor that is the higher of ``min_counter`` and the counter committed to
PSA Internal Trusted Storage, kept in one of :kconfig:option:`CONFIG_LLEXT_AUTH_FLOOR_SLOTS` slots.

Loading never raises the floor. Only :c:func:`llext_auth_commit` does, and the application picks
the moment. That is deliberate. A new version that breaks right after an update can still be
swapped for the previous one, right up until someone confirms it works and commits.

.. mermaid::
   :caption: Retiring a vulnerable version with a commit
   :alt: Version 2 with counter 2 is loaded on first boot, when no floor is stored and
         min_counter applies. It is unloaded, version 3 with counter 3 is loaded and confirmed,
         and the application commits it, storing a floor of 3. After a reboot, loading version 2
         is rejected as below the floor.

   ---
   config:
     sequence:
       useMaxWidth: false
   ---
   sequenceDiagram
       participant App as Application
       participant L as llext_load()
       participant ITS as PSA ITS
       App->>L: load v2 (counter 2)
       L->>ITS: read floor slots
       ITS-->>L: no slot for this identity
       Note over L: floor = min_counter = 2
       L-->>App: accepted
       Note over App: llext_unload(v2)
       App->>L: load v3 (counter 3)
       L-->>App: accepted
       Note over App: v3 confirmed working
       App->>ITS: llext_auth_commit(v3)
       Note over ITS: slot floor = 3
       Note over App,ITS: reboot
       App->>L: load v2 (counter 2)
       L->>ITS: read floor slots
       ITS-->>L: 3
       L-->>App: -EACCES (BELOW_FLOOR)

A floor slot that cannot be read, or that fails its integrity check, fails closed. Loads of every
identity under a ``ratchet: commit`` anchor are refused until the storage is repaired. The
alternative would let a flaky flash sector undo a commit, and that is exactly the attack the
floor exists to stop.

Handling a rejected load
************************

A rejected load returns a negative error code that says what kind of problem it was. The exact
check is in the :c:enum:`llext_auth_outcome` of the load.

.. list-table::
   :header-rows: 1
   :widths: 15 45 40

   * - Error
     - Meaning
     - Typical action
   * - ``-EBADMSG``
     - The image is damaged, unsigned, not signed by a known anchor, or its signature does not
       verify.
     - Fetch the image again and check which key signed it.
   * - ``-EACCES``
     - The image is fine, but its policy does not allow this load: namespace, name, floor, import
       group, absolute symbol or a reserved field.
     - Retrying will not help. Report the outcome to the vendor or fix the Policy File.
   * - ``-ENOEXEC``
     - The ABI version does not match, or the extension cannot be linked.
     - Rebuild against the firmware's ABI, or load the provider it depends on first.
   * - ``-EFBIG``
     - The image exceeds a size limit.
     - Raise the ``CONFIG_LLEXT_AUTH_MAX_*`` limits.
   * - ``-EIO``
     - A read, crypto or Security Floor storage operation failed.
     - Retry, or look at the storage.
   * - ``-ENOMEM``
     - Not enough llext memory.
     - Unload other extensions or raise the llext heap size.
   * - ``-ENOTSUP``
     - A load parameter that bypasses the checks, see `Limitations`_.
     - Use :c:macro:`LLEXT_LOAD_PARAM_DEFAULT`.

Error codes are coarse on purpose. When you want the exact check, for a log line or a report to
the backend, register a handler with :c:macro:`LLEXT_AUTH_EVENT_HANDLER_DEFINE`. It gets a
:c:struct:`llext_auth_event` for every load, accepted or not, with the outcome and, if the image
could be parsed, its authentication record. A commit emits one once it reaches the floor
storage, whether the write works or not. A commit refused with ``-EPERM`` or ``-ENOTSUP`` emits
none. For an image signed by an unknown key the event also carries the key hash, which makes
"who signed this?" a much shorter conversation.

Handlers run with the llext lock held. Keep them short. They must not block, and must not load,
unload or commit an extension.

.. code-block:: c

   static void auth_event(const struct llext_auth_event *evt)
   {
           LOG_INF("%s: %s", evt->name, llext_auth_outcome_str(evt->outcome));
   }

   LLEXT_AUTH_EVENT_HANDLER_DEFINE(auth_logger, auth_event);

Shell
=====

With :kconfig:option:`CONFIG_LLEXT_AUTH_SHELL`, ``llext_auth status`` lists the anchors and the
loaded extensions with their Trust State, and ``llext_auth floors`` lists the committed floors.

:kconfig:option:`CONFIG_LLEXT_AUTH_SHELL_COMMIT` adds ``llext_auth commit <name>``. Treat it as a
development tool. A commit cannot be undone, and on a production device that decision belongs to
the application, not to whoever happens to have a UART cable.

Policy File reference
*********************

``scripts/build/gen_llext_auth_policy.py`` turns the Policy File into read-only tables at build
time. Unknown and duplicate keys are build errors. A typo in a security policy should break the
build, not silently weaken the device.

``production``
   With ``true``, the build fails when :kconfig:option:`CONFIG_LLEXT_AUTH_PERMISSIVE` is enabled
   or when an anchor uses an in-tree MCUboot or Zephyr test key of any type, and warns when
   :kconfig:option:`CONFIG_LLEXT_AUTH_SHELL_COMMIT` is enabled. Defaults to ``false``.

``anchors``
   The trust anchors. Two anchors may not share a key or a name. Each anchor has:

   ``name``
      Name reported by :c:func:`llext_auth_anchor_name` and in the logs.

   ``key``
      Public key in PEM format, relative to the Policy File.

   ``alg``
      ``ecdsa-p256-sha256``, ``ecdsa-p384-sha384``, ``rsa3072-pss-sha256`` or
      ``rsa2048-pss-sha256``.

   ``psa_key_id``
      Optional persistent PSA key ID to verify with.

   ``policy``
      ``namespace``
         Required list of vendor names, as passed to ``--vid``, that the anchor may sign for.
         Two anchors may not list the same vendor name.

      ``import_groups``
         :ref:`Export groups <llext_symbol_groups>` of built-in symbols the extension may link
         against. ``UNASSIGNED`` stands for symbols exported without a group. Defaults to none.

      ``linkable_providers``
         Vendor names whose verified extensions the extension may link against. Defaults to
         ``namespace``.

      ``min_counter``
         Lowest accepted security counter. Defaults to 0.

      ``ratchet``
         ``commit`` lets :c:func:`llext_auth_commit` raise the Security Floor of the anchor's
         identities. Defaults to ``none``.

      ``claim_unpinned``
         Whether extensions may be loaded under names that are not pinned. Defaults to ``false``.

      ``abi_required``
         Whether the ABI version TLV is required. Defaults to ``true``.

``pins``
   Names that only the given identity, ``vid`` and ``cid``, may be loaded under.

Limitations
***********

* :c:func:`llext_find_section` returns ``-ENOTSUP`` for a signed image. Its offsets point into
  the storage, which nobody checks again after the load, so reading through them could return
  data that was never verified.
* The ``pre_located`` and ``section_detached`` load parameters, and ``relocate_local`` set to
  ``false``, are rejected with ``-ENOTSUP``. The first two would use the ELF file in place and
  walk right past the checking loader. The last one skips linking, and with it the Import Group
  checks.
* The trust anchors are fixed at build time. Adding or revoking one takes a firmware update.
* A corrupt Security Floor slot can only be repaired by erasing the storage. There is no recovery
  API yet.
