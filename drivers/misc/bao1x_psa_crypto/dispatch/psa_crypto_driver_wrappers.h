/*
 * Functions to delegate cryptographic operations to an available
 * and appropriate accelerator.
 * Warning: This file is now auto-generated.
 */
/*
 * Copyright The Mbed TLS Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * From the dispatch code of zephyrproject-rtos/tf-psa-crypto at commit 06810b5a2, with the
 * entry points of the driver of the Baochip bao1x public key engine added where a file
 * has entry points, without the code of the test driver, of the CC3XX driver and of
 * the key loader of TF-M, and in the style of Zephyr.
 */

#ifndef PSA_CRYPTO_DRIVER_WRAPPERS_H
#define PSA_CRYPTO_DRIVER_WRAPPERS_H

/* BEGIN-common headers */
#include "tf_psa_crypto_common.h"
#include "psa_crypto_aead.h"
#include "psa_crypto_cipher.h"
#include "psa_crypto_core.h"
#include "psa_crypto_driver_wrappers_no_static.h"
#include "psa_crypto_hash.h"
#include "psa_crypto_xof.h"
#include "psa_crypto_mac.h"
#include "psa_crypto_pake.h"
#include "psa_crypto_rsa.h"

#include "mbedtls/platform.h"
#include "mbedtls/constant_time.h"
/* END-common headers */

#if defined(MBEDTLS_PSA_CRYPTO_C)

/* BEGIN-driver headers */
/* Headers for mbedtls_test opaque driver */
/* Headers for mbedtls_test transparent driver */
/* Headers for p256 transparent driver */
#if defined(MBEDTLS_PSA_P256M_DRIVER_ENABLED)
#include "../drivers/p256-m/p256-m_driver_entrypoints.h"

#endif

/* Include TF-M builtin key driver */

#if defined(PSA_CRYPTO_DRIVER_BAOCHIP_BAO1X)
#ifndef PSA_CRYPTO_DRIVER_PRESENT
#define PSA_CRYPTO_DRIVER_PRESENT
#endif
#ifndef PSA_CRYPTO_ACCELERATOR_DRIVER_PRESENT
#define PSA_CRYPTO_ACCELERATOR_DRIVER_PRESENT
#endif
#include "bao1x_psa_crypto.h"
#endif /* PSA_CRYPTO_DRIVER_BAOCHIP_BAO1X */

/* END-driver headers */

/*
 * Auto-generated values depending on which drivers are registered.
 * ID 0 is reserved for unallocated operations.
 * ID 1 is reserved for the Mbed TLS software driver.
 */
/* BEGIN-driver id definition */
enum {
	PSA_CRYPTO_MBED_TLS_DRIVER_ID = 1,
	MBEDTLS_TEST_OPAQUE_DRIVER_ID,
	MBEDTLS_TEST_TRANSPARENT_DRIVER_ID,
	P256_TRANSPARENT_DRIVER_ID,
};

/* END-driver id */

/* BEGIN-Common Macro definitions */

/* END-Common Macro definitions */

static inline psa_status_t psa_driver_wrapper_init(void)
{
	psa_status_t status = PSA_ERROR_CORRUPTION_DETECTED;

	(void)status;
	return PSA_SUCCESS;
}

static inline void psa_driver_wrapper_free(void)
{
}

/* Start delegation functions */
static inline psa_status_t
psa_driver_wrapper_sign_message(const psa_key_attributes_t *attributes, const uint8_t *key_buffer,
				size_t key_buffer_size, psa_algorithm_t alg, const uint8_t *input,
				size_t input_length, uint8_t *signature, size_t signature_size,
				size_t *signature_length)
{
	psa_status_t status = PSA_ERROR_CORRUPTION_DETECTED;
	psa_key_location_t location =
		PSA_KEY_LIFETIME_GET_LOCATION(psa_get_key_lifetime(attributes));

	if (location == PSA_KEY_LOCATION_LOCAL_STORAGE) {
		/*
		 * Key is stored in the slot in export representation, so
		 * cycle through all known transparent accelerators
		 */
		return psa_sign_message_builtin(attributes, key_buffer, key_buffer_size, alg, input,
						input_length, signature, signature_size,
						signature_length);

		/* Add cases for opaque driver here */
	} else {
		/* Key is declared with a lifetime not known to us */
		(void)status;
		return PSA_ERROR_INVALID_ARGUMENT;
	}
}

static inline psa_status_t
psa_driver_wrapper_verify_message(const psa_key_attributes_t *attributes, const uint8_t *key_buffer,
				  size_t key_buffer_size, psa_algorithm_t alg, const uint8_t *input,
				  size_t input_length, const uint8_t *signature,
				  size_t signature_length)
{
	psa_status_t status = PSA_ERROR_CORRUPTION_DETECTED;
	psa_key_location_t location =
		PSA_KEY_LIFETIME_GET_LOCATION(psa_get_key_lifetime(attributes));

	if (location == PSA_KEY_LOCATION_LOCAL_STORAGE) {
		/*
		 * Key is stored in the slot in export representation, so
		 * cycle through all known transparent accelerators
		 */
		return psa_verify_message_builtin(attributes, key_buffer, key_buffer_size, alg,
						  input, input_length, signature, signature_length);

		/* Add cases for opaque driver here */
	} else {
		/* Key is declared with a lifetime not known to us */
		(void)status;
		return PSA_ERROR_INVALID_ARGUMENT;
	}
}

static inline psa_status_t psa_driver_wrapper_sign_hash(const psa_key_attributes_t *attributes,
							const uint8_t *key_buffer,
							size_t key_buffer_size, psa_algorithm_t alg,
							const uint8_t *hash, size_t hash_length,
							uint8_t *signature, size_t signature_size,
							size_t *signature_length)
{
	psa_status_t status = PSA_ERROR_CORRUPTION_DETECTED;
	psa_key_location_t location =
		PSA_KEY_LIFETIME_GET_LOCATION(psa_get_key_lifetime(attributes));

	if (location == PSA_KEY_LOCATION_LOCAL_STORAGE) {
		/*
		 * Key is stored in the slot in export representation, so
		 * cycle through all known transparent accelerators
		 */
#if defined(PSA_CRYPTO_ACCELERATOR_DRIVER_PRESENT)
#if defined(PSA_CRYPTO_DRIVER_BAOCHIP_BAO1X)
		status = bao1x_psa_sign_hash(attributes, key_buffer, key_buffer_size, alg, hash,
					     hash_length, signature, signature_size,
					     signature_length);
		if (status != PSA_ERROR_NOT_SUPPORTED) {
			return status;
		}
#endif /* PSA_CRYPTO_DRIVER_BAOCHIP_BAO1X */
#if defined(MBEDTLS_PSA_P256M_DRIVER_ENABLED)
		if (PSA_KEY_TYPE_IS_ECC(psa_get_key_type(attributes)) &&
		    PSA_ALG_IS_RANDOMIZED_ECDSA(alg) &&
		    PSA_KEY_TYPE_ECC_GET_FAMILY(psa_get_key_type(attributes)) ==
			    PSA_ECC_FAMILY_SECP_R1 &&
		    psa_get_key_bits(attributes) == 256) {
			status = p256_transparent_sign_hash(attributes, key_buffer, key_buffer_size,
							    alg, hash, hash_length, signature,
							    signature_size, signature_length);
			if (status != PSA_ERROR_NOT_SUPPORTED) {
				return status;
			}
		}
#endif /* MBEDTLS_PSA_P256M_DRIVER_ENABLED */
#endif /* PSA_CRYPTO_ACCELERATOR_DRIVER_PRESENT */
		/* Fell through, meaning no accelerator supports this operation */
		return psa_sign_hash_builtin(attributes, key_buffer, key_buffer_size, alg, hash,
					     hash_length, signature, signature_size,
					     signature_length);

		/* Add cases for opaque driver here */
	} else {
		/* Key is declared with a lifetime not known to us */
		(void)status;
		return PSA_ERROR_INVALID_ARGUMENT;
	}
}

