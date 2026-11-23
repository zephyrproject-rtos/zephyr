/*
 * Copyright (c) 2022 The Chromium OS Authors
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/smf.h>
#include <zephyr/usb_c/usbc.h>
#include <zephyr/drivers/usb_c/usbc_pd.h>
#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(usbc_stack, CONFIG_USBC_STACK_LOG_LEVEL);

#include "usbc_stack.h"
#include "usbc_pe_common_internal.h"
#include "usbc_pe_snk_states_internal.h"
#include "usbc_pe_src_states_internal.h"
#include "usbc_config.h"

static const struct smf_state pe_states[PE_STATE_COUNT];

/**
 * @brief Set the ready state for sink or source.
 */
static void pe_set_ready_state(const struct device *dev)
{
	if (pe_is_source(dev)) {
		pe_set_state(dev, PE_SRC_READY);
	} else {
		pe_set_state(dev, PE_SNK_READY);
	}
}

bool pe_is_source(const struct device *dev)
{
	return pe_get_power_role(dev) == TC_ROLE_SOURCE;
}

/**
 * @brief Starts a Hard Reset in the Hard Reset state of the power role.
 */
static void pe_send_hard_reset(const struct device *dev)
{
	pe_set_state(dev, pe_is_source(dev) ? PE_SRC_HARD_RESET : PE_SNK_HARD_RESET);
}

/**
 * @brief Give up on a Power Role Swap that cannot complete
 *
 * Detach detection comes back, and Error Recovery rebuilds the connection.
 */
static void pe_prs_error_recovery(const struct device *dev)
{
	struct usbc_port_data *data = dev->data;
	struct policy_engine *pe = data->pe;

	atomic_clear_bit(pe->flags, PE_FLAGS_PR_SWAP_IN_PROGRESS);
	usbc_request(dev, REQUEST_TC_ERROR_RECOVERY);
}

/**
 * @brief Ends a Power Role Swap under way with Error Recovery, in place of a
 *	  Soft Reset
 *
 * Once a swap is under way, VBUS and the terminations may be half changed,
 * and a Soft Reset restores neither.
 *
 * @retval true if a swap was under way
 */
static bool pe_prs_abort_instead_of_soft_reset(const struct device *dev)
{
	if (!pe_is_pr_swap_in_progress(dev)) {
		return false;
	}

	LOG_ERR("PR_Swap: Soft Reset during the swap");
	pe_prs_error_recovery(dev);
	return true;
}

/**
 * @brief Repeats a swap the partner answered with Wait, as the Device Policy
 *	  Manager request that started it, once its wait is over.
 *
 * A request from the Device Policy Manager in the same cycle goes first. The
 * wait timer is checked only when the repeat can go out, because checking it
 * consumes the expiry, so the repeat stays pending until then.
 */
static void pe_repeat_after_wait(const struct device *dev)
{
	struct usbc_port_data *data = dev->data;
	struct policy_engine *pe = data->pe;

	if (pe->dpm_request != REQUEST_NOP) {
		return;
	}

	if (atomic_test_bit(pe->flags, PE_FLAGS_WAIT_DATA_ROLE_SWAP) &&
	    usbc_timer_expired(&pe->pd_t_dr_swap_wait)) {
		atomic_clear_bit(pe->flags, PE_FLAGS_WAIT_DATA_ROLE_SWAP);
		pe->dpm_request = REQUEST_PE_DR_SWAP;
		return;
	}

	if (atomic_test_bit(pe->flags, PE_FLAGS_WAIT_POWER_ROLE_SWAP) &&
	    usbc_timer_expired(&pe->pd_t_pr_swap_wait)) {
		atomic_clear_bit(pe->flags, PE_FLAGS_WAIT_POWER_ROLE_SWAP);
		pe->dpm_request = REQUEST_PE_PR_SWAP;
	}
}

/**
 * @brief Handle common DPM requests
 *
 * Both Ready states come here first, so a swap to repeat after a Wait is
 * turned back into its request here.
 *
 * @retval true if request was handled, else false
 */
bool common_dpm_requests(const struct device *dev)
{
	struct usbc_port_data *data = dev->data;
	struct policy_engine *pe = data->pe;

	pe_repeat_after_wait(dev);

	if (pe->dpm_request > REQUEST_TC_END) {
		atomic_set_bit(pe->flags, PE_FLAGS_DPM_INITIATED_AMS);

		if (pe->dpm_request == REQUEST_PE_DR_SWAP) {
			pe_set_state(dev, PE_DRS_SEND_SWAP);
			return true;
#ifdef CONFIG_USBC_CSM_DRP
		} else if (pe->dpm_request == REQUEST_PE_PR_SWAP) {
			/* Which family applies depends on the role being left. */
			pe_set_state(dev, pe_is_source(dev) ? PE_PRS_SRC_SNK_SEND_SWAP
							    : PE_PRS_SNK_SRC_SEND_SWAP);
			return true;
#endif /* CONFIG_USBC_CSM_DRP */
		} else if (pe->dpm_request == REQUEST_PE_SOFT_RESET_SEND) {
			pe_set_state(dev, PE_SEND_SOFT_RESET);
			return true;
		}
	}

	return false;
}

/**
 * @brief Initializes the PE state machine and enters the PE_SUSPEND state.
 */
void pe_subsys_init(const struct device *dev)
{
	struct usbc_port_data *data = dev->data;
	struct policy_engine *pe = data->pe;

	/* Save the port device object so states can access it */
	pe->dev = dev;

	/* Initialize the state machine */
	smf_set_initial(SMF_CTX(pe), &pe_states[PE_SUSPEND]);
}

/**
 * @brief Starts the Policy Engine layer
 */
void pe_start(const struct device *dev)
{
	struct usbc_port_data *data = dev->data;

	data->pe_enabled = true;
}

/**
 * @brief Suspend the Policy Engine layer
 */
void pe_suspend(const struct device *dev)
{
	struct usbc_port_data *data = dev->data;

	data->pe_enabled = false;

	/*
	 * While we are paused, exit all states
	 * and wait until initialized again.
	 */
	pe_set_state(dev, PE_SUSPEND);
}

/**
 * @brief Initialize the Policy Engine layer
 */
static void pe_init(const struct device *dev)
{
	struct usbc_port_data *data = dev->data;
	struct policy_engine *pe = data->pe;

	/* Clear all flags */
	atomic_clear(pe->flags);

	/* Initialize common timers */
	usbc_timer_init(&pe->pd_t_sender_response, PD_T_NO_RESPONSE_MAX_MS);
	usbc_timer_init(&pe->pd_t_ps_source_off, PD_T_PS_SOURCE_OFF_MAX_MS);
	usbc_timer_init(&pe->pd_t_ps_source_on, PD_T_PS_SOURCE_ON_MAX_MS);
	usbc_timer_init(&pe->pd_t_src_transition, PD_T_SRC_TRANSITION_MIN_MS);
	usbc_timer_init(&pe->pd_t_safe_0v, PD_T_SAFE_0V_MAX_MS);
	usbc_timer_init(&pe->pd_t_chunking_not_supported, PD_T_CHUNKING_NOT_SUPPORTED_NOM_MS);
	usbc_timer_init(&pe->pd_t_dr_swap_wait, PD_T_AMS_REPEAT_MIN_MS);
	usbc_timer_init(&pe->pd_t_pr_swap_wait, PD_T_AMS_REPEAT_MIN_MS);

	/* Initialize common counters */
	pe->hard_reset_counter = 0;

	if (IS_ENABLED(CONFIG_USBC_CSM_SINK_ONLY)) {
		pe_snk_init(dev);
	} else if (IS_ENABLED(CONFIG_USBC_CSM_SOURCE_ONLY)) {
		pe_src_init(dev);
	}
#ifdef CONFIG_USBC_CSM_DRP
	else {
		enum tc_state_t tc_state = tc_get_state(dev);

		/*
		 * A Power Role Swap enters the other role's states without
		 * its init function, so set up that role's timers here too.
		 */
		if (tc_state == TC_ATTACHED_SRC_STATE) {
			pe_snk_init_timers(dev);
			pe_src_init(dev);
		} else {
			pe_src_init_timers(dev);
			pe_snk_init(dev);
		}
	}
#endif
}

/**
 * @brief Tests if the Policy Engine layer is running
 */
bool pe_is_running(const struct device *dev)
{
	struct usbc_port_data *data = dev->data;

	return data->pe_sm_state == SM_RUN;
}

/**
 * @brief Run the Policy Engine layer
 */
void pe_run(const struct device *dev, const int32_t dpm_request)
{
	struct usbc_port_data *data = dev->data;
	struct policy_engine *pe = data->pe;

	switch (data->pe_sm_state) {
	case SM_PAUSED:
		if (data->pe_enabled == false) {
			break;
		}
	/* fall through */
	case SM_INIT:
		pe_init(dev);
		data->pe_sm_state = SM_RUN;
	/* fall through */
	case SM_RUN:
		if (data->pe_enabled == false) {
			data->pe_sm_state = SM_PAUSED;
			break;
		}

		if (prl_is_running(dev) == false) {
			break;
		}

		/* Get any DPM Requests */
		pe->dpm_request = dpm_request;

		/*
		 * 8.3.3.2.9 PE_SRC_Hard_Reset and 8.3.3.3.8 PE_SNK_Hard_Reset
		 * The Policy Engine Shall transition to the Hard Reset state of
		 * its power role from any state when:
		 * - Hard Reset request from Device Policy Manager
		 */
		if (dpm_request == REQUEST_PE_HARD_RESET_SEND) {
			pe_send_hard_reset(dev);
		}

		/* Run state machine */
		smf_run_state(SMF_CTX(pe));

		break;
	}
}

/**
 * @brief Sets Data Role
 */
void pe_set_data_role(const struct device *dev, enum tc_data_role dr)
{
	struct usbc_port_data *data = dev->data;
	struct policy_engine *pe = data->pe;

	/* Update data role */
	pe->data_role = dr;

	/* Notify TCPC of role update */
	tcpc_set_roles(data->tcpc, pe->power_role, pe->data_role);
	/* Inform Device Policy Manager of Data Role Change */
	policy_notify(dev, (dr == TC_ROLE_UFP) ? DATA_ROLE_IS_UFP : DATA_ROLE_IS_DFP);
}

