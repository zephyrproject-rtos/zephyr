/*
 * Copyright (c) 2023 The Chromium OS Authors
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(usbc_stack, CONFIG_USBC_STACK_LOG_LEVEL);

#include "usbc_stack.h"
#include "usbc_tc_src_states_internal.h"
#include <zephyr/drivers/usb_c/usbc_ppc.h>

/**
 * @brief Spec. Release 1.3, section 4.5.2.2.7 Unattached.SRC State
 *
 * When in the Unattached.SRC state, the port is waiting to detect the
 * presence of a Sink or an Accessory.
 *
 * Requirements:
 *   1: The port shall not drive VBUS or VCONN.
 *      NOTE: Implemented in the tc_attached_src_exit
 *            function and initially set the tc_init function.
 *
 *   2: The port shall provide a separate Rp termination on the CC1 and
 *      CC2 pins.
 *      NOTE: Implemented in the tc_cc_rp super state.
 */

void tc_unattached_src_entry(void *obj)
{
	LOG_INF("Unattached.SRC");

#ifdef CONFIG_USBC_CSM_DRP
	struct tc_sm_t *tc = (struct tc_sm_t *)obj;

	/* Start DRP toggle timer with tDRP Source time */
	tc_drp_cycle_draw(tc);
	usbc_timer_start_with_value(&tc->tc_t_drp_toggle, tc->drp_src_window_ms);
#endif
}

enum smf_state_result tc_unattached_src_run(void *obj)
{
	struct tc_sm_t *tc = (struct tc_sm_t *)obj;
	const struct device *dev = tc->dev;

	/*
	 * Transition to AttachWait.SRC when:
	 *   The SRC.Rd is detected on either CC1 or CC2 pin or
	 *   SRC.Ra is detected on both CC1 and CC2 pins.
	 *   NOTE: Audio Adapter Accessory Mode is not supported, so
	 *   SRC.Ra will not be checked.
	 */
	if (tcpc_is_cc_at_least_one_rd(tc->cc1, tc->cc2)) {
#ifdef CONFIG_USBC_CSM_DRP
		/* Stop DRP toggle timer when CC connection detected */
		usbc_timer_stop(&tc->tc_t_drp_toggle);
#endif
		tc_set_state(dev, TC_ATTACH_WAIT_SRC_STATE);
		return SMF_EVENT_HANDLED;
	}

#ifdef CONFIG_USBC_CSM_DRP
	/* Check if DRP toggle timer expired - transition to Unattached.SNK */
	if (usbc_timer_expired(&tc->tc_t_drp_toggle)) {
		tc_set_state(dev, TC_UNATTACHED_SNK_STATE);
		/* Execute transition immediately to improve DRP timing accuracy */
		usbc_bypass_next_sleep(tc->dev);
		return SMF_EVENT_HANDLED;
	}
#endif

	return SMF_EVENT_PROPAGATE;
}

/**
 * @brief Spec. Release 1.3, section 4.5.2.2.6 UnattachedWait.SRC State
 *
 * When in the UnattachedWait.SRC state, the port is discharging the CC pin
 * that was providing VCONN in the previous Attached.SRC state.
 *
 * Requirements:
 *  1: The port shall not enable VBUS or VCONN.
 *     NOTE: Implemented in tc_attached_src_exit
 *
 *  2: The port shall continue to provide an Rp termination on the CC pin not
 *     being discharged.
 *     NOTE: Implemented in TC_CC_RP_SUPER_STATE super state.
 *
 *  3: The port shall provide an Rdch termination on the CC pin being
 *     discharged.
 *     NOTE: Implemented in tc_unattached_wait_src_entry
 */

void tc_unattached_wait_src_entry(void *obj)
{
	struct tc_sm_t *tc = (struct tc_sm_t *)obj;
	const struct device *dev = tc->dev;
	struct usbc_port_data *data = dev->data;
	const struct device *tcpc = data->tcpc;

	LOG_INF("UnattachedWait.SRC");

	/* Start discharging VCONN */
	tcpc_vconn_discharge(tcpc, true);

	/* Start VCONN off timer */
	usbc_timer_start(&tc->tc_t_vconn_off);
}

