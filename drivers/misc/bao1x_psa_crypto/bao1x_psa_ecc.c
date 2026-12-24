/*
 * Copyright (c) 2026 Baochip contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * PSA driver for the public key engine of the Baochip bao1x: public keys, ECDH and
 * ECDSA on secp256r1, secp256k1 and secp384r1.
 *
 * ECDSA follows SEC 1 version 2, sections 4.1.3 and 4.1.4, and the check of a public
 * key section 3.2.2.1. The curves have a cofactor of one, and a prime p between their
 * order n and twice their order, so that one subtraction reduces a coordinate modulo n.
 *
 * The engine is not constant time.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include "mbedtls/platform_util.h"
#include "psa/crypto.h"

#include "bao1x_pke.h"
#include "bao1x_psa_crypto.h"

#define MAX_WORDS BAO1X_PKE_MAX_WORDS
#define MAX_BYTES (4U * MAX_WORDS)

/* The form of an uncompressed point: this byte, then x and y */
#define POINT_UNCOMPRESSED 0x04U

/* Candidates for the secret number of a signature, of which the first one works */
#define SIGN_TRIES 16U

LOG_MODULE_DECLARE(bao1x_pke, CONFIG_BAO1X_PKE_LOG_LEVEL);

static const struct device *const pke = DEVICE_DT_GET_ONE(baochip_bao1x_pke);

static void be_to_words(uint32_t *dst, const uint8_t *src, uint32_t words)
{
	for (uint32_t i = 0U; i < words; i++) {
		dst[i] = sys_get_be32(&src[4U * (words - 1U - i)]);
	}
}

static void words_to_be(uint8_t *dst, const uint32_t *src, uint32_t words)
{
	for (uint32_t i = 0U; i < words; i++) {
		sys_put_be32(src[i], &dst[4U * (words - 1U - i)]);
	}
}

static bool bn_is_zero(const uint32_t *a, uint32_t words)
{
	uint32_t acc = 0U;

	for (uint32_t i = 0U; i < words; i++) {
		acc |= a[i];
	}

	return acc == 0U;
}

/* Whether a is below b */
static bool bn_below(const uint32_t *a, const uint32_t *b, uint32_t words)
{
	for (uint32_t i = words; i > 0U; i--) {
		if (a[i - 1U] != b[i - 1U]) {
			return a[i - 1U] < b[i - 1U];
		}
	}

	return false;
}

/* Reduce a number below twice the modulus */
static void bn_reduce(uint32_t *a, const uint32_t *m, uint32_t words)
{
	uint32_t borrow = 0U;

	if (bn_below(a, m, words)) {
		return;
	}

	for (uint32_t i = 0U; i < words; i++) {
		const uint64_t diff = (uint64_t)a[i] - m[i] - borrow;

		a[i] = (uint32_t)diff;
		borrow = (uint32_t)(diff >> 32) & 1U;
	}
}

static psa_status_t status_of(int ret)
{
	switch (ret) {
	case 0:
		return PSA_SUCCESS;
	case -EINVAL:
		return PSA_ERROR_INVALID_ARGUMENT;
	default:
		return PSA_ERROR_HARDWARE_FAILURE;
	}
}

/* The curve of a key, NULL if the engine or the driver does not have it */
static const struct bao1x_pke_curve *curve_of(const psa_key_attributes_t *attributes)
{
	const psa_key_type_t type = psa_get_key_type(attributes);
	const size_t bits = psa_get_key_bits(attributes);

	if (!PSA_KEY_TYPE_IS_ECC(type) || !device_is_ready(pke)) {
		return NULL;
	}

	switch (PSA_KEY_TYPE_ECC_GET_FAMILY(type)) {
	case PSA_ECC_FAMILY_SECP_R1:
		if (bits == 256U) {
			return bao1x_pke_curve_get(BAO1X_PKE_SECP256R1);
		}

		if (bits == 384U) {
			return bao1x_pke_curve_get(BAO1X_PKE_SECP384R1);
		}

		return NULL;
	case PSA_ECC_FAMILY_SECP_K1:
		return bits == 256U ? bao1x_pke_curve_get(BAO1X_PKE_SECP256K1) : NULL;
	default:
		return NULL;
	}
}

/* Read a private key, which is above zero and below the order of the curve */
static psa_status_t private_key_read(const struct bao1x_pke_curve *curve, const uint8_t *key,
				     size_t key_size, uint32_t *d)
{
	if (key_size != 4U * curve->words) {
		return PSA_ERROR_INVALID_ARGUMENT;
	}

	be_to_words(d, key, curve->words);
	if (bn_is_zero(d, curve->words) || !bn_below(d, curve->n, curve->words)) {
		return PSA_ERROR_INVALID_ARGUMENT;
	}

	return PSA_SUCCESS;
}