/**
 * @brief Gets the current data role
 */
enum tc_data_role pe_get_data_role(const struct device *dev)
{
	struct usbc_port_data *data = dev->data;

	return data->pe->data_role;
}

/**
 * @brief Gets the current power role
 */
enum tc_power_role pe_get_power_role(const struct device *dev)
{
	struct usbc_port_data *data = dev->data;

	return data->pe->power_role;
}

/**
 * @brief Gets the current cable plug role
 */
enum tc_cable_plug pe_get_cable_plug(const struct device *dev)
{
	return PD_PLUG_FROM_DFP_UFP;
}

/**
 * @brief Informs the Policy Engine that a soft reset was received.
 */
void pe_got_soft_reset(const struct device *dev)
{
	if (pe_prs_abort_instead_of_soft_reset(dev)) {
		return;
	}

	/*
	 * The PE_SRC_Soft_Reset state Shall be entered from any state when a
	 * Soft_Reset Message is received from the Protocol Layer.
	 */
	pe_set_state(dev, PE_SOFT_RESET);
}

/**
 * @brief Informs the Policy Engine that a message was successfully sent
 */
void pe_message_sent(const struct device *dev)
{
	struct usbc_port_data *data = dev->data;
	struct policy_engine *pe = data->pe;

	atomic_set_bit(pe->flags, PE_FLAGS_TX_COMPLETE);
}

/**
 * @brief See section 8.3.3.4.1.1 PE_SRC_Send_Soft_Reset State:
 *
 * The PE_Send_Soft_Reset state shall be entered from
 * any state when
 * * A Protocol Error is detected by Protocol Layer during a
 *   Non-Interruptible AMS or
 * * A message has not been sent after retries or
 * * When not in an explicit contract and
 *   * Protocol Errors occurred on SOP during an Interruptible AMS or
 *   * Protocol Errors occurred on SOP during any AMS where the first
 *     Message in the sequence has not yet been sent i.e. an unexpected
 *     Message is received instead of the expected GoodCRC Message
 *     response.
 */
static bool pe_soft_reset_is_required(const struct device *dev, const enum pd_packet_type type)
{
	struct usbc_port_data *data = dev->data;
	struct policy_engine *pe = data->pe;

	/* Protocol Error not on SOP */
	if (type != PD_PACKET_SOP) {
		return false;
	}

	if (atomic_test_bit(pe->flags, PE_FLAGS_EXPLICIT_CONTRACT)) {
		/*
		 * If the first Message in an AMS has been passed to the
		 * Protocol Layer by the Policy Engine but has not yet been sent
		 * when the Protocol Error occurs, the Policy Engine Shall Not
		 * issue a Soft Reset
		 */
		if (!atomic_test_bit(pe->flags, PE_FLAGS_FIRST_MSG_SENT)) {
			return false;
		}

		/*
		 * If the Protocol Error occurs during an Interruptible AMS then
		 * the Policy Engine Shall Not issue a Soft Reset
		 */
		if (atomic_test_bit(pe->flags, PE_FLAGS_INTERRUPTIBLE_AMS)) {
			return false;
		}
	}

	return true;
}

/**
 * @brief Informs the Policy Engine of an error.
 */
void pe_report_error(const struct device *dev, const enum pe_error e,
		     const enum pd_packet_type type)
{
	struct usbc_port_data *data = dev->data;
	struct policy_engine *pe = data->pe;

	/*
	 * Generate Hard Reset if Protocol Error occurred
	 * while in PE_Send_Soft_Reset state.
	 */
	if (pe_get_state(dev) == PE_SEND_SOFT_RESET || pe_get_state(dev) == PE_SOFT_RESET) {
		atomic_set_bit(pe->flags, PE_FLAGS_PROTOCOL_ERROR);
		return;
	}

	/* Transmit error */
	if (e == ERR_XMIT) {
		atomic_set_bit(pe->flags, PE_FLAGS_MSG_XMIT_ERROR);
	}
	/* All error types besides transmit errors are Protocol Errors. */
	else if (pe_soft_reset_is_required(dev, type)) {
		policy_notify(dev, PROTOCOL_ERROR);
		pe_send_soft_reset(dev, type);
	}
	/*
	 * Transition to PE_Snk_Ready by a Protocol
	 * Error during an Interruptible AMS.
	 */
	else {
		pe_set_ready_state(dev);
	}
}

/**
 * @brief Informs the Policy Engine of a discard.
 */
void pe_report_discard(const struct device *dev)
{
	struct usbc_port_data *data = dev->data;
	struct policy_engine *pe = data->pe;

	/*
	 * Clear local AMS indicator as our AMS message was discarded, and flag
	 * the discard for the PE
	 */
	pe_dpm_end_ams(dev);
	atomic_set_bit(pe->flags, PE_FLAGS_MSG_DISCARDED);
}

/**
 * @brief Called by the Protocol Layer to informs the Policy Engine
 *	  that a message has been received.
 */
void pe_message_received(const struct device *dev)
{
	struct usbc_port_data *data = dev->data;
	struct policy_engine *pe = data->pe;

	atomic_set_bit(pe->flags, PE_FLAGS_MSG_RECEIVED);

	/* Allow the PE to be executed once more and respond faster for the received message */
	usbc_bypass_next_sleep(dev);
}

/**
 * @brief Informs the Policy Engine that a hard reset was received.
 */
void pe_got_hard_reset(const struct device *dev)
{
	if (pe_is_source(dev)) {
		pe_set_state(dev, PE_SRC_HARD_RESET_RECEIVED);
	} else {
		pe_set_state(dev, PE_SNK_TRANSITION_TO_DEFAULT);
	}
}

/**
 * @brief Informs the Policy Engine that a hard reset was sent.
 */
void pe_hard_reset_sent(const struct device *dev)
{
	struct usbc_port_data *data = dev->data;
	struct policy_engine *pe = data->pe;

	atomic_clear_bit(pe->flags, PE_FLAGS_HARD_RESET_PENDING);
}

/**
 * @brief Indicates if an explicit contract is in place
 */
bool pe_is_explicit_contract(const struct device *dev)
{
	struct usbc_port_data *data = dev->data;
	struct policy_engine *pe = data->pe;

	return atomic_test_bit(pe->flags, PE_FLAGS_EXPLICIT_CONTRACT);
}

/**
 * @brief Return true if a Power Role Swap is in progress
 */
bool pe_is_pr_swap_in_progress(const struct device *dev)
{
	struct usbc_port_data *data = dev->data;
	struct policy_engine *pe = data->pe;

	return atomic_test_bit(pe->flags, PE_FLAGS_PR_SWAP_IN_PROGRESS);
}

/**
 * @brief Return true if the PE is within an atomic messaging sequence
 *	  that it initiated with a SOP* port partner.
 */
bool pe_dpm_initiated_ams(const struct device *dev)
{
	struct usbc_port_data *data = dev->data;
	struct policy_engine *pe = data->pe;

	return atomic_test_bit(pe->flags, PE_FLAGS_DPM_INITIATED_AMS);
}

/**
 * @brief End and atomic messaging sequence
 */
void pe_dpm_end_ams(const struct device *dev)
{
	struct usbc_port_data *data = dev->data;
	struct policy_engine *pe = data->pe;

	atomic_clear_bit(pe->flags, PE_FLAGS_DPM_INITIATED_AMS);
}

/**
 * @brief First message in AMS has been sent
 */
void pe_first_msg_sent(const struct device *dev)
{
	struct usbc_port_data *data = dev->data;
	struct policy_engine *pe = data->pe;

	atomic_set_bit(pe->flags, PE_FLAGS_FIRST_MSG_SENT);
}

/** Private Policy Engine Layer API below */

/**
 * @brief Sets a Policy Engine state
 */
void pe_set_state(const struct device *dev, const enum usbc_pe_state state)
{
	struct usbc_port_data *data = dev->data;

	__ASSERT(state < ARRAY_SIZE(pe_states), "invalid pe_state %d", state);
	smf_set_state(SMF_CTX(data->pe), &pe_states[state]);

	/* Allow the PE to execute logic from the new state without additional delay */
	usbc_bypass_next_sleep(dev);
}

/**
 * @brief Get the Policy Engine's current state
 */
enum usbc_pe_state pe_get_state(const struct device *dev)
{
	struct usbc_port_data *data = dev->data;

	return data->pe->ctx.current - &pe_states[0];
}

/**
 * @brief Get the Policy Engine's previous state
 */
enum usbc_pe_state pe_get_last_state(const struct device *dev)
{
	struct usbc_port_data *data = dev->data;

	return data->pe->ctx.previous - &pe_states[0];
}

/**
 * @brief Send a soft reset message
 */
void pe_send_soft_reset(const struct device *dev, const enum pd_packet_type type)
{
	struct usbc_port_data *data = dev->data;

	if (pe_prs_abort_instead_of_soft_reset(dev)) {
		return;
	}

	data->pe->soft_reset_sop = type;
	pe_set_state(dev, PE_SEND_SOFT_RESET);
}

/**
 * @brief Clears the outcome of an earlier message.
 *
 * Each state that sends a message looks for that message's outcome, so one
 * left over from an earlier message would end the state early.
 */
static void pe_clear_tx_status(struct policy_engine *pe)
{
	atomic_clear_bit(pe->flags, PE_FLAGS_TX_COMPLETE);
	atomic_clear_bit(pe->flags, PE_FLAGS_MSG_XMIT_ERROR);
	atomic_clear_bit(pe->flags, PE_FLAGS_MSG_DISCARDED);
}

/**
 * @brief Send a Power Delivery Data Message
 */
void pe_send_data_msg(const struct device *dev, const enum pd_packet_type type,
		      const enum pd_data_msg_type msg)
{
	struct usbc_port_data *data = dev->data;
	struct policy_engine *pe = data->pe;

	/* Clear any previous TX status before sending a new message */
	pe_clear_tx_status(pe);
	prl_send_data_msg(dev, type, msg);
}