static inline psa_status_t
psa_driver_wrapper_verify_hash(const psa_key_attributes_t *attributes, const uint8_t *key_buffer,
			       size_t key_buffer_size, psa_algorithm_t alg, const uint8_t *hash,
			       size_t hash_length, const uint8_t *signature,
			       size_t signature_length)
{
	psa_status_t status = PSA_ERROR_CORRUPTION_DETECTED;
	psa_key_location_t location =
		PSA_KEY_LIFETIME_GET_LOCATION(psa_get_key_lifetime(attributes));

	if (location == PSA_KEY_LOCATION_LOCAL_STORAGE) {
		/*
		 * Key is stored in the slot in export representation, so
		 * cycle through all known transparent accelerators
		 */
#if defined(PSA_CRYPTO_ACCELERATOR_DRIVER_PRESENT)
#if defined(PSA_CRYPTO_DRIVER_BAOCHIP_BAO1X)
		status = bao1x_psa_verify_hash(attributes, key_buffer, key_buffer_size, alg, hash,
					       hash_length, signature, signature_length);
		if (status != PSA_ERROR_NOT_SUPPORTED) {
			return status;
		}
#endif /* PSA_CRYPTO_DRIVER_BAOCHIP_BAO1X */
#if defined(MBEDTLS_PSA_P256M_DRIVER_ENABLED)
		if (PSA_KEY_TYPE_IS_ECC(psa_get_key_type(attributes)) && PSA_ALG_IS_ECDSA(alg) &&
		    PSA_KEY_TYPE_ECC_GET_FAMILY(psa_get_key_type(attributes)) ==
			    PSA_ECC_FAMILY_SECP_R1 &&
		    psa_get_key_bits(attributes) == 256) {
			status = p256_transparent_verify_hash(
				attributes, key_buffer, key_buffer_size, alg, hash, hash_length,
				signature, signature_length);
			if (status != PSA_ERROR_NOT_SUPPORTED) {
				return status;
			}
		}
#endif /* MBEDTLS_PSA_P256M_DRIVER_ENABLED */
#endif /* PSA_CRYPTO_ACCELERATOR_DRIVER_PRESENT */

		return psa_verify_hash_builtin(attributes, key_buffer, key_buffer_size, alg, hash,
					       hash_length, signature, signature_length);

		/* Add cases for opaque driver here */
	} else {
		/* Key is declared with a lifetime not known to us */
		(void)status;
		return PSA_ERROR_INVALID_ARGUMENT;
	}
}

static inline uint32_t
psa_driver_wrapper_sign_hash_get_num_ops(psa_sign_hash_interruptible_operation_t *operation)
{
	switch (operation->id) {
	/* If uninitialised, return 0, as no work can have been done. */
	case 0:
		return 0;

	case PSA_CRYPTO_MBED_TLS_DRIVER_ID:
		return mbedtls_psa_sign_hash_get_num_ops(&operation->ctx.mbedtls_ctx);
	default:
		break;
	}

	/* Can't happen (see discussion in #8271) */
	return 0;
}

static inline uint32_t
psa_driver_wrapper_verify_hash_get_num_ops(psa_verify_hash_interruptible_operation_t *operation)
{
	switch (operation->id) {
	/* If uninitialised, return 0, as no work can have been done. */
	case 0:
		return 0;

	case PSA_CRYPTO_MBED_TLS_DRIVER_ID:
		return mbedtls_psa_verify_hash_get_num_ops(&operation->ctx.mbedtls_ctx);
	default:
		break;
	}

	/* Can't happen (see discussion in #8271) */
	return 0;
}

static inline psa_status_t
psa_driver_wrapper_sign_hash_start(psa_sign_hash_interruptible_operation_t *operation,
				   const psa_key_attributes_t *attributes,
				   const uint8_t *key_buffer, size_t key_buffer_size,
				   psa_algorithm_t alg, const uint8_t *hash, size_t hash_length)
{
	psa_status_t status = PSA_ERROR_CORRUPTION_DETECTED;
	psa_key_location_t location =
		PSA_KEY_LIFETIME_GET_LOCATION(psa_get_key_lifetime(attributes));

	if (location == PSA_KEY_LOCATION_LOCAL_STORAGE) {
		/*
		 * Key is stored in the slot in export representation, so
		 * cycle through all known transparent accelerators
		 */

		/* Fell through, meaning no accelerator supports this operation */
		operation->id = PSA_CRYPTO_MBED_TLS_DRIVER_ID;
		status = mbedtls_psa_sign_hash_start(&operation->ctx.mbedtls_ctx, attributes,
						     key_buffer, key_buffer_size, alg, hash,
						     hash_length);

		/* Add cases for opaque driver here */
	} else {
		/* Key is declared with a lifetime not known to us */
		status = PSA_ERROR_INVALID_ARGUMENT;
	}

	return status;
}

static inline psa_status_t
psa_driver_wrapper_sign_hash_complete(psa_sign_hash_interruptible_operation_t *operation,
				      uint8_t *signature, size_t signature_size,
				      size_t *signature_length)
{
	if (operation->id == PSA_CRYPTO_MBED_TLS_DRIVER_ID) {
		return mbedtls_psa_sign_hash_complete(&operation->ctx.mbedtls_ctx, signature,
						      signature_size, signature_length);
	}

	(void)signature;
	(void)signature_size;
	(void)signature_length;

	return PSA_ERROR_INVALID_ARGUMENT;
}

static inline psa_status_t
psa_driver_wrapper_sign_hash_abort(psa_sign_hash_interruptible_operation_t *operation)
{
	if (operation->id == PSA_CRYPTO_MBED_TLS_DRIVER_ID) {
		return mbedtls_psa_sign_hash_abort(&operation->ctx.mbedtls_ctx);
	}

	return PSA_ERROR_INVALID_ARGUMENT;
}

static inline psa_status_t
psa_driver_wrapper_verify_hash_start(psa_verify_hash_interruptible_operation_t *operation,
				     const psa_key_attributes_t *attributes,
				     const uint8_t *key_buffer, size_t key_buffer_size,
				     psa_algorithm_t alg, const uint8_t *hash, size_t hash_length,
				     const uint8_t *signature, size_t signature_length)
{
	psa_status_t status = PSA_ERROR_CORRUPTION_DETECTED;
	psa_key_location_t location =
		PSA_KEY_LIFETIME_GET_LOCATION(psa_get_key_lifetime(attributes));

	if (location == PSA_KEY_LOCATION_LOCAL_STORAGE) {
		/*
		 * Key is stored in the slot in export representation, so
		 * cycle through all known transparent accelerators
		 */

		/* Fell through, meaning no accelerator supports this operation */
		operation->id = PSA_CRYPTO_MBED_TLS_DRIVER_ID;
		status = mbedtls_psa_verify_hash_start(&operation->ctx.mbedtls_ctx, attributes,
						       key_buffer, key_buffer_size, alg, hash,
						       hash_length, signature, signature_length);

		/* Add cases for opaque driver here */
	} else {
		/* Key is declared with a lifetime not known to us */
		status = PSA_ERROR_INVALID_ARGUMENT;
	}

	return status;
}

static inline psa_status_t
psa_driver_wrapper_verify_hash_complete(psa_verify_hash_interruptible_operation_t *operation)
{
	if (operation->id == PSA_CRYPTO_MBED_TLS_DRIVER_ID) {
		return mbedtls_psa_verify_hash_complete(&operation->ctx.mbedtls_ctx);
	}

	return PSA_ERROR_INVALID_ARGUMENT;
}

static inline psa_status_t
psa_driver_wrapper_verify_hash_abort(psa_verify_hash_interruptible_operation_t *operation)
{
	if (operation->id == PSA_CRYPTO_MBED_TLS_DRIVER_ID) {
		return mbedtls_psa_verify_hash_abort(&operation->ctx.mbedtls_ctx);
	}

	return PSA_ERROR_INVALID_ARGUMENT;
}

/*
 * * Calculate the key buffer size required to store the key material of a key
 * associated with an opaque driver from input key data.
 *
 * \param[in] attributes        The key attributes
 * \param[in] data              The input key data.
 * \param[in] data_length       The input data length.
 * \param[out] key_buffer_size  Minimum buffer size to contain the key material.
 *
 * \retval #PSA_SUCCESS \emptydescription
 * \retval #PSA_ERROR_INVALID_ARGUMENT \emptydescription
 * \retval #PSA_ERROR_NOT_SUPPORTED \emptydescription
 */
static inline psa_status_t
psa_driver_wrapper_get_key_buffer_size_from_key_data(const psa_key_attributes_t *attributes,
						     const uint8_t *data, size_t data_length,
						     size_t *key_buffer_size)
{
	psa_key_location_t location =
		PSA_KEY_LIFETIME_GET_LOCATION(psa_get_key_lifetime(attributes));
	psa_key_type_t key_type = psa_get_key_type(attributes);

	*key_buffer_size = 0;

	(void)location;
	(void)key_type;
	(void)data;
	(void)data_length;
	return PSA_ERROR_INVALID_ARGUMENT;
}

