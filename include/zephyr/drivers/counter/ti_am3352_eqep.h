/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Texas Instruments
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @ingroup ti_am3352_eqep_interface
 * @brief Public API for TI AM3352 Enhanced Quadrature Encoder Pulse (EQEP) counter
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_COUNTER_TI_AM3352_EQEP_H_
#define ZEPHYR_INCLUDE_DRIVERS_COUNTER_TI_AM3352_EQEP_H_

#include <zephyr/drivers/counter.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief TI AM3352 EQEP counter device-specific API extension
 * @defgroup ti_am3352_eqep_interface TI AM3352 EQEP counter
 * @since 4.4.0
 * @version 0.1.0
 * @ingroup counter_interface
 * @{
 */

/** Number of EQEP alarm channels */
#define TI_EQEP_ALARM_CHAN_NUM (4)

/**
 * @brief EQEP Event Source Identifiers (Logical Channels)
 *
 * These represent different interrupt sources within the EQEP peripheral,
 * not independent hardware channels. Each corresponds to a distinct functional
 * unit that can generate events and trigger callbacks through the counter API.
 */
enum ti_eqep_alarm_channel {
	/** Alarm for position compare unit */
	TI_EQEP_ALARM_CHAN_COMPARE = 0,
	/** Alarm for strobe event */
	TI_EQEP_ALARM_CHAN_STROBE = 1,
	/** Alarm for index event */
	TI_EQEP_ALARM_CHAN_INDEX = 2,
	/** Alarm for unit timeout event */
	TI_EQEP_ALARM_CHAN_TIMEOUT = 3,
};

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_COUNTER_TI_AM3352_EQEP_H_ */