/**
 * @brief Send a Power Delivery Control Message
 */
void pe_send_ctrl_msg(const struct device *dev, const enum pd_packet_type type,
		      const enum pd_ctrl_msg_type msg)
{
	struct usbc_port_data *data = dev->data;
	struct policy_engine *pe = data->pe;

	/* Clear any previous TX status before sending a new message */
	pe_clear_tx_status(pe);
	prl_send_ctrl_msg(dev, type, msg);
}


/**
 * @brief Request desired voltage from source.
 */
void pe_send_request_msg(const struct device *dev, const uint32_t rdo)
{
	struct usbc_port_data *data = dev->data;
	struct protocol_layer_tx_t *prl_tx = data->prl_tx;
	struct pd_msg *msg = &prl_tx->emsg;
	uint8_t rdo_bytes[4];

	msg->len = sizeof(rdo);
	sys_put_le32(rdo, rdo_bytes);
	memcpy(msg->data, rdo_bytes, msg->len);
	pe_send_data_msg(dev, PD_PACKET_SOP, PD_DATA_REQUEST);
}

/**
 * @brief Transitions state after receiving an extended message.
 */
void extended_message_not_supported(const struct device *dev)
{
	struct usbc_port_data *data = dev->data;
	struct protocol_layer_rx_t *prl_rx = data->prl_rx;
	uint32_t *payload = (uint32_t *)prl_rx->emsg.data;
	union pd_ext_header ext_header;

	ext_header.raw_value = *payload;

	if (ext_header.chunked && ext_header.data_size > PD_MAX_EXTENDED_MSG_CHUNK_LEN) {
		pe_set_state(dev, PE_CHUNK_RECEIVED);
	} else {
		pe_set_state(dev, PE_SEND_NOT_SUPPORTED);
	}
}

/**
 * @brief Check if a specific control message was received
 */
bool received_control_message(const struct device *dev, const union pd_header header,
			      const enum pd_ctrl_msg_type mt)
{
	struct usbc_port_data *data = dev->data;
	struct protocol_layer_rx_t *prl_rx = data->prl_rx;

	if (prl_rx->emsg.len == 0 && header.message_type == mt && header.extended == 0) {
		return true;
	}

	return false;
}

/**
 * @brief Check if a specific data message was received
 */
bool received_data_message(const struct device *dev, const union pd_header header,
			   const enum pd_data_msg_type mt)
{
	struct usbc_port_data *data = dev->data;
	struct protocol_layer_rx_t *prl_rx = data->prl_rx;

	if (prl_rx->emsg.len > 0 && header.message_type == mt && header.extended == 0) {
		return true;
	}

	return false;
}

/**
 * @brief Check a DPM policy
 */
bool policy_check(const struct device *dev, const enum usbc_policy_check_t pc)
{
	struct usbc_port_data *data = dev->data;

	if (data->policy_cb_check) {
		return data->policy_cb_check(dev, pc);
	} else {
		return false;
	}
}

/**
 * @brief Notify the DPM of a policy change
 */
void policy_notify(const struct device *dev, const enum usbc_policy_notify_t notify)
{
	struct usbc_port_data *data = dev->data;

	if (data->policy_cb_notify) {
		data->policy_cb_notify(dev, notify);
	}
}

/**
 * @brief Notify the DPM of a WAIT message reception
 */
bool policy_wait_notify(const struct device *dev, const enum usbc_policy_wait_t notify)
{
	struct usbc_port_data *data = dev->data;

	if (data->policy_cb_wait_notify) {
		return data->policy_cb_wait_notify(dev, notify);
	}

	return false;
}

#ifdef CONFIG_USBC_CSM_SUPPORTS_SINK

/**
 * @brief Get a Request Data Object from the DPM
 */
uint32_t policy_get_request_data_object(const struct device *dev)
{
	struct usbc_port_data *data = dev->data;

	/* This callback must be implemented */
	__ASSERT(data->policy_cb_get_rdo != NULL, "Callback pointer should not be NULL");

	return data->policy_cb_get_rdo(dev);
}

/**
 * @brief Send the received source caps to the DPM
 */
void policy_set_src_cap(const struct device *dev, const uint32_t *pdos, const int num_pdos)
{
	struct usbc_port_data *data = dev->data;

	if (data->policy_cb_set_src_cap) {
		data->policy_cb_set_src_cap(dev, pdos, num_pdos);
	}
}

/**
 * @brief Check if the sink is a default level
 */
bool policy_is_snk_at_default(const struct device *dev)
{
	struct usbc_port_data *data = dev->data;

	if (data->policy_cb_is_snk_at_default) {
		return data->policy_cb_is_snk_at_default(dev);
	}

	return true;
}

/**
 * @brief Get sink caps from the DPM
 */
void policy_get_snk_cap(const struct device *dev, uint32_t **pdos, int *num_pdos)
{
	struct usbc_port_data *data = dev->data;

	/* This callback must be implemented */
	__ASSERT(data->policy_cb_get_snk_cap != NULL, "Callback pointer should not be NULL");

	data->policy_cb_get_snk_cap(dev, pdos, num_pdos);
}

#endif /* CONFIG_USBC_CSM_SUPPORTS_SINK */

#ifdef CONFIG_USBC_CSM_SUPPORTS_SOURCE

/**
 * @brief Send the received sink caps to the DPM
 */
void policy_set_port_partner_snk_cap(const struct device *dev, const uint32_t *pdos,
				     const int num_pdos)
{
	struct usbc_port_data *data = dev->data;

	if (data->policy_cb_set_port_partner_snk_cap) {
		data->policy_cb_set_port_partner_snk_cap(dev, pdos, num_pdos);
	}
}

/**
 * @brief Check if Sink Request can be met by DPM
 */
enum usbc_snk_req_reply_t policy_check_sink_request(const struct device *dev,
						    const uint32_t request_msg)
{
	struct usbc_port_data *data = dev->data;

	/* This callback must be implemented */
	__ASSERT(data->policy_cb_check_sink_request != NULL, "Callback pointer should not be NULL");

	return data->policy_cb_check_sink_request(dev, request_msg);
}

/**
 * @brief Check if the present contract is still valid
 */
bool policy_present_contract_is_valid(const struct device *dev, const uint32_t present_contract)
{
	struct usbc_port_data *data = dev->data;

	/* This callback must be implemented */
	__ASSERT(data->policy_present_contract_is_valid != NULL,
		 "Callback pointer should not be NULL");

	return data->policy_present_contract_is_valid(dev, present_contract);
}

/**
 * @brief Check if the power supply is ready
 */
bool policy_is_ps_ready(const struct device *dev)
{
	struct usbc_port_data *data = dev->data;

	/* This callback must be implemented */
	__ASSERT(data->policy_is_ps_ready != NULL, "Callback pointer should not be NULL");

	return data->policy_is_ps_ready(dev);
}

/**
 * @brief Ask the DPM to change the Source Caps.
 *	  Returns true if source caps have been updated, else false
 */
bool policy_change_src_caps(const struct device *dev)
{
	struct usbc_port_data *data = dev->data;

	if (data->policy_change_src_caps == NULL) {
		return false;
	}

	return data->policy_change_src_caps(dev);
}

#endif /* CONFIG_USBC_CSM_SUPPORTS_SOURCE */

#ifdef CONFIG_USBC_CSM_DRP
/**
 * @brief PE_PRS_SRC_SNK_Send_Swap and PE_PRS_SNK_SRC_Send_Swap
 *
 * The initiating half. Both directions are identical up to which state the
 * Accept leads into, so they share a run handler. The SenderResponseTimer is
 * handled by the parent state, which returns to Ready on expiry.
 */
static void pe_prs_send_swap_entry(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;
	const struct device *dev = pe->dev;

	LOG_INF("PE_PRS_Send_Swap");

	/* This one supersedes a PR_Swap waiting to be sent again */
	atomic_clear_bit(pe->flags, PE_FLAGS_WAIT_POWER_ROLE_SWAP);
	pe_send_ctrl_msg(dev, PD_PACKET_SOP, PD_CTRL_PR_SWAP);
}

static enum smf_state_result pe_prs_send_swap_run(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;
	const struct device *dev = pe->dev;
	struct usbc_port_data *data = dev->data;
	struct protocol_layer_rx_t *prl_rx = data->prl_rx;
	bool from_source = (pe_get_state(dev) == PE_PRS_SRC_SNK_SEND_SWAP);
	union pd_header header;

	/*
	 * A message arrived before PR_Swap went out. Nothing has moved, so
	 * return to Ready, which handles that message.
	 */
	if (atomic_test_and_clear_bit(pe->flags, PE_FLAGS_MSG_DISCARDED)) {
		policy_notify(dev, MSG_DISCARDED);
		pe_set_state(dev, from_source ? PE_SRC_READY : PE_SNK_READY);
		return SMF_EVENT_PROPAGATE;
	}

	/*
	 * A PR_Swap that is not sent after retries is followed by a Soft
	 * Reset, as any Message is (8.3.3.4.1.1).
	 */
	if (atomic_test_and_clear_bit(pe->flags, PE_FLAGS_MSG_XMIT_ERROR)) {
		policy_notify(dev, PROTOCOL_ERROR);
		pe_send_soft_reset(dev, PD_PACKET_SOP);
		return SMF_EVENT_PROPAGATE;
	}

	if (!atomic_test_and_clear_bit(pe->flags, PE_FLAGS_MSG_RECEIVED)) {
		return SMF_EVENT_PROPAGATE;
	}

	header = prl_rx->emsg.header;

	if (received_control_message(dev, header, PD_CTRL_ACCEPT)) {
		/*
		 * Only now, because until the partner agrees nothing has
		 * moved and the Type-C layer must keep behaving normally.
		 */
		atomic_set_bit(pe->flags, PE_FLAGS_PR_SWAP_IN_PROGRESS);
		pe_set_state(dev, from_source ? PE_PRS_SRC_SNK_TRANSITION_TO_OFF
					      : PE_PRS_SNK_SRC_TRANSITION_TO_OFF);
	} else if (received_control_message(dev, header, PD_CTRL_REJECT)) {
		policy_notify(dev, MSG_REJECTED_RECEIVED);
		pe_set_state(dev, from_source ? PE_SRC_READY : PE_SNK_READY);
	} else if (received_control_message(dev, header, PD_CTRL_WAIT)) {
		/*
		 * Inform the Device Policy Manager that the Power Role Swap
		 * needs to Wait, and send it again later if it asks for that.
		 */
		if (policy_wait_notify(dev, WAIT_POWER_ROLE_SWAP)) {
			atomic_set_bit(pe->flags, PE_FLAGS_WAIT_POWER_ROLE_SWAP);
			usbc_timer_start(&pe->pd_t_pr_swap_wait);
		}
		pe_set_state(dev, from_source ? PE_SRC_READY : PE_SNK_READY);
	} else {
		pe_set_state(dev, from_source ? PE_SRC_READY : PE_SNK_READY);
	}

	return SMF_EVENT_PROPAGATE;
}