static inline psa_status_t psa_driver_wrapper_generate_key(
	const psa_key_attributes_t *attributes, const psa_custom_key_parameters_t *custom,
	const uint8_t *custom_data, size_t custom_data_length, uint8_t *key_buffer,
	size_t key_buffer_size, size_t *key_buffer_length)
{
	psa_status_t status = PSA_ERROR_CORRUPTION_DETECTED;
	psa_key_location_t location =
		PSA_KEY_LIFETIME_GET_LOCATION(psa_get_key_lifetime(attributes));

#if defined(PSA_WANT_KEY_TYPE_RSA_KEY_PAIR_GENERATE)
	int is_default_production =
		psa_custom_key_parameters_are_default(custom, custom_data_length);
	if (location != PSA_KEY_LOCATION_LOCAL_STORAGE && !is_default_production) {
		/*
		 * We don't support passing custom production parameters
		 * to drivers yet.
		 */
		return PSA_ERROR_NOT_SUPPORTED;
	}
#else
	int is_default_production = 1;
	(void)is_default_production;
#endif

	switch (location) {
	case PSA_KEY_LOCATION_LOCAL_STORAGE: {
#if defined(PSA_CRYPTO_ACCELERATOR_DRIVER_PRESENT)
		/* Transparent drivers are limited to generating asymmetric keys. */
		/*
		 * We don't support passing custom production parameters
		 * to drivers yet.
		 */
		if (PSA_KEY_TYPE_IS_ASYMMETRIC(psa_get_key_type(attributes)) &&
		    is_default_production) {
			/* Cycle through all known transparent accelerators */
#if defined(MBEDTLS_PSA_P256M_DRIVER_ENABLED)
			if (PSA_KEY_TYPE_IS_ECC(psa_get_key_type(attributes)) &&
			    psa_get_key_type(attributes) ==
				    PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1) &&
			    psa_get_key_bits(attributes) == 256) {
				status = p256_transparent_generate_key(
					attributes, key_buffer, key_buffer_size, key_buffer_length);
				if (status != PSA_ERROR_NOT_SUPPORTED) {
					break;
				}
			}

#endif /* MBEDTLS_PSA_P256M_DRIVER_ENABLED */
		}
#endif /* PSA_CRYPTO_ACCELERATOR_DRIVER_PRESENT */

		/* Software fallback */
		status = psa_generate_key_internal(attributes, custom, custom_data,
						   custom_data_length, key_buffer, key_buffer_size,
						   key_buffer_length);
		break;

		/* Add cases for opaque driver here */
	}
	default:
		/* Key is declared with a lifetime not known to us */
		status = PSA_ERROR_INVALID_ARGUMENT;
		break;
	}

	return status;
}

static inline psa_status_t psa_driver_wrapper_import_key(const psa_key_attributes_t *attributes,
							 const uint8_t *data, size_t data_length,
							 uint8_t *key_buffer,
							 size_t key_buffer_size,
							 size_t *key_buffer_length, size_t *bits)
{

	psa_status_t status = PSA_ERROR_CORRUPTION_DETECTED;
	psa_key_location_t location =
		PSA_KEY_LIFETIME_GET_LOCATION(psa_get_key_lifetime(attributes));

	if (location == PSA_KEY_LOCATION_LOCAL_STORAGE) {
		/*
		 * Key is stored in the slot in export representation, so
		 * cycle through all known transparent accelerators
		 */
#if defined(PSA_CRYPTO_ACCELERATOR_DRIVER_PRESENT)

#if (defined(MBEDTLS_PSA_P256M_DRIVER_ENABLED))
		status = p256_transparent_import_key(attributes, data, data_length, key_buffer,
						     key_buffer_size, key_buffer_length, bits);

		if (status != PSA_ERROR_NOT_SUPPORTED) {
			return status;
		}
#endif

#endif /* PSA_CRYPTO_ACCELERATOR_DRIVER_PRESENT */

		/* Fell through, meaning no accelerator supports this operation */
		return psa_import_key_into_slot(attributes, data, data_length, key_buffer,
						key_buffer_size, key_buffer_length, bits);
		/* Add cases for opaque driver here */
	} else {
		(void)status;
		return PSA_ERROR_INVALID_ARGUMENT;
	}
}

static inline psa_status_t psa_driver_wrapper_export_key(const psa_key_attributes_t *attributes,
							 const uint8_t *key_buffer,
							 size_t key_buffer_size, uint8_t *data,
							 size_t data_size, size_t *data_length)

{

	psa_status_t status = PSA_ERROR_INVALID_ARGUMENT;
	psa_key_location_t location =
		PSA_KEY_LIFETIME_GET_LOCATION(psa_get_key_lifetime(attributes));

	if (location == PSA_KEY_LOCATION_LOCAL_STORAGE) {
		return psa_export_key_internal(attributes, key_buffer, key_buffer_size, data,
					       data_size, data_length);

		/* Add cases for opaque driver here */
	} else {
		/* Key is declared with a lifetime not known to us */
		return status;
	}
}

static inline psa_status_t
psa_driver_wrapper_copy_key(psa_key_attributes_t *attributes, const uint8_t *source_key,
			    size_t source_key_length, uint8_t *target_key_buffer,
			    size_t target_key_buffer_size, size_t *target_key_buffer_length)
{

	psa_status_t status = PSA_ERROR_CORRUPTION_DETECTED;
	psa_key_location_t location =
		PSA_KEY_LIFETIME_GET_LOCATION(psa_get_key_lifetime(attributes));

	(void)location;
	(void)source_key;
	(void)source_key_length;
	(void)target_key_buffer;
	(void)target_key_buffer_size;
	(void)target_key_buffer_length;
	status = PSA_ERROR_INVALID_ARGUMENT;
	return status;
}

/*
 * Cipher functions
 */
static inline psa_status_t
psa_driver_wrapper_cipher_encrypt(const psa_key_attributes_t *attributes, const uint8_t *key_buffer,
				  size_t key_buffer_size, psa_algorithm_t alg, const uint8_t *iv,
				  size_t iv_length, const uint8_t *input, size_t input_length,
				  uint8_t *output, size_t output_size, size_t *output_length)
{
	psa_status_t status = PSA_ERROR_CORRUPTION_DETECTED;
	psa_key_location_t location =
		PSA_KEY_LIFETIME_GET_LOCATION(psa_get_key_lifetime(attributes));

	if (location == PSA_KEY_LOCATION_LOCAL_STORAGE) {
		/*
		 * Key is stored in the slot in export representation, so
		 * cycle through all known transparent accelerators
		 */

#if defined(MBEDTLS_PSA_BUILTIN_CIPHER)
		return mbedtls_psa_cipher_encrypt(attributes, key_buffer, key_buffer_size, alg, iv,
						  iv_length, input, input_length, output,
						  output_size, output_length);
#else
		return PSA_ERROR_NOT_SUPPORTED;
#endif /* MBEDTLS_PSA_BUILTIN_CIPHER */

		/* Add cases for opaque driver here */
	} else {
		/* Key is declared with a lifetime not known to us */
		(void)status;
		(void)key_buffer;
		(void)key_buffer_size;
		(void)alg;
		(void)iv;
		(void)iv_length;
		(void)input;
		(void)input_length;
		(void)output;
		(void)output_size;
		(void)output_length;
		return PSA_ERROR_INVALID_ARGUMENT;
	}
}

static inline psa_status_t
psa_driver_wrapper_cipher_decrypt(const psa_key_attributes_t *attributes, const uint8_t *key_buffer,
				  size_t key_buffer_size, psa_algorithm_t alg, const uint8_t *input,
				  size_t input_length, uint8_t *output, size_t output_size,
				  size_t *output_length)
{
	psa_status_t status = PSA_ERROR_CORRUPTION_DETECTED;
	psa_key_location_t location =
		PSA_KEY_LIFETIME_GET_LOCATION(psa_get_key_lifetime(attributes));

	if (location == PSA_KEY_LOCATION_LOCAL_STORAGE) {
		/*
		 * Key is stored in the slot in export representation, so
		 * cycle through all known transparent accelerators
		 */

#if defined(MBEDTLS_PSA_BUILTIN_CIPHER)
		return mbedtls_psa_cipher_decrypt(attributes, key_buffer, key_buffer_size, alg,
						  input, input_length, output, output_size,
						  output_length);
#else
		return PSA_ERROR_NOT_SUPPORTED;
#endif /* MBEDTLS_PSA_BUILTIN_CIPHER */

		/* Add cases for opaque driver here */
	} else {
		/* Key is declared with a lifetime not known to us */
		(void)status;
		(void)key_buffer;
		(void)key_buffer_size;
		(void)alg;
		(void)input;
		(void)input_length;
		(void)output;
		(void)output_size;
		(void)output_length;
		return PSA_ERROR_INVALID_ARGUMENT;
	}
}

