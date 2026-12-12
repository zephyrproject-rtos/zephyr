/*
 * Copyright (c) 2026 Pedro Ramos
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Channel indexes and installation topologies of AC energy meters
 * @ingroup sensor_energy_meter
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_SENSOR_ENERGY_METER_H_
#define ZEPHYR_INCLUDE_DRIVERS_SENSOR_ENERGY_METER_H_

#include <stdint.h>

#include <zephyr/drivers/sensor.h>
#include <zephyr/sys/util_macro.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup sensor_energy_meter Energy meters
 * @ingroup sensor_interface
 *
 * An energy meter reports most AC quantities once per line of the
 * installation. The line is the channel index, @ref sensor_chan_spec.chan_idx,
 * and which lines a channel has depends on the topology of the installation,
 * see sensor_ac_topology_lines().
 *
 * @{
 */

/** Channel index of phase A (L1). */
#define SENSOR_CHAN_IDX_PHASE_A 0
/** Channel index of phase B (L2). */
#define SENSOR_CHAN_IDX_PHASE_B 1
/** Channel index of phase C (L3). */
#define SENSOR_CHAN_IDX_PHASE_C 2
/** Channel index of the neutral. */
#define SENSOR_CHAN_IDX_NEUTRAL 3
/**
 * Channel index of the totals over the phases, and of values of the whole
 * installation, such as its frequency.
 */
#define SENSOR_CHAN_IDX_TOTAL   4

/**
 * @brief Wiring of an AC power line
 *
 * The value of @ref SENSOR_ATTR_AC_TOPOLOGY.
 */
enum sensor_ac_topology {
	/** Single phase, two wires: phase A and neutral. */
	SENSOR_AC_TOPOLOGY_1P2W,
	/** Split phase, three wires: phases A and B, 180 degrees apart, and neutral. */
	SENSOR_AC_TOPOLOGY_1P3W,
	/** Two phases of a three-phase system, three wires: phases A and B and neutral. */
	SENSOR_AC_TOPOLOGY_2P3W,
	/**
	 * Three phases, three wires, without neutral. Phase B is the reference
	 * of the measurements on lines A and C.
	 */
	SENSOR_AC_TOPOLOGY_3P3W,
	/** Three phases, four wires: phases A, B and C and neutral. */
	SENSOR_AC_TOPOLOGY_3P4W,
};

/** @cond INTERNAL_HIDDEN */
#define SENSOR_AC_A BIT(SENSOR_CHAN_IDX_PHASE_A)
#define SENSOR_AC_B BIT(SENSOR_CHAN_IDX_PHASE_B)
#define SENSOR_AC_C BIT(SENSOR_CHAN_IDX_PHASE_C)
#define SENSOR_AC_N BIT(SENSOR_CHAN_IDX_NEUTRAL)
#define SENSOR_AC_T BIT(SENSOR_CHAN_IDX_TOTAL)
/** @endcond */

/**
 * @brief Get the lines a channel can have in an installation topology
 *
 * A meter may not measure every line returned here: a neutral current, for
 * instance, is only reported if the meter has a sensor on the neutral.
 * A decoder returns no data for the lines the current topology does not have.
 *
 * - @ref SENSOR_CHAN_VOLTAGE is the voltage between a phase and the neutral,
 *   so a topology without neutral has none.
 * - @ref SENSOR_CHAN_VOLTAGE_LL is the voltage between two phases: on line A,
 *   between A and B; on line B, between B and C; on line C, between C and A.
 *   In @ref SENSOR_AC_TOPOLOGY_3P3W, it is measured against phase B: on
 *   line A, between A and B; on line C, between C and B.
 * - In @ref SENSOR_AC_TOPOLOGY_3P3W, power and energy on lines A and C are
 *   those of the two measuring elements, not of the phases; only their total
 *   is the power or energy of the installation.
 * - @ref SENSOR_CHAN_VOLTAGE_ANGLE is relative to line A, which has none.
 * - @ref SENSOR_CHAN_FREQUENCY is a value of the installation, on the total.
 *
 * @param[in] topology Topology of the installation
 * @param[in] chan Channel type
 * @return Bit mask of the channel indexes, BIT(SENSOR_CHAN_IDX_PHASE_A) to
 *         BIT(SENSOR_CHAN_IDX_TOTAL); 0 if @p chan is not an AC channel or
 *         @p topology is unknown.
 */
static inline uint8_t sensor_ac_topology_lines(enum sensor_ac_topology topology,
					       enum sensor_channel chan)
{
	uint8_t phases;
	uint8_t neutral;

	switch (topology) {
	case SENSOR_AC_TOPOLOGY_1P2W:
		phases = SENSOR_AC_A;
		neutral = SENSOR_AC_N;
		break;
	case SENSOR_AC_TOPOLOGY_1P3W:
	case SENSOR_AC_TOPOLOGY_2P3W:
		phases = SENSOR_AC_A | SENSOR_AC_B;
		neutral = SENSOR_AC_N;
		break;
	case SENSOR_AC_TOPOLOGY_3P3W:
		phases = SENSOR_AC_A | SENSOR_AC_C;
		neutral = 0;
		break;
	case SENSOR_AC_TOPOLOGY_3P4W:
		phases = SENSOR_AC_A | SENSOR_AC_B | SENSOR_AC_C;
		neutral = SENSOR_AC_N;
		break;
	default:
		return 0;
	}

	switch (chan) {
	case SENSOR_CHAN_VOLTAGE:
		return neutral != 0 ? phases : 0;
	case SENSOR_CHAN_VOLTAGE_LL:
		if (topology == SENSOR_AC_TOPOLOGY_3P4W || topology == SENSOR_AC_TOPOLOGY_3P3W) {
			return phases;
		}
		/* Only two phases: a single voltage, between A and B */
		return topology == SENSOR_AC_TOPOLOGY_1P2W ? 0 : SENSOR_AC_A;
	case SENSOR_CHAN_CURRENT:
		if (topology == SENSOR_AC_TOPOLOGY_3P3W) {
			/* Phase B carries a current, although no measuring element is on it */
			return SENSOR_AC_A | SENSOR_AC_B | SENSOR_AC_C;
		}
		return phases | neutral;
	case SENSOR_CHAN_PHASE_ANGLE:
		return phases;
	case SENSOR_CHAN_VOLTAGE_ANGLE:
		return phases & ~SENSOR_AC_A;
	case SENSOR_CHAN_POWER:
	case SENSOR_CHAN_REACTIVE_POWER:
	case SENSOR_CHAN_APPARENT_POWER:
	case SENSOR_CHAN_POWER_FACTOR:
	case SENSOR_CHAN_ACTIVE_ENERGY_IMPORT:
	case SENSOR_CHAN_ACTIVE_ENERGY_EXPORT:
	case SENSOR_CHAN_REACTIVE_ENERGY_IMPORT:
	case SENSOR_CHAN_REACTIVE_ENERGY_EXPORT:
	case SENSOR_CHAN_APPARENT_ENERGY:
		return phases | SENSOR_AC_T;
	case SENSOR_CHAN_FREQUENCY:
		return SENSOR_AC_T;
	default:
		return 0;
	}
}

/** @cond INTERNAL_HIDDEN */
#undef SENSOR_AC_A
#undef SENSOR_AC_B
#undef SENSOR_AC_C
#undef SENSOR_AC_N
#undef SENSOR_AC_T
/** @endcond */

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_SENSOR_ENERGY_METER_H_ */