enum smf_state_result tc_unattached_wait_src_run(void *obj)
{
	struct tc_sm_t *tc = (struct tc_sm_t *)obj;
	const struct device *dev = tc->dev;

	/* CC Debounce time should be enough time for VCONN to discharge */
	if (usbc_timer_expired(&tc->tc_t_vconn_off)) {
		tc_set_state(dev, TC_UNATTACHED_SRC_STATE);
	}
	return SMF_EVENT_PROPAGATE;
}

void tc_unattached_wait_src_exit(void *obj)
{
	struct tc_sm_t *tc = (struct tc_sm_t *)obj;
	const struct device *dev = tc->dev;
	struct usbc_port_data *data = dev->data;
	const struct device *tcpc = data->tcpc;

	/* Stop discharging VCONN */
	tcpc_vconn_discharge(tcpc, false);

	/* Stop timer */
	usbc_timer_stop(&tc->tc_t_vconn_off);
}

/**
 * @brief Spec. Release 1.3, section 4.5.2.2.8 AttachWait.SRC State
 *
 * The AttachWait.SRC state is used to ensure that the state of both of
 * the CC1 and CC2 pins is stable after a Sink is connected.
 *
 * Requirements:
 *   The requirements for this state are identical to Unattached.SRC.
 */

void tc_attach_wait_src_entry(void *obj)
{
	struct tc_sm_t *tc = (struct tc_sm_t *)obj;
	const struct device *dev = tc->dev;
	struct usbc_port_data *data = dev->data;
	const struct device *vbus = data->vbus;

	LOG_INF("AttachWait.SRC");

	/* Initialize the cc state to open */
	tc->cc_state = TC_CC_NONE;

	usbc_vbus_enable(vbus, true);
}

enum smf_state_result tc_attach_wait_src_run(void *obj)
{
	struct tc_sm_t *tc = (struct tc_sm_t *)obj;
	const struct device *dev = tc->dev;
	struct usbc_port_data *data = dev->data;
	const struct device *vbus = data->vbus;
	enum tc_cc_states new_cc_state;

	/* Is a connection detected? */
	if (tcpc_is_cc_at_least_one_rd(tc->cc1, tc->cc2)) {
		/* UFP attached */
		new_cc_state = TC_CC_UFP_ATTACHED;
	} else if (tcpc_is_cc_open(tc->cc1, tc->cc2)) {
		/*
		 * SRC.Open: a DRP goes to Unattached.SNK,
		 * a Source to Unattached.SRC (USB Type-C 4.5.2.2.8.2)
		 */
#ifdef CONFIG_USBC_CSM_DRP
		tc_set_state(dev, TC_UNATTACHED_SNK_STATE);
#else
		tc_set_state(dev, TC_UNATTACHED_SRC_STATE);
#endif
		return SMF_EVENT_HANDLED;
	} else {
		/* Neither SRC.Rd nor SRC.Open */
		return SMF_EVENT_PROPAGATE;
	}

	/* Debounce the cc state */
	if (new_cc_state != tc->cc_state) {
		/* Start debounce timer */
		usbc_timer_start(&tc->tc_t_cc_debounce);
		tc->cc_state = new_cc_state;
	}

	/* Wait for CC debounce */
	if (usbc_timer_running(&tc->tc_t_cc_debounce) &&
	    !usbc_timer_expired(&tc->tc_t_cc_debounce)) {
		return SMF_EVENT_PROPAGATE;
	}

	/*
	 * The port shall transition to Attached.SRC when VBUS is at vSafe0V
	 * and the SRC.Rd state is detected on exactly one of the CC1 or CC2
	 * pins for at least tCCDebounce.
	 *
	 * A DRP that strongly prefers the Sink role may optionally transition
	 * to Try.SNK instead of Attached.SRC.
	 */
	if (usbc_vbus_check_level(vbus, TC_VBUS_SAFE0V)) {
		if (new_cc_state == TC_CC_UFP_ATTACHED) {
#ifdef CONFIG_USBC_CSM_DRP_TRY_SNK
			tc_set_state(dev, TC_TRY_SNK_STATE);
#else
			tc_set_state(dev, TC_ATTACHED_SRC_STATE);
#endif
		}
	}
	return SMF_EVENT_PROPAGATE;
}

