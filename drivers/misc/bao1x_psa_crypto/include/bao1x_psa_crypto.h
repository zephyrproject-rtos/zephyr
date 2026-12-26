/*
 * Copyright (c) 2026 Baochip contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_MISC_BAO1X_PSA_CRYPTO_BAO1X_PSA_CRYPTO_H_
#define ZEPHYR_DRIVERS_MISC_BAO1X_PSA_CRYPTO_BAO1X_PSA_CRYPTO_H_

#include <stddef.h>
#include <stdint.h>

#include "psa/crypto.h"

/*
 * Entry points of the PSA driver of the public key engine of the Baochip bao1x, for keys
 * of the curves secp256r1, secp256k1 and secp384r1. Each returns PSA_ERROR_NOT_SUPPORTED
 * for a key or an algorithm that the driver does not have, for which the dispatch code
 * of TF-PSA-Crypto goes on to the next driver.
 */

/**
 * @brief Export the public key of a key pair.
 *
 * @param attributes Attributes of the key
 * @param key_buffer Private key
 * @param key_buffer_size Size of the private key in bytes
 * @param data Buffer for the public key, an uncompressed point
 * @param data_size Size of the buffer in bytes
 * @param data_length Bytes of the public key
 *
 * @retval PSA_SUCCESS Success
 * @retval PSA_ERROR_NOT_SUPPORTED The driver does not have the key type
 * @retval PSA_ERROR_INVALID_ARGUMENT The private key is not one of the curve
 * @retval PSA_ERROR_BUFFER_TOO_SMALL The buffer does not hold the public key
 * @retval PSA_ERROR_HARDWARE_FAILURE The engine did not finish
 */
psa_status_t bao1x_psa_export_public_key(const psa_key_attributes_t *attributes,
					 const uint8_t *key_buffer, size_t key_buffer_size,
					 uint8_t *data, size_t data_size, size_t *data_length);

/**
 * @brief Compute the shared secret of an ECDH key agreement.
 *
 * @param attributes Attributes of the private key
 * @param key_buffer Private key
 * @param key_buffer_size Size of the private key in bytes
 * @param alg Key agreement algorithm
 * @param peer_key Public key of the peer, an uncompressed point
 * @param peer_key_length Size of the public key of the peer in bytes
 * @param shared_secret Buffer for the shared secret
 * @param shared_secret_size Size of the buffer in bytes
 * @param shared_secret_length Bytes of the shared secret
 *
 * @retval PSA_SUCCESS Success
 * @retval PSA_ERROR_NOT_SUPPORTED The driver does not have the key type or the algorithm
 * @retval PSA_ERROR_INVALID_ARGUMENT A key is not one of the curve
 * @retval PSA_ERROR_BUFFER_TOO_SMALL The buffer does not hold the shared secret
 * @retval PSA_ERROR_HARDWARE_FAILURE The engine did not finish
 */
psa_status_t bao1x_psa_key_agreement(const psa_key_attributes_t *attributes,
				     const uint8_t *key_buffer, size_t key_buffer_size,
				     psa_algorithm_t alg, const uint8_t *peer_key,
				     size_t peer_key_length, uint8_t *shared_secret,
				     size_t shared_secret_size, size_t *shared_secret_length);

/**
 * @brief Sign a hash with randomized ECDSA.
 *
 * @param attributes Attributes of the key
 * @param key_buffer Private key
 * @param key_buffer_size Size of the private key in bytes
 * @param alg Signature algorithm
 * @param hash Hash to sign
 * @param hash_length Size of the hash in bytes
 * @param signature Buffer for the signature, r followed by s
 * @param signature_size Size of the buffer in bytes
 * @param signature_length Bytes of the signature
 *
 * @retval PSA_SUCCESS Success
 * @retval PSA_ERROR_NOT_SUPPORTED The driver does not have the key type or the algorithm
 * @retval PSA_ERROR_INVALID_ARGUMENT The private key is not one of the curve
 * @retval PSA_ERROR_BUFFER_TOO_SMALL The buffer does not hold the signature
 * @retval PSA_ERROR_HARDWARE_FAILURE The engine did not finish
 */
psa_status_t bao1x_psa_sign_hash(const psa_key_attributes_t *attributes,
				 const uint8_t *key_buffer, size_t key_buffer_size,
				 psa_algorithm_t alg, const uint8_t *hash, size_t hash_length,
				 uint8_t *signature, size_t signature_size,
				 size_t *signature_length);

/**
 * @brief Verify an ECDSA signature of a hash.
 *
 * @param attributes Attributes of the key
 * @param key_buffer Public key, or private key of a key pair
 * @param key_buffer_size Size of the key in bytes
 * @param alg Signature algorithm
 * @param hash Hash that was signed
 * @param hash_length Size of the hash in bytes
 * @param signature Signature, r followed by s
 * @param signature_length Size of the signature in bytes
 *
 * @retval PSA_SUCCESS The signature is valid
 * @retval PSA_ERROR_NOT_SUPPORTED The driver does not have the key type or the algorithm
 * @retval PSA_ERROR_INVALID_ARGUMENT The key is not one of the curve
 * @retval PSA_ERROR_INVALID_SIGNATURE The signature is not valid
 * @retval PSA_ERROR_HARDWARE_FAILURE The engine did not finish
 */
psa_status_t bao1x_psa_verify_hash(const psa_key_attributes_t *attributes,
				   const uint8_t *key_buffer, size_t key_buffer_size,
				   psa_algorithm_t alg, const uint8_t *hash, size_t hash_length,
				   const uint8_t *signature, size_t signature_length);

#endif /* ZEPHYR_DRIVERS_MISC_BAO1X_PSA_CRYPTO_BAO1X_PSA_CRYPTO_H_ */
