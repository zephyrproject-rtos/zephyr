/*
 * Copyright (c) 2023 The Chromium OS Authors
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SUBSYS_USBC_TC_COMMON_INTERNAL_H_
#define ZEPHYR_SUBSYS_USBC_TC_COMMON_INTERNAL_H_

#include <zephyr/kernel.h>
#include <zephyr/usb_c/usbc.h>
#include <zephyr/smf.h>

#include "usbc_timer.h"
#include "usbc_stack.h"
#include "usbc_config.h"

#ifdef CONFIG_USBC_CSM_DRP_TRY_SNK
/*
 * Not in the spec: bounds the wait for VBUS in Try.SNK. A DRP partner ends its
 * Sink part of the toggle (tDRP * dcSRC.DRP max), debounces our Rd (tCCDebounce)
 * and turns on VBUS (tVBUSON). The margin covers timer error.
 */
#define TC_T_TRY_SNK_VBUS_MARGIN_MS 30
#define TC_T_TRY_SNK_VBUS_MS                                                                       \
	(TC_T_DRP_PW_MAX_MS + TC_T_CC_DEBOUNCE_MAX_MS + TC_T_VBUS_ON_MAX_MS +                      \
	 TC_T_TRY_SNK_VBUS_MARGIN_MS)
#endif

enum tc_flags {
	/**
	 * Flag to track Rp resistor change when the sink attached
	 * sub-state runs
	 */
	TC_FLAGS_RP_SUBSTATE_CHANGE = 0,
	/** Tracks if VCONN is ON or OFF */
	TC_FLAGS_VCONN_ON,
};

/**
 * @brief Type-C States
 */
enum tc_state_t {
	/** Super state that opens the CC lines */
	TC_CC_OPEN_SUPER_STATE,
#ifdef CONFIG_USBC_CSM_SUPPORTS_SINK
	/** Super state that applies Rd to the CC lines */
	TC_CC_RD_SUPER_STATE,
	/** Unattached Sink State */
	TC_UNATTACHED_SNK_STATE,
	/** Attach Wait Sink State */
	TC_ATTACH_WAIT_SNK_STATE,
	/** Attached Sink State */
	TC_ATTACHED_SNK_STATE,
#endif
#ifdef CONFIG_USBC_CSM_DRP_TRY_SNK
	/** Try Sink State */
	TC_TRY_SNK_STATE,
	/** Try Wait Source State */
	TC_TRY_WAIT_SRC_STATE,
#endif
#ifdef CONFIG_USBC_CSM_SUPPORTS_SOURCE
	/** Super state that applies Rp to the CC lines */
	TC_CC_RP_SUPER_STATE,
	/** Unattached Source State */
	TC_UNATTACHED_SRC_STATE,
	/** Unattached Wait Source State */
	TC_UNATTACHED_WAIT_SRC_STATE,
	/** Attach Wait Source State */
	TC_ATTACH_WAIT_SRC_STATE,
	/** Attached Source State */
	TC_ATTACHED_SRC_STATE,
#endif
	/** Startup State */
	TC_STARTUP_STATE,
	/** Disabled State */
	TC_DISABLED_STATE,
	/** Error Recovery State */
	TC_ERROR_RECOVERY_STATE,

	/** Number of TC States */
	TC_STATE_COUNT
};

/**
 * @brief TC Layer State Machine Object
 */
struct tc_sm_t {
	/** TC layer state machine context */
	struct smf_ctx ctx;
	/** Port device */
	const struct device *dev;
	/** TC layer flags */
	atomic_t flags;
	/** VBUS measurement device */
	const struct device *vbus_dev;
	/** Port polarity */
	enum tc_cc_polarity cc_polarity;
	/** The cc state */
	enum tc_cc_states cc_state;
	/** Voltage on CC pin */
	enum tc_cc_voltage_state cc_voltage;
	/** Current CC1 value */
	enum tc_cc_voltage_state cc1;
	/** Current CC2 value */
	enum tc_cc_voltage_state cc2;

	/* Timers */

	/** tCCDebounce timer */
	struct usbc_timer_t tc_t_cc_debounce;
	/** tRpValueChange timer */
	struct usbc_timer_t tc_t_rp_value_change;
	/** tErrorRecovery timer */
	struct usbc_timer_t tc_t_error_recovery;
#ifdef CONFIG_USBC_CSM_SUPPORTS_SOURCE
	/** tVconnOff timer */
	struct usbc_timer_t tc_t_vconn_off;
#endif
#ifdef CONFIG_USBC_CSM_DRP
	/** tDRP toggle timer */
	struct usbc_timer_t tc_t_drp_toggle;
	/** Source advertisement window */
	uint32_t drp_src_window_ms;
	/** Sink advertisement window */
	uint32_t drp_snk_window_ms;
	/** PRNG state for toggle jitter */
	uint32_t drp_rng_state;
#endif
#ifdef CONFIG_USBC_CSM_DRP_TRY_SNK
	/** tDRPTry timer */
	struct usbc_timer_t tc_t_drp_try;
	/** tTryCCDebounce timer */
	struct usbc_timer_t tc_t_try_cc_debounce;
	/** Try.SNK VBUS timeout timer */
	struct usbc_timer_t tc_t_try_snk_vbus;
#endif
};
#ifdef CONFIG_USBC_CSM_DRP