void tc_attach_wait_src_exit(void *obj)
{
	struct tc_sm_t *tc = (struct tc_sm_t *)obj;

	/* Stop debounce timer */
	usbc_timer_stop(&tc->tc_t_cc_debounce);
}

/**
 * @brief Spec. Release 1.3, section 4.5.2.2.9 Attached.SRC State
 *
 * When in the Attached.SRC state, the port is attached and operating as a
 * Source. When the port initially enters this state it is also operating
 * as a DFP. Subsequently, the initial power and data roles can be changed
 * using USB PD commands.
 *
 * Requirements:
 *  1: If the port needs to determine the orientation of the connector, it
 *     shall do so only upon entry to the Attached.SRC state by detecting
 *     which of the CC1 or CC2 pins is connected through the
 *     cable, i.e., which CC pin is in the SRC.Rd state.
 *     NOTE: Implemented in tc_attached_src_entry.
 *
 * 2: If the port has entered this state from the AttachWait.SRC state,
 *    the SRC.Rd state will be on only one of the CC1 or CC2 pins. The
 *    port shall source current on this CC pin and monitor its state.
 *    NOTE: Implemented in the super state of AttachWait.SRC.
 *
 * 3: The port shall provide an Rp
 *    NOTE: Implemented in the super state of AttachWait.SRC.
 *
 * 5: The port shall supply VBUS current at the level it advertises on Rp.
 *    NOTE: Implemented in tc_attached_src_entry.
 *
 * 7: The port shall not initiate any USB PD communications until VBUS
 *    reaches vSafe5V.
 *    NOTE: Implemented in tc_attached_src_run.
 *
 * 8: The port may negotiate a USB PD PR_Swap, DR_Swap or VCONN_Swap.
 *    NOTE: Implemented in tc_attached_src_run.
 *
 * 9: If the port supplies VCONN, it shall do so within t_VCONN_ON.
 *    NOTE: Implemented in tc_attached_src_entry.
 */

void tc_attached_src_entry(void *obj)
{
	struct tc_sm_t *tc = (struct tc_sm_t *)obj;
	const struct device *dev = tc->dev;
	struct usbc_port_data *data = dev->data;
	const struct device *tcpc = data->tcpc;
	int ret;

	LOG_INF("Attached.SRC");

	/*
	 * Initial roles are source and DFP. A Power Role Swap keeps the data
	 * role, and tc_swap_power_role() and the Policy Engine set and report
	 * the power role themselves.
	 */
	if (!pe_is_pr_swap_in_progress(dev)) {
		tcpc_set_roles(tcpc, TC_ROLE_SOURCE, TC_ROLE_DFP);
		policy_notify(dev, POWER_ROLE_IS_SOURCE);
		policy_notify(dev, DATA_ROLE_IS_DFP);
	}

	/* Set cc polarity. In a Power Role Swap, as in Attached.SNK's entry. */
	if (!pe_is_pr_swap_in_progress(dev)) {
		ret = tcpc_set_cc_polarity(tcpc, tc->cc_polarity);
		if (ret != 0) {
			LOG_ERR("Couldn't set CC polarity to %d: %d", tc->cc_polarity, ret);
			tc_set_state(dev, TC_ERROR_RECOVERY_STATE);
			return;
		}
	}

	/* Start sourcing VBUS */
	if (usbc_policy_src_en(dev, tcpc, true) == 0) {
		/*
		 * Start sourcing VCONN. Not in a Power Role Swap, which leaves
		 * the VCONN Source as it was.
		 */
		if (!pe_is_pr_swap_in_progress(dev) && policy_check(dev, CHECK_VCONN_CONTROL)) {
			if (tcpc_set_vconn(tcpc, true) == 0) {
				atomic_set_bit(&tc->flags, TC_FLAGS_VCONN_ON);
			} else {
				LOG_ERR("VCONN can't be enabled\n");
			}
		}
	} else {
		LOG_ERR("Power Supply can't be enabled\n");
	}

	/* Enable PD */
	/*
	 * Not during a Power Role Swap: prl_start() and pe_start() would reset
	 * the layers this crossover is trying to carry through intact, and the
	 * policy engine is mid-sequence in PE_PRS_*.
	 */
	if (!pe_is_pr_swap_in_progress(dev)) {
		tc_pd_enable(dev, true);
	}

	/* Enable the VBUS sourcing by the PPC */
	if (data->ppc != NULL) {
		ret = ppc_set_src_ctrl(data->ppc, true);
		if (ret < 0 && ret != -ENOSYS) {
			LOG_ERR("Couldn't disable PPC source");
		}
	}
}