static inline psa_status_t psa_driver_wrapper_cipher_encrypt_setup(
	psa_cipher_operation_t *operation, const psa_key_attributes_t *attributes,
	const uint8_t *key_buffer, size_t key_buffer_size, psa_algorithm_t alg)
{
	psa_status_t status = PSA_ERROR_CORRUPTION_DETECTED;
	psa_key_location_t location =
		PSA_KEY_LIFETIME_GET_LOCATION(psa_get_key_lifetime(attributes));

	if (location == PSA_KEY_LOCATION_LOCAL_STORAGE) {
		/*
		 * Key is stored in the slot in export representation, so
		 * cycle through all known transparent accelerators
		 */
#if defined(MBEDTLS_PSA_BUILTIN_CIPHER)
		/* Fell through, meaning no accelerator supports this operation */
		status = mbedtls_psa_cipher_encrypt_setup(&operation->ctx.mbedtls_ctx, attributes,
							  key_buffer, key_buffer_size, alg);
		if (status == PSA_SUCCESS) {
			operation->id = PSA_CRYPTO_MBED_TLS_DRIVER_ID;
		}

		if (status != PSA_ERROR_NOT_SUPPORTED) {
			return status;
		}
#endif /* MBEDTLS_PSA_BUILTIN_CIPHER */
		return PSA_ERROR_NOT_SUPPORTED;

		/* Add cases for opaque driver here */
	} else {
		/* Key is declared with a lifetime not known to us */
		(void)status;
		(void)operation;
		(void)key_buffer;
		(void)key_buffer_size;
		(void)alg;
		return PSA_ERROR_INVALID_ARGUMENT;
	}
}

static inline psa_status_t psa_driver_wrapper_cipher_decrypt_setup(
	psa_cipher_operation_t *operation, const psa_key_attributes_t *attributes,
	const uint8_t *key_buffer, size_t key_buffer_size, psa_algorithm_t alg)
{
	psa_status_t status = PSA_ERROR_INVALID_ARGUMENT;
	psa_key_location_t location =
		PSA_KEY_LIFETIME_GET_LOCATION(psa_get_key_lifetime(attributes));

	if (location == PSA_KEY_LOCATION_LOCAL_STORAGE) {
		/*
		 * Key is stored in the slot in export representation, so
		 * cycle through all known transparent accelerators
		 */
#if defined(MBEDTLS_PSA_BUILTIN_CIPHER)
		/* Fell through, meaning no accelerator supports this operation */
		status = mbedtls_psa_cipher_decrypt_setup(&operation->ctx.mbedtls_ctx, attributes,
							  key_buffer, key_buffer_size, alg);
		if (status == PSA_SUCCESS) {
			operation->id = PSA_CRYPTO_MBED_TLS_DRIVER_ID;
		}

		return status;
#else  /* MBEDTLS_PSA_BUILTIN_CIPHER */
		return PSA_ERROR_NOT_SUPPORTED;
#endif /* MBEDTLS_PSA_BUILTIN_CIPHER */

		/* Add cases for opaque driver here */
	} else {
		/* Key is declared with a lifetime not known to us */
		(void)status;
		(void)operation;
		(void)key_buffer;
		(void)key_buffer_size;
		(void)alg;
		return PSA_ERROR_INVALID_ARGUMENT;
	}
}

static inline psa_status_t psa_driver_wrapper_cipher_set_iv(psa_cipher_operation_t *operation,
							    const uint8_t *iv, size_t iv_length)
{
#if defined(MBEDTLS_PSA_BUILTIN_CIPHER)
	if (operation->id == PSA_CRYPTO_MBED_TLS_DRIVER_ID) {
		return mbedtls_psa_cipher_set_iv(&operation->ctx.mbedtls_ctx, iv, iv_length);
	}
#endif /* MBEDTLS_PSA_BUILTIN_CIPHER */
	(void)operation;

	(void)iv;
	(void)iv_length;

	return PSA_ERROR_INVALID_ARGUMENT;
}

static inline psa_status_t psa_driver_wrapper_cipher_update(psa_cipher_operation_t *operation,
							    const uint8_t *input,
							    size_t input_length, uint8_t *output,
							    size_t output_size,
							    size_t *output_length)
{
#if defined(MBEDTLS_PSA_BUILTIN_CIPHER)
	if (operation->id == PSA_CRYPTO_MBED_TLS_DRIVER_ID) {
		return mbedtls_psa_cipher_update(&operation->ctx.mbedtls_ctx, input, input_length,
						 output, output_size, output_length);
	}
#endif /* MBEDTLS_PSA_BUILTIN_CIPHER */
	(void)operation;

	(void)input;
	(void)input_length;
	(void)output;
	(void)output_size;
	(void)output_length;

	return PSA_ERROR_INVALID_ARGUMENT;
}

static inline psa_status_t psa_driver_wrapper_cipher_finish(psa_cipher_operation_t *operation,
							    uint8_t *output, size_t output_size,
							    size_t *output_length)
{
#if defined(MBEDTLS_PSA_BUILTIN_CIPHER)
	if (operation->id == PSA_CRYPTO_MBED_TLS_DRIVER_ID) {
		return mbedtls_psa_cipher_finish(&operation->ctx.mbedtls_ctx, output, output_size,
						 output_length);
	}
#endif /* MBEDTLS_PSA_BUILTIN_CIPHER */
	(void)operation;

	(void)output;
	(void)output_size;
	(void)output_length;

	return PSA_ERROR_INVALID_ARGUMENT;
}

static inline psa_status_t psa_driver_wrapper_cipher_abort(psa_cipher_operation_t *operation)
{
	psa_status_t status = PSA_ERROR_CORRUPTION_DETECTED;

#if defined(MBEDTLS_PSA_BUILTIN_CIPHER)
	if (operation->id == PSA_CRYPTO_MBED_TLS_DRIVER_ID) {
		return mbedtls_psa_cipher_abort(&operation->ctx.mbedtls_ctx);
	}
#endif /* MBEDTLS_PSA_BUILTIN_CIPHER */
	(void)operation;

	(void)status;
	return PSA_ERROR_INVALID_ARGUMENT;
}

/*
 * Hashing functions
 */
static inline psa_status_t psa_driver_wrapper_hash_compute(psa_algorithm_t alg,
							   const uint8_t *input,
							   size_t input_length, uint8_t *hash,
							   size_t hash_size, size_t *hash_length)
{
	psa_status_t status = PSA_ERROR_CORRUPTION_DETECTED;

	/* Try accelerators first */

	/* If software fallback is compiled in, try fallback */
#if defined(MBEDTLS_PSA_BUILTIN_HASH)
	status = mbedtls_psa_hash_compute(alg, input, input_length, hash, hash_size, hash_length);
	if (status != PSA_ERROR_NOT_SUPPORTED) {
		return status;
	}
#endif
	(void)status;
	(void)alg;
	(void)input;
	(void)input_length;
	(void)hash;
	(void)hash_size;
	(void)hash_length;

	return PSA_ERROR_NOT_SUPPORTED;
}

static inline psa_status_t psa_driver_wrapper_hash_setup(psa_hash_operation_t *operation,
							 psa_algorithm_t alg)
{
	psa_status_t status = PSA_ERROR_CORRUPTION_DETECTED;

	/* Try setup on accelerators first */

	/* If software fallback is compiled in, try fallback */
#if defined(MBEDTLS_PSA_BUILTIN_HASH)
	status = mbedtls_psa_hash_setup(&operation->ctx.mbedtls_ctx, alg);
	if (status == PSA_SUCCESS) {
		operation->id = PSA_CRYPTO_MBED_TLS_DRIVER_ID;
	}

	if (status != PSA_ERROR_NOT_SUPPORTED) {
		return status;
	}
#endif
	/* Nothing left to try if we fall through here */
	(void)status;
	(void)operation;
	(void)alg;
	return PSA_ERROR_NOT_SUPPORTED;
}

static inline psa_status_t
psa_driver_wrapper_hash_clone(const psa_hash_operation_t *source_operation,
			      psa_hash_operation_t *target_operation)
{
#if defined(MBEDTLS_PSA_BUILTIN_HASH)
	if (source_operation->id == PSA_CRYPTO_MBED_TLS_DRIVER_ID) {
		target_operation->id = PSA_CRYPTO_MBED_TLS_DRIVER_ID;
		return mbedtls_psa_hash_clone(&source_operation->ctx.mbedtls_ctx,
					      &target_operation->ctx.mbedtls_ctx);
	}
#endif
	(void)source_operation;
	(void)target_operation;
	return PSA_ERROR_BAD_STATE;
}