/*
 * Power Role Swap, PD 3.1 8.3.3.6. These are reached when the partner sends
 * PR_Swap, or from PE_PRS_SRC_SNK_Send_Swap or PE_PRS_SNK_SRC_Send_Swap once
 * the partner has accepted ours.
 *
 * The sequence runs with PE_FLAGS_PR_SWAP_IN_PROGRESS set throughout, because
 * it takes VBUS away and crosses the terminations over while the partner stays
 * attached, which the Type-C layer would otherwise read as a detach. The
 * states share PE_PRS_PARENT, whose exit clears the flag however the swap
 * ends, and a Soft Reset during the swap becomes Error Recovery.
 */

/**
 * @brief PE_PRS_SRC_SNK_Evaluate_Swap Entry state
 *
 * Accept and Reject are embedded here rather than given their own states, as
 * the Data Role Swap below also does.
 */
static void pe_prs_src_snk_evaluate_swap_entry(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;
	const struct device *dev = pe->dev;

	LOG_INF("PE_PRS_SRC_SNK_Evaluate_Swap");

	/* The partner's PR_Swap makes one waiting to be sent again moot */
	atomic_clear_bit(pe->flags, PE_FLAGS_WAIT_POWER_ROLE_SWAP);

	if (policy_check(dev, CHECK_POWER_ROLE_SWAP)) {
		atomic_set_bit(pe->flags, PE_FLAGS_PR_SWAP_IN_PROGRESS);
		pe_send_ctrl_msg(dev, PD_PACKET_SOP, PD_CTRL_ACCEPT);
	} else {
		pe_send_ctrl_msg(dev, PD_PACKET_SOP, PD_CTRL_REJECT);
	}
}

/**
 * @brief Run handler shared by both Evaluate_Swap states
 *
 * Once the answer has gone out, an Accept leads into the swap and a Reject
 * back to Ready. An answer that is not sent after retries, or is discarded
 * because a message arrived first, is a Protocol Error during the AMS. The
 * power supply is not yet in transition, so a Soft Reset follows, as it does
 * for a DR_Swap (8.3.3.4.1.1).
 */
static void pe_prs_evaluate_swap_run(const struct device *dev, enum usbc_pe_state next,
				     enum usbc_pe_state ready)
{
	struct usbc_port_data *data = dev->data;
	struct policy_engine *pe = data->pe;

	if (atomic_test_and_clear_bit(pe->flags, PE_FLAGS_TX_COMPLETE)) {
		if (atomic_test_bit(pe->flags, PE_FLAGS_PR_SWAP_IN_PROGRESS)) {
			pe_set_state(dev, next);
		} else {
			/* Rejected, so the contract stands and nothing has moved. */
			pe_set_state(dev, ready);
		}
	} else if (atomic_test_and_clear_bit(pe->flags, PE_FLAGS_MSG_DISCARDED)) {
		atomic_clear_bit(pe->flags, PE_FLAGS_PR_SWAP_IN_PROGRESS);
		policy_notify(dev, MSG_DISCARDED);
		pe_send_soft_reset(dev, PD_PACKET_SOP);
	} else if (atomic_test_and_clear_bit(pe->flags, PE_FLAGS_MSG_XMIT_ERROR)) {
		atomic_clear_bit(pe->flags, PE_FLAGS_PR_SWAP_IN_PROGRESS);
		policy_notify(dev, PROTOCOL_ERROR);
		pe_send_soft_reset(dev, PD_PACKET_SOP);
	} else {
		/* The answer is still on its way */
	}
}

static enum smf_state_result pe_prs_src_snk_evaluate_swap_run(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;

	pe_prs_evaluate_swap_run(pe->dev, PE_PRS_SRC_SNK_TRANSITION_TO_OFF, PE_SRC_READY);

	return SMF_EVENT_PROPAGATE;
}

/**
 * @brief PE_PRS_SRC_SNK_Transition_to_off Entry state
 */
static void pe_prs_src_snk_transition_to_off_entry(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;
	const struct device *dev = pe->dev;

	LOG_INF("PE_PRS_SRC_SNK_Transition_to_off");

	/*
	 * Tell the device policy manager before the supply goes, so it can put
	 * its own power path in order while it still knows it is the Source.
	 */
	policy_notify(dev, POWER_ROLE_IS_SINK);

	/* The Sink gets tSrcTransition to prepare before the supply goes. */
	usbc_timer_start(&pe->pd_t_src_transition);
}

static enum smf_state_result pe_prs_src_snk_transition_to_off_run(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;
	const struct device *dev = pe->dev;
	struct usbc_port_data *data = dev->data;

	/*
	 * Turn the supply off and discharge VBUS, then wait for it to reach
	 * vSafe0V: PS_RDY, sent once Rd is asserted, tells the partner it may
	 * start sourcing. If the supply cannot be turned off, or VBUS does not
	 * discharge within tSafe0V, the swap is abandoned rather than let both
	 * ends drive VBUS. A board without a discharge path still works if
	 * VBUS falls fast enough on its own.
	 */
	if (usbc_timer_expired(&pe->pd_t_src_transition)) {
		if (tc_src_power_off(dev) != 0) {
			LOG_ERR("PR_Swap: the supply could not be turned off");
			pe_prs_error_recovery(dev);
		} else {
			(void)usbc_vbus_discharge(data->vbus, true);
			usbc_timer_start(&pe->pd_t_safe_0v);
		}
	} else if (!usbc_timer_running(&pe->pd_t_safe_0v)) {
		/* Still within tSrcTransition */
	} else if (usbc_vbus_check_level(data->vbus, TC_VBUS_SAFE0V)) {
		pe_set_state(dev, PE_PRS_SRC_SNK_ASSERT_RD);
	} else if (usbc_timer_expired(&pe->pd_t_safe_0v)) {
		LOG_ERR("PR_Swap: VBUS did not reach vSafe0V");
		pe_prs_error_recovery(dev);
	} else {
		/* VBUS is still discharging */
	}

	return SMF_EVENT_PROPAGATE;
}

static void pe_prs_src_snk_transition_to_off_exit(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;
	struct usbc_port_data *data = pe->dev->data;

	/* Before PS_RDY, so the discharge does not load the new Source */
	(void)usbc_vbus_discharge(data->vbus, false);
	usbc_timer_stop(&pe->pd_t_src_transition);
	usbc_timer_stop(&pe->pd_t_safe_0v);
}

/**
 * @brief PE_PRS_SRC_SNK_Assert_Rd Entry state
 */
static void pe_prs_src_snk_assert_rd_entry(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;
	const struct device *dev = pe->dev;

	LOG_INF("PE_PRS_SRC_SNK_Assert_Rd");

	/*
	 * The supply is already off and VBUS at vSafe0V. tc_swap_power_role()
	 * leaves Attached.SRC, whose exit makes sure of the supply again, and
	 * then asserts Rd. Without Rd, PS_RDY must not go out.
	 */
	pe->power_role = TC_ROLE_SINK;
	if (tc_swap_power_role(dev, true) != 0) {
		pe_prs_error_recovery(dev);
		return;
	}
	pe_set_state(dev, PE_PRS_SRC_SNK_WAIT_SOURCE_ON);
}

/**
 * @brief PE_PRS_SRC_SNK_Wait_Source_on Entry state
 */
static void pe_prs_src_snk_wait_source_on_entry(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;
	const struct device *dev = pe->dev;

	LOG_INF("PE_PRS_SRC_SNK_Wait_Source_on");

	/*
	 * PS_RDY tells the partner the supply is off and it may start. The
	 * roles have already changed, so this goes out as a Sink. PSSourceOn
	 * runs from when it has been sent.
	 */
	pe_send_ctrl_msg(dev, PD_PACKET_SOP, PD_CTRL_PS_RDY);
}

static enum smf_state_result pe_prs_src_snk_wait_source_on_run(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;
	const struct device *dev = pe->dev;
	struct usbc_port_data *data = dev->data;
	struct protocol_layer_rx_t *prl_rx = data->prl_rx;

	if (atomic_test_and_clear_bit(pe->flags, PE_FLAGS_MSG_XMIT_ERROR) ||
	    atomic_test_and_clear_bit(pe->flags, PE_FLAGS_MSG_DISCARDED)) {
		/* Without PS_RDY the partner never starts sourcing. */
		LOG_ERR("PR_Swap: PS_RDY was not sent");
		pe_prs_error_recovery(dev);
		return SMF_EVENT_PROPAGATE;
	}

	if (atomic_test_and_clear_bit(pe->flags, PE_FLAGS_TX_COMPLETE)) {
		usbc_timer_start(&pe->pd_t_ps_source_on);
	}

	if (atomic_test_and_clear_bit(pe->flags, PE_FLAGS_MSG_RECEIVED)) {
		if (received_control_message(dev, prl_rx->emsg.header, PD_CTRL_PS_RDY)) {
			/* The partner is sourcing; the swap is done. */
			atomic_clear_bit(pe->flags, PE_FLAGS_PR_SWAP_IN_PROGRESS);
			pe_set_state(dev, PE_SNK_STARTUP);
			return SMF_EVENT_PROPAGATE;
		}
	}

	/*
	 * 8.3.3.6.3.7: no PS_RDY within PSSourceOn calls for Error Recovery
	 * rather than a Hard Reset. Neither end is sourcing, so there is
	 * nothing to reset to and the connection has to be rebuilt.
	 */
	if (usbc_timer_expired(&pe->pd_t_ps_source_on)) {
		LOG_ERR("PSSourceOn expired; the partner never started sourcing");
		pe_prs_error_recovery(dev);
	}

	return SMF_EVENT_PROPAGATE;
}