enum smf_state_result tc_attached_src_run(void *obj)
{
	struct tc_sm_t *tc = (struct tc_sm_t *)obj;
	const struct device *dev = tc->dev;

	/*
	 * Monitor for CC disconnection. Suppressed during a Power Role Swap:
	 * the terminations on both ends change as the roles cross over and the
	 * partner is still attached throughout.
	 */
	if (!pe_is_pr_swap_in_progress(dev) && tcpc_is_cc_open(tc->cc1, tc->cc2)) {
		/*
		 * A Source that is supplying VCONN or has yielded VCONN source
		 * responsibility to the Sink through USBPD VCONN_Swap messaging
		 * shall transition to UnattachedWait.SRC when the SRC.Open state
		 * is detected on the monitored CC pin. The Source shall detect
		 * the SRC.Open state within tSRCDisconnect, but should detect
		 * it as quickly as possible.
		 */
		if (atomic_test_and_clear_bit(&tc->flags, TC_FLAGS_VCONN_ON)) {
			tc_set_state(dev, TC_UNATTACHED_WAIT_SRC_STATE);
		}
		/*
		 * A Source that is not supplying VCONN and has not yielded
		 * VCONN responsibility to the Sink through USBPD VCONN_Swap
		 * messaging shall transition to Unattached.SRC when the
		 * SRC.Open state is detected on the monitored CC pin. The
		 * Source shall detect the SRC.Open state within tSRCDisconnect,
		 * but should detect it as quickly as possible.
		 */
		else {
			tc_set_state(dev, TC_UNATTACHED_SRC_STATE);
		}
	}
	return SMF_EVENT_PROPAGATE;
}

void tc_attached_src_exit(void *obj)
{
	struct tc_sm_t *tc = (struct tc_sm_t *)obj;
	const struct device *dev = tc->dev;
	struct usbc_port_data *data = dev->data;
	const struct device *tcpc = data->tcpc;
	int ret;

	/*
	 * Disable PD, unless this exit is a Power Role Swap crossing over to
	 * Attached.SNK. The connection survives the swap and the protocol
	 * layer has to survive with it: suspending it here discards the
	 * PS_RDY that PE_PRS_SRC_SNK_Wait_Source_on is about to queue, and
	 * the partner then waits out PSSourceOn for a message that never
	 * arrives.
	 */
	if (!pe_is_pr_swap_in_progress(dev)) {
		tc_pd_enable(dev, false);
	}

	/* Stop sourcing VBUS */
	if (usbc_policy_src_en(dev, tcpc, false) != 0) {
		LOG_ERR("Couldn't disable VBUS source");
	}

	/* Disable the VBUS sourcing by the PPC */
	if (data->ppc != NULL) {
		ret = ppc_set_src_ctrl(data->ppc, false);
		if (ret < 0 && ret != -ENOSYS) {
			LOG_ERR("Couldn't disable PPC source");
		}
	}

	/*
	 * Stop sourcing VCONN, unless this is a Power Role Swap, which leaves
	 * the VCONN Source as it was. Attached.SNK's exit then turns it off.
	 */
	if (!pe_is_pr_swap_in_progress(dev)) {
		ret = tcpc_set_vconn(tcpc, false);
		if (ret != 0 && ret != -ENOSYS) {
			LOG_ERR("Couldn't disable VCONN source");
		}
	}
}

#ifdef CONFIG_USBC_CSM_DRP_TRY_SNK
/**
 * @brief Spec. Release 2.5, section 4.5.2.2.13 TryWait.SRC State
 *
 * When in the TryWait.SRC state, the port has failed to become a Sink and
 * is waiting to attach as a Source.
 *
 * Requirements:
 *   The requirements for this state are identical to Unattached.SRC.
 */
