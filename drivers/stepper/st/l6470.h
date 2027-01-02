/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Frédéric Mahiant
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Internal interface between the L6470 parent device and its
 *        stepper-driver / motion-controller children.
 */

#ifndef ZEPHYR_DRIVERS_STEPPER_ST_L6470_H_
#define ZEPHYR_DRIVERS_STEPPER_ST_L6470_H_

#include <stdint.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>

#include "l6470_reg.h"

/* SPI mode 3, 8-bit frames, MSB first (§8) */
#define L6470_SPI_OPERATION                                                                        \
	(SPI_OP_MODE_CONTROLLER | SPI_WORD_SET(8) | SPI_TRANSFER_MSB | SPI_MODE_CPOL |             \
	 SPI_MODE_CPHA)

/* CS must stay high for t_disCS = 800 ns between bytes (Table 5) */
#define L6470_T_DISCS_US 1

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Node identifier of the okay child of @p parent_node_id with compatible @p compat. */
#define L6470_DT_CHILD_BY_COMPAT(parent_node_id, compat)                                           \
	DT_FOREACH_CHILD_STATUS_OKAY_VARGS(parent_node_id, L6470_DT_CHILD_BY_COMPAT_HELPER, compat)

#define L6470_DT_CHILD_BY_COMPAT_HELPER(node_id, compat)                                           \
	COND_CODE_1(DT_NODE_HAS_COMPAT(node_id, compat), (node_id), ())

/**
 * @brief Mutex of a daisy chain, to hold while the bytes of a command are sent.
 *
 * @param dev L6470 daisy chain device.
 */
struct k_mutex *l6470_chain_lock(const struct device *dev);

/**
 * @brief One CS cycle of a daisy chain: a byte for one chip, NOP for the others.
 *
 * @param dev L6470 daisy chain device.
 * @param position Position of the chip, 0 being the one wired to MOSI.
 * @param tx Byte sent to the chip.
 * @param rx Byte returned by the chip, may be NULL.
 */
int l6470_chain_xfer_byte(const struct device *dev, uint8_t position, uint8_t tx, uint8_t *rx);

/**
 * @brief Send a command byte followed by an argument of @p arg_len bytes (MSB first).
 *
 * @param dev L6470 parent device.
 * @param cmd Command byte (opcode with any DIR/ACT bits already OR'ed in).
 * @param arg Argument value.
 * @param arg_len Number of argument bytes, 0 to 3.
 */
int l6470_send(const struct device *dev, uint8_t cmd, uint32_t arg, uint8_t arg_len);

/** @brief Send a command without argument (stops, HiZ, ResetPos, ...). */
static inline int l6470_cmd(const struct device *dev, uint8_t cmd)
{
	return l6470_send(dev, cmd, 0, 0);
}

/** @brief SetParam: write @p value to register @p reg (length from the register map). */
int l6470_set_param(const struct device *dev, uint8_t reg, uint32_t value);

/** @brief GetParam: read register @p reg into @p value (not sign-extended). */
int l6470_get_param(const struct device *dev, uint8_t reg, uint32_t *value);

/**
 * @brief GetStatus: read STATUS and clear its latched flags.
 *
 * Reserved for the parent's status work item, which turns the latched flags
 * into events. Elsewhere use l6470_read_status() so no event is lost.
 */
int l6470_get_status(const struct device *dev, uint16_t *status);

/** @brief GetParam(STATUS): read STATUS without clearing its latched flags. */
static inline int l6470_read_status(const struct device *dev, uint16_t *status)
{
	uint32_t value;
	int ret;

	ret = l6470_get_param(dev, L6470_REG_STATUS, &value);
	if (ret == 0) {
		*status = (uint16_t)value;
	}

	return ret;
}

/**
 * @brief Report the end of a motion command when BUSY is not wired.
 *
 * Called by the motion controller after starting a command that ends with a
 * BUSY release (Move, GoTo, SoftStop). Without busy-gpios, the parent then
 * polls STATUS until BUSY is released. No-op when busy-gpios is wired.
 */
void l6470_poll_motion(const struct device *dev);

/**
 * @brief Status hooks called by the parent from its work item after a GetStatus.
 *
 * Implemented by the children. They translate @p status into their own events.
 */
void l6470_stepper_driver_handle_status(const struct device *dev, uint16_t status);
void l6470_stepper_ctrl_handle_status(const struct device *dev, uint16_t status);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_DRIVERS_STEPPER_ST_L6470_H_ */
