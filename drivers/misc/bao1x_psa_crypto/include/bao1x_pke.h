/*
 * Copyright (c) 2026 Baochip contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_MISC_BAO1X_PSA_CRYPTO_BAO1X_PKE_H_
#define ZEPHYR_DRIVERS_MISC_BAO1X_PSA_CRYPTO_BAO1X_PKE_H_

#include <stdint.h>

#include <zephyr/device.h>

/*
 * Public key engine of the Baochip bao1x.
 *
 * Numbers are arrays of 32-bit words, least significant word first. A point is its x
 * coordinate followed by its y coordinate. Every number of a call has the words of the
 * curve, or of the modulus.
 */

/* Words of a coordinate of the largest curve */
#define BAO1X_PKE_MAX_WORDS 12U

enum bao1x_pke_curve_id {
	BAO1X_PKE_SECP256R1,
	BAO1X_PKE_SECP256K1,
	BAO1X_PKE_SECP384R1,
	BAO1X_PKE_NUM_CURVES,
};

/* A curve y^2 = x^3 + a x + b over the field of p, with the base point g of order n */
struct bao1x_pke_curve {
	/* Words of a coordinate and of a scalar */
	uint8_t words;
	/* p followed by a, as the engine takes them */
	const uint32_t *p_a;
	const uint32_t *b;
	const uint32_t *n;
	const uint32_t *g;
};

/**
 * @brief Get the parameters of a curve.
 *
 * @param id Curve
 *
 * @return The parameters of the curve.
 */
const struct bao1x_pke_curve *bao1x_pke_curve_get(enum bao1x_pke_curve_id id);

/**
 * @brief Take the engine for a sequence of operations.
 *
 * @param dev Engine
 */
void bao1x_pke_lock(const struct device *dev);

/**
 * @brief Clear the memory of the engine and give the engine back.
 *
 * @param dev Engine
 */
void bao1x_pke_unlock(const struct device *dev);

/**
 * @brief Multiply a point of a curve by a scalar.
 *
 * @param dev Engine
 * @param curve Curve
 * @param k Scalar, which must not be zero
 * @param p Point
 * @param out The product, which may be p
 *
 * @retval 0 Success
 * @retval -EINVAL The scalar is zero
 * @retval -ETIMEDOUT The engine did not finish
 */
int bao1x_pke_point_mul(const struct device *dev, const struct bao1x_pke_curve *curve,
			const uint32_t *k, const uint32_t *p, uint32_t *out);

/**
 * @brief Add two points of a curve.
 *
 * The points must not be the negative of one another.
 *
 * @param dev Engine
 * @param curve Curve
 * @param a First point
 * @param b Second point
 * @param out The sum, which may be a or b
 *
 * @retval 0 Success
 * @retval -ETIMEDOUT The engine did not finish
 */
int bao1x_pke_point_add(const struct device *dev, const struct bao1x_pke_curve *curve,
			const uint32_t *a, const uint32_t *b, uint32_t *out);

/**
 * @brief Add two numbers modulo an odd number.
 *
 * @param dev Engine
 * @param x First number, below two to the power of the bits of n
 * @param y Second number, below two to the power of the bits of n
 * @param n Modulus, of 256 bits or more
 * @param words Words of each number
 * @param out The sum, which may be x or y
 *
 * @retval 0 Success
 * @retval -ETIMEDOUT The engine did not finish
 */
int bao1x_pke_mod_add(const struct device *dev, const uint32_t *x, const uint32_t *y,
		      const uint32_t *n, uint32_t words, uint32_t *out);

/**
 * @brief Subtract a number from another modulo an odd number.
 *
 * @param dev Engine
 * @param x Number to subtract from, below two to the power of the bits of n
 * @param y Number to subtract, below two to the power of the bits of n
 * @param n Modulus, of 256 bits or more
 * @param words Words of each number
 * @param out The difference, which may be x or y
 *
 * @retval 0 Success
 * @retval -ETIMEDOUT The engine did not finish
 */
int bao1x_pke_mod_sub(const struct device *dev, const uint32_t *x, const uint32_t *y,
		      const uint32_t *n, uint32_t words, uint32_t *out);

/**
 * @brief Multiply two numbers modulo an odd number.
 *
 * @param dev Engine
 * @param x First number, below two to the power of the bits of n
 * @param y Second number, below two to the power of the bits of n
 * @param n Modulus, of 256 bits or more
 * @param words Words of each number
 * @param out The product, which may be x or y
 *
 * @retval 0 Success
 * @retval -ETIMEDOUT The engine did not finish
 */
int bao1x_pke_mod_mul(const struct device *dev, const uint32_t *x, const uint32_t *y,
		      const uint32_t *n, uint32_t words, uint32_t *out);

/**
 * @brief Invert a number modulo another.
 *
 * @param dev Engine
 * @param x Number to invert, which must not be zero
 * @param n Modulus
 * @param words Words of each number
 * @param out The inverse, which may be x
 *
 * @retval 0 Success
 * @retval -EINVAL The number has no inverse
 * @retval -ETIMEDOUT The engine did not finish
 */
int bao1x_pke_mod_inv(const struct device *dev, const uint32_t *x, const uint32_t *n,
		      uint32_t words, uint32_t *out);

#endif /* ZEPHYR_DRIVERS_MISC_BAO1X_PSA_CRYPTO_BAO1X_PKE_H_ */
