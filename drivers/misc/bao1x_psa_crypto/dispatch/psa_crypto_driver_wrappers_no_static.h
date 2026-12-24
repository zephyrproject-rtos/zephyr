/*
 * Function signatures for functionality that can be provided by
 * cryptographic accelerators.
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

#ifndef TF_PSA_CRYPTO_PSA_CRYPTO_DRIVER_WRAPPERS_NO_STATIC_H
#define TF_PSA_CRYPTO_PSA_CRYPTO_DRIVER_WRAPPERS_NO_STATIC_H

#include "psa/crypto.h"
#include "psa/crypto_driver_common.h"

psa_status_t psa_driver_wrapper_export_public_key(const psa_key_attributes_t *attributes,
						  const uint8_t *key_buffer, size_t key_buffer_size,
						  uint8_t *data, size_t data_size,
						  size_t *data_length);

psa_status_t psa_driver_wrapper_get_key_buffer_size(const psa_key_attributes_t *attributes,
						    size_t *key_buffer_size);

psa_status_t psa_driver_wrapper_get_builtin_key(psa_drv_slot_number_t slot_number,
						psa_key_attributes_t *attributes,
						uint8_t *key_buffer, size_t key_buffer_size,
						size_t *key_buffer_length);

#endif /* TF_PSA_CRYPTO_PSA_CRYPTO_DRIVER_WRAPPERS_NO_STATIC_H */

/* End of automatically generated file. */