/**
 * @brief Draw DRP toggle timing from PRNG xorshift to meet specs jitter
 * requirements
 *
 * @param tc Type-C state machine context
 */
static inline void tc_drp_cycle_draw(struct tc_sm_t *tc)
{
	uint32_t period_span = MIN(CONFIG_USBC_DRP_PERIOD_MS - TC_T_DRP_MIN_MS,
				   TC_T_DRP_MAX_MS - CONFIG_USBC_DRP_PERIOD_MS);
	uint32_t duty_span = MIN(CONFIG_USBC_DRP_DUTY_CYCLE - 30, 70 - CONFIG_USBC_DRP_DUTY_CYCLE);
	uint32_t period;
	uint32_t duty;
	uint32_t x;

	if (tc->drp_rng_state == 0) {
		tc->drp_rng_state = (k_cycle_get_32() ^ (uint32_t)(uintptr_t)tc->dev) | 1;
	}

	x = tc->drp_rng_state;

	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	tc->drp_rng_state = x;

	period = CONFIG_USBC_DRP_PERIOD_MS + x % (2 * period_span + 1) - period_span;
	duty = CONFIG_USBC_DRP_DUTY_CYCLE + (x >> 8) % (2 * duty_span + 1) - duty_span;

	tc->drp_src_window_ms = (period * duty) / 100;
	tc->drp_snk_window_ms = period - tc->drp_src_window_ms;
}
#endif /* CONFIG_USBC_CSM_DRP */

/**
 * @brief Sets a Type-C State
 *
 * @param dev Pointer to the device structure for the driver instance
 * @param state next Type-C State to enter
 */
void tc_set_state(const struct device *dev, const enum tc_state_t state);

/**
 * @brief Get current Type-C State
 *
 * @param dev Pointer to the device structure for the driver instance
 * @return current Type-C state
 */
enum tc_state_t tc_get_state(const struct device *dev);

/**
 * @brief Enable Power Delivery
 *
 * @param dev Pointer to the device structure for the driver instance
 * @param enable set true to enable Power Deliver
 */
void tc_pd_enable(const struct device *dev, const bool enable);

/**
 * @brief This function must only be called in the subsystem init function.
 *
 * @param dev Pointer to the device structure for the driver instance.
 */
void tc_subsys_init(const struct device *dev);

/**
 * @brief Run the TC Layer state machine. This is called from the subsystems
 *        port stack thread.
 *
 * @param dev Pointer to the device structure for the driver instance.
 * @param dpm_request Device Policy Manager request
 */
void tc_run(const struct device *dev, int32_t dpm_request);

/**
 * @brief Checks if the TC Layer is in an Attached state
 *
 * @param dev Pointer to the device structure for the driver instance.
 *
 * @retval true if TC Layer is in an Attached state, else false
 */
bool tc_is_in_attached_state(const struct device *dev);

/**
 * @brief Sets the Collision Avoidance Rp value
 *
 * @param dev Pointer to the device structure for the driver instance.
 * @param rp Collision Avoidance Rp to set
 */
void tc_select_src_collision_rp(const struct device *dev, enum tc_rp_value rp);

#ifdef CONFIG_USBC_CSM_DRP
/**
 * @brief Move the port between Attached.SRC and Attached.SNK without detaching
 *
 * Used by the Power Role Swap states. Sets the new termination, the CC
 * polarity and the TCPC's power role, as neither Attached state is under a CC
 * super state, and leaves the supply to the Attached states' entry and exit
 * handlers. Detach detection is suppressed by the policy engine's
 * PE_FLAGS_PR_SWAP_IN_PROGRESS for the duration.
 *
 * @param dev  Runtime device structure
 * @param sink true to become the Sink, false to become the Source
 *
 * @retval 0 on success
 * @retval negative errno if a TCPC write failed; the caller abandons the swap
 */
int tc_swap_power_role(const struct device *dev, bool sink);

/**
 * @brief Turn off the VBUS supply of the attached Source, which stays attached
 *
 * Used by the old Source in a Power Role Swap, which turns its supply off
 * before it asserts Rd. Leaving Attached.SRC turns it off again, harmlessly.
 *
 * @param dev Runtime device structure
 *
 * @retval 0 on success
 * @retval negative errno if the supply could not be turned off
 */
int tc_src_power_off(const struct device *dev);
#endif /* CONFIG_USBC_CSM_DRP */

#endif /* ZEPHYR_SUBSYS_USBC_TC_COMMON_INTERNAL_H_ */