void tc_try_wait_src_entry(void *obj)
{
	struct tc_sm_t *tc = (struct tc_sm_t *)obj;

	LOG_INF("TryWait.SRC");

	tc->cc_state = TC_CC_NONE;

	usbc_timer_start(&tc->tc_t_drp_try);
}

enum smf_state_result tc_try_wait_src_run(void *obj)
{
	struct tc_sm_t *tc = (struct tc_sm_t *)obj;
	const struct device *dev = tc->dev;
	struct usbc_port_data *data = dev->data;
	const struct device *vbus = data->vbus;
	enum tc_cc_states new_cc_state;

	/*
	 * The port shall transition to Unattached.SNK after tDRPTry if neither
	 * of the CC1 or CC2 pins are in the SRC.Rd state.
	 */
	if (tcpc_is_cc_at_least_one_rd(tc->cc1, tc->cc2) == false) {
		if (usbc_timer_expired(&tc->tc_t_drp_try)) {
			tc_set_state(dev, TC_UNATTACHED_SNK_STATE);
			return SMF_EVENT_HANDLED;
		}
	}

	if (tcpc_is_cc_only_one_rd(tc->cc1, tc->cc2)) {
		new_cc_state = TC_CC_UFP_ATTACHED;
	} else {
		new_cc_state = TC_CC_NONE;
	}

	/* Debounce the cc state */
	if (new_cc_state != tc->cc_state) {
		usbc_timer_start(&tc->tc_t_try_cc_debounce);
		tc->cc_state = new_cc_state;
	}

	/* Wait for tTryCCDebounce */
	if (usbc_timer_running(&tc->tc_t_try_cc_debounce) &&
	    usbc_timer_expired(&tc->tc_t_try_cc_debounce) == false) {
		if (CONFIG_USBC_STATE_MACHINE_CYCLE_TIME >= TC_T_TRY_CC_DEBOUNCE_MS) {
			/* Make sure the debounce time won't be longer than specified */
			usbc_bypass_next_sleep(tc->dev);
		}

		return SMF_EVENT_PROPAGATE;
	}

	/*
	 * The port shall transition to Attached.SRC when VBUS is at vSafe0V
	 * and the SRC.Rd state is detected on exactly one of the CC pins for
	 * at least tTryCCDebounce.
	 */
	if (usbc_vbus_check_level(vbus, TC_VBUS_SAFE0V)) {
		if (new_cc_state == TC_CC_UFP_ATTACHED) {
			tc_set_state(dev, TC_ATTACHED_SRC_STATE);
		}
	}
	return SMF_EVENT_PROPAGATE;
}

void tc_try_wait_src_exit(void *obj)
{
	struct tc_sm_t *tc = (struct tc_sm_t *)obj;

	usbc_timer_stop(&tc->tc_t_drp_try);
	usbc_timer_stop(&tc->tc_t_try_cc_debounce);
}
#endif

/**
 * @brief This is a super state for Source States that
 *	  requirement the Rp value placed on the CC lines.
 */
void tc_cc_rp_entry(void *obj)
{
	struct tc_sm_t *tc = (struct tc_sm_t *)obj;
	const struct device *dev = tc->dev;
	struct usbc_port_data *data = dev->data;
	const struct device *tcpc = data->tcpc;
	enum tc_rp_value rp = TC_RP_USB;
	int ret;

	/*
	 * Get initial Rp value from Device Policy Manager or use
	 * default TC_RP_USB.
	 */
	if (data->policy_cb_get_src_rp) {
		data->policy_cb_get_src_rp(dev, &rp);
	}

	/* Select Rp value */
	ret = tcpc_select_rp_value(tcpc, rp);
	if (ret != 0 && ret != -ENOTSUP) {
		LOG_ERR("Couldn't set Rp value to %d: %d", rp, ret);
		tc_set_state(dev, TC_ERROR_RECOVERY_STATE);
		return;
	}

	/* Place Rp on CC lines */
	ret = tcpc_set_cc(tcpc, TC_CC_RP);
	if (ret != 0) {
		LOG_ERR("Couldn't set CC lines to Rp: %d", ret);
		tc_set_state(dev, TC_ERROR_RECOVERY_STATE);
	}
}
