/*
 * Copyright (C) 2024 BayLibre SAS
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <zephyr/types.h>
#include <errno.h>

#include <zephyr/data/jwt.h>
#include <zephyr/data/json.h>
#include <psa/crypto.h>

#include "jwt.h"

#if defined(CONFIG_JWT_SIGN_ECDSA_PSA)
#define JWT_PSA_ALG PSA_ALG_ECDSA(PSA_ALG_SHA_256)
#else
#define JWT_PSA_ALG PSA_ALG_RSA_PKCS1V15_SIGN(PSA_ALG_SHA_256)
#endif

int jwt_sign_key_id_impl(struct jwt_builder *builder, psa_key_id_t key_id,
			 unsigned char *sig, size_t sig_size)
{
	psa_status_t status;
	size_t sig_len_out;
	psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;

	status = psa_get_key_attributes(key_id, &attr);
	if (status == PSA_SUCCESS) {
#if defined(CONFIG_JWT_SIGN_ECDSA_PSA)
		if (psa_get_key_type(&attr) !=
		    PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1) ||
		    psa_get_key_bits(&attr) != 256) {
#else
		if (psa_get_key_type(&attr) != PSA_KEY_TYPE_RSA_KEY_PAIR ||
		    psa_get_key_bits(&attr) != 2048) {
#endif
			status = PSA_ERROR_INVALID_ARGUMENT;
		} else {
			status = psa_sign_message(key_id, JWT_PSA_ALG,
						  builder->base, builder->buf - builder->base,
						  sig, sig_size, &sig_len_out);
			if (status == PSA_SUCCESS && sig_len_out != sig_size) {
				status = PSA_ERROR_GENERIC_ERROR;
			}
		}
	}
	psa_reset_key_attributes(&attr);

	switch (status) {
	case PSA_SUCCESS:
		return 0;
	case PSA_ERROR_INVALID_HANDLE:
	case PSA_ERROR_DOES_NOT_EXIST:
		return -ENOENT;
	case PSA_ERROR_NOT_PERMITTED:
		return -EACCES;
	case PSA_ERROR_INVALID_ARGUMENT:
		return -EINVAL;
	case PSA_ERROR_BUFFER_TOO_SMALL:
		return -ENOBUFS;
	case PSA_ERROR_NOT_SUPPORTED:
		return -ENOTSUP;
	case PSA_ERROR_INSUFFICIENT_MEMORY:
		return -ENOMEM;
	default:
		return -EIO;
	}
}

int jwt_sign_impl(struct jwt_builder *builder, const unsigned char *der_key, size_t der_key_len,
		  unsigned char *sig, size_t sig_size)
{
	psa_status_t status;
	psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
	psa_key_id_t key_id;
	int ret;

#if defined(CONFIG_JWT_SIGN_ECDSA_PSA)
	psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
#else
	psa_set_key_type(&attr, PSA_KEY_TYPE_RSA_KEY_PAIR);
#endif
	psa_set_key_algorithm(&attr, JWT_PSA_ALG);
	psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_MESSAGE);

	status = psa_import_key(&attr, der_key, der_key_len, &key_id);
	if (status != PSA_SUCCESS) {
		return -EINVAL;
	}

	ret = jwt_sign_key_id_impl(builder, key_id, sig, sig_size);

	psa_destroy_key(key_id);

	return ret;
}