static void pe_prs_src_snk_wait_source_on_exit(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;

	usbc_timer_stop(&pe->pd_t_ps_source_on);
}

/**
 * @brief PE_PRS_SNK_SRC_Evaluate_Swap Entry state
 */
static void pe_prs_snk_src_evaluate_swap_entry(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;
	const struct device *dev = pe->dev;

	LOG_INF("PE_PRS_SNK_SRC_Evaluate_Swap");

	/* The partner's PR_Swap makes one waiting to be sent again moot */
	atomic_clear_bit(pe->flags, PE_FLAGS_WAIT_POWER_ROLE_SWAP);

	if (policy_check(dev, CHECK_POWER_ROLE_SWAP)) {
		atomic_set_bit(pe->flags, PE_FLAGS_PR_SWAP_IN_PROGRESS);
		pe_send_ctrl_msg(dev, PD_PACKET_SOP, PD_CTRL_ACCEPT);
	} else {
		pe_send_ctrl_msg(dev, PD_PACKET_SOP, PD_CTRL_REJECT);
	}
}

static enum smf_state_result pe_prs_snk_src_evaluate_swap_run(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;

	pe_prs_evaluate_swap_run(pe->dev, PE_PRS_SNK_SRC_TRANSITION_TO_OFF, PE_SNK_READY);

	return SMF_EVENT_PROPAGATE;
}

/**
 * @brief PE_PRS_SNK_SRC_Transition_to_off Entry state
 */
static void pe_prs_snk_src_transition_to_off_entry(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;
	const struct device *dev = pe->dev;

	LOG_INF("PE_PRS_SNK_SRC_Transition_to_off");

	policy_notify(dev, POWER_ROLE_IS_SOURCE);
	usbc_timer_start(&pe->pd_t_ps_source_off);
}

static enum smf_state_result pe_prs_snk_src_transition_to_off_run(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;
	const struct device *dev = pe->dev;
	struct usbc_port_data *data = dev->data;
	struct protocol_layer_rx_t *prl_rx = data->prl_rx;

	if (atomic_test_and_clear_bit(pe->flags, PE_FLAGS_MSG_RECEIVED)) {
		if (received_control_message(dev, prl_rx->emsg.header, PD_CTRL_PS_RDY)) {
			/* The old Source has stopped; we may take over. */
			pe_set_state(dev, PE_PRS_SNK_SRC_ASSERT_RP);
			return SMF_EVENT_PROPAGATE;
		}
	}

	if (usbc_timer_expired(&pe->pd_t_ps_source_off)) {
		LOG_ERR("PSSourceOff expired; the partner never stopped sourcing");
		pe_prs_error_recovery(dev);
	}

	return SMF_EVENT_PROPAGATE;
}

static void pe_prs_snk_src_transition_to_off_exit(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;

	usbc_timer_stop(&pe->pd_t_ps_source_off);
}

/**
 * @brief PE_PRS_SNK_SRC_Assert_Rp Entry state
 */
static void pe_prs_snk_src_assert_rp_entry(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;
	const struct device *dev = pe->dev;

	LOG_INF("PE_PRS_SNK_SRC_Assert_Rp");

	/*
	 * tc_swap_power_role() asserts Rp, then enters Attached.SRC, which turns
	 * the supply on: 8.3.3.6.2.5 and the start of .6.
	 */
	pe->power_role = TC_ROLE_SOURCE;
	if (tc_swap_power_role(dev, false) != 0) {
		pe_prs_error_recovery(dev);
		return;
	}
	pe_set_state(dev, PE_PRS_SNK_SRC_SOURCE_ON);
}

/**
 * @brief PE_PRS_SNK_SRC_Source_on Entry state
 */
static void pe_prs_snk_src_source_on_entry(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;

	LOG_INF("PE_PRS_SNK_SRC_Source_on");

	/*
	 * Attached.SRC has already turned the supply on. The run handler waits
	 * for it to come up before announcing it, but not past PSSourceOn,
	 * after which the partner no longer waits for PS_RDY.
	 */
	usbc_timer_start(&pe->pd_t_ps_source_on);
}

static enum smf_state_result pe_prs_snk_src_source_on_run(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;
	const struct device *dev = pe->dev;

	if (atomic_test_bit(pe->flags, PE_FLAGS_PR_SWAP_IN_PROGRESS)) {
		/* Announce the supply only once it is actually up. */
		if (policy_is_ps_ready(dev)) {
			atomic_clear_bit(pe->flags, PE_FLAGS_PR_SWAP_IN_PROGRESS);
			usbc_timer_stop(&pe->pd_t_ps_source_on);
			pe_send_ctrl_msg(dev, PD_PACKET_SOP, PD_CTRL_PS_RDY);
		} else if (usbc_timer_expired(&pe->pd_t_ps_source_on)) {
			LOG_ERR("PR_Swap: the supply did not come up");
			pe_prs_error_recovery(dev);
		} else {
			/* The supply is still coming up */
		}
	} else if (atomic_test_and_clear_bit(pe->flags, PE_FLAGS_TX_COMPLETE)) {
		pe_set_state(dev, PE_SRC_STARTUP);
	} else if (atomic_test_and_clear_bit(pe->flags, PE_FLAGS_MSG_XMIT_ERROR) ||
		   atomic_test_and_clear_bit(pe->flags, PE_FLAGS_MSG_DISCARDED)) {
		/* The partner waits for PS_RDY until PSSourceOn, then gives up. */
		LOG_ERR("PR_Swap: PS_RDY was not sent");
		pe_prs_error_recovery(dev);
	} else {
		/* PS_RDY is still on its way */
	}

	return SMF_EVENT_PROPAGATE;
}

static void pe_prs_snk_src_source_on_exit(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;

	usbc_timer_stop(&pe->pd_t_ps_source_on);
}
#endif /* CONFIG_USBC_CSM_DRP */

/**
 * @brief PE_DRS_Evaluate_Swap Entry state
 */
static void pe_drs_evaluate_swap_entry(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;
	const struct device *dev = pe->dev;

	/* The partner's DR_Swap makes one waiting to be sent again moot */
	atomic_clear_bit(pe->flags, PE_FLAGS_WAIT_DATA_ROLE_SWAP);

	/* Get evaluation of Data Role Swap request from Device Policy Manager */
	if (policy_check(dev, (pe->data_role == TC_ROLE_UFP) ? CHECK_DATA_ROLE_SWAP_TO_DFP
							     : CHECK_DATA_ROLE_SWAP_TO_UFP)) {
		/*
		 * PE_DRS_DFP_UFP_Accept_Swap and PE_DRS_UFP_DFP_Accept_Swap
		 * State embedded here
		 */
		/* Send Accept message */
		pe_send_ctrl_msg(dev, PD_PACKET_SOP, PD_CTRL_ACCEPT);
	} else {
		/*
		 * PE_DRS_DFP_UFP_Reject_Swap and PE_DRS_UFP_DFP_Reject_Swap
		 * State embedded here
		 */
		/* Send Reject message */
		pe_send_ctrl_msg(dev, PD_PACKET_SOP, PD_CTRL_REJECT);
	}
}

/**
 * @brief PE_DRS_Evaluate_Swap Run state
 */
static enum smf_state_result pe_drs_evaluate_swap_run(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;
	const struct device *dev = pe->dev;
	struct usbc_port_data *data = dev->data;
	struct protocol_layer_tx_t *prl_tx = data->prl_tx;
	struct protocol_layer_rx_t *prl_rx = data->prl_rx;

	if (atomic_test_and_clear_bit(pe->flags, PE_FLAGS_TX_COMPLETE)) {
		/* Only update data roles if last message sent was Accept */
		if (prl_tx->msg_type == PD_CTRL_ACCEPT) {
			/* Update Data Role */
			pe_set_data_role(dev, (pe->data_role == TC_ROLE_UFP) ? TC_ROLE_DFP
									     : TC_ROLE_UFP);
		}
		pe_set_ready_state(dev);
	} else if (atomic_test_and_clear_bit(pe->flags, PE_FLAGS_MSG_DISCARDED)) {
		/*
		 * Inform Device Policy Manager that the message was
		 * discarded
		 */
		policy_notify(dev, MSG_DISCARDED);
		pe_send_soft_reset(dev, prl_rx->emsg.type);
	}
	return SMF_EVENT_PROPAGATE;
}

/**
 * @brief PE_DRS_Send_Swap Entry state
 *	  NOTE: 8.3.3.18.1.5 PE_DRS_DFP_UFP_Send_Swap State
 *		8.3.3.18.2.5 PE_DRS_UFP_DFP_Send_Swap State
 */
static void pe_drs_send_swap_entry(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;
	const struct device *dev = pe->dev;

	/* This one supersedes a DR_Swap waiting to be sent again */
	atomic_clear_bit(pe->flags, PE_FLAGS_WAIT_DATA_ROLE_SWAP);

	/* Send Swap DR message */
	pe_send_ctrl_msg(dev, PD_PACKET_SOP, PD_CTRL_DR_SWAP);
}

/**
 * @brief PE_DRS_Send_Swap Run state
 *	  NOTE: Sender Response Timer is handled in super state.
 */