static inline psa_status_t psa_driver_wrapper_hash_update(psa_hash_operation_t *operation,
							  const uint8_t *input, size_t input_length)
{
#if defined(MBEDTLS_PSA_BUILTIN_HASH)
	if (operation->id == PSA_CRYPTO_MBED_TLS_DRIVER_ID) {
		return mbedtls_psa_hash_update(&operation->ctx.mbedtls_ctx, input, input_length);
	}
#endif
	(void)operation;
	(void)input;
	(void)input_length;
	return PSA_ERROR_BAD_STATE;
}

static inline psa_status_t psa_driver_wrapper_hash_finish(psa_hash_operation_t *operation,
							  uint8_t *hash, size_t hash_size,
							  size_t *hash_length)
{
#if defined(MBEDTLS_PSA_BUILTIN_HASH)
	if (operation->id == PSA_CRYPTO_MBED_TLS_DRIVER_ID) {
		return mbedtls_psa_hash_finish(&operation->ctx.mbedtls_ctx, hash, hash_size,
					       hash_length);
	}
#endif
	(void)operation;
	(void)hash;
	(void)hash_size;
	(void)hash_length;
	return PSA_ERROR_BAD_STATE;
}

static inline psa_status_t psa_driver_wrapper_hash_abort(psa_hash_operation_t *operation)
{
#if defined(MBEDTLS_PSA_BUILTIN_HASH)
	if (operation->id == PSA_CRYPTO_MBED_TLS_DRIVER_ID) {
		return mbedtls_psa_hash_abort(&operation->ctx.mbedtls_ctx);
	}
#endif
	(void)operation;
	return PSA_ERROR_BAD_STATE;
}

/*
 * XOF functions
 */
static inline psa_status_t psa_driver_wrapper_xof_setup(psa_xof_operation_t *operation,
							psa_algorithm_t alg)
{
	psa_status_t status = PSA_ERROR_CORRUPTION_DETECTED;

	/* Try setup on accelerators first */

	/* If software fallback is compiled in, try fallback */
#if defined(MBEDTLS_PSA_BUILTIN_XOF)
	status = mbedtls_psa_xof_setup(&operation->ctx.mbedtls_ctx, alg);
	if (status == PSA_SUCCESS) {
		operation->id = PSA_CRYPTO_MBED_TLS_DRIVER_ID;
	}

	if (status != PSA_ERROR_NOT_SUPPORTED) {
		return status;
	}
#endif
	/* Nothing left to try if we fall through here */
	(void)status;
	(void)operation;
	(void)alg;
	return PSA_ERROR_NOT_SUPPORTED;
}

static inline psa_status_t psa_driver_wrapper_xof_set_context(psa_xof_operation_t *operation,
							      const uint8_t *context,
							      size_t context_length)
{
#if defined(MBEDTLS_PSA_BUILTIN_XOF)
	if (operation->id == PSA_CRYPTO_MBED_TLS_DRIVER_ID) {
		return mbedtls_psa_xof_set_context(&operation->ctx.mbedtls_ctx, context,
						   context_length);
	}
#endif
	(void)operation;
	(void)context;
	(void)context_length;
	return PSA_ERROR_BAD_STATE;
}

static inline psa_status_t psa_driver_wrapper_xof_update(psa_xof_operation_t *operation,
							 const uint8_t *input, size_t input_length)
{
#if defined(MBEDTLS_PSA_BUILTIN_XOF)
	if (operation->id == PSA_CRYPTO_MBED_TLS_DRIVER_ID) {
		return mbedtls_psa_xof_update(&operation->ctx.mbedtls_ctx, input, input_length);
	}
#endif
	(void)operation;
	(void)input;
	(void)input_length;
	return PSA_ERROR_BAD_STATE;
}

static inline psa_status_t psa_driver_wrapper_xof_output(psa_xof_operation_t *operation,
							 uint8_t *output, size_t output_length)
{
#if defined(MBEDTLS_PSA_BUILTIN_XOF)
	if (operation->id == PSA_CRYPTO_MBED_TLS_DRIVER_ID) {
		return mbedtls_psa_xof_output(&operation->ctx.mbedtls_ctx, output, output_length);
	}
#endif
	(void)operation;
	(void)output;
	(void)output_length;
	return PSA_ERROR_BAD_STATE;
}

static inline psa_status_t psa_driver_wrapper_xof_abort(psa_xof_operation_t *operation)
{
#if defined(MBEDTLS_PSA_BUILTIN_XOF)
	if (operation->id == PSA_CRYPTO_MBED_TLS_DRIVER_ID) {
		return mbedtls_psa_xof_abort(&operation->ctx.mbedtls_ctx);
	}
#endif
	(void)operation;
	return PSA_ERROR_BAD_STATE;
}

/*
 * AEAD functions
 */
static inline psa_status_t
psa_driver_wrapper_aead_encrypt(const psa_key_attributes_t *attributes, const uint8_t *key_buffer,
				size_t key_buffer_size, psa_algorithm_t alg, const uint8_t *nonce,
				size_t nonce_length, const uint8_t *additional_data,
				size_t additional_data_length, const uint8_t *plaintext,
				size_t plaintext_length, uint8_t *ciphertext,
				size_t ciphertext_size, size_t *ciphertext_length)
{
	psa_status_t status = PSA_ERROR_CORRUPTION_DETECTED;
	psa_key_location_t location =
		PSA_KEY_LIFETIME_GET_LOCATION(psa_get_key_lifetime(attributes));

	if (location == PSA_KEY_LOCATION_LOCAL_STORAGE) {
		/*
		 * Key is stored in the slot in export representation, so
		 * cycle through all known transparent accelerators
		 */

		/* Fell through, meaning no accelerator supports this operation */
#if defined(MBEDTLS_PSA_BUILTIN_AEAD)
		return mbedtls_psa_aead_encrypt(attributes, key_buffer, key_buffer_size, alg, nonce,
						nonce_length, additional_data,
						additional_data_length, plaintext, plaintext_length,
						ciphertext, ciphertext_size, ciphertext_length);
#else
		return PSA_ERROR_NOT_SUPPORTED;
#endif

		/* Add cases for opaque driver here */
	} else {
		/* Key is declared with a lifetime not known to us */
		(void)status;
		(void)key_buffer;
		(void)key_buffer_size;
		(void)alg;
		(void)nonce;
		(void)nonce_length;
		(void)additional_data;
		(void)additional_data_length;
		(void)plaintext;
		(void)plaintext_length;
		(void)ciphertext;
		(void)ciphertext_size;
		(void)ciphertext_length;
		return PSA_ERROR_INVALID_ARGUMENT;
	}
}

static inline psa_status_t
psa_driver_wrapper_aead_decrypt(const psa_key_attributes_t *attributes, const uint8_t *key_buffer,
				size_t key_buffer_size, psa_algorithm_t alg, const uint8_t *nonce,
				size_t nonce_length, const uint8_t *additional_data,
				size_t additional_data_length, const uint8_t *ciphertext,
				size_t ciphertext_length, uint8_t *plaintext, size_t plaintext_size,
				size_t *plaintext_length)
{
	psa_status_t status = PSA_ERROR_CORRUPTION_DETECTED;
	psa_key_location_t location =
		PSA_KEY_LIFETIME_GET_LOCATION(psa_get_key_lifetime(attributes));

	if (location == PSA_KEY_LOCATION_LOCAL_STORAGE) {
		/*
		 * Key is stored in the slot in export representation, so
		 * cycle through all known transparent accelerators
		 */

		/* Fell through, meaning no accelerator supports this operation */
#if defined(MBEDTLS_PSA_BUILTIN_AEAD)
		return mbedtls_psa_aead_decrypt(
			attributes, key_buffer, key_buffer_size, alg, nonce, nonce_length,
			additional_data, additional_data_length, ciphertext, ciphertext_length,
			plaintext, plaintext_size, plaintext_length);
#else
		return PSA_ERROR_NOT_SUPPORTED;
#endif

		/* Add cases for opaque driver here */
	} else {
		/* Key is declared with a lifetime not known to us */
		(void)status;
		(void)key_buffer;
		(void)key_buffer_size;
		(void)alg;
		(void)nonce;
		(void)nonce_length;
		(void)additional_data;
		(void)additional_data_length;
		(void)ciphertext;
		(void)ciphertext_length;
		(void)plaintext;
		(void)plaintext_size;
		(void)plaintext_length;
		return PSA_ERROR_INVALID_ARGUMENT;
	}
}

