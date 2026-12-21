/*
 * Copyright (c) 2026 Baochip contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SOC_BAOCHIP_BAO1X_BAO1X_SCE_H_
#define ZEPHYR_SOC_BAOCHIP_BAO1X_BAO1X_SCE_H_

#include <stdint.h>

/*
 * The blocks of the security engine (SCE) of the bao1x share its control registers and
 * its RAM, and the public key engine clears that RAM for every operation. A driver of a
 * block takes the SCE while it works with the block, and compares the count of the
 * clears with the one it has seen to know whether the RAM still holds what it put there.
 */

/**
 * @brief Take the SCE for the calling thread.
 *
 * The same thread may take the SCE more than once.
 */
void bao1x_sce_lock(void);

/**
 * @brief Give the SCE back.
 */
void bao1x_sce_unlock(void);

/**
 * @brief Count that the RAM of the SCE has been cleared.
 *
 * The caller has taken the SCE.
 */
void bao1x_sce_cleared(void);

/**
 * @brief Get the count of the clears of the RAM of the SCE.
 *
 * The caller has taken the SCE.
 *
 * @return The count.
 */
uint32_t bao1x_sce_clears(void);

#endif /* ZEPHYR_SOC_BAOCHIP_BAO1X_BAO1X_SCE_H_ */
