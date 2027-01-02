/*
 * Copyright (c) 2018 Linaro Ltd
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief JSON Web Token (JWT) creation and signing.
 * @ingroup jwt
 */

#ifndef ZEPHYR_INCLUDE_DATA_JWT_H_
#define ZEPHYR_INCLUDE_DATA_JWT_H_

#include <zephyr/types.h>
#include <stdbool.h>
#include <zephyr/sys/util.h>
#include <psa/crypto.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief JSON Web Token (JWT) - RFC 7519
 * @defgroup jwt JSON Web Token (JWT)
 * @ingroup json
 * @since 1.14
 * @version 0.1.0
 * @{
 */

/**
 * @brief JWT data tracking.
 *
 * JSON Web Tokens contain several sections, each encoded in Base64URL.
 * This structure tracks the token as it is being built, including
 * limits on the amount of available space.  It should be initialized
 * with jwt_init_builder().
 */
struct jwt_builder {
	/** The base of the buffer we are writing to. */
	char *base;

	/** The place in this buffer where we are currently writing.
	 */
	char *buf;

	/** The remaining free space in @p buf. */
	size_t len;

	/**
	 * Flag that is set if we try to write past the end of the
	 * buffer.  If set, the token is not valid.
	 */
	bool overflowed;

	/** @cond INTERNAL_HIDDEN */
	/* Pending bytes yet to be converted to base64. */
	unsigned char wip[3];

	/* Number of pending bytes. */
	int pending;
	/** @endcond */
};

/**
 * @brief Initialize the JWT builder.
 *
 * Initialize the given JWT builder for the creation of a fresh token.
 * The buffer size should be long enough to store the entire token.
 *
 * @param builder The builder to initialize.
 * @param buffer The buffer to write the token to.
 * @param buffer_size The size of this buffer.  The token will be NULL
 * terminated, which needs to be allowed for in this size.
 *
 * @retval 0 Success.
 * @retval -ENOSPC Buffer is insufficient to initialize.
 */
int jwt_init_builder(struct jwt_builder *builder,
		     char *buffer,
		     size_t buffer_size);

/**
 * @brief Add JWT payload.
 *
 * Add JWT payload to a previously initialized builder with the following fields:
 * - Expiration Time
 * - Issued At
 * - Audience
 *
 * See RFC 7519 section 4.1 to get more information about these fields.
 *
 * @param builder A previously initialized builder.
 * @param exp Expiration Time (epoch format).
 * @param iat Issued At (epoch format).
 * @param aud Audience.
 *
 * @retval 0 Success.
 * @retval <0 Failure.
 */
int jwt_add_payload(struct jwt_builder *builder,
		    int32_t exp,
		    int32_t iat,
		    const char *aud);

/** Include the @c exp claim in the payload. */
#define JWT_CLAIM_EXP BIT(0)
/** Include the @c iat claim in the payload. */
#define JWT_CLAIM_IAT BIT(1)

/**
 * @brief JWT registered claims.
 *
 * Claims that are not selected are omitted from the payload.
 * See RFC 7519 section 4.1 for the meaning of each claim.
 */
struct jwt_claims {
	/** Audience (@c aud). Omitted if NULL. */
	const char *audience;

	/** Subject (@c sub). Omitted if NULL. */
	const char *subject;

	/** Expiration Time (@c exp, epoch format). Used if #JWT_CLAIM_EXP is set in @a flags. */
	int32_t expiration_time;

	/** Issued At (@c iat, epoch format). Used if #JWT_CLAIM_IAT is set in @a flags. */
	int32_t issued_at;

	/** Bitmask of @c JWT_CLAIM_* selecting the numeric claims to include. */
	uint32_t flags;
};

/**
 * @brief Add JWT payload with selectable claims.
 *
 * Add a payload containing only the claims selected in @p claims to a previously initialized
 * builder.
 *
 * @param builder A previously initialized builder.
 * @param claims Claims to include.
 *
 * @retval 0 Success.
 * @retval <0 Failure.
 */
int jwt_add_payload_claims(struct jwt_builder *builder, const struct jwt_claims *claims);

/**
 * @brief Sign the JWT.
 *
 * Sign a previously initialized with payload JWT. The key is imported into the PSA Crypto key
 * store for the duration of the call and destroyed afterwards, so it is passed in PSA import
 * format:
 * - @kconfig{CONFIG_JWT_SIGN_RSA_PSA}: an unencrypted PKCS#1 DER @c RSAPrivateKey (2048 bits).
 * - @kconfig{CONFIG_JWT_SIGN_ECDSA_PSA}: the 32-byte big-endian P-256 private value. An EC key
 *   in SEC1 or PKCS#8 DER encoding is not accepted.
 *
 * @param builder A previously initialized builder with payload.
 * @param key Private key in PSA import format.
 * @param key_len Size of the private key in bytes.
 *
 * @retval 0 Success.
 * @retval <0 Failure.
 */
int jwt_sign(struct jwt_builder *builder,
	     const char *key,
	     size_t key_len);

/**
 * @brief Sign the JWT with an existing PSA key.
 *
 * Sign a JWT that already has its payload, using a key that is already present in the PSA
 * Crypto key store. The key is neither imported nor destroyed, so it can be non-exportable or
 * persistent. It must be a key pair matching the configured algorithm
 * (@kconfig{CONFIG_JWT_SIGN_ECDSA_PSA} or @kconfig{CONFIG_JWT_SIGN_RSA_PSA}),
 * with usage flag @c PSA_KEY_USAGE_SIGN_MESSAGE and the matching SHA-256 signature algorithm.
 *
 * @param builder A previously initialized builder with payload.
 * @param key_id PSA key identifier of the signing key.
 *
 * @retval 0 Success.
 * @retval -ENOENT The key does not exist.
 * @retval -EACCES The key policy does not permit signing with the configured algorithm.
 * @retval -EINVAL The key type, size, or signing parameters are invalid.
 * @retval -ENOBUFS The internal signature buffer is too small.
 * @retval -ENOTSUP The requested signing operation is not supported.
 * @retval -ENOMEM The token did not fit in the buffer, or PSA Crypto has insufficient memory.
 * @retval -EIO Another PSA Crypto failure occurred, or the signature length was unexpected.
 */
int jwt_sign_psa_key(struct jwt_builder *builder, psa_key_id_t key_id);

#ifdef __cplusplus
}
#endif

/**
 * @}
 */

#endif /* ZEPHYR_INCLUDE_DATA_JWT_H_ */