static enum smf_state_result pe_drs_send_swap_run(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;
	const struct device *dev = pe->dev;
	struct usbc_port_data *data = dev->data;
	struct protocol_layer_rx_t *prl_rx = data->prl_rx;
	union pd_header header;

	if (atomic_test_and_clear_bit(pe->flags, PE_FLAGS_MSG_RECEIVED)) {
		header = prl_rx->emsg.header;
		if (received_control_message(dev, header, PD_CTRL_REJECT)) {
			/*
			 * Inform Device Policy Manager that Data Role Swap
			 * was Rejected
			 */
			policy_notify(dev, MSG_REJECTED_RECEIVED);
		} else if (received_control_message(dev, header, PD_CTRL_NOT_SUPPORTED)) {
			/*
			 * The Port Partner does not support DR_Swap (PD 3.0): no
			 * role has changed, so this is a refusal, not a Protocol
			 * Error during the swap.
			 */
			policy_notify(dev, MSG_NOT_SUPPORTED_RECEIVED);
		} else if (received_control_message(dev, header, PD_CTRL_WAIT)) {
			/*
			 * Inform Device Policy Manager that Data Role Swap
			 * needs to Wait
			 */
			if (policy_wait_notify(dev, WAIT_DATA_ROLE_SWAP)) {
				atomic_set_bit(pe->flags, PE_FLAGS_WAIT_DATA_ROLE_SWAP);
				usbc_timer_start(&pe->pd_t_dr_swap_wait);
			}
		} else if (received_control_message(dev, header, PD_CTRL_ACCEPT)) {
			/* Update Data Role */
			pe_set_data_role(dev, (pe->data_role == TC_ROLE_UFP) ? TC_ROLE_DFP
									     : TC_ROLE_UFP);
		} else {
			/*
			 * A Protocol Error during a Data Role Swap when the
			 * DFP/UFP roles are changing shall directly trigger
			 * a Type-C Error Recovery.
			 */
			usbc_request(dev, REQUEST_TC_ERROR_RECOVERY);
			return SMF_EVENT_PROPAGATE;
		}

		/* return to ready state */
		pe_set_ready_state(dev);
		return SMF_EVENT_PROPAGATE;
	} else if (atomic_test_and_clear_bit(pe->flags, PE_FLAGS_MSG_DISCARDED)) {
		/*
		 * Inform Device Policy Manager that the message
		 * was discarded
		 */
		policy_notify(dev, MSG_DISCARDED);
		pe_set_ready_state(dev);
		return SMF_EVENT_PROPAGATE;
	}

	/*
	 * A DR_Swap that is not sent after retries is followed by a Soft
	 * Reset, as any Message is (8.3.3.4.1.1). The SenderResponseTimer
	 * starts only once the DR_Swap is sent, so it can't end this state.
	 */
	if (atomic_test_and_clear_bit(pe->flags, PE_FLAGS_MSG_XMIT_ERROR)) {
		policy_notify(dev, PROTOCOL_ERROR);
		pe_send_soft_reset(dev, PD_PACKET_SOP);
	}

	return SMF_EVENT_PROPAGATE;
}

/**
 * PE_Get_Sink_Cap Entry state
 * @brief 8.3.3.18.7.1 PE_DR_SRC_Get_Source_Cap State
 * @brief 8.3.3.18.9.1 PE_DR_SNK_Get_Sink_Cap State
 */
void pe_get_sink_cap_entry(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;
	const struct device *dev = pe->dev;

	/*
	 * On entry to the PE_DR_SNK_Get_Sink_Cap state the Policy Engine
	 * Shall send a Get_Sink_Cap Message and initialize and run the
	 * SenderResponseTimer.
	 */
	pe_send_ctrl_msg(dev, PD_PACKET_SOP, PD_CTRL_GET_SINK_CAP);
	/* Initialize Submachine */
	pe->submachine = SM_WAIT_FOR_TX;
}

/**
 * @brief PE_Get_Sink_Cap Run state
 *        NOTE: Sender Response Timer is handled in super state.
 */
enum smf_state_result pe_get_sink_cap_run(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;
	const struct device *dev = pe->dev;
	struct usbc_port_data *data = dev->data;
	struct protocol_layer_rx_t *prl_rx = data->prl_rx;
	union pd_header header;

	switch (pe->submachine) {
	case SM_WAIT_FOR_TX:
		if (!atomic_test_and_clear_bit(pe->flags, PE_FLAGS_TX_COMPLETE)) {
			break;
		}
		pe->submachine = SM_WAIT_FOR_RX;
		/* fall through */
	case SM_WAIT_FOR_RX:
		if (atomic_test_and_clear_bit(pe->flags, PE_FLAGS_MSG_RECEIVED)) {
			header = prl_rx->emsg.header;

			if (prl_rx->emsg.type == PD_PACKET_SOP) {
				if (received_data_message(dev, header, PD_DATA_SINK_CAP)) {
#ifdef CONFIG_USBC_CSM_SUPPORTS_SOURCE
					uint32_t *pdos = (uint32_t *)prl_rx->emsg.data;
					uint32_t num_pdos = PD_CONVERT_BYTES_TO_PD_HEADER_COUNT(
						prl_rx->emsg.len);

					policy_set_port_partner_snk_cap(dev, pdos, num_pdos);
#endif
					pe_set_ready_state(dev);
					return SMF_EVENT_PROPAGATE;
				} else if (received_control_message(dev, header, PD_CTRL_REJECT) ||
					   received_control_message(dev, header,
								    PD_CTRL_NOT_SUPPORTED)) {
					pe_set_ready_state(dev);
					return SMF_EVENT_PROPAGATE;
				}
				/* Unexpected messages fall through to soft reset */
			}
			pe_send_soft_reset(dev, PD_PACKET_SOP);
			return SMF_EVENT_PROPAGATE;
		}
		/*
		 * Inform Device Policy Manager that the message
		 * was discarded
		 */
		else if (atomic_test_and_clear_bit(pe->flags, PE_FLAGS_MSG_DISCARDED)) {
			policy_notify(dev, MSG_DISCARDED);
			pe_set_ready_state(dev);
			return SMF_EVENT_PROPAGATE;
		}
	}
	return SMF_EVENT_PROPAGATE;
}

static void pe_suspend_entry(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;
	const struct device *dev = pe->dev;

	LOG_INF("PE_SUSPEND");

	/* Invalidate explicit contract */
	atomic_clear_bit(pe->flags, PE_FLAGS_EXPLICIT_CONTRACT);

	/* Inform Device Policy Manager that PD is not connected */
	policy_notify(dev, NOT_PD_CONNECTED);
}

static enum smf_state_result pe_suspend_run(void *obj)
{
	/* DO NOTHING */
	return SMF_EVENT_PROPAGATE;
}

/**
 * @brief Leaves a Soft Reset that completed.
 *
 * The Soft Reset states are shared by both power roles. Once the Soft Reset
 * completes, a Source sends its capabilities, and a Sink waits for them.
 */
static void pe_soft_reset_complete(const struct device *dev)
{
	struct usbc_port_data *data = dev->data;

	/* The Soft Reset AMS has ended */
	atomic_clear_bit(data->pe->flags, PE_FLAGS_DPM_INITIATED_AMS);

	/*
	 * PE_Send_Soft_Reset started the SenderResponseTimer for its Soft_Reset.
	 * PE_SRC_Send_Capabilities shares its parent state, whose exit would
	 * otherwise stop the timer, and checks it while it waits for a Request.
	 */
	usbc_timer_stop(&data->pe->pd_t_sender_response);

	pe_set_state(dev,
		     pe_is_source(dev) ? PE_SRC_SEND_CAPABILITIES : PE_SNK_WAIT_FOR_CAPABILITIES);
}

/**
 * @brief The PE_SOFT_RESET state has two embedded states
 *	  that handle sending an accept message.
 */
enum pe_soft_reset_submachine_states {
	/* Send Accept message sub state */
	PE_SOFT_RESET_RUN_SEND_ACCEPT_MSG,
	/* Wait for Accept message to be sent or an error sub state */
	PE_SOFT_RESET_RUN_SEND_ACCEPT_MSG_COMPLETE
};

/**
 * @brief 8.3.3.4.1.2 PE_SRC_Soft_Reset and 8.3.3.4.2.2 PE_SNK_Soft_Reset States
 */
static void pe_soft_reset_entry(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;
	const struct device *dev = pe->dev;

	LOG_INF("%s", pe_is_source(dev) ? "PE_SRC_Soft_Reset" : "PE_SNK_Soft_Reset");

	/* Reset the protocol layer */
	prl_reset(dev);

	/* Initialize PE Submachine */
	pe->submachine = PE_SOFT_RESET_RUN_SEND_ACCEPT_MSG;
}

static enum smf_state_result pe_soft_reset_run(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;
	const struct device *dev = pe->dev;

	if (!prl_is_running(dev)) {
		return SMF_EVENT_PROPAGATE;
	}

	switch (pe->submachine) {
	case PE_SOFT_RESET_RUN_SEND_ACCEPT_MSG:
		/* Send Accept message to SOP */
		pe_send_ctrl_msg(dev, PD_PACKET_SOP, PD_CTRL_ACCEPT);
		/* Move to next substate */
		pe->submachine = PE_SOFT_RESET_RUN_SEND_ACCEPT_MSG_COMPLETE;
		break;
	case PE_SOFT_RESET_RUN_SEND_ACCEPT_MSG_COMPLETE:
		if (atomic_test_and_clear_bit(pe->flags, PE_FLAGS_TX_COMPLETE)) {
			pe_soft_reset_complete(dev);
		} else if (atomic_test_and_clear_bit(pe->flags, PE_FLAGS_PROTOCOL_ERROR)) {
			pe_send_hard_reset(dev);
		}
		break;
	}
	return SMF_EVENT_PROPAGATE;
}

/**
 * @brief PE_Send_Soft_Reset Entry State
 *	  NOTE: Sender Response Timer is handled in super state.
 */