static inline psa_status_t psa_driver_wrapper_aead_encrypt_setup(
	psa_aead_operation_t *operation, const psa_key_attributes_t *attributes,
	const uint8_t *key_buffer, size_t key_buffer_size, psa_algorithm_t alg)
{
	psa_status_t status = PSA_ERROR_CORRUPTION_DETECTED;
	psa_key_location_t location =
		PSA_KEY_LIFETIME_GET_LOCATION(psa_get_key_lifetime(attributes));

	if (location == PSA_KEY_LOCATION_LOCAL_STORAGE) {
		/*
		 * Key is stored in the slot in export representation, so
		 * cycle through all known transparent accelerators
		 */

		/* Fell through, meaning no accelerator supports this operation */
#if defined(MBEDTLS_PSA_BUILTIN_AEAD)
		operation->id = PSA_CRYPTO_MBED_TLS_DRIVER_ID;
		status = mbedtls_psa_aead_encrypt_setup(&operation->ctx.mbedtls_ctx, attributes,
							key_buffer, key_buffer_size, alg);
		return status;
#else
		return PSA_ERROR_NOT_SUPPORTED;
#endif

		/* Add cases for opaque driver here */
	} else {
		/* Key is declared with a lifetime not known to us */
		(void)status;
		(void)operation;
		(void)key_buffer;
		(void)key_buffer_size;
		(void)alg;
		return PSA_ERROR_INVALID_ARGUMENT;
	}
}

static inline psa_status_t psa_driver_wrapper_aead_decrypt_setup(
	psa_aead_operation_t *operation, const psa_key_attributes_t *attributes,
	const uint8_t *key_buffer, size_t key_buffer_size, psa_algorithm_t alg)
{
	psa_status_t status = PSA_ERROR_CORRUPTION_DETECTED;
	psa_key_location_t location =
		PSA_KEY_LIFETIME_GET_LOCATION(psa_get_key_lifetime(attributes));

	if (location == PSA_KEY_LOCATION_LOCAL_STORAGE) {
		/*
		 * Key is stored in the slot in export representation, so
		 * cycle through all known transparent accelerators
		 */

		/* Fell through, meaning no accelerator supports this operation */
#if defined(MBEDTLS_PSA_BUILTIN_AEAD)
		operation->id = PSA_CRYPTO_MBED_TLS_DRIVER_ID;
		status = mbedtls_psa_aead_decrypt_setup(&operation->ctx.mbedtls_ctx, attributes,
							key_buffer, key_buffer_size, alg);
		return status;
#else
		return PSA_ERROR_NOT_SUPPORTED;
#endif
		/* Add cases for opaque driver here */
	} else {
		/* Key is declared with a lifetime not known to us */
		(void)status;
		(void)operation;
		(void)key_buffer;
		(void)key_buffer_size;
		(void)alg;
		return PSA_ERROR_INVALID_ARGUMENT;
	}
}

static inline psa_status_t psa_driver_wrapper_aead_set_nonce(psa_aead_operation_t *operation,
							     const uint8_t *nonce,
							     size_t nonce_length)
{
#if defined(MBEDTLS_PSA_BUILTIN_AEAD)
	if (operation->id == PSA_CRYPTO_MBED_TLS_DRIVER_ID) {
		return mbedtls_psa_aead_set_nonce(&operation->ctx.mbedtls_ctx, nonce, nonce_length);
	}
#endif /* MBEDTLS_PSA_BUILTIN_AEAD */
	(void)operation;

	(void)nonce;
	(void)nonce_length;

	return PSA_ERROR_INVALID_ARGUMENT;
}

static inline psa_status_t psa_driver_wrapper_aead_set_lengths(psa_aead_operation_t *operation,
							       size_t ad_length,
							       size_t plaintext_length)
{
#if defined(MBEDTLS_PSA_BUILTIN_AEAD)
	if (operation->id == PSA_CRYPTO_MBED_TLS_DRIVER_ID) {
		return mbedtls_psa_aead_set_lengths(&operation->ctx.mbedtls_ctx, ad_length,
						    plaintext_length);
	}
#endif /* MBEDTLS_PSA_BUILTIN_AEAD */
	(void)operation;

	(void)ad_length;
	(void)plaintext_length;

	return PSA_ERROR_INVALID_ARGUMENT;
}

static inline psa_status_t psa_driver_wrapper_aead_update_ad(psa_aead_operation_t *operation,
							     const uint8_t *input,
							     size_t input_length)
{
#if defined(MBEDTLS_PSA_BUILTIN_AEAD)
	if (operation->id == PSA_CRYPTO_MBED_TLS_DRIVER_ID) {
		return mbedtls_psa_aead_update_ad(&operation->ctx.mbedtls_ctx, input, input_length);
	}
#endif /* MBEDTLS_PSA_BUILTIN_AEAD */
	(void)operation;

	(void)input;
	(void)input_length;

	return PSA_ERROR_INVALID_ARGUMENT;
}

static inline psa_status_t psa_driver_wrapper_aead_update(psa_aead_operation_t *operation,
							  const uint8_t *input, size_t input_length,
							  uint8_t *output, size_t output_size,
							  size_t *output_length)
{
#if defined(MBEDTLS_PSA_BUILTIN_AEAD)
	if (operation->id == PSA_CRYPTO_MBED_TLS_DRIVER_ID) {
		return mbedtls_psa_aead_update(&operation->ctx.mbedtls_ctx, input, input_length,
					       output, output_size, output_length);
	}
#endif /* MBEDTLS_PSA_BUILTIN_AEAD */
	(void)operation;

	(void)input;
	(void)input_length;
	(void)output;
	(void)output_size;
	(void)output_length;

	return PSA_ERROR_INVALID_ARGUMENT;
}

static inline psa_status_t psa_driver_wrapper_aead_finish(psa_aead_operation_t *operation,
							  uint8_t *ciphertext,
							  size_t ciphertext_size,
							  size_t *ciphertext_length, uint8_t *tag,
							  size_t tag_size, size_t *tag_length)
{
#if defined(MBEDTLS_PSA_BUILTIN_AEAD)
	if (operation->id == PSA_CRYPTO_MBED_TLS_DRIVER_ID) {
		return mbedtls_psa_aead_finish(&operation->ctx.mbedtls_ctx, ciphertext,
					       ciphertext_size, ciphertext_length, tag, tag_size,
					       tag_length);
	}
#endif /* MBEDTLS_PSA_BUILTIN_AEAD */
	(void)operation;

	(void)ciphertext;
	(void)ciphertext_size;
	(void)ciphertext_length;
	(void)tag;
	(void)tag_size;
	(void)tag_length;

	return PSA_ERROR_INVALID_ARGUMENT;
}

static inline psa_status_t psa_driver_wrapper_aead_verify(psa_aead_operation_t *operation,
							  uint8_t *plaintext, size_t plaintext_size,
							  size_t *plaintext_length,
							  const uint8_t *tag, size_t tag_length)
{
#if defined(MBEDTLS_PSA_BUILTIN_AEAD)
	if (operation->id == PSA_CRYPTO_MBED_TLS_DRIVER_ID) {
		psa_status_t status = PSA_ERROR_CORRUPTION_DETECTED;
		uint8_t check_tag[PSA_AEAD_TAG_MAX_SIZE];
		size_t check_tag_length;

		status = mbedtls_psa_aead_finish(&operation->ctx.mbedtls_ctx, plaintext,
						 plaintext_size, plaintext_length, check_tag,
						 sizeof(check_tag), &check_tag_length);

		if (status == PSA_SUCCESS) {
			if (tag_length != check_tag_length ||
			    mbedtls_ct_memcmp(tag, check_tag, tag_length) != 0) {
				status = PSA_ERROR_INVALID_SIGNATURE;
			}
		}

		mbedtls_platform_zeroize(check_tag, sizeof(check_tag));

		return status;
	}

#endif /* MBEDTLS_PSA_BUILTIN_AEAD */
	(void)operation;

	(void)plaintext;
	(void)plaintext_size;
	(void)plaintext_length;
	(void)tag;
	(void)tag_length;

	return PSA_ERROR_INVALID_ARGUMENT;
}

static inline psa_status_t psa_driver_wrapper_aead_abort(psa_aead_operation_t *operation)
{
#if defined(MBEDTLS_PSA_BUILTIN_AEAD)
	if (operation->id == PSA_CRYPTO_MBED_TLS_DRIVER_ID) {
		return mbedtls_psa_aead_abort(&operation->ctx.mbedtls_ctx);
	}
#endif /* MBEDTLS_PSA_BUILTIN_AEAD */
	(void)operation;

	return PSA_ERROR_INVALID_ARGUMENT;
}

