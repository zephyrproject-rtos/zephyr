/*
 * Copyright (c) 2026 Texas Instruments Incorporated
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Private types for the TI CC23x0 BASIC_RADIO backend.
 * Not part of the public driver API.
 */

#ifndef DRIVERS_BASIC_RADIO_BACKENDS_TI_CC23X0_BASIC_RADIO_CC23X0_H_
#define DRIVERS_BASIC_RADIO_BACKENDS_TI_CC23X0_BASIC_RADIO_CC23X0_H_

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/drivers/basic_radio.h>
#include <zephyr/drivers/basic_radio/ti_cc23x0.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>

#include <ti/drivers/rcl/RCL.h>
#include <ti/drivers/rcl/commands/generic.h>

/* Padding bytes in front of the TX header for the PBE generic image */
#define NUM_PAD_BYTES 3

/* Frame header layout of a PHY, from its LENCFG */
struct basic_radio_cc23x0_hdr {
	uint8_t len_index; /* Byte holding the length field */
	uint8_t len;       /* Header bytes up to and including the length field */
	uint8_t len_mask;  /* Length field bits within that byte */
};

/* TX power range of a PHY, from its TX power table */
struct basic_radio_cc23x0_power_range {
	bool is_known; /* False if the PHY has no TX power table */
	int8_t min_dbm;
	int8_t max_dbm;
};

/*
 * Radio state. Only one operation runs at a time, and the radio goes back
 * to IDLE before the final event of the operation is reported.
 */
enum radio_state {
	RADIO_STATE_IDLE = 0,
	RADIO_STATE_TX_ACTIVE,
	RADIO_STATE_RX_ACTIVE,
	RADIO_STATE_TONE_ACTIVE,
	RADIO_STATE_CONFIG,
};

struct basic_radio_cc23x0_data {
	RCL_Client rcl_client;
	RCL_Handle handle;
	RCL_StatsGeneric stats;

	atomic_t state;

	/* Event callback of the active operation */
	basic_radio_callback_t cb;
	void *user_data;

	/* Active PHY, NULL until a PHY is applied */
	const struct basic_radio_cc23x0_phy *phy;

	/* Frame header layout of the active PHY */
	struct basic_radio_cc23x0_hdr hdr;

	/* TX power range of the active PHY */
	struct basic_radio_cc23x0_power_range power;

	/* Current frequency, sync word, TX power and maximum length */
	uint32_t cfg_frequency_hz;
	uint32_t cfg_sync_word;
	int8_t cfg_tx_power_dbm;
	uint16_t cfg_max_packet_len;

	/* Statistics, only written from the RCL interrupt */
	uint32_t rx_ok_count;
	uint32_t rx_crc_err_count;
	uint32_t sched_reject_count;
	uint32_t cmd_started_count;
	/* Receptions ended for lack of RX buffer space (-ENOBUFS) */
	uint32_t rx_overflow_count;
};

#endif /* DRIVERS_BASIC_RADIO_BACKENDS_TI_CC23X0_BASIC_RADIO_CC23X0_H_ */