/* Read a public key and check that it is a point of the curve. The engine is taken. */
static psa_status_t public_key_read(const struct bao1x_pke_curve *curve, const uint8_t *key,
				    size_t key_size, uint32_t *q)
{
	const uint32_t words = curve->words;
	const uint32_t *p = curve->p_a;
	const uint32_t *a = &curve->p_a[words];
	const uint32_t *x = q;
	const uint32_t *y = &q[words];
	uint32_t lhs[MAX_WORDS];
	uint32_t rhs[MAX_WORDS];
	uint32_t tmp[MAX_WORDS];
	int ret;

	if (key_size != 1U + (8U * words) || key[0] != POINT_UNCOMPRESSED) {
		return PSA_ERROR_INVALID_ARGUMENT;
	}

	be_to_words(q, &key[1], words);
	be_to_words(&q[words], &key[1U + (4U * words)], words);
	if (!bn_below(x, p, words) || !bn_below(y, p, words)) {
		return PSA_ERROR_INVALID_ARGUMENT;
	}

	/* y^2 = x^3 + a x + b */
	ret = bao1x_pke_mod_mul(pke, y, y, p, words, lhs);
	if (ret == 0) {
		ret = bao1x_pke_mod_mul(pke, x, x, p, words, tmp);
	}
	if (ret == 0) {
		ret = bao1x_pke_mod_mul(pke, tmp, x, p, words, rhs);
	}
	if (ret == 0) {
		ret = bao1x_pke_mod_mul(pke, a, x, p, words, tmp);
	}
	if (ret == 0) {
		ret = bao1x_pke_mod_add(pke, rhs, tmp, p, words, rhs);
	}
	if (ret == 0) {
		ret = bao1x_pke_mod_add(pke, rhs, curve->b, p, words, rhs);
	}
	if (ret != 0) {
		return status_of(ret);
	}

	return memcmp(lhs, rhs, 4U * words) == 0 ? PSA_SUCCESS : PSA_ERROR_INVALID_ARGUMENT;
}

/* The number that a hash stands for in a signature: its first bits, modulo n */
static void hash_read(const struct bao1x_pke_curve *curve, const uint8_t *hash, size_t hash_length,
		      uint32_t *e)
{
	const size_t size = 4U * curve->words;
	uint8_t buf[MAX_BYTES] = {0};

	if (hash_length >= size) {
		memcpy(buf, hash, size);
	} else {
		memcpy(&buf[size - hash_length], hash, hash_length);
	}

	be_to_words(e, buf, curve->words);
	bn_reduce(e, curve->n, curve->words);
}

psa_status_t bao1x_psa_export_public_key(const psa_key_attributes_t *attributes,
					 const uint8_t *key_buffer, size_t key_buffer_size,
					 uint8_t *data, size_t data_size, size_t *data_length)
{
	const struct bao1x_pke_curve *curve = curve_of(attributes);
	uint32_t d[MAX_WORDS];
	uint32_t q[2U * MAX_WORDS];
	psa_status_t status;
	uint32_t words;

	if (curve == NULL || !PSA_KEY_TYPE_IS_ECC_KEY_PAIR(psa_get_key_type(attributes))) {
		return PSA_ERROR_NOT_SUPPORTED;
	}

	LOG_DBG("export public key");
	words = curve->words;
	if (data_size < 1U + (8U * words)) {
		return PSA_ERROR_BUFFER_TOO_SMALL;
	}

	status = private_key_read(curve, key_buffer, key_buffer_size, d);
	if (status == PSA_SUCCESS) {
		bao1x_pke_lock(pke);
		status = status_of(bao1x_pke_point_mul(pke, curve, d, curve->g, q));
		bao1x_pke_unlock(pke);
	}

	if (status == PSA_SUCCESS) {
		data[0] = POINT_UNCOMPRESSED;
		words_to_be(&data[1], q, words);
		words_to_be(&data[1U + (4U * words)], &q[words], words);
		*data_length = 1U + (8U * words);
	}

	mbedtls_platform_zeroize(d, sizeof(d));

	return status;
}

