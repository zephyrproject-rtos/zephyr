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
 * @brief Handle common DPM requests
 *
 * @retval true if request was handled, else false
 */
bool common_dpm_requests(const struct device *dev)
{
	struct usbc_port_data *data = dev->data;
	struct policy_engine *pe = data->pe;

	if (pe->dpm_request > REQUEST_TC_END) {
		atomic_set_bit(pe->flags, PE_FLAGS_DPM_INITIATED_AMS);

		if (pe->dpm_request == REQUEST_PE_DR_SWAP) {
			pe_set_state(dev, PE_DRS_SEND_SWAP);
			return true;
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
	usbc_timer_init(&pe->pd_t_chunking_not_supported, PD_T_CHUNKING_NOT_SUPPORTED_NOM_MS);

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

		if (tc_state == TC_ATTACHED_SRC_STATE) {
			pe_src_init(dev);
		} else {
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
		 * 8.3.3.3.8 PE_SNK_Hard_Reset State
		 * The Policy Engine Shall transition to the PE_SNK_Hard_Reset
		 * state from any state when:
		 * - Hard Reset request from Device Policy Manager
		 */
		if (dpm_request == REQUEST_PE_HARD_RESET_SEND) {
			pe_set_state(dev, PE_SNK_HARD_RESET);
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
	/* Run the PE at once so it sees the GoodCRC in this cycle, not CYCLE_TIME later */
	usbc_bypass_next_sleep(dev);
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

	data->pe->soft_reset_sop = type;
	pe_set_state(dev, PE_SEND_SOFT_RESET);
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
	atomic_clear_bit(pe->flags, PE_FLAGS_TX_COMPLETE);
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
	atomic_clear_bit(pe->flags, PE_FLAGS_TX_COMPLETE);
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

/**
 * @brief PE_DRS_Evaluate_Swap Entry state
 */
static void pe_drs_evaluate_swap_entry(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;
	const struct device *dev = pe->dev;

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
		} else if (received_control_message(dev, header, PD_CTRL_WAIT)) {
			/*
			 * Inform Device Policy Manager that Data Role Swap
			 * needs to Wait
			 */
			if (policy_wait_notify(dev, WAIT_DATA_ROLE_SWAP)) {
				atomic_set_bit(pe->flags, PE_FLAGS_WAIT_DATA_ROLE_SWAP);
				usbc_timer_start(&pe->pd_t_wait_to_resend);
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

	/* The run handler acts on these, so forget any from an earlier message */
	atomic_clear_bit(pe->flags, PE_FLAGS_MSG_XMIT_ERROR);
	atomic_clear_bit(pe->flags, PE_FLAGS_MSG_DISCARDED);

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

	/*
	 * Back to Ready once the reply is sent, discarded because a message
	 * arrived first, or not sent after retries. The partner's own timer
	 * covers a reply that never arrived.
	 */
	if (atomic_test_bit(pe->flags, PE_FLAGS_TX_COMPLETE) ||
	    atomic_test_bit(pe->flags, PE_FLAGS_MSG_DISCARDED) ||
	    atomic_test_bit(pe->flags, PE_FLAGS_MSG_XMIT_ERROR)) {
		atomic_clear_bit(pe->flags, PE_FLAGS_TX_COMPLETE);
		atomic_clear_bit(pe->flags, PE_FLAGS_MSG_DISCARDED);
		atomic_clear_bit(pe->flags, PE_FLAGS_MSG_XMIT_ERROR);
		pe_set_ready_state(dev);
	}
	return SMF_EVENT_PROPAGATE;
}

/**
 * @brief What PE_RESP_VDM found to do with the VDM, for its run handler
 */
enum pe_resp_vdm_submachine_states {
	/** Nothing to send */
	PE_RESP_VDM_DONE,
	/** The response is being sent */
	PE_RESP_VDM_SENDING,
	/** Reply Not_Supported */
	PE_RESP_VDM_NOT_SUPPORTED,
};

/**
 * @brief Checks a Structured VDM request against what the specification
 *	  requires of the commands it defines, in USB PD Revision 3.3,
 *	  6.4.12.2 to 6.4.12.8 and 8.5.
 */
static bool pe_svdm_request_valid(const struct device *dev, const union pd_vdm_header hdr,
				  const uint32_t count)
{
	bool ufp = pe_get_data_role(dev) == TC_ROLE_UFP;
	uint32_t pos = hdr.svdm.object_position;

	switch (hdr.svdm.command) {
	case PD_SVDM_CMD_DISCOVER_IDENTITY:
	case PD_SVDM_CMD_DISCOVER_SVIDS:
		return (hdr.svdm.svid == PD_SID) && (count == 1U);
	case PD_SVDM_CMD_DISCOVER_MODES:
		return count == 1U;
	case PD_SVDM_CMD_ENTER_MODE:
		/* Only the DFP enters a mode, naming one of up to six */
		return ufp && (count <= 2U) && (pos >= 1U) && (pos <= 6U);
	case PD_SVDM_CMD_EXIT_MODE:
		/* Object Position 7 exits every mode */
		return ufp && (count == 1U) && (pos >= 1U);
	case PD_SVDM_CMD_ATTENTION:
		return (count <= 2U) && (pos >= 1U) && (pos <= 6U);
	default:
		/* Commands 0 and 7 to 15 are invalid; the SVID defines 16 to 31 */
		return hdr.svdm.command >= (uint32_t)PD_SVDM_CMD_SVID_SPECIFIC;
	}
}

/**
 * @brief The fewest VDOs an ACK to a Structured VDM request may carry
 */
static uint32_t pe_svdm_ack_min_vdos(const union pd_vdm_header hdr)
{
	if (hdr.svdm.command == PD_SVDM_CMD_DISCOVER_IDENTITY) {
		return 3U;
	}

	if ((hdr.svdm.command == PD_SVDM_CMD_DISCOVER_SVIDS) ||
	    (hdr.svdm.command == PD_SVDM_CMD_DISCOVER_MODES)) {
		return 1U;
	}

	return 0U;
}

/**
 * @brief Builds the response to a Structured VDM, asking the DPM for it
 *
 * @return the number of objects in @p rsp to send, 0 to send nothing, or a
 *	   negative value to reply Not_Supported
 */
static int pe_svdm_response(const struct device *dev, const uint32_t *req, const uint32_t count,
			    uint32_t *rsp)
{
	struct usbc_port_data *data = dev->data;
	const union pd_vdm_header hdr = {.raw_value = req[0]};
	union pd_vdm_header rsp_hdr = {.raw_value = 0};
	bool pd20 = prl_get_rev(dev, PD_PACKET_SOP) == PD_REV20;
	bool dfp = pe_get_data_role(dev) == TC_ROLE_DFP;
	bool mode = (hdr.svdm.command == PD_SVDM_CMD_ENTER_MODE) ||
		    (hdr.svdm.command == PD_SVDM_CMD_EXIT_MODE);
	enum pd_svdm_cmd_type type = PD_SVDM_CMD_TYPE_NAK;
	uint32_t vdo_count = 0;

	/* A port that does not support Structured VDMs replies Not_Supported */
	if (data->policy_cb_svdm_request == NULL) {
		return -ENOTSUP;
	}

	/* A response is for an Initiator, and this port never asked */
	if (hdr.svdm.command_type != PD_SVDM_CMD_TYPE_REQ) {
		return 0;
	}

	/*
	 * Attention has no response, and one that is not valid is ignored.
	 * At PD 2.0, only the UFP sends it.
	 */
	if (hdr.svdm.command == PD_SVDM_CMD_ATTENTION) {
		if ((!pd20 || dfp) && pe_svdm_request_valid(dev, hdr, count)) {
			(void)data->policy_cb_svdm_request(dev, hdr, &req[1], count - 1U, &rsp[1],
							   &vdo_count);
		}
		return 0;
	}

	/* At PD 2.0, only the UFP responds to Structured VDMs */
	if (pd20 && dfp) {
		return 0;
	}

	if (pe_svdm_request_valid(dev, hdr, count)) {
		type = data->policy_cb_svdm_request(dev, hdr, &req[1], count - 1U, &rsp[1],
						    &vdo_count);
	}

	/*
	 * A response is ACK, NAK or BUSY, but Exit Mode cannot be BUSY (Table
	 * 8.1; Enter Mode can since Revision 3.3). An ACK to a discovery
	 * command must carry what it was asked for: an ACK to Discover
	 * Identity at least the ID Header, Cert Stat and Product VDOs, and
	 * one to Discover SVIDs or Discover Modes at least one VDO (6.4.12.3
	 * to 6.4.12.5).
	 */
	if (((type != PD_SVDM_CMD_TYPE_ACK) && (type != PD_SVDM_CMD_TYPE_NAK) &&
	     ((type != PD_SVDM_CMD_TYPE_BUSY) || (hdr.svdm.command == PD_SVDM_CMD_EXIT_MODE))) ||
	    ((type == PD_SVDM_CMD_TYPE_ACK) && (vdo_count < pe_svdm_ack_min_vdos(hdr)))) {
		type = PD_SVDM_CMD_TYPE_NAK;
	}

	rsp_hdr.svdm.svid = hdr.svdm.svid;
	rsp_hdr.svdm.vdm_type = 1U;
	/*
	 * The request's version, but 2.0 at most (8.5.1). A Major version of
	 * 2 or 3 is invalid and read as 2.x.
	 */
	rsp_hdr.svdm.version_major = (hdr.svdm.version_major == 0U) ? 0U : 1U;
	if (hdr.svdm.command >= (uint32_t)PD_SVDM_CMD_SVID_SPECIFIC) {
		/* The SVID defines these for its own commands */
		rsp_hdr.svdm.version_minor = hdr.svdm.version_minor;
		rsp_hdr.svdm.object_position = hdr.svdm.object_position;
	} else if (mode) {
		rsp_hdr.svdm.object_position = hdr.svdm.object_position;
	}
	rsp_hdr.svdm.command_type = type;
	rsp_hdr.svdm.command = hdr.svdm.command;
	rsp[0] = rsp_hdr.raw_value;

	/* Only an ACK carries VDOs, and not one to Enter Mode or Exit Mode */
	if ((type != PD_SVDM_CMD_TYPE_ACK) || mode) {
		vdo_count = 0;
	}

	return 1 + (int)MIN(vdo_count, PDO_MAX_DATA_OBJECTS - 1U);
}

/**
 * @brief Gets the response to an Unstructured VDM from the DPM
 *
 * @return the number of objects in @p rsp to send, 0 to send nothing, or a
 *	   negative value to reply Not_Supported
 */
static int pe_uvdm_response(const struct device *dev, const uint32_t *req, const uint32_t count,
			    uint32_t *rsp)
{
	struct usbc_port_data *data = dev->data;
	int rsp_count;

	/* Only the UFP responds to Unstructured VDMs (8.4) */
	if ((data->policy_cb_uvdm_received == NULL) ||
	    (pe_get_data_role(dev) != TC_ROLE_UFP)) {
		return -ENOTSUP;
	}

	rsp_count = data->policy_cb_uvdm_received(dev, req, count, rsp);

	return MIN(rsp_count, PDO_MAX_DATA_OBJECTS);
}

/**
 * @brief PE_RESP_VDM, the responder to every Vendor Defined Message
 *
 * Not one of the specification's states. It stands for all the responder
 * states of USB PD Revision 3.3, 9.2.23 and 9.2.25, with the DPM deciding
 * the content of each response:
 *
 * - PE_RESP_VDM_Get_Identity, PE_RESP_VDM_Send_Identity and
 *   PE_RESP_VDM_Get_Identity_NAK
 * - PE_RESP_VDM_Get_SVIDs, PE_RESP_VDM_Send_SVIDs and
 *   PE_RESP_VDM_Get_SVIDs_NAK
 * - PE_RESP_VDM_Get_Modes, PE_RESP_VDM_Send_Modes and
 *   PE_RESP_VDM_Get_Modes_NAK
 * - PE_RCV_VDM_Attention_Request
 * - PE_UFP_VDM_Evaluate_Mode_Entry, PE_UFP_VDM_Mode_Entry_ACK and
 *   PE_UFP_VDM_Mode_Entry_NAK
 * - PE_UFP_VDM_Mode_Exit, PE_UFP_VDM_Mode_Exit_ACK and
 *   PE_UFP_VDM_Mode_Exit_NAK
 *
 * It also answers SVID Specific Commands and Unstructured VDMs.
 */
static void pe_resp_vdm_entry(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;
	const struct device *dev = pe->dev;
	struct usbc_port_data *data = dev->data;
	const struct pd_msg *rx = &data->prl_rx->emsg;
	struct pd_msg *tx = &data->prl_tx->emsg;
	uint32_t count = rx->header.number_of_data_objects;
	uint32_t req[PDO_MAX_DATA_OBJECTS];
	uint32_t rsp[PDO_MAX_DATA_OBJECTS];
	union pd_vdm_header hdr;
	int rsp_count;

	LOG_INF("PE_RESP_VDM");

	pe->submachine = PE_RESP_VDM_DONE;

	/*
	 * Only a VDM from the port partner: a cable plug only answers
	 * requests, so a VDM from one asks nothing of this port. And only one
	 * that holds its VDM Header and exactly the objects its Message Header
	 * counts.
	 */
	if ((rx->type != PD_PACKET_SOP) || (count == 0U) ||
	    (rx->len != PD_CONVERT_PD_HEADER_COUNT_TO_BYTES(count))) {
		return;
	}

	for (uint32_t i = 0; i < count; i++) {
		req[i] = sys_get_le32(&rx->data[PD_CONVERT_PD_HEADER_COUNT_TO_BYTES(i)]);
	}

	hdr.raw_value = req[0];
	if (hdr.svdm.vdm_type == 1U) {
		rsp_count = pe_svdm_response(dev, req, count, rsp);
	} else {
		rsp_count = pe_uvdm_response(dev, req, count, rsp);
	}

	if (rsp_count > 0) {
		for (uint32_t i = 0; i < (uint32_t)rsp_count; i++) {
			sys_put_le32(rsp[i], &tx->data[PD_CONVERT_PD_HEADER_COUNT_TO_BYTES(i)]);
		}
		tx->len = PD_CONVERT_PD_HEADER_COUNT_TO_BYTES((uint32_t)rsp_count);

		/* The run handler acts on these, so forget any from an earlier message */
		atomic_clear_bit(pe->flags, PE_FLAGS_MSG_XMIT_ERROR);
		atomic_clear_bit(pe->flags, PE_FLAGS_MSG_DISCARDED);
		pe_send_data_msg(dev, PD_PACKET_SOP, PD_DATA_VENDOR_DEF);
		pe->submachine = PE_RESP_VDM_SENDING;
	} else if ((rsp_count < 0) && (prl_get_rev(dev, PD_PACKET_SOP) > PD_REV20)) {
		/* PD 2.0 has no Not_Supported, and ignores the VDM instead */
		pe->submachine = PE_RESP_VDM_NOT_SUPPORTED;
	} else {
		/* Nothing to send */
	}
}

static enum smf_state_result pe_resp_vdm_run(void *obj)
{
	struct policy_engine *pe = (struct policy_engine *)obj;
	const struct device *dev = pe->dev;

	switch (pe->submachine) {
	case PE_RESP_VDM_SENDING:
		/*
		 * Back to Ready once the response is sent, discarded because a
		 * message arrived first, or not sent after retries. A VDM
		 * exchange may be interrupted, so none of these calls for a
		 * Soft Reset: the partner's VDMResponseTimer covers a response
		 * that never arrived.
		 */
		if (atomic_test_bit(pe->flags, PE_FLAGS_TX_COMPLETE) ||
		    atomic_test_bit(pe->flags, PE_FLAGS_MSG_DISCARDED) ||
		    atomic_test_bit(pe->flags, PE_FLAGS_MSG_XMIT_ERROR)) {
			atomic_clear_bit(pe->flags, PE_FLAGS_TX_COMPLETE);
			atomic_clear_bit(pe->flags, PE_FLAGS_MSG_DISCARDED);
			atomic_clear_bit(pe->flags, PE_FLAGS_MSG_XMIT_ERROR);
			pe_set_ready_state(dev);
		}
		break;
	case PE_RESP_VDM_NOT_SUPPORTED:
		pe_set_state(dev, PE_SEND_NOT_SUPPORTED);
		break;
	default:
		pe_set_ready_state(dev);
		break;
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
	[PE_RESP_VDM] = SMF_CREATE_STATE(
		pe_resp_vdm_entry,
		pe_resp_vdm_run,
		NULL,
		NULL,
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
