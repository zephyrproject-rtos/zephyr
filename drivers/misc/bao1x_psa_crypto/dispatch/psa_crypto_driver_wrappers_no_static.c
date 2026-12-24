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

/* BEGIN-common headers */
#include "tf_psa_crypto_common.h"
#include "psa_crypto_aead.h"
#include "psa_crypto_cipher.h"
#include "psa_crypto_core.h"
#include "psa_crypto_driver_wrappers_no_static.h"
#include "psa_crypto_hash.h"
#include "psa_crypto_mac.h"
#include "psa_crypto_pake.h"
#include "psa_crypto_rsa.h"

#include "mbedtls/platform.h"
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

/*
 * * Get the key buffer size required to store the key material of a key
 * associated with an opaque driver.
 *
 * \param[in] attributes  The key attributes.
 * \param[out] key_buffer_size  Minimum buffer size to contain the key material
 *
 * \retval #PSA_SUCCESS
 * The minimum size for a buffer to contain the key material has been
 * returned successfully.
 * \retval #PSA_ERROR_NOT_SUPPORTED
 * The type and/or the size in bits of the key or the combination of
 * the two is not supported.
 * \retval #PSA_ERROR_INVALID_ARGUMENT
 * The key is declared with a lifetime not known to us.
 */
psa_status_t psa_driver_wrapper_get_key_buffer_size(const psa_key_attributes_t *attributes,
						    size_t *key_buffer_size)
{
	psa_key_location_t location =
		PSA_KEY_LIFETIME_GET_LOCATION(psa_get_key_lifetime(attributes));
	psa_key_type_t key_type = psa_get_key_type(attributes);
	size_t key_bits = psa_get_key_bits(attributes);

	*key_buffer_size = 0;

	(void)location;
	(void)key_type;
	(void)key_bits;
	return PSA_ERROR_INVALID_ARGUMENT;
}

psa_status_t psa_driver_wrapper_export_public_key(const psa_key_attributes_t *attributes,
						  const uint8_t *key_buffer, size_t key_buffer_size,
						  uint8_t *data, size_t data_size,
						  size_t *data_length)

{

	psa_status_t status = PSA_ERROR_INVALID_ARGUMENT;
	psa_key_location_t location =
		PSA_KEY_LIFETIME_GET_LOCATION(psa_get_key_lifetime(attributes));

	if (location == PSA_KEY_LOCATION_LOCAL_STORAGE) {
		/*
		 * Key is stored in the slot in export representation, so
		 * cycle through all known transparent accelerators
		 */
#if defined(PSA_CRYPTO_ACCELERATOR_DRIVER_PRESENT)

#if defined(PSA_CRYPTO_DRIVER_BAOCHIP_BAO1X)
		status = bao1x_psa_export_public_key(attributes, key_buffer, key_buffer_size, data,
						     data_size, data_length);
		if (status != PSA_ERROR_NOT_SUPPORTED) {
			return status;
		}
#endif /* PSA_CRYPTO_DRIVER_BAOCHIP_BAO1X */

#if (defined(MBEDTLS_PSA_P256M_DRIVER_ENABLED))
		status = p256_transparent_export_public_key(attributes, key_buffer, key_buffer_size,
							    data, data_size, data_length);

		if (status != PSA_ERROR_NOT_SUPPORTED) {
			return status;
		}
#endif

#endif /* PSA_CRYPTO_ACCELERATOR_DRIVER_PRESENT */
		/* Fell through, meaning no accelerator supports this operation */
		return psa_export_public_key_internal(attributes, key_buffer, key_buffer_size, data,
						      data_size, data_length);

		/* Add cases for opaque driver here */
	} else {
		/* Key is declared with a lifetime not known to us */
		return status;
	}
}

psa_status_t psa_driver_wrapper_get_builtin_key(psa_drv_slot_number_t slot_number,
						psa_key_attributes_t *attributes,
						uint8_t *key_buffer, size_t key_buffer_size,
						size_t *key_buffer_length)
{

	psa_key_location_t location =
		PSA_KEY_LIFETIME_GET_LOCATION(psa_get_key_lifetime(attributes));
	(void)location;
	(void)slot_number;
	(void)key_buffer;
	(void)key_buffer_size;
	(void)key_buffer_length;
	return PSA_ERROR_DOES_NOT_EXIST;
}

#endif /* MBEDTLS_PSA_CRYPTO_C */