psa_status_t bao1x_psa_key_agreement(const psa_key_attributes_t *attributes,
				     const uint8_t *key_buffer, size_t key_buffer_size,
				     psa_algorithm_t alg, const uint8_t *peer_key,
				     size_t peer_key_length, uint8_t *shared_secret,
				     size_t shared_secret_size, size_t *shared_secret_length)
{
	const struct bao1x_pke_curve *curve = curve_of(attributes);
	uint32_t d[MAX_WORDS];
	uint32_t q[2U * MAX_WORDS];
	psa_status_t status;
	uint32_t words;

	if (curve == NULL || alg != PSA_ALG_ECDH ||
	    !PSA_KEY_TYPE_IS_ECC_KEY_PAIR(psa_get_key_type(attributes))) {
		return PSA_ERROR_NOT_SUPPORTED;
	}

	LOG_DBG("key agreement");
	words = curve->words;
	if (shared_secret_size < 4U * words) {
		return PSA_ERROR_BUFFER_TOO_SMALL;
	}

	status = private_key_read(curve, key_buffer, key_buffer_size, d);
	if (status == PSA_SUCCESS) {
		bao1x_pke_lock(pke);
		status = public_key_read(curve, peer_key, peer_key_length, q);
		if (status == PSA_SUCCESS) {
			status = status_of(bao1x_pke_point_mul(pke, curve, d, q, q));
		}
		bao1x_pke_unlock(pke);
	}

	if (status == PSA_SUCCESS) {
		words_to_be(shared_secret, q, words);
		*shared_secret_length = 4U * words;
	}

	mbedtls_platform_zeroize(d, sizeof(d));
	mbedtls_platform_zeroize(q, sizeof(q));

	return status;
}

/* One attempt at a signature. Returns -EAGAIN for a secret number that gives none. */
static int sign_try(const struct bao1x_pke_curve *curve, const uint32_t *d, const uint32_t *e,
		    const uint32_t *k, uint32_t *r, uint32_t *s)
{
	const uint32_t words = curve->words;
	uint32_t point[2U * MAX_WORDS];
	uint32_t kinv[MAX_WORDS];
	uint32_t tmp[MAX_WORDS];
	int ret;

	if (bn_is_zero(k, words) || !bn_below(k, curve->n, words)) {
		return -EAGAIN;
	}

	/* r is the x coordinate of k G, s is (e + r d) / k */
	ret = bao1x_pke_point_mul(pke, curve, k, curve->g, point);
	if (ret == 0) {
		memcpy(r, point, 4U * words);
		bn_reduce(r, curve->n, words);
		if (bn_is_zero(r, words)) {
			ret = -EAGAIN;
		}
	}
	if (ret == 0) {
		ret = bao1x_pke_mod_inv(pke, k, curve->n, words, kinv);
	}
	if (ret == 0) {
		ret = bao1x_pke_mod_mul(pke, r, d, curve->n, words, tmp);
	}
	if (ret == 0) {
		ret = bao1x_pke_mod_add(pke, tmp, e, curve->n, words, tmp);
	}
	if (ret == 0) {
		ret = bao1x_pke_mod_mul(pke, kinv, tmp, curve->n, words, s);
	}
	if (ret == 0 && bn_is_zero(s, words)) {
		ret = -EAGAIN;
	}

	mbedtls_platform_zeroize(kinv, sizeof(kinv));
	mbedtls_platform_zeroize(tmp, sizeof(tmp));

	return ret;
}

psa_status_t bao1x_psa_sign_hash(const psa_key_attributes_t *attributes,
				 const uint8_t *key_buffer, size_t key_buffer_size,
				 psa_algorithm_t alg, const uint8_t *hash, size_t hash_length,
				 uint8_t *signature, size_t signature_size,
				 size_t *signature_length)
{
	const struct bao1x_pke_curve *curve = curve_of(attributes);
	uint8_t random[MAX_BYTES];
	uint32_t d[MAX_WORDS];
	uint32_t e[MAX_WORDS];
	uint32_t k[MAX_WORDS];
	uint32_t r[MAX_WORDS];
	uint32_t s[MAX_WORDS];
	psa_status_t status;
	uint32_t words;
	int ret = -EAGAIN;

	/* A deterministic signature is left to a driver that has the HMAC it takes */
	if (curve == NULL || !PSA_ALG_IS_RANDOMIZED_ECDSA(alg) ||
	    !PSA_KEY_TYPE_IS_ECC_KEY_PAIR(psa_get_key_type(attributes))) {
		return PSA_ERROR_NOT_SUPPORTED;
	}

	LOG_DBG("sign hash");
	words = curve->words;
	if (signature_size < 8U * words) {
		return PSA_ERROR_BUFFER_TOO_SMALL;
	}

	status = private_key_read(curve, key_buffer, key_buffer_size, d);
	if (status != PSA_SUCCESS) {
		goto out;
	}

	hash_read(curve, hash, hash_length, e);

	for (uint32_t i = 0U; i < SIGN_TRIES && ret == -EAGAIN; i++) {
		status = psa_generate_random(random, 4U * words);
		if (status != PSA_SUCCESS) {
			goto out;
		}

		be_to_words(k, random, words);
		bao1x_pke_lock(pke);
		ret = sign_try(curve, d, e, k, r, s);
		bao1x_pke_unlock(pke);
	}

	status = ret == -EAGAIN ? PSA_ERROR_HARDWARE_FAILURE : status_of(ret);
	if (status == PSA_SUCCESS) {
		words_to_be(signature, r, words);
		words_to_be(&signature[4U * words], s, words);
		*signature_length = 8U * words;
	}

out:
	mbedtls_platform_zeroize(random, sizeof(random));
	mbedtls_platform_zeroize(d, sizeof(d));
	mbedtls_platform_zeroize(k, sizeof(k));

	return status;
}

