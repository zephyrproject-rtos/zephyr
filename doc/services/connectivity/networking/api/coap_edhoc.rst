.. _coap_edhoc_interface:

EDHOC Support (RFC 9528)
########################

.. contents::
    :local:
    :depth: 2

Overview
========

The Zephyr CoAP library provides server-side support for Ephemeral
Diffie-Hellman Over COSE (EDHOC) as specified in :rfc:`9528`. EDHOC is a
lightweight authenticated key exchange that establishes an OSCORE security
context (see :ref:`coap_oscore_interface`) between a client (initiator) and a
server (responder).

The server exposes the **EDHOC over CoAP transport** at ``/.well-known/edhoc``
(:rfc:`9528` Appendix A.2), carrying the forward message flow.
On completion an OSCORE security context is derived and installed, which the
client then uses with ordinary OSCORE requests (see :ref:`coap_oscore_interface`).
Only services defined with :c:macro:`COAP_SERVICE_DEFINE_OSCORE` expose the
transport.

.. note::

   EDHOC support is experimental (:ref:`api_lifecycle_experimental`). It
   supports EDHOC method 3 (static Diffie-Hellman authentication on both
   sides) and cipher suites 2 and 3 (P-256, SHA-256, AES-CCM). The reverse
   message flow (:rfc:`9528` Appendix A.2.2), ``message_4``, the EDHOC + OSCORE
   combined request (:rfc:`9668`) and client-side EDHOC are not provided. A single
   trusted initiator certificate is supported. Validation of initiator
   certificates against a CA is not supported.

The cryptographic handshake is performed by the ``uoscore-uedhoc`` module
(:kconfig:option:`CONFIG_UEDHOC`). The credentials are loaded from Zephyr TLS
credential storage (sec_tag) and selected with
:c:func:`coap_edhoc_set_sec_tag_config`.

Configuration
=============

Enable EDHOC support with the following Kconfig options:

.. code-block:: cfg

   CONFIG_COAP_SERVER=y
   CONFIG_COAP_OSCORE=y
   CONFIG_UEDHOC=y
   CONFIG_ZCBOR=y
   CONFIG_ZCBOR_CANONICAL=y
   CONFIG_TLS_CREDENTIALS=y
   CONFIG_MBEDTLS_X509_CRT_PARSE_C=y
   CONFIG_COAP_EDHOC=y

:kconfig:option:`CONFIG_COAP_EDHOC` enables the responder and its ``/.well-known/edhoc``
transport. The other options are its direct dependencies. Their own dependencies have to be
enabled as well, for example :kconfig:option:`CONFIG_UOSCORE` for
:kconfig:option:`CONFIG_COAP_OSCORE`. Additional options:

- :kconfig:option:`CONFIG_COAP_EDHOC_MAX_HANDSHAKES`: Number of concurrent
  EDHOC handshakes.
- :kconfig:option:`CONFIG_COAP_EDHOC_SESSION_LIFETIME_MS`: Lifetime of an
  incomplete EDHOC session.
- :kconfig:option:`CONFIG_COAP_EDHOC_OSCORE_CTX_LIFETIME_MS`: Idle lifetime of
  an EDHOC-derived OSCORE context.
- :kconfig:option:`CONFIG_COAP_EDHOC_MAX_CERT_SIZE`: Maximum size of a DER
  certificate fetched from sec_tag storage. Larger values increase EDHOC
  credential buffer and stack usage.

Credentials
===========

The responder identity and the trusted initiator credentials are loaded from
Zephyr TLS credential storage (sec_tag). Register the responder's X.509
certificate and P-256 private key, and the trusted initiator's certificate, with
:c:func:`tls_credential_add`, then select them with
:c:func:`coap_edhoc_set_sec_tag_config`:

.. code-block:: c

   #define RESPONDER_TAG 1 /* Example, any unused sec_tag_t value */
   #define INITIATOR_TAG 2 /* Example, must differ from RESPONDER_TAG */

   static const struct coap_edhoc_sec_tag_config edhoc_cfg = {
           .responder_sec_tag = RESPONDER_TAG,
           .initiator_sec_tag = INITIATOR_TAG,
   };

   tls_credential_add(RESPONDER_TAG, TLS_CREDENTIAL_PUBLIC_CERTIFICATE,
                      responder_cert_der, sizeof(responder_cert_der));
   tls_credential_add(RESPONDER_TAG, TLS_CREDENTIAL_PRIVATE_KEY,
                      responder_key_der, sizeof(responder_key_der));
   tls_credential_add(INITIATOR_TAG, TLS_CREDENTIAL_CA_CERTIFICATE,
                      initiator_cert_der, sizeof(initiator_cert_der));

   coap_edhoc_set_sec_tag_config(&edhoc_cfg);