static void pe_send_soft_reset_entry(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;
	const struct device *dev = pe->dev;

	LOG_INF("%s", pe_is_source(dev) ? "PE_SRC_Send_Soft_Reset" : "PE_SNK_Send_Soft_Reset");

	/* Reset Protocol Layer */
	prl_reset(dev);
	/*
	 * The Soft_Reset goes out from the run handler, after the parent state
	 * has looked for PE_FLAGS_TX_COMPLETE to start the SenderResponseTimer,
	 * so an earlier outcome must not be left for it to find.
	 */
	pe_clear_tx_status(pe);
	atomic_set_bit(pe->flags, PE_FLAGS_SEND_SOFT_RESET);
}

/**
 * @brief PE_Send_Soft_Reset Run State
 */
static enum smf_state_result pe_send_soft_reset_run(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;
	const struct device *dev = pe->dev;
	struct usbc_port_data *data = dev->data;
	struct protocol_layer_rx_t *prl_rx = data->prl_rx;
	union pd_header header;

	if (prl_is_running(dev) == false) {
		return SMF_EVENT_PROPAGATE;
	}

	if (atomic_test_and_clear_bit(pe->flags, PE_FLAGS_SEND_SOFT_RESET)) {
		/* Send Soft Reset message */
		pe_send_ctrl_msg(dev, pe->soft_reset_sop, PD_CTRL_SOFT_RESET);
		return SMF_EVENT_PROPAGATE;
	}

	if (atomic_test_and_clear_bit(pe->flags, PE_FLAGS_MSG_DISCARDED)) {
		/* Inform Device Policy Manager that the message was discarded */
		policy_notify(dev, MSG_DISCARDED);
		pe_set_ready_state(dev);
	} else if (atomic_test_and_clear_bit(pe->flags, PE_FLAGS_MSG_RECEIVED)) {
		header = prl_rx->emsg.header;

		if (received_control_message(dev, header, PD_CTRL_ACCEPT)) {
			pe_soft_reset_complete(dev);
		}
	} else if (atomic_test_and_clear_bit(pe->flags, PE_FLAGS_PROTOCOL_ERROR)) {
		/* A SenderResponseTimer timeout is handled in the parent state */
		pe_send_hard_reset(dev);
	}
	return SMF_EVENT_PROPAGATE;
}

/**
 * @brief 8.3.3.6.2.1 PE_SNK_Send_Not_Supported State
 */
static void pe_send_not_supported_entry(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;
	const struct device *dev = pe->dev;

	LOG_INF("PE_Not_Supported");

	/* Notify the Device Policy Manager of unsupported message reception */
	policy_notify(dev, MSG_NOT_SUPPORTED_RECEIVED);

	/* Request the Protocol Layer to send a Not_Supported or Reject Message. */
	if (prl_get_rev(dev, PD_PACKET_SOP) > PD_REV20) {
		pe_send_ctrl_msg(dev, PD_PACKET_SOP, PD_CTRL_NOT_SUPPORTED);
	} else {
		pe_send_ctrl_msg(dev, PD_PACKET_SOP, PD_CTRL_REJECT);
	}
}

static enum smf_state_result pe_send_not_supported_run(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;
	const struct device *dev = pe->dev;

	if (atomic_test_bit(pe->flags, PE_FLAGS_TX_COMPLETE) ||
	    atomic_test_bit(pe->flags, PE_FLAGS_MSG_DISCARDED)) {
		atomic_clear_bit(pe->flags, PE_FLAGS_TX_COMPLETE);
		atomic_clear_bit(pe->flags, PE_FLAGS_MSG_DISCARDED);
		pe_set_ready_state(dev);
	}
	return SMF_EVENT_PROPAGATE;
}

/**
 * @brief 8.3.3.6.2.3 PE_SNK_Chunk_Received State
 */
static void pe_chunk_received_entry(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;

	LOG_INF("PE_SNK_Chunk_Received");

	/*
	 * On entry to the PE_SNK_Chunk_Received state, the Policy Engine
	 * Shall initialize and run the ChunkingNotSupportedTimer.
	 */
	usbc_timer_start(&pe->pd_t_chunking_not_supported);
}

/**
 * @brief PE_Chunk_Received Run State
 */
static enum smf_state_result pe_chunk_received_run(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;
	const struct device *dev = pe->dev;

	/*
	 * The Policy Engine Shall transition to PE_SNK_Send_Not_Supported
	 * when:
	 *	1: The ChunkingNotSupportedTimer has timed out.
	 */
	if (usbc_timer_expired(&pe->pd_t_chunking_not_supported)) {
		pe_set_state(dev, PE_SEND_NOT_SUPPORTED);
	}
	return SMF_EVENT_PROPAGATE;
}

/*
 * @brief Super State for any message that requires
 *	  Sender Response Timer functionality
 */
static enum smf_state_result pe_sender_response_run(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;
	const struct device *dev = pe->dev;
	enum usbc_pe_state current_state = pe_get_state(dev);

	/* Start the Sender Response Timer after the message is sent */
	if (atomic_test_and_clear_bit(pe->flags, PE_FLAGS_TX_COMPLETE)) {
		/* Start Sender Response Timer */
		usbc_timer_start(&pe->pd_t_sender_response);
	}

	/* Check if the Sender Response Timer has expired */
	if (usbc_timer_expired(&pe->pd_t_sender_response)) {
		/*
		 * Handle Sender Response Timeouts
		 */
		switch (current_state) {
#ifdef CONFIG_USBC_CSM_DRP
		/*
		 * A Power Role Swap the partner never answered. Nothing has
		 * moved yet, so returning to Ready is enough.
		 */
		case PE_PRS_SRC_SNK_SEND_SWAP:
			LOG_INF("no answer to PR_Swap");
			pe_set_state(dev, PE_SRC_READY);
			break;
		case PE_PRS_SNK_SRC_SEND_SWAP:
			LOG_INF("no answer to PR_Swap");
			pe_set_state(dev, PE_SNK_READY);
			break;
#endif /* CONFIG_USBC_CSM_DRP */
#ifdef CONFIG_USBC_CSM_SUPPORTS_SINK
		/* Sink states */
		case PE_SNK_SELECT_CAPABILITY:
			pe_set_state(dev, PE_SNK_HARD_RESET);
			break;
		case PE_SNK_GET_SOURCE_CAP:
			pe_set_state(dev, PE_SNK_READY);
			break;
#endif
#ifdef CONFIG_USBC_CSM_SUPPORTS_SOURCE
		/* Source states */
		case PE_SRC_DISCOVERY:
			/*
			 * The Policy Engine Shall go to the PE_SRC_Disabled state when:
			 *      1) The Port Partners have not been PD Connected
			 *      2) And the NoResponseTimer times out
			 *      3) And the HardResetCounter > nHardResetCount.
			 */
			if ((atomic_test_bit(pe->flags, PE_FLAGS_HAS_BEEN_PD_CONNECTED) == false) &&
			    pe->hard_reset_counter > PD_N_HARD_RESET_COUNT) {
				pe_set_state(dev, PE_SUSPEND);
			}
			break;
		case PE_SRC_SEND_CAPABILITIES:
			/*
			 * The Policy Engine Shall go to the ErrorRecovery state when:
			 *      1) The Port Partners have previously been PD Connected
			 *      2) And the NoResponseTimer times out
			 *      3) And the HardResetCounter > nHardResetCount
			 */
			if (atomic_test_bit(pe->flags, PE_FLAGS_HAS_BEEN_PD_CONNECTED) &&
			    pe->hard_reset_counter > PD_N_HARD_RESET_COUNT) {
				usbc_request(dev, REQUEST_TC_ERROR_RECOVERY);
			}
			/*
			 * The Policy Engine Shall transition to the PE_SRC_Hard_Reset
			 * state when:
			 *      1) The SenderResponseTimer times out
			 */
			else {
				pe_set_state(dev, PE_SRC_HARD_RESET);
			}
			break;
		case PE_GET_SINK_CAP:
			pe_send_soft_reset(dev, PD_PACKET_SOP);
			break;
#endif
		/*
		 * Common states:
		 * Could transition to a Sink or Source states,
		 * depending on the current Power Role
		 */
		case PE_SEND_SOFT_RESET:
			pe_send_hard_reset(dev);
			break;
		case PE_DRS_SEND_SWAP:
			pe_set_ready_state(dev);
			break;

		/* This should not happen. Implementation error */
		default:
			LOG_INF("Unhandled Sender Response Timeout State!");
		}
	}
	return SMF_EVENT_PROPAGATE;
}

static void pe_sender_response_exit(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;

	/* Stop Sender Response Timer */
	usbc_timer_stop(&pe->pd_t_sender_response);
}

#ifdef CONFIG_USBC_CSM_DRP
/**
 * @brief Exit of the parent of the Power Role Swap states
 *
 * The swap is over however they are left: when it completes, and also on a
 * Hard Reset, Error Recovery or a detach. Each of those clears the flag, so
 * the Type-C layer detects a detach again.
 */
static void pe_prs_parent_exit(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;

	atomic_clear_bit(pe->flags, PE_FLAGS_PR_SWAP_IN_PROGRESS);
}
#endif /* CONFIG_USBC_CSM_DRP */

/**
 * @brief Policy engine State table
 */
