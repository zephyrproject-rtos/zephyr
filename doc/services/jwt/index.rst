.. _jwt_api:

JSON Web Token (JWT)
####################

Overview
********

JSON Web Tokens (JWT) are an open, industry standard (:rfc:`7519`) method for representing claims
securely between two parties. This API creates signed tokens containing selected registered claims.

At a high level, a JWT is just a signed blob of JSON that a client can present as a token instead
of sending, for example, their username/password every time.

Usage
=====

To use the JWT API, include the header file:

.. code-block:: c

   #include <zephyr/data/jwt.h>

Generating a JWT
----------------

The JWT subsystem provides a lightweight, builder-based API for constructing JSON Web Tokens (JWT).
The payload can contain expiration time (``exp``), issued-at time (``iat``), audience (``aud``),
and subject (``sub``). The token is signed using a private key or an existing PSA key.

The following example adds ``exp``, ``iat``, and ``aud`` with :c:func:`jwt_add_payload` and signs
the token with :c:func:`jwt_sign`. The private key must use the PSA import format: an unencrypted
PKCS#1 DER ``RSAPrivateKey`` (2048 bits) for RSA, or the 32-byte big-endian private value for P-256.

.. code-block:: c

   #include <zephyr/data/jwt.h>

   struct jwt_builder builder;
   char buffer[1024];
   int ret;

   /* Initialize the builder */
   ret = jwt_init_builder(&builder, buffer, sizeof(buffer));
   if (ret < 0) {
       /* Handle error */
   }

   /* Add payload: expiration, issued at, audience */
   ret = jwt_add_payload(&builder, 1767221999, 1764605987, "project-id");
   if (ret < 0) {
       /* Handle error */
   }

   /* Sign the token using a private key in PSA import format */
   ret = jwt_sign(&builder, private_key, private_key_len);
   if (ret < 0) {
       /* Handle error */
   }

   /*
    * buffer now contains the JWT; it can be passed to a third-party service that will be able
    * to validate it against the public key associated with private_key.
    */

Selecting claims
----------------

Use :c:func:`jwt_add_payload_claims` instead of :c:func:`jwt_add_payload` to select which claims
to include. Set ``JWT_CLAIM_EXP`` and/or ``JWT_CLAIM_IAT`` in ``flags`` to include the numeric
claims, even if their values are zero. The ``aud`` and ``sub`` claims are included when their
pointers are non-NULL.

For example, replace the payload step above with:

.. code-block:: c

   const struct jwt_claims claims = {
       .subject = "device-1",
       .expiration_time = 1767221999,
       .flags = JWT_CLAIM_EXP,
   };

   ret = jwt_add_payload_claims(&builder, &claims);
   if (ret < 0) {
       /* Handle error */
   }

This payload contains ``exp`` and ``sub``, but omits ``iat`` and ``aud``.

Signing with a PSA key
----------------------

Use :c:func:`jwt_sign_psa_key` instead of :c:func:`jwt_sign` to sign with an existing key in the
PSA Crypto key store:

.. code-block:: c

   ret = jwt_sign_psa_key(&builder, key_id);
   if (ret < 0) {
       /* Handle error */
   }

The key identified by ``key_id`` must be a key pair with ``PSA_KEY_USAGE_SIGN_MESSAGE`` and a
policy permitting the configured signature algorithm. For
:kconfig:option:`CONFIG_JWT_SIGN_ECDSA_PSA`, use a P-256 key and
``PSA_ALG_ECDSA(PSA_ALG_SHA_256)``. For :kconfig:option:`CONFIG_JWT_SIGN_RSA_PSA`, use a
2048-bit RSA key and ``PSA_ALG_RSA_PKCS1V15_SIGN(PSA_ALG_SHA_256)``.

The key is not imported or destroyed by the JWT API, so it may be non-exportable or persistent.
PSA Crypto must be initialized and the key provisioned before signing. The caller remains
responsible for the key's lifecycle.

Configuration
*************

Related configuration options:

* :kconfig:option:`CONFIG_JWT`
* :kconfig:option-regex:`CONFIG_JWT_.*`


API Reference
*************

.. doxygengroup:: jwt