/* Whether a signature is that of a hash. The engine is taken. */
static psa_status_t verify(const struct bao1x_pke_curve *curve, const uint32_t *q,
			   const uint32_t *e, const uint32_t *r, const uint32_t *s)
{
	const uint32_t words = curve->words;
	uint32_t p1[2U * MAX_WORDS];
	uint32_t p2[2U * MAX_WORDS];
	uint32_t u1[MAX_WORDS];
	uint32_t u2[MAX_WORDS];
	uint32_t w[MAX_WORDS];
	int ret;

	/* The point (e / s) G + (r / s) Q has an x coordinate of r */
	ret = bao1x_pke_mod_inv(pke, s, curve->n, words, w);
	if (ret == 0) {
		ret = bao1x_pke_mod_mul(pke, e, w, curve->n, words, u1);
	}
	if (ret == 0) {
		ret = bao1x_pke_mod_mul(pke, r, w, curve->n, words, u2);
	}
	if (ret == 0) {
		ret = bao1x_pke_point_mul(pke, curve, u2, q, p2);
	}
	if (ret == 0 && !bn_is_zero(u1, words)) {
		ret = bao1x_pke_point_mul(pke, curve, u1, curve->g, p1);
		if (ret == 0 && memcmp(p1, p2, 4U * words) == 0 &&
		    memcmp(&p1[words], &p2[words], 4U * words) != 0) {
			/* The sum of a point and its negative is no point */
			return PSA_ERROR_INVALID_SIGNATURE;
		}
		if (ret == 0) {
			ret = bao1x_pke_point_add(pke, curve, p1, p2, p2);
		}
	}
	if (ret != 0) {
		return status_of(ret);
	}

	bn_reduce(p2, curve->n, words);

	return memcmp(p2, r, 4U * words) == 0 ? PSA_SUCCESS : PSA_ERROR_INVALID_SIGNATURE;
}

psa_status_t bao1x_psa_verify_hash(const psa_key_attributes_t *attributes,
				   const uint8_t *key_buffer, size_t key_buffer_size,
				   psa_algorithm_t alg, const uint8_t *hash, size_t hash_length,
				   const uint8_t *signature, size_t signature_length)
{
	const struct bao1x_pke_curve *curve = curve_of(attributes);
	uint32_t q[2U * MAX_WORDS];
	uint32_t d[MAX_WORDS];
	uint32_t e[MAX_WORDS];
	uint32_t r[MAX_WORDS];
	uint32_t s[MAX_WORDS];
	psa_status_t status;
	uint32_t words;

	if (curve == NULL || !PSA_ALG_IS_ECDSA(alg)) {
		return PSA_ERROR_NOT_SUPPORTED;
	}

	LOG_DBG("verify hash");
	words = curve->words;
	if (signature_length != 8U * words) {
		return PSA_ERROR_INVALID_SIGNATURE;
	}

	be_to_words(r, signature, words);
	be_to_words(s, &signature[4U * words], words);
	if (bn_is_zero(r, words) || !bn_below(r, curve->n, words) || bn_is_zero(s, words) ||
	    !bn_below(s, curve->n, words)) {
		return PSA_ERROR_INVALID_SIGNATURE;
	}

	hash_read(curve, hash, hash_length, e);

	bao1x_pke_lock(pke);
	if (PSA_KEY_TYPE_IS_ECC_KEY_PAIR(psa_get_key_type(attributes))) {
		status = private_key_read(curve, key_buffer, key_buffer_size, d);
		if (status == PSA_SUCCESS) {
			status = status_of(bao1x_pke_point_mul(pke, curve, d, curve->g, q));
		}
		mbedtls_platform_zeroize(d, sizeof(d));
	} else {
		status = public_key_read(curve, key_buffer, key_buffer_size, q);
	}

	if (status == PSA_SUCCESS) {
		status = verify(curve, q, e, r, s);
	}
	bao1x_pke_unlock(pke);

	return status;
}