/* clang-format off */
static const struct smf_state pe_states[PE_STATE_COUNT] = {
	/* PE Super States */
	[PE_SENDER_RESPONSE_PARENT] = SMF_CREATE_STATE(
		NULL,
		pe_sender_response_run,
		pe_sender_response_exit,
		NULL,
		NULL),
#ifdef CONFIG_USBC_CSM_SUPPORTS_SOURCE
	[PE_SRC_HARD_RESET_PARENT] = SMF_CREATE_STATE(
		pe_src_hard_reset_parent_entry,
		pe_src_hard_reset_parent_run,
		pe_src_hard_reset_parent_exit,
		NULL,
		NULL),
#endif
#ifdef CONFIG_USBC_CSM_DRP
	[PE_PRS_PARENT] = SMF_CREATE_STATE(
		NULL,
		NULL,
		pe_prs_parent_exit,
		NULL,
		NULL),
#endif /* CONFIG_USBC_CSM_DRP */
#ifdef CONFIG_USBC_CSM_SUPPORTS_SINK
	[PE_SNK_STARTUP] = SMF_CREATE_STATE(
		pe_snk_startup_entry,
		pe_snk_startup_run,
		NULL,
		NULL,
		NULL),
	[PE_SNK_DISCOVERY] = SMF_CREATE_STATE(
		pe_snk_discovery_entry,
		pe_snk_discovery_run,
		NULL,
		NULL,
		NULL),
	[PE_SNK_WAIT_FOR_CAPABILITIES] = SMF_CREATE_STATE(
		pe_snk_wait_for_capabilities_entry,
		pe_snk_wait_for_capabilities_run,
		pe_snk_wait_for_capabilities_exit,
		NULL,
		NULL),
	[PE_SNK_EVALUATE_CAPABILITY] = SMF_CREATE_STATE(
		pe_snk_evaluate_capability_entry,
		NULL,
		NULL,
		NULL,
		NULL),
	[PE_SNK_SELECT_CAPABILITY] = SMF_CREATE_STATE(
		pe_snk_select_capability_entry,
		pe_snk_select_capability_run,
		NULL,
		&pe_states[PE_SENDER_RESPONSE_PARENT],
		NULL),
	[PE_SNK_READY] = SMF_CREATE_STATE(
		pe_snk_ready_entry,
		pe_snk_ready_run,
		pe_snk_ready_exit,
		NULL,
		NULL),
	[PE_SNK_HARD_RESET] = SMF_CREATE_STATE(
		pe_snk_hard_reset_entry,
		pe_snk_hard_reset_run,
		NULL,
		NULL,
		NULL),
	[PE_SNK_TRANSITION_TO_DEFAULT] = SMF_CREATE_STATE(
		pe_snk_transition_to_default_entry,
		pe_snk_transition_to_default_run,
		NULL,
		NULL,
		NULL),
	[PE_SNK_GIVE_SINK_CAP] = SMF_CREATE_STATE(
		pe_snk_give_sink_cap_entry,
		pe_snk_give_sink_cap_run,
		NULL,
		NULL,
		NULL),
	[PE_SNK_GET_SOURCE_CAP] = SMF_CREATE_STATE(
		pe_snk_get_source_cap_entry,
		pe_snk_get_source_cap_run,
		NULL,
		&pe_states[PE_SENDER_RESPONSE_PARENT],
		NULL),
	[PE_SNK_TRANSITION_SINK] = SMF_CREATE_STATE(
		pe_snk_transition_sink_entry,
		pe_snk_transition_sink_run,
		pe_snk_transition_sink_exit,
		NULL,
		NULL),
#endif /* CONFIG_USBC_CSM_SUPPORTS_SINK */
#ifdef CONFIG_USBC_CSM_SUPPORTS_SOURCE
	[PE_SRC_STARTUP] = SMF_CREATE_STATE(
		pe_src_startup_entry,
		pe_src_startup_run,
		NULL,
		NULL,
		NULL),
	[PE_SRC_DISCOVERY] = SMF_CREATE_STATE(
		pe_src_discovery_entry,
		pe_src_discovery_run,
		pe_src_discovery_exit,
		&pe_states[PE_SENDER_RESPONSE_PARENT],
		NULL),
	[PE_SRC_SEND_CAPABILITIES] = SMF_CREATE_STATE(
		pe_src_send_capabilities_entry,
		pe_src_send_capabilities_run,
		NULL,
		&pe_states[PE_SENDER_RESPONSE_PARENT],
		NULL),
	[PE_SRC_NEGOTIATE_CAPABILITY] = SMF_CREATE_STATE(
		pe_src_negotiate_capability_entry,
		NULL,
		NULL,
		NULL,
		NULL),
	[PE_SRC_CAPABILITY_RESPONSE] = SMF_CREATE_STATE(
		pe_src_capability_response_entry,
		pe_src_capability_response_run,
		NULL,
		NULL,
		NULL),
	[PE_SRC_TRANSITION_SUPPLY] = SMF_CREATE_STATE(
		pe_src_transition_supply_entry,
		pe_src_transition_supply_run,
		pe_src_transition_supply_exit,
		NULL,
		NULL),
	[PE_SRC_READY] = SMF_CREATE_STATE(
		pe_src_ready_entry,
		pe_src_ready_run,
		pe_src_ready_exit,
		NULL,
		NULL),
	[PE_SRC_DISABLED] = SMF_CREATE_STATE(
		pe_src_disabled_entry,
		NULL,
		NULL,
		NULL,
		NULL),
	[PE_SRC_TRANSITION_TO_DEFAULT] = SMF_CREATE_STATE(
		pe_src_transition_to_default_entry,
		pe_src_transition_to_default_run,
		pe_src_transition_to_default_exit,
		NULL,
		NULL),
	[PE_SRC_HARD_RESET_RECEIVED] = SMF_CREATE_STATE(
		NULL,
		NULL,
		NULL,
		&pe_states[PE_SRC_HARD_RESET_PARENT],
		NULL),
	[PE_SRC_HARD_RESET] = SMF_CREATE_STATE(
		pe_src_hard_reset_entry,
		NULL,
		NULL,
		&pe_states[PE_SRC_HARD_RESET_PARENT],
		NULL),
#endif /* CONFIG_USBC_CSM_SUPPORTS_SOURCE */
	[PE_GET_SINK_CAP] = SMF_CREATE_STATE(
		pe_get_sink_cap_entry,
		pe_get_sink_cap_run,
		NULL,
		&pe_states[PE_SENDER_RESPONSE_PARENT],
		NULL),
	[PE_SEND_SOFT_RESET] = SMF_CREATE_STATE(
		pe_send_soft_reset_entry,
		pe_send_soft_reset_run,
		NULL,
		&pe_states[PE_SENDER_RESPONSE_PARENT],
		NULL),
	[PE_SOFT_RESET] = SMF_CREATE_STATE(
		pe_soft_reset_entry,
		pe_soft_reset_run,
		NULL,
		NULL,
		NULL),
	[PE_SEND_NOT_SUPPORTED] = SMF_CREATE_STATE(
		pe_send_not_supported_entry,
		pe_send_not_supported_run,
		NULL,
		NULL,
		NULL),
#ifdef CONFIG_USBC_CSM_DRP
	[PE_PRS_SRC_SNK_SEND_SWAP] = SMF_CREATE_STATE(
		pe_prs_send_swap_entry,
		pe_prs_send_swap_run,
		NULL,
		&pe_states[PE_SENDER_RESPONSE_PARENT],
		NULL),
	[PE_PRS_SNK_SRC_SEND_SWAP] = SMF_CREATE_STATE(
		pe_prs_send_swap_entry,
		pe_prs_send_swap_run,
		NULL,
		&pe_states[PE_SENDER_RESPONSE_PARENT],
		NULL),
	[PE_PRS_SRC_SNK_EVALUATE_SWAP] = SMF_CREATE_STATE(
		pe_prs_src_snk_evaluate_swap_entry,
		pe_prs_src_snk_evaluate_swap_run,
		NULL, &pe_states[PE_PRS_PARENT], NULL),
	[PE_PRS_SRC_SNK_TRANSITION_TO_OFF] = SMF_CREATE_STATE(
		pe_prs_src_snk_transition_to_off_entry,
		pe_prs_src_snk_transition_to_off_run,
		pe_prs_src_snk_transition_to_off_exit,
		&pe_states[PE_PRS_PARENT], NULL),
	[PE_PRS_SRC_SNK_ASSERT_RD] = SMF_CREATE_STATE(
		pe_prs_src_snk_assert_rd_entry,
		NULL, NULL, &pe_states[PE_PRS_PARENT], NULL),
	[PE_PRS_SRC_SNK_WAIT_SOURCE_ON] = SMF_CREATE_STATE(
		pe_prs_src_snk_wait_source_on_entry,
		pe_prs_src_snk_wait_source_on_run,
		pe_prs_src_snk_wait_source_on_exit,
		&pe_states[PE_PRS_PARENT], NULL),
	[PE_PRS_SNK_SRC_EVALUATE_SWAP] = SMF_CREATE_STATE(
		pe_prs_snk_src_evaluate_swap_entry,
		pe_prs_snk_src_evaluate_swap_run,
		NULL, &pe_states[PE_PRS_PARENT], NULL),
	[PE_PRS_SNK_SRC_TRANSITION_TO_OFF] = SMF_CREATE_STATE(
		pe_prs_snk_src_transition_to_off_entry,
		pe_prs_snk_src_transition_to_off_run,
		pe_prs_snk_src_transition_to_off_exit,
		&pe_states[PE_PRS_PARENT], NULL),
	[PE_PRS_SNK_SRC_ASSERT_RP] = SMF_CREATE_STATE(
		pe_prs_snk_src_assert_rp_entry,
		NULL, NULL, &pe_states[PE_PRS_PARENT], NULL),
	[PE_PRS_SNK_SRC_SOURCE_ON] = SMF_CREATE_STATE(
		pe_prs_snk_src_source_on_entry,
		pe_prs_snk_src_source_on_run,
		pe_prs_snk_src_source_on_exit,
		&pe_states[PE_PRS_PARENT], NULL),
#endif /* CONFIG_USBC_CSM_DRP */
	[PE_DRS_EVALUATE_SWAP] = SMF_CREATE_STATE(
		pe_drs_evaluate_swap_entry,
		pe_drs_evaluate_swap_run,
		NULL,
		NULL,
		NULL),
	[PE_DRS_SEND_SWAP] = SMF_CREATE_STATE(
		pe_drs_send_swap_entry,
		pe_drs_send_swap_run,
		NULL,
		&pe_states[PE_SENDER_RESPONSE_PARENT],
		NULL),
	[PE_CHUNK_RECEIVED] = SMF_CREATE_STATE(
		pe_chunk_received_entry,
		pe_chunk_received_run,
		NULL,
		NULL,
		NULL),
	[PE_SUSPEND] = SMF_CREATE_STATE(
		pe_suspend_entry,
		pe_suspend_run,
		NULL,
		NULL,
		NULL),
};
/* clang-format on */
BUILD_ASSERT(ARRAY_SIZE(pe_states) == PE_STATE_COUNT);