The server fetches the DER material, parses the certificates and the SEC1 or
PKCS#8 private key with Mbed TLS, extracts the static Diffie-Hellman keys,
wraps each certificate as ``CRED`` and derives ``ID_CRED`` from the COSE x5t
certificate thumbprint. Keys other than P-256, and a private key that does not
belong to the responder certificate, are rejected. Until a configuration is
installed the handshake cannot complete. Pass ``NULL`` to
:c:func:`coap_edhoc_set_sec_tag_config` to clear it.
Per :rfc:`9528` Appendix A.1 the responder uses OSCORE Sender ID = ``C_I`` and
Recipient ID = ``C_R``. The server binds to one responder identity and one
trusted initiator identity, with P-256 keys in DER/X.509 credentials.

Derived contexts
================

On completion of ``message_3`` the derived OSCORE context is added to the same
pool as contexts created with :c:func:`coap_oscore_context_add`, so
:kconfig:option:`CONFIG_COAP_OSCORE_MAX_CONTEXTS` must account for both. If the
pool is full, ``message_3`` is answered with 5.03 (Service Unavailable).

An EDHOC-derived context expires after
:kconfig:option:`CONFIG_COAP_EDHOC_OSCORE_CTX_LIFETIME_MS` without a
successfully verified request. Each verified request restarts the lifetime.
Requests for an expired context are rejected with 4.01 (Unauthorized) and the
client has to run EDHOC again. Pending exchanges and observers keep using the
expired context until they end, after which its slot is reused.

A context also expires as soon as its Sender Sequence Number reaches the
AES-CCM-16-64-128 limit of 2^23-1 (:rfc:`8613#section-7.2.1`). Requests that
hit the limit are rejected with 4.01 (Unauthorized), and the client has to
run EDHOC again.

Discovery
=========

Every service defined with :c:macro:`COAP_SERVICE_DEFINE_OSCORE` or
:c:macro:`COAPS_SERVICE_DEFINE_OSCORE` serves a built-in ``/.well-known/edhoc``
resource and advertises the
``</.well-known/edhoc>;rt=core.edhoc;ed-r`` link in its ``/.well-known/core`` responses.
The entry participates in query filtering like any other resource. Applications must not
define another resource at this path on the same service.

The ``rt=core.edhoc`` query is 13 bytes long, more than the default 12-byte CoAP option
buffer, so :kconfig:option:`CONFIG_COAP_EDHOC` implies
:kconfig:option:`CONFIG_COAP_EXTENDED_OPTIONS_LEN`. If that option is disabled, requests with
this query are dropped. The handshake and unfiltered discovery still work.

Services defined with :c:macro:`COAP_SERVICE_DEFINE` cannot use OSCORE contexts, so they
neither serve nor advertise the built-in transport.

API Reference
=============

.. doxygengroup:: coap_edhoc

Limitations
===========

- Only EDHOC method 3 and cipher suites 2 and 3 are supported. Both use P-256,
  ES256 and SHA-256 and differ only in the EDHOC MAC and tag length (8 and 16
  bytes). The derived OSCORE context uses AES-CCM-16-64-128. The selected cipher
  suite is accepted when it is the first suite in ``SUITES_I`` that the server
  supports; otherwise ``message_1`` is answered with EDHOC error code 2 and
  ``SUITES_R`` listing all supported suites (:rfc:`9528#section-6.3`).
- Credentials are identified by their COSE ``x5t`` certificate thumbprint only.
  An initiator that identifies its credential with ``kid`` in ``ID_CRED_I`` is
  not recognized, although :rfc:`9528#section-8` requires support for ``kid``.
- ``message_4`` and the EDHOC + OSCORE combined request (:rfc:`9668`) are not
  supported. Requests carrying the EDHOC option are rejected as carrying an
  unrecognized critical option.
- Connection identifiers ``C_R`` are single-byte values.
- No External Authorization Data (EAD) item is supported (:rfc:`9528#section-3.8`).
  Padding and other non-critical items in ``EAD_1`` and ``EAD_3`` are ignored. A
  critical item aborts the session with an EDHOC error before ``message_2`` is
  sent, or before the OSCORE context is installed for ``EAD_3``.