/*
 * MAC functions
 */
static inline psa_status_t psa_driver_wrapper_mac_compute(const psa_key_attributes_t *attributes,
							  const uint8_t *key_buffer,
							  size_t key_buffer_size,
							  psa_algorithm_t alg, const uint8_t *input,
							  size_t input_length, uint8_t *mac,
							  size_t mac_size, size_t *mac_length)
{
	psa_status_t status = PSA_ERROR_CORRUPTION_DETECTED;
	psa_key_location_t location =
		PSA_KEY_LIFETIME_GET_LOCATION(psa_get_key_lifetime(attributes));

	if (location == PSA_KEY_LOCATION_LOCAL_STORAGE) {
		/*
		 * Key is stored in the slot in export representation, so
		 * cycle through all known transparent accelerators
		 */
#if defined(MBEDTLS_PSA_BUILTIN_MAC)
		/* Fell through, meaning no accelerator supports this operation */
		status = mbedtls_psa_mac_compute(attributes, key_buffer, key_buffer_size, alg,
						 input, input_length, mac, mac_size, mac_length);
		if (status != PSA_ERROR_NOT_SUPPORTED) {
			return status;
		}
#endif /* MBEDTLS_PSA_BUILTIN_MAC */
		return PSA_ERROR_NOT_SUPPORTED;

		/* Add cases for opaque driver here */
	} else {
		/* Key is declared with a lifetime not known to us */
		(void)key_buffer;
		(void)key_buffer_size;
		(void)alg;
		(void)input;
		(void)input_length;
		(void)mac;
		(void)mac_size;
		(void)mac_length;
		(void)status;
		return PSA_ERROR_INVALID_ARGUMENT;
	}
}

static inline psa_status_t psa_driver_wrapper_mac_sign_setup(psa_mac_operation_t *operation,
							     const psa_key_attributes_t *attributes,
							     const uint8_t *key_buffer,
							     size_t key_buffer_size,
							     psa_algorithm_t alg)
{
	psa_status_t status = PSA_ERROR_CORRUPTION_DETECTED;
	psa_key_location_t location =
		PSA_KEY_LIFETIME_GET_LOCATION(psa_get_key_lifetime(attributes));

	if (location == PSA_KEY_LOCATION_LOCAL_STORAGE) {
		/*
		 * Key is stored in the slot in export representation, so
		 * cycle through all known transparent accelerators
		 */
#if defined(MBEDTLS_PSA_BUILTIN_MAC)
		/* Fell through, meaning no accelerator supports this operation */
		status = mbedtls_psa_mac_sign_setup(&operation->ctx.mbedtls_ctx, attributes,
						    key_buffer, key_buffer_size, alg);
		if (status == PSA_SUCCESS) {
			operation->id = PSA_CRYPTO_MBED_TLS_DRIVER_ID;
		}

		if (status != PSA_ERROR_NOT_SUPPORTED) {
			return status;
		}
#endif /* MBEDTLS_PSA_BUILTIN_MAC */
		return PSA_ERROR_NOT_SUPPORTED;

		/* Add cases for opaque driver here */
	} else {
		/* Key is declared with a lifetime not known to us */
		(void)status;
		(void)operation;
		(void)key_buffer;
		(void)key_buffer_size;
		(void)alg;
		return PSA_ERROR_INVALID_ARGUMENT;
	}
}

static inline psa_status_t psa_driver_wrapper_mac_verify_setup(
	psa_mac_operation_t *operation, const psa_key_attributes_t *attributes,
	const uint8_t *key_buffer, size_t key_buffer_size, psa_algorithm_t alg)
{
	psa_status_t status = PSA_ERROR_CORRUPTION_DETECTED;
	psa_key_location_t location =
		PSA_KEY_LIFETIME_GET_LOCATION(psa_get_key_lifetime(attributes));

	if (location == PSA_KEY_LOCATION_LOCAL_STORAGE) {
		/*
		 * Key is stored in the slot in export representation, so
		 * cycle through all known transparent accelerators
		 */
#if defined(MBEDTLS_PSA_BUILTIN_MAC)
		/* Fell through, meaning no accelerator supports this operation */
		status = mbedtls_psa_mac_verify_setup(&operation->ctx.mbedtls_ctx, attributes,
						      key_buffer, key_buffer_size, alg);
		if (status == PSA_SUCCESS) {
			operation->id = PSA_CRYPTO_MBED_TLS_DRIVER_ID;
		}

		if (status != PSA_ERROR_NOT_SUPPORTED) {
			return status;
		}
#endif /* MBEDTLS_PSA_BUILTIN_MAC */
		return PSA_ERROR_NOT_SUPPORTED;

		/* Add cases for opaque driver here */
	} else {
		/* Key is declared with a lifetime not known to us */
		(void)status;
		(void)operation;
		(void)key_buffer;
		(void)key_buffer_size;
		(void)alg;
		return PSA_ERROR_INVALID_ARGUMENT;
	}
}

static inline psa_status_t psa_driver_wrapper_mac_update(psa_mac_operation_t *operation,
							 const uint8_t *input, size_t input_length)
{
#if defined(MBEDTLS_PSA_BUILTIN_MAC)
	if (operation->id == PSA_CRYPTO_MBED_TLS_DRIVER_ID) {
		return mbedtls_psa_mac_update(&operation->ctx.mbedtls_ctx, input, input_length);
	}
#endif /* MBEDTLS_PSA_BUILTIN_MAC */
	(void)operation;
	(void)input;
	(void)input_length;
	return PSA_ERROR_INVALID_ARGUMENT;
}

static inline psa_status_t psa_driver_wrapper_mac_sign_finish(psa_mac_operation_t *operation,
							      uint8_t *mac, size_t mac_size,
							      size_t *mac_length)
{
#if defined(MBEDTLS_PSA_BUILTIN_MAC)
	if (operation->id == PSA_CRYPTO_MBED_TLS_DRIVER_ID) {
		return mbedtls_psa_mac_sign_finish(&operation->ctx.mbedtls_ctx, mac, mac_size,
						   mac_length);
	}
#endif /* MBEDTLS_PSA_BUILTIN_MAC */
	(void)operation;
	(void)mac;
	(void)mac_size;
	(void)mac_length;
	return PSA_ERROR_INVALID_ARGUMENT;
}

static inline psa_status_t psa_driver_wrapper_mac_verify_finish(psa_mac_operation_t *operation,
								const uint8_t *mac,
								size_t mac_length)
{
#if defined(MBEDTLS_PSA_BUILTIN_MAC)
	if (operation->id == PSA_CRYPTO_MBED_TLS_DRIVER_ID) {
		return mbedtls_psa_mac_verify_finish(&operation->ctx.mbedtls_ctx, mac, mac_length);
	}
#endif /* MBEDTLS_PSA_BUILTIN_MAC */
	(void)operation;
	(void)mac;
	(void)mac_length;
	return PSA_ERROR_INVALID_ARGUMENT;
}

static inline psa_status_t psa_driver_wrapper_mac_abort(psa_mac_operation_t *operation)
{
#if defined(MBEDTLS_PSA_BUILTIN_MAC)
	if (operation->id == PSA_CRYPTO_MBED_TLS_DRIVER_ID) {
		return mbedtls_psa_mac_abort(&operation->ctx.mbedtls_ctx);
	}
#endif /* MBEDTLS_PSA_BUILTIN_MAC */
	(void)operation;
	return PSA_ERROR_INVALID_ARGUMENT;
}

/*
 * Asymmetric cryptography
 */
static inline psa_status_t psa_driver_wrapper_asymmetric_encrypt(
	const psa_key_attributes_t *attributes, const uint8_t *key_buffer, size_t key_buffer_size,
	psa_algorithm_t alg, const uint8_t *input, size_t input_length, const uint8_t *salt,
	size_t salt_length, uint8_t *output, size_t output_size, size_t *output_length)
{
	psa_status_t status = PSA_ERROR_CORRUPTION_DETECTED;
	psa_key_location_t location =
		PSA_KEY_LIFETIME_GET_LOCATION(psa_get_key_lifetime(attributes));

	if (location == PSA_KEY_LOCATION_LOCAL_STORAGE) {
		/*
		 * Key is stored in the slot in export representation, so
		 * cycle through all known transparent accelerators
		 */
		return mbedtls_psa_asymmetric_encrypt(attributes, key_buffer, key_buffer_size, alg,
						      input, input_length, salt, salt_length,
						      output, output_size, output_length);
		/* Add cases for opaque driver here */
	} else {
		/* Key is declared with a lifetime not known to us */
		(void)status;
		(void)key_buffer;
		(void)key_buffer_size;
		(void)alg;
		(void)input;
		(void)input_length;
		(void)salt;
		(void)salt_length;
		(void)output;
		(void)output_size;
		(void)output_length;
		return PSA_ERROR_INVALID_ARGUMENT;
	}
}

static inline psa_status_t psa_driver_wrapper_asymmetric_decrypt(
	const psa_key_attributes_t *attributes, const uint8_t *key_buffer, size_t key_buffer_size,
	psa_algorithm_t alg, const uint8_t *input, size_t input_length, const uint8_t *salt,
	size_t salt_length, uint8_t *output, size_t output_size, size_t *output_length)
{
	psa_status_t status = PSA_ERROR_CORRUPTION_DETECTED;
	psa_key_location_t location =
		PSA_KEY_LIFETIME_GET_LOCATION(psa_get_key_lifetime(attributes));

	if (location == PSA_KEY_LOCATION_LOCAL_STORAGE) {
		/*
		 * Key is stored in the slot in export representation, so
		 * cycle through all known transparent accelerators
		 */
		return mbedtls_psa_asymmetric_decrypt(attributes, key_buffer, key_buffer_size, alg,
						      input, input_length, salt, salt_length,
						      output, output_size, output_length);
		/* Add cases for opaque driver here */
	} else {
		/* Key is declared with a lifetime not known to us */
		(void)status;
		(void)key_buffer;
		(void)key_buffer_size;
		(void)alg;
		(void)input;
		(void)input_length;
		(void)salt;
		(void)salt_length;
		(void)output;
		(void)output_size;
		(void)output_length;
		return PSA_ERROR_INVALID_ARGUMENT;
	}
}

static inline psa_status_t psa_driver_wrapper_key_agreement(
	const psa_key_attributes_t *attributes, const uint8_t *key_buffer, size_t key_buffer_size,
	psa_algorithm_t alg, const uint8_t *peer_key, size_t peer_key_length,
	uint8_t *shared_secret, size_t shared_secret_size, size_t *shared_secret_length)
{
	psa_status_t status = PSA_ERROR_CORRUPTION_DETECTED;
	psa_key_location_t location =
		PSA_KEY_LIFETIME_GET_LOCATION(psa_get_key_lifetime(attributes));

	if (location == PSA_KEY_LOCATION_LOCAL_STORAGE) {
		/*
		 * Key is stored in the slot in export representation, so
		 * cycle through all known transparent accelerators
		 */
#if defined(PSA_CRYPTO_ACCELERATOR_DRIVER_PRESENT)
#if defined(PSA_CRYPTO_DRIVER_BAOCHIP_BAO1X)
		status = bao1x_psa_key_agreement(attributes, key_buffer, key_buffer_size, alg,
						 peer_key, peer_key_length, shared_secret,
						 shared_secret_size, shared_secret_length);
		if (status != PSA_ERROR_NOT_SUPPORTED) {
			return status;
		}
#endif /* PSA_CRYPTO_DRIVER_BAOCHIP_BAO1X */
#if defined(MBEDTLS_PSA_P256M_DRIVER_ENABLED)
		if (PSA_KEY_TYPE_IS_ECC(psa_get_key_type(attributes)) && PSA_ALG_IS_ECDH(alg) &&
		    PSA_KEY_TYPE_ECC_GET_FAMILY(psa_get_key_type(attributes)) ==
			    PSA_ECC_FAMILY_SECP_R1 &&
		    psa_get_key_bits(attributes) == 256) {
			status = p256_transparent_key_agreement(
				attributes, key_buffer, key_buffer_size, alg, peer_key,
				peer_key_length, shared_secret, shared_secret_size,
				shared_secret_length);
			if (status != PSA_ERROR_NOT_SUPPORTED) {
				return status;
			}
		}
#endif /* MBEDTLS_PSA_P256M_DRIVER_ENABLED */
#endif /* PSA_CRYPTO_ACCELERATOR_DRIVER_PRESENT */

		/* Software Fallback */
		status = psa_key_agreement_raw_builtin(attributes, key_buffer, key_buffer_size, alg,
						       peer_key, peer_key_length, shared_secret,
						       shared_secret_size, shared_secret_length);
		return status;
	} else {
		(void)attributes;
		(void)key_buffer;
		(void)key_buffer_size;
		(void)peer_key;
		(void)peer_key_length;
		(void)shared_secret;
		(void)shared_secret_size;
		(void)shared_secret_length;
		return PSA_ERROR_NOT_SUPPORTED;
	}
}

static inline psa_status_t
psa_driver_wrapper_pake_setup(psa_pake_operation_t *operation,
			      const psa_crypto_driver_pake_inputs_t *inputs)
{
	psa_status_t status = PSA_ERROR_CORRUPTION_DETECTED;

	psa_key_location_t location =
		PSA_KEY_LIFETIME_GET_LOCATION(psa_get_key_lifetime(&inputs->attributes));

	if (location == PSA_KEY_LOCATION_LOCAL_STORAGE) {
		/*
		 * Key is stored in the slot in export representation, so
		 * cycle through all known transparent accelerators
		 */
		status = PSA_ERROR_NOT_SUPPORTED;
#if defined(MBEDTLS_PSA_BUILTIN_PAKE)
		status = mbedtls_psa_pake_setup(&operation->data.ctx.mbedtls_ctx, inputs);
		if (status == PSA_SUCCESS) {
			operation->id = PSA_CRYPTO_MBED_TLS_DRIVER_ID;
		}
#endif
		return status;
		/* Add cases for opaque driver here */
	} else {
		/* Key is declared with a lifetime not known to us */
		(void)operation;
		return PSA_ERROR_INVALID_ARGUMENT;
	}
}

static inline psa_status_t psa_driver_wrapper_pake_output(psa_pake_operation_t *operation,
							  psa_crypto_driver_pake_step_t step,
							  uint8_t *output, size_t output_size,
							  size_t *output_length)
{
#if defined(MBEDTLS_PSA_BUILTIN_PAKE)
	if (operation->id == PSA_CRYPTO_MBED_TLS_DRIVER_ID) {
		return mbedtls_psa_pake_output(&operation->data.ctx.mbedtls_ctx, step, output,
					       output_size, output_length);
	}
#endif /* MBEDTLS_PSA_BUILTIN_PAKE */
	(void)operation;
	(void)step;
	(void)output;
	(void)output_size;
	(void)output_length;
	return PSA_ERROR_INVALID_ARGUMENT;
}

static inline psa_status_t psa_driver_wrapper_pake_input(psa_pake_operation_t *operation,
							 psa_crypto_driver_pake_step_t step,
							 const uint8_t *input, size_t input_length)
{
#if defined(MBEDTLS_PSA_BUILTIN_PAKE)
	if (operation->id == PSA_CRYPTO_MBED_TLS_DRIVER_ID) {
		return mbedtls_psa_pake_input(&operation->data.ctx.mbedtls_ctx, step, input,
					      input_length);
	}
#endif /* MBEDTLS_PSA_BUILTIN_PAKE */
	(void)operation;
	(void)step;
	(void)input;
	(void)input_length;
	return PSA_ERROR_INVALID_ARGUMENT;
}

static inline psa_status_t psa_driver_wrapper_pake_get_shared_key(psa_pake_operation_t *operation,
								  uint8_t *output,
								  size_t output_size,
								  size_t *output_length)
{
#if defined(MBEDTLS_PSA_BUILTIN_PAKE)
	if (operation->id == PSA_CRYPTO_MBED_TLS_DRIVER_ID) {
		return mbedtls_psa_pake_get_implicit_key(&operation->data.ctx.mbedtls_ctx, output,
							 output_size, output_length);
	}
#endif /* MBEDTLS_PSA_BUILTIN_PAKE */
	(void)operation;
	(void)output;
	(void)output_size;
	(void)output_length;
	return PSA_ERROR_INVALID_ARGUMENT;
}

static inline psa_status_t psa_driver_wrapper_pake_abort(psa_pake_operation_t *operation)
{
#if defined(MBEDTLS_PSA_BUILTIN_PAKE)
	if (operation->id == PSA_CRYPTO_MBED_TLS_DRIVER_ID) {
		return mbedtls_psa_pake_abort(&operation->data.ctx.mbedtls_ctx);
	}
#endif /* MBEDTLS_PSA_BUILTIN_PAKE */
	(void)operation;
	return PSA_ERROR_INVALID_ARGUMENT;
}

#endif /* MBEDTLS_PSA_CRYPTO_C */

#endif /* PSA_CRYPTO_DRIVER_WRAPPERS_H */
