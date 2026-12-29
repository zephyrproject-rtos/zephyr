/*
 * Copyright (c) 2025 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/bluetooth/hci_types.h>

#include "hal/ccm.h"
#include "hal/ticker.h"

#include "util/util.h"
#include "util/memq.h"
#include "util/mayfly.h"
#include "util/dbuf.h"

#include "ticker/ticker.h"

#include "pdu_df.h"
#include "lll/pdu_vendor.h"
#include "pdu.h"

#include "lll.h"
#include "lll/lll_df_types.h"
#include "lll_conn.h"
#include "lll_conn_iso.h"
#include "lll_clock.h"
#include "lll/lll_vendor.h"

#include "ull_tx_queue.h"

#include "isoal.h"

#include "ull_iso_types.h"
#include "ull_cs_types.h"
#include "ull_cs_drbg.h"
#include "ull_conn_types.h"
#include "ull_conn_iso_types.h"

#include "ull_internal.h"
#include "ull_conn_internal.h"
#include "ull_iso_internal.h"
#include "ull_conn_iso_internal.h"
#include "ull_cs_internal.h"
#include "ull_cs_cap.h"

#include "ull_llcp.h"

#include "lll_cs.h"

#include "hal/radio.h"
#include "hal/radio_cs.h"

#include "hal/debug.h"

/* CS procedure execution context. One per connection that has an active CS
 * procedure. Uses a controller ticker to periodically schedule CS events and a
 * mayfly to dispatch the LLL radio event from the ULL_HIGH ticker timeout into
 * the LLL execution context. The LLL radio event walks the
 * event -> subevent -> step hierarchy, captures the per-step measurement
 * results and reports the CS subevent results towards the ULL and the Host.
 */
struct ull_cs_proc {
	uint16_t handle;
	uint8_t  config_id;
	uint8_t  access_address[4];
	/* CS DRBG instance and channel selection algorithm #3b state used to
	 * plan the steps of the CS subevents of this procedure.
	 */
	struct ull_cs_drbg drbg;
	uint16_t step_counter;
	uint8_t  min_main_mode_steps;
	uint8_t  max_main_mode_steps;
	uint8_t  chm_repetition;
	uint8_t  chm_repetition_count;
	uint8_t  filtered_count;
	uint8_t  mode_0_index;
	uint8_t  non_mode_0_index;
	uint8_t  filtered[LLL_CS_MAX_CHANNELS];
	uint8_t  mode_0_channels[LLL_CS_MAX_CHANNELS];
	uint8_t  non_mode_0_channels[LLL_CS_MAX_CHANNELS];
	uint16_t procedure_counter;
	uint16_t procedure_count_max;
	uint32_t procedure_interval_us;
	uint16_t event_interval;
	uint8_t  subevents_per_event;
	uint16_t subevent_interval;
	uint8_t  subevent_len[3];
	uint8_t  active;
	uint8_t  ticker_id;
	uint8_t  is_test;
	/* Procedure instance state, see CS_STATE_*. Ownership of the planned
	 * steps in the LLL context follows the state: the ULL_LOW planner in
	 * CS_STATE_PLAN and CS_STATE_DONE, the ACL event hook in
	 * CS_STATE_READY, and the ticker and LLL in CS_STATE_SCHEDULED and
	 * CS_STATE_STARTED.
	 */
	volatile uint8_t state;
	/* ACL connection event counter that anchors the procedure instance
	 * being planned or scheduled, procedure interval in ACL connection
	 * events and offset from the anchoring ACL anchor point.
	 */
	uint16_t instance_event_counter;
	uint16_t procedure_interval;
	uint32_t offset_us;
	/* ACL connection event counter anchoring the first CS event of the
	 * procedure, and whether the procedure continues in the next CS event.
	 */
	uint16_t proc_event_counter;
	uint8_t  proc_continue;
	/* Maximum CS procedure length, 0 when not limited, and the ACL
	 * connection interval.
	 */
	uint32_t max_procedure_len_us;
	uint32_t conn_interval_us;
	/* Latest ACL connection event counter seen by the ACL event hook. */
	volatile uint16_t acl_event_counter;
	/* Planner mayflies, one per caller execution context. */
	memq_link_t plan_link_lll;
	struct mayfly plan_mfy_lll;
	memq_link_t plan_link_ull;
	struct mayfly plan_mfy_ull;
	/* LLL radio event context and its prepare mayfly. Used to schedule the
	 * event -> subevent -> step radio stepping and the per-step measurement
	 * capture. The struct ull_hdr provides the prepare reference counting
	 * expected by the LLL prepare/done pipeline.
	 */
	struct ull_hdr ull;
	struct lll_cs lll;
	memq_link_t lll_prepare_link;
	struct mayfly lll_prepare_mfy;
	struct lll_prepare_param lll_prepare_param;
};

/* CS procedure instance states. */
#define CS_STATE_IDLE      0U /* No procedure. */
#define CS_STATE_PLAN      1U /* Steps of the instance to be planned. */
#define CS_STATE_READY     2U /* Steps planned, waiting for the anchor. */
#define CS_STATE_SCHEDULED 3U /* CS ticker started for the instance. */
#define CS_STATE_STARTED   4U /* LLL radio event prepared. */
#define CS_STATE_DONE      5U /* Instance done, advance to the next one. */

/* Time from the start of the CS radio event (radio timer start) to the
 * anchor of the first step, covering the radio and the step planning setup.
 */
#define CS_LEAD_US ULL_CS_LEAD_US

/* Additional reflector receive window widening covering the clock drift
 * over the offset from the ACL anchor point.
 */
#define CS_WINDOW_MARGIN_US 16U

/* Value used by the host to indicate that no sub mode is configured. */
#define ULL_CS_SUB_MODE_NONE 0xFFU

#define ULL_CS_MAX_PROCEDURES CONFIG_BT_MAX_CONN
static struct ull_cs_proc cs_procs[ULL_CS_MAX_PROCEDURES];

/* CS Test mode state. Uses a dedicated procedure slot with the test
 * connection handle (0x0FFF) and configuration derived from the CS_TEST
 * command parameters.
 */
static struct {
	uint8_t  active;
	uint8_t  main_mode;
	uint8_t  sub_mode;
	uint8_t  main_mode_steps;
	uint8_t  main_mode_repetition;
	uint8_t  mode_0_steps;
	uint8_t  rtt_type;
	uint8_t  role;
	uint8_t  num_ant_paths;
	/* Reflector has aligned its CS Test timing to the initiator. */
	uint8_t  timing_ref;
	struct ull_cs_proc proc;
} cs_test_state;

static void cs_ticker_cb(uint32_t ticks_at_expire, uint32_t ticks_drift,
			 uint32_t remainder, uint16_t lazy, uint8_t force,
			 void *param);
static void cs_ticker_op_start_cb(uint32_t status, void *param);
static void cs_ticker_op_stop_cb(uint32_t status, void *param);
static void cs_proc_lll_init(struct ull_cs_proc *proc);
static void cs_proc_chan_sel_init(struct ull_cs_proc *proc, const uint8_t *iv,
				  const uint8_t *in, const uint8_t *pv, uint8_t chm_repetition);
static void cs_subevent_plan(struct ull_cs_proc *proc);
static void cs_plan(void *param);

static struct ll_cs_local_capabilities local_capabilities = {
	.num_config_supported = CONFIG_BT_CTLR_CHANNEL_SOUNDING_MAX_CONFIG,
	.max_consecutive_procedures_supported = 0xFFFF,
	.num_antennas_supported = ULL_CS_NUM_ANTENNAS,
	.max_antenna_paths_supported = ULL_CS_MAX_ANTENNA_PATHS,
	.roles_supported = BT_HCI_OP_LE_CS_INITIATOR_ROLE_MASK |
			   BT_HCI_OP_LE_CS_REFLECTOR_ROLE_MASK,
	.modes_supported = ULL_CS_LL_MODE_TYPE_3_MASK,
	/* AA-only RTT with 150 ns precision, timed by a 1 us radio timer */
	.rtt_capability = 0U,
	.rtt_aa_only_n = 1,
	.rtt_sounding_n = 0,
	.rtt_random_payload_n = 0,
	.nadm_sounding_capability = 0,
	.nadm_random_capability = 0,
	.cs_sync_phys_supported = BIT(0)
#if defined(CONFIG_BT_CTLR_CS_SYNC_2M)
		| BIT(1)
#endif
		,
	/* The transmitter frequency actuation error is not characterized,
	 * hence No_FAE is not claimed.
	 */
	.subfeatures_supported = 0U
#if defined(CONFIG_BT_CTLR_CS_CHSEL_3C)
		| BT_HCI_LE_CS_SUBFEATURE_CHSEL_ALG_3C_MASK
#endif
		,
	.t_ip1_times_supported = ULL_CS_CAP_T_IP1_MANDATORY,
	.t_ip2_times_supported = ULL_CS_CAP_T_IP2_MANDATORY,
	.t_fcs_times_supported = ULL_CS_CAP_T_FCS_MANDATORY,
	.t_pm_times_supported = ULL_CS_CAP_T_PM_MANDATORY,
	.t_sw_time_supported = 10,
	.tx_snr_capability = 0,
};

static uint8_t channel_classification[10];

static void cs_proc_lll_init(struct ull_cs_proc *proc)
{
	/* Initialise the LLL prepare reference counting and the back pointer
	 * from the LLL context to the owning ULL header, as expected by the
	 * LLL prepare/done pipeline. The mayfly carries the per-event
	 * struct lll_prepare_param from the ULL ticker callback into the LLL
	 * execution context.
	 */
	ull_hdr_init(&proc->ull);
	proc->lll.hdr.parent = &proc->ull;

	proc->lll_prepare_mfy._req = 0U;
	proc->lll_prepare_mfy._ack = 0U;
	proc->lll_prepare_mfy._link = &proc->lll_prepare_link;
	proc->lll_prepare_mfy.param = NULL;
	proc->lll_prepare_mfy.fp = lll_cs_prepare;

	proc->plan_mfy_lll._req = 0U;
	proc->plan_mfy_lll._ack = 0U;
	proc->plan_mfy_lll._link = &proc->plan_link_lll;
	proc->plan_mfy_lll.param = proc;
	proc->plan_mfy_lll.fp = cs_plan;

	proc->plan_mfy_ull._req = 0U;
	proc->plan_mfy_ull._ack = 0U;
	proc->plan_mfy_ull._link = &proc->plan_link_ull;
	proc->plan_mfy_ull.param = proc;
	proc->plan_mfy_ull.fp = cs_plan;

	proc->state = CS_STATE_IDLE;
}

int ull_cs_init(void)
{
	memset(channel_classification, 0xFF, sizeof(channel_classification));

	for (uint8_t i = 0U; i < ULL_CS_MAX_PROCEDURES; i++) {
		cs_procs[i].active = 0U;
		cs_procs[i].ticker_id = TICKER_ID_CS_BASE + i;
		cs_proc_lll_init(&cs_procs[i]);
	}

	cs_test_state.active = 0U;
	cs_test_state.proc.ticker_id = TICKER_ID_CS_TEST;
	cs_proc_lll_init(&cs_test_state.proc);
	cs_test_state.proc.is_test = 1U;

	return 0;
}

int ull_cs_reset(void)
{
	memset(channel_classification, 0xFF, sizeof(channel_classification));

	for (uint8_t i = 0U; i < ULL_CS_MAX_PROCEDURES; i++) {
		cs_procs[i].state = CS_STATE_IDLE;
		if (cs_procs[i].active) {
			cs_procs[i].active = 0U;
			(void)ticker_stop(TICKER_INSTANCE_ID_CTLR,
					  TICKER_USER_ID_ULL_HIGH,
					  cs_procs[i].ticker_id,
					  cs_ticker_op_stop_cb, &cs_procs[i]);
		}
	}

	cs_test_state.proc.state = CS_STATE_IDLE;
	if (cs_test_state.active) {
		cs_test_state.active = 0U;
		(void)ticker_stop(TICKER_INSTANCE_ID_CTLR,
				  TICKER_USER_ID_ULL_HIGH,
				  cs_test_state.proc.ticker_id,
				  cs_ticker_op_stop_cb, &cs_test_state.proc);
	}

	return 0;
}

const struct ll_cs_local_capabilities *ull_cs_local_capabilities_get(void)
{
	return &local_capabilities;
}

uint8_t ll_cs_read_local_supported_capabilities(
	struct bt_hci_rp_le_read_local_supported_capabilities *rp)
{
	rp->status = BT_HCI_ERR_SUCCESS;
	rp->num_config_supported = local_capabilities.num_config_supported;
	rp->max_consecutive_procedures_supported =
		sys_cpu_to_le16(local_capabilities.max_consecutive_procedures_supported);
	rp->num_antennas_supported = local_capabilities.num_antennas_supported;
	rp->max_antenna_paths_supported = local_capabilities.max_antenna_paths_supported;
	rp->roles_supported = local_capabilities.roles_supported;
	rp->modes_supported = local_capabilities.modes_supported;
	rp->rtt_capability = local_capabilities.rtt_capability;
	rp->rtt_aa_only_n = local_capabilities.rtt_aa_only_n;
	rp->rtt_sounding_n = local_capabilities.rtt_sounding_n;
	rp->rtt_random_payload_n = local_capabilities.rtt_random_payload_n;
	rp->nadm_sounding_capability =
		sys_cpu_to_le16(local_capabilities.nadm_sounding_capability);
	rp->nadm_random_capability =
		sys_cpu_to_le16(local_capabilities.nadm_random_capability);
	rp->cs_sync_phys_supported = local_capabilities.cs_sync_phys_supported;
	rp->subfeatures_supported =
		sys_cpu_to_le16(local_capabilities.subfeatures_supported);
	rp->t_ip1_times_supported =
		sys_cpu_to_le16(local_capabilities.t_ip1_times_supported);
	rp->t_ip2_times_supported =
		sys_cpu_to_le16(local_capabilities.t_ip2_times_supported);
	rp->t_fcs_times_supported =
		sys_cpu_to_le16(local_capabilities.t_fcs_times_supported);
	rp->t_pm_times_supported =
		sys_cpu_to_le16(local_capabilities.t_pm_times_supported);
	rp->t_sw_time_supported = local_capabilities.t_sw_time_supported;
	rp->tx_snr_capability = local_capabilities.tx_snr_capability;

	return BT_HCI_ERR_SUCCESS;
}

uint8_t ll_cs_read_remote_supported_capabilities(uint16_t handle)
{
	struct ll_conn *conn;

	conn = ll_connected_get(handle);
	if (!conn) {
		return BT_HCI_ERR_UNKNOWN_CONN_ID;
	}

	return ull_cp_cs_read_remote_supported_capabilities(conn);
}

uint8_t ll_cs_write_cached_remote_supported_capabilities(
	const struct bt_hci_cp_le_write_cached_remote_supported_capabilities *cmd)
{
	uint16_t handle = sys_le16_to_cpu(cmd->handle);
	struct ll_conn_cs_data *cs_data;
	struct ll_conn *conn;

	conn = ll_connected_get(handle);
	if (!conn) {
		return BT_HCI_ERR_UNKNOWN_CONN_ID;
	}

	cs_data = &conn->llcp.cs;

	cs_data->remote_capabilities.num_config_supported = cmd->num_config_supported;
	cs_data->remote_capabilities.max_consecutive_procedures_supported =
		sys_le16_to_cpu(cmd->max_consecutive_procedures_supported);
	cs_data->remote_capabilities.num_antennas_supported = cmd->num_antennas_supported;
	cs_data->remote_capabilities.max_antenna_paths_supported =
		cmd->max_antenna_paths_supported;
	cs_data->remote_capabilities.roles_supported = cmd->roles_supported;
	cs_data->remote_capabilities.modes_supported = cmd->modes_supported;
	cs_data->remote_capabilities.rtt_capability = cmd->rtt_capability;
	cs_data->remote_capabilities.rtt_aa_only_n = cmd->rtt_aa_only_n;
	cs_data->remote_capabilities.rtt_sounding_n = cmd->rtt_sounding_n;
	cs_data->remote_capabilities.rtt_random_payload_n = cmd->rtt_random_payload_n;
	cs_data->remote_capabilities.nadm_sounding_capability =
		sys_le16_to_cpu(cmd->nadm_sounding_capability);
	cs_data->remote_capabilities.nadm_random_capability =
		sys_le16_to_cpu(cmd->nadm_random_capability);
	cs_data->remote_capabilities.cs_sync_phys_supported = cmd->cs_sync_phys_supported;
	cs_data->remote_capabilities.subfeatures_supported =
		sys_le16_to_cpu(cmd->subfeatures_supported);
	cs_data->remote_capabilities.t_ip1_times_supported =
		sys_le16_to_cpu(cmd->t_ip1_times_supported);
	cs_data->remote_capabilities.t_ip2_times_supported =
		sys_le16_to_cpu(cmd->t_ip2_times_supported);
	cs_data->remote_capabilities.t_fcs_times_supported =
		sys_le16_to_cpu(cmd->t_fcs_times_supported);
	cs_data->remote_capabilities.t_pm_times_supported =
		sys_le16_to_cpu(cmd->t_pm_times_supported);
	cs_data->remote_capabilities.t_sw_time_supported = cmd->t_sw_time_supported;
	cs_data->remote_capabilities.tx_snr_capability = cmd->tx_snr_capability;
	cs_data->remote_capabilities_available = 1;

	return BT_HCI_ERR_SUCCESS;
}

uint8_t ll_cs_security_enable(uint16_t handle)
{
	struct ll_conn *conn;

	conn = ll_connected_get(handle);
	if (!conn) {
		return BT_HCI_ERR_UNKNOWN_CONN_ID;
	}

	/* The CS security start procedure is initiated by the Central on an
	 * encrypted ACL connection.
	 */
	if ((conn->lll.role != BT_HCI_ROLE_CENTRAL) || !conn->lll.enc_tx) {
		return BT_HCI_ERR_CMD_DISALLOWED;
	}

	return ull_cp_cs_security_enable(conn);
}

uint8_t ll_cs_set_default_settings(
	const struct bt_hci_cp_le_cs_set_default_settings *cmd)
{
	uint16_t handle = sys_le16_to_cpu(cmd->handle);
	struct ll_conn_cs_data *cs_data;
	struct ll_conn *conn;

	conn = ll_connected_get(handle);
	if (!conn) {
		return BT_HCI_ERR_UNKNOWN_CONN_ID;
	}

	cs_data = &conn->llcp.cs;
	cs_data->role_enable = cmd->role_enable;
	cs_data->cs_sync_antenna_selection = cmd->cs_sync_antenna_selection;
	cs_data->max_tx_power = cmd->max_tx_power;

	return BT_HCI_ERR_SUCCESS;
}

uint8_t ll_cs_read_remote_fae_table(uint16_t handle)
{
	struct ll_conn *conn;

	conn = ll_connected_get(handle);
	if (!conn) {
		return BT_HCI_ERR_UNKNOWN_CONN_ID;
	}

	return ull_cp_cs_read_remote_fae_table(conn);
}

uint8_t ll_cs_write_cached_remote_fae_table(
	const struct bt_hci_cp_le_write_cached_remote_fae_table *cmd)
{
	uint16_t handle = sys_le16_to_cpu(cmd->handle);
	struct ll_conn_cs_data *cs_data;
	struct ll_conn *conn;

	conn = ll_connected_get(handle);
	if (!conn) {
		return BT_HCI_ERR_UNKNOWN_CONN_ID;
	}

	cs_data = &conn->llcp.cs;
	memcpy(cs_data->remote_fae_table, cmd->remote_fae_table,
	       sizeof(cs_data->remote_fae_table));
	cs_data->remote_fae_available = 1;

	return BT_HCI_ERR_SUCCESS;
}

/* Validate the step mode, RTT type and CS_SYNC PHY of a CS configuration or
 * of the CS Test.
 */
static uint8_t cs_mode_params_validate(uint8_t main_mode_type, uint8_t sub_mode_type,
				       uint8_t rtt_type, uint8_t cs_sync_phy)
{
	if (main_mode_type == 0U) {
		return BT_HCI_ERR_INVALID_PARAM;
	}

#if defined(CONFIG_BT_CTLR_CS_STEP_MODE3)
	if (main_mode_type > BT_HCI_OP_LE_CS_MAIN_MODE_3) {
#else
	if (main_mode_type > BT_HCI_OP_LE_CS_MAIN_MODE_2) {
#endif
		return BT_HCI_ERR_UNSUPP_FEATURE_PARAM_VAL;
	}

	if (sub_mode_type != BT_HCI_OP_LE_CS_SUB_MODE_UNUSED) {
		if ((sub_mode_type < BT_HCI_OP_LE_CS_SUB_MODE_1) ||
		    (sub_mode_type > BT_HCI_OP_LE_CS_SUB_MODE_3)) {
			return BT_HCI_ERR_INVALID_PARAM;
		}
#if !defined(CONFIG_BT_CTLR_CS_STEP_MODE3)
		if (sub_mode_type == BT_HCI_OP_LE_CS_SUB_MODE_3) {
			return BT_HCI_ERR_UNSUPP_FEATURE_PARAM_VAL;
		}
#endif
	}

	if (rtt_type != BT_HCI_OP_LE_CS_RTT_TYPE_AA_ONLY) {
		return BT_HCI_ERR_UNSUPP_FEATURE_PARAM_VAL;
	}

	if (cs_sync_phy != BT_HCI_OP_LE_CS_CS_SYNC_1M) {
#if defined(CONFIG_BT_CTLR_CS_SYNC_2M)
		if ((cs_sync_phy != BT_HCI_OP_LE_CS_CS_SYNC_2M) &&
		    (cs_sync_phy != BT_HCI_OP_LE_CS_CS_SYNC_2M_2BT)) {
			return BT_HCI_ERR_UNSUPP_FEATURE_PARAM_VAL;
		}
#else
		return BT_HCI_ERR_UNSUPP_FEATURE_PARAM_VAL;
#endif
	}

	return BT_HCI_ERR_SUCCESS;
}

static uint8_t ll_cs_create_config_validate(const struct bt_hci_cp_le_cs_create_config *cmd)
{
	uint8_t status;

	status = cs_mode_params_validate(cmd->main_mode_type, cmd->sub_mode_type,
					 cmd->rtt_type, cmd->cs_sync_phy);
	if (status != BT_HCI_ERR_SUCCESS) {
		return status;
	}

	if (cmd->channel_selection_type == ULL_CS_CHSEL_ALG_3C) {
#if !defined(CONFIG_BT_CTLR_CS_CHSEL_3C)
		return BT_HCI_ERR_UNSUPP_FEATURE_PARAM_VAL;
#endif
	} else if (cmd->channel_selection_type != ULL_CS_CHSEL_ALG_3B) {
		return BT_HCI_ERR_INVALID_PARAM;
	}

	return BT_HCI_ERR_SUCCESS;
}

uint8_t ll_cs_create_config(const struct bt_hci_cp_le_cs_create_config *cmd,
			    uint8_t *config_id_out)
{
	uint16_t handle = sys_le16_to_cpu(cmd->handle);
	uint8_t config_id = cmd->config_id;
	struct ll_conn_cs_data *cs_data;
	struct ll_conn *conn;
	bool was_used;
	uint8_t err;

	conn = ll_connected_get(handle);
	if (!conn) {
		return BT_HCI_ERR_UNKNOWN_CONN_ID;
	}

	cs_data = &conn->llcp.cs;

	if (config_id >= CONFIG_BT_CTLR_CHANNEL_SOUNDING_MAX_CONFIG) {
		return BT_HCI_ERR_INVALID_PARAM;
	}

	err = ll_cs_create_config_validate(cmd);
	if (err != BT_HCI_ERR_SUCCESS) {
		return err;
	}

	if (!cs_data->config[config_id].in_use &&
	    (cs_data->num_config >= CONFIG_BT_CTLR_CHANNEL_SOUNDING_MAX_CONFIG)) {
		return BT_HCI_ERR_MEM_CAPACITY_EXCEEDED;
	}

	was_used = cs_data->config[config_id].in_use;

	cs_data->config[config_id].create_context = cmd->create_context;
	cs_data->config[config_id].main_mode_type = cmd->main_mode_type;
	cs_data->config[config_id].sub_mode_type = cmd->sub_mode_type;
	cs_data->config[config_id].min_main_mode_steps = cmd->min_main_mode_steps;
	cs_data->config[config_id].max_main_mode_steps = cmd->max_main_mode_steps;
	cs_data->config[config_id].main_mode_repetition = cmd->main_mode_repetition;
	cs_data->config[config_id].mode_0_steps = cmd->mode_0_steps;
	cs_data->config[config_id].role = cmd->role;
	cs_data->config[config_id].rtt_type = cmd->rtt_type;
	cs_data->config[config_id].cs_sync_phy = cmd->cs_sync_phy;
	memcpy(cs_data->config[config_id].channel_map, cmd->channel_map,
	       sizeof(cs_data->config[config_id].channel_map));
	cs_data->config[config_id].channel_map_repetition = cmd->channel_map_repetition;
	cs_data->config[config_id].channel_selection_type = cmd->channel_selection_type;
	cs_data->config[config_id].ch3c_shape = cmd->ch3c_shape;
	cs_data->config[config_id].ch3c_jump = cmd->ch3c_jump;
	cs_data->config[config_id].in_use = 1U;

	if (!was_used) {
		cs_data->num_config++;
	}

	*config_id_out = config_id;

	return ull_cp_cs_create_config(conn, config_id,
				       BT_HCI_LE_CS_CONFIG_ACTION_CREATED);
}

uint8_t ll_cs_remove_config(uint16_t handle, uint8_t config_id)
{
	struct ll_conn_cs_data *cs_data;
	struct ll_conn *conn;
	uint8_t err;

	conn = ll_connected_get(handle);
	if (!conn) {
		return BT_HCI_ERR_UNKNOWN_CONN_ID;
	}

	cs_data = &conn->llcp.cs;

	if (config_id >= CONFIG_BT_CTLR_CHANNEL_SOUNDING_MAX_CONFIG) {
		return BT_HCI_ERR_INVALID_PARAM;
	}

	/* Per spec section 6.38: if an active CS procedure is using this
	 * config, terminate it before removing the config.
	 */
	if (cs_data->procedure_enable && cs_data->config_id == config_id) {
		err = ull_cp_cs_procedure_enable(conn, config_id, 0U);
		if (err) {
			return err;
		}
		cs_data->procedure_enable = 0U;
	}

	if (cs_data->config[config_id].in_use) {
		cs_data->config[config_id].in_use = 0U;
		memset(&cs_data->config[config_id], 0, sizeof(cs_data->config[config_id]));

		if (cs_data->num_config > 0U) {
			cs_data->num_config--;
		}
	}

	if (cs_data->config_id == config_id) {
		cs_data->procedure_params_set = 0U;
	}

	return ull_cp_cs_create_config(conn, config_id,
				       BT_HCI_LE_CS_CONFIG_ACTION_REMOVED);
}

uint8_t ll_cs_set_channel_classification(const uint8_t *channel_map)
{
	memcpy(channel_classification, channel_map, sizeof(channel_classification));
	return BT_HCI_ERR_SUCCESS;
}

static uint32_t cs_max_subevent_len_us(const struct ll_conn *conn)
{
	uint32_t interval_us = lll_conn_interval_us(&conn->lll);
	uint32_t offset_min_us = MAX(ULL_CS_LEAD_US + EVENT_OVERHEAD_START_US,
				     ULL_CS_OFFSET_MIN_US);

	if (interval_us <= offset_min_us + EVENT_OVERHEAD_END_US) {
		return ULL_CS_MIN_SUBEVENT_LEN_US;
	}

	return interval_us - offset_min_us - EVENT_OVERHEAD_END_US;
}

uint8_t ll_cs_set_procedure_parameters(
	const struct bt_hci_cp_le_set_procedure_parameters *cmd)
{
	uint16_t handle = sys_le16_to_cpu(cmd->handle);
	struct ll_conn_cs_data *cs_data;
	uint32_t min_subevent_len;
	uint32_t max_subevent_len;
	struct ll_conn *conn;
	uint32_t max_fit_us;

	conn = ll_connected_get(handle);
	if (!conn) {
		return BT_HCI_ERR_UNKNOWN_CONN_ID;
	}

	min_subevent_len = sys_get_le24(cmd->min_subevent_len);
	max_subevent_len = sys_get_le24(cmd->max_subevent_len);

	if ((min_subevent_len < ULL_CS_MIN_SUBEVENT_LEN_US) ||
	    (max_subevent_len < ULL_CS_MIN_SUBEVENT_LEN_US) ||
	    (min_subevent_len > max_subevent_len)) {
		return BT_HCI_ERR_INVALID_PARAM;
	}

	max_fit_us = cs_max_subevent_len_us(conn);
	if (max_subevent_len > max_fit_us) {
		max_subevent_len = max_fit_us;
	}
	if (min_subevent_len > max_subevent_len) {
		min_subevent_len = max_subevent_len;
	}
	if (min_subevent_len < ULL_CS_MIN_SUBEVENT_LEN_US) {
		return BT_HCI_ERR_INVALID_PARAM;
	}

	if (cmd->config_id >= CONFIG_BT_CTLR_CHANNEL_SOUNDING_MAX_CONFIG) {
		return BT_HCI_ERR_INVALID_PARAM;
	}

	cs_data = &conn->llcp.cs;

	if (!cs_data->config[cmd->config_id].in_use) {
		return BT_HCI_ERR_INVALID_PARAM;
	}

	/* Only Antenna Configuration Index 0 (1:1) uses a single local
	 * antenna and a single antenna path.
	 */
	if (cmd->tone_antenna_config_selection != 0U) {
		return BT_HCI_ERR_UNSUPP_FEATURE_PARAM_VAL;
	}

	cs_data->config_id = cmd->config_id;
	cs_data->max_procedure_len = sys_le16_to_cpu(cmd->max_procedure_len);
	cs_data->min_procedure_interval = sys_le16_to_cpu(cmd->min_procedure_interval);
	cs_data->max_procedure_interval = sys_le16_to_cpu(cmd->max_procedure_interval);
	cs_data->max_procedure_count = sys_le16_to_cpu(cmd->max_procedure_count);
	sys_put_le24(min_subevent_len, cs_data->min_subevent_len);
	sys_put_le24(max_subevent_len, cs_data->max_subevent_len);
	cs_data->tone_antenna_config_selection = cmd->tone_antenna_config_selection;
	cs_data->phy = cmd->phy;
	cs_data->tx_power_delta = cmd->tx_power_delta;
	cs_data->preferred_peer_antenna = cmd->preferred_peer_antenna;
	cs_data->snr_control_initiator = cmd->snr_control_initiator;
	cs_data->snr_control_reflector = cmd->snr_control_reflector;
	cs_data->procedure_params_set = 1U;

	return BT_HCI_ERR_SUCCESS;
}

uint8_t ll_cs_procedure_enable(uint16_t handle, uint8_t config_id,
			       uint8_t enable)
{
	struct ll_conn_cs_data *cs_data;
	struct ll_conn *conn;

	conn = ll_connected_get(handle);
	if (!conn) {
		return BT_HCI_ERR_UNKNOWN_CONN_ID;
	}

	cs_data = &conn->llcp.cs;

	if (config_id >= CONFIG_BT_CTLR_CHANNEL_SOUNDING_MAX_CONFIG) {
		return BT_HCI_ERR_INVALID_PARAM;
	}

	if (enable != 0U) {
		if (!conn->lll.enc_tx || !cs_data->security_enabled) {
			return BT_HCI_ERR_CMD_DISALLOWED;
		}

		if (!cs_data->config[config_id].in_use) {
			return BT_HCI_ERR_INVALID_PARAM;
		}

		if (!cs_data->remote_capabilities_available) {
			return BT_HCI_ERR_CMD_DISALLOWED;
		}

		if (!cs_data->procedure_params_set ||
		    cs_data->config_id != config_id) {
			return BT_HCI_ERR_CMD_DISALLOWED;
		}
	}

	cs_data->config_id = config_id;
	cs_data->procedure_enable = enable;

	return ull_cp_cs_procedure_enable(conn, config_id, enable);
}

#if defined(CONFIG_BT_CTLR_CS_TEST)
/* CS Test defaults for parameters not provided by the Host. */
#define CS_TEST_MAIN_MODE_STEPS     10U
#define CS_TEST_INTERVAL_US         100000U
#define CS_TEST_SUBEVENT_LEN_MIN_US 1250U
#define CS_TEST_SUBEVENT_LEN_MAX_US 3999999U

/* Length of the Override_Parameters_Data fields of the channel map form of
 * override configuration bit 0: Channel_Map, Channel_Selection_Type,
 * Ch3c_Shape and Ch3c_Jump.
 */
#define CS_TEST_OVERRIDE_0_CHM_LEN 13U

static uint8_t cs_test_validate(const struct bt_hci_op_le_cs_test *cmd)
{
	uint8_t status;

	status = cs_mode_params_validate(cmd->main_mode_type, cmd->sub_mode_type,
					 cmd->rtt_type, cmd->cs_sync_phy);
	if (status != BT_HCI_ERR_SUCCESS) {
		return status;
	}

	if ((cmd->role != BT_HCI_OP_LE_CS_INITIATOR_ROLE) &&
	    (cmd->role != BT_HCI_OP_LE_CS_REFLECTOR_ROLE)) {
		return BT_HCI_ERR_INVALID_PARAM;
	}

	if ((sys_get_le24(cmd->subevent_len) < CS_TEST_SUBEVENT_LEN_MIN_US) ||
	    (sys_get_le24(cmd->subevent_len) > CS_TEST_SUBEVENT_LEN_MAX_US) ||
	    (cmd->channel_map_repetition == 0U)) {
		return BT_HCI_ERR_INVALID_PARAM;
	}

	if ((cmd->t_sw_time != 0U) && (cmd->t_sw_time != 1U) && (cmd->t_sw_time != 2U) &&
	    (cmd->t_sw_time != 4U) && (cmd->t_sw_time != 10U)) {
		return BT_HCI_ERR_INVALID_PARAM;
	}

	/* Only the mandatory step timings, a single antenna path, and no
	 * transmitter SNR control are supported.
	 */
	if ((cmd->t_ip1_time != LLL_CS_T_IP1_US) || (cmd->t_ip2_time != LLL_CS_T_IP2_US) ||
	    (cmd->t_fcs_time != LLL_CS_T_FCS_US) || (cmd->t_pm_time != LLL_CS_T_PM_US) ||
	    (cmd->tone_antenna_config_selection != 0U) ||
	    (cmd->snr_control_initiator != BT_HCI_OP_LE_CS_SNR_NOT_USED) ||
	    (cmd->snr_control_reflector != BT_HCI_OP_LE_CS_SNR_NOT_USED)) {
		return BT_HCI_ERR_UNSUPP_FEATURE_PARAM_VAL;
	}

	return BT_HCI_ERR_SUCCESS;
}

/* Parse the Override_Parameters_Data. Only the channel map form of override
 * configuration bit 0 with channel selection algorithm #3b, and the main mode
 * steps of bit 2, are supported.
 */
static uint8_t cs_test_override_parse(const struct bt_hci_op_le_cs_test *cmd,
				      uint8_t channel_map[10], uint8_t *main_mode_steps)
{
	const uint8_t *data = cmd->override_parameters_data;
	uint8_t len = cmd->override_parameters_length;
	uint16_t override_config;

	override_config = sys_le16_to_cpu(cmd->override_config);
	if (((override_config & ~BT_HCI_OP_LE_CS_TEST_OVERRIDE_CONFIG_2_MASK) != 0U)) {
		return BT_HCI_ERR_UNSUPP_FEATURE_PARAM_VAL;
	}

	if (len < CS_TEST_OVERRIDE_0_CHM_LEN) {
		return BT_HCI_ERR_INVALID_PARAM;
	}

	if (data[10] != BT_HCI_OP_LE_CS_TEST_CHSEL_TYPE_3B) {
		return BT_HCI_ERR_UNSUPP_FEATURE_PARAM_VAL;
	}

	memcpy(channel_map, data, 10U);
	data += CS_TEST_OVERRIDE_0_CHM_LEN;
	len -= CS_TEST_OVERRIDE_0_CHM_LEN;

	*main_mode_steps = CS_TEST_MAIN_MODE_STEPS;
	if ((override_config & BT_HCI_OP_LE_CS_TEST_OVERRIDE_CONFIG_2_MASK) != 0U) {
		if ((len < 1U) || (data[0] == 0U)) {
			return BT_HCI_ERR_INVALID_PARAM;
		}

		*main_mode_steps = data[0];
	}

	return BT_HCI_ERR_SUCCESS;
}

uint8_t ll_cs_test(const struct bt_hci_op_le_cs_test *cmd)
{
	static const uint8_t zero[ULL_CS_DRBG_IV_SIZE];
	struct ull_cs_proc *proc = &cs_test_state.proc;
	struct lll_cs *lll = &proc->lll;
	uint8_t channel_map[10];
	uint8_t main_mode_steps;
	uint32_t ticks_interval;
	uint32_t interval_us;
	uint8_t status;
	uint32_t ret;

	if (cs_test_state.active) {
		return BT_HCI_ERR_CMD_DISALLOWED;
	}

	status = cs_test_validate(cmd);
	if (status != BT_HCI_ERR_SUCCESS) {
		return status;
	}

	status = cs_test_override_parse(cmd, channel_map, &main_mode_steps);
	if (status != BT_HCI_ERR_SUCCESS) {
		return status;
	}

	if (ull_cs_filtered_channels_get(channel_map, proc->filtered,
					 sizeof(proc->filtered)) == 0U) {
		return BT_HCI_ERR_INVALID_PARAM;
	}

	/* Each CS Test subevent is a CS procedure, repeated every subevent
	 * interval, or every CS_TEST_INTERVAL_US when a single subevent is
	 * requested.
	 */
	interval_us = (uint32_t)sys_le16_to_cpu(cmd->subevent_interval) * 625U;
	if (interval_us == 0U) {
		interval_us = CS_TEST_INTERVAL_US;
	}
	if (interval_us < (sys_get_le24(cmd->subevent_len) + (CS_LEAD_US << 1))) {
		return BT_HCI_ERR_UNSUPP_FEATURE_PARAM_VAL;
	}

	cs_test_state.main_mode = cmd->main_mode_type;
	cs_test_state.sub_mode = cmd->sub_mode_type;
	cs_test_state.main_mode_steps = main_mode_steps;
	cs_test_state.main_mode_repetition = cmd->main_mode_repetition;
	cs_test_state.mode_0_steps = cmd->mode_0_steps;
	cs_test_state.rtt_type = cmd->rtt_type;
	cs_test_state.role = cmd->role;
	cs_test_state.num_ant_paths = 1U;
	cs_test_state.timing_ref = 0U;

	proc->handle = BT_HCI_LE_CS_TEST_CONN_HANDLE;
	proc->config_id = 0U;
	*((uint32_t *)proc->access_address) = 0x8E89BED6UL;
	proc->procedure_counter = 0U;
	proc->procedure_count_max = 0U; /* Unlimited */
	proc->procedure_interval_us = interval_us;
	proc->subevents_per_event = 1U;
	proc->proc_continue = 0U;
	proc->active = 1U;
	cs_test_state.active = 1U;

	/* Populate the LLL radio event context for CS Test mode so the LLL can
	 * step through the test subevent and steps.
	 */
	lll->handle = BT_HCI_LE_CS_TEST_CONN_HANDLE;
	lll->config_id = 0U;
	memcpy(lll->access_address, proc->access_address, sizeof(lll->access_address));
	lll->role = (cs_test_state.role == BT_HCI_OP_LE_CS_INITIATOR_ROLE) ?
			    LLL_CS_ROLE_INITIATOR : LLL_CS_ROLE_REFLECTOR;
#if defined(CONFIG_BT_CTLR_CS_SYNC_2M)
	lll->phy = (cmd->cs_sync_phy == BT_HCI_OP_LE_CS_CS_SYNC_1M) ? PHY_1M : PHY_2M;
#else
	lll->phy = PHY_1M;
#endif
	lll->main_mode = cs_test_state.main_mode;
	lll->sub_mode = cs_test_state.sub_mode;
	lll->main_mode_steps = cs_test_state.main_mode_steps;
	lll->main_mode_repetition = cs_test_state.main_mode_repetition;
	lll->mode_0_steps = cs_test_state.mode_0_steps;
	lll->rtt_type = cs_test_state.rtt_type;
	memcpy(lll->channel_map, channel_map, sizeof(lll->channel_map));
	lll->n_ap = 1U;
	lll->t_sw_us = cmd->t_sw_time;
	lll->fae_table = NULL;
	lll->subevents_per_event = 1U;
	lll->subevent_interval_us = 0U;
	lll->subevent_len_us = sys_get_le24(cmd->subevent_len);
	lll->procedure_counter = 0U;
	lll->procedure_count_max = 0U;

	/* CS Test mode has no timing reference between the two devices. The
	 * reflector listens for the first initiator CS_SYNC in a receive
	 * window covering the CS Test interval, excluding its own subevent,
	 * and aligns its timing to it, see cs_test_timing_update().
	 */
	lll->remainder = 0U;
	if (lll->role == LLL_CS_ROLE_REFLECTOR) {
		lll->window_us = MAX((interval_us - lll->subevent_len_us -
				      (CS_LEAD_US << 2)) >> 1, CS_LEAD_US >> 1);
		lll->start_offset_us = CS_LEAD_US + lll->window_us;
		lll->sync_search = 1U;
	} else {
		lll->window_us = 0U;
		lll->start_offset_us = CS_LEAD_US;
		lll->sync_search = 0U;
	}
	lll->acl_periph = 0U;
	lll->acl_phy = PHY_1M;
	lll->acl_ww_us = 0U;
	lll->acl_lll = NULL;

	/* CS Test mode uses all-zero CS security vectors to instantiate the CS
	 * DRBG, and the DRBG_Nonce as octets 14 and 15 of its nonce.
	 */
	proc->min_main_mode_steps = lll->main_mode_steps;
	proc->max_main_mode_steps = lll->main_mode_steps;
	cs_proc_chan_sel_init(proc, zero, zero, zero, cmd->channel_map_repetition);
	sys_put_le16(sys_le16_to_cpu(cmd->drbg_nonce), &proc->drbg.v[14]);

	proc->state = CS_STATE_PLAN;
	cs_plan(proc);

	/* ll_cs_test() runs in the thread (HCI) execution context */
	ticks_interval = HAL_TICKER_US_TO_TICKS(interval_us);
	ret = ticker_start(TICKER_INSTANCE_ID_CTLR, TICKER_USER_ID_THREAD, proc->ticker_id,
			   ticker_ticks_now_get(), ticks_interval, ticks_interval,
			   HAL_TICKER_REMAINDER(interval_us), TICKER_NULL_LAZY, TICKER_NULL_SLOT,
			   cs_ticker_cb, proc, cs_ticker_op_start_cb, proc);
	LL_ASSERT((ret == TICKER_STATUS_SUCCESS) || (ret == TICKER_STATUS_BUSY));

	return BT_HCI_ERR_SUCCESS;
}

uint8_t ll_cs_test_end(void)
{
	uint8_t status;

	if (!cs_test_state.active) {
		return BT_HCI_ERR_CMD_DISALLOWED;
	}

	cs_test_state.active = 0U;
	cs_test_state.proc.active = 0U;
	cs_test_state.proc.state = CS_STATE_IDLE;
	(void)ticker_stop(TICKER_INSTANCE_ID_CTLR, TICKER_USER_ID_THREAD,
			  cs_test_state.proc.ticker_id, cs_ticker_op_stop_cb,
			  &cs_test_state.proc);

	status = BT_HCI_ERR_SUCCESS;
	ull_cs_host_ntf(NODE_RX_TYPE_CS_TEST_END_COMPLETE, status,
			BT_HCI_LE_CS_TEST_CONN_HANDLE);

	return status;
}
#else /* !CONFIG_BT_CTLR_CS_TEST */
uint8_t ll_cs_test(const struct bt_hci_op_le_cs_test *cmd)
{
	ARG_UNUSED(cmd);

	return BT_HCI_ERR_CMD_DISALLOWED;
}

uint8_t ll_cs_test_end(void)
{
	return BT_HCI_ERR_CMD_DISALLOWED;
}
#endif /* !CONFIG_BT_CTLR_CS_TEST */

/* Total number of Channel Sounding RF channel indices (2402..2480 MHz). */
#define ULL_CS_CHAN_COUNT 79U


/* Returns true if the given Channel Sounding channel index (0..78) is allowed
 * to be used for a CS step. The indices 0, 1, 23, 24, 25, 77 and 78 are not
 * allowed (they overlap the LE primary advertising channels and the band
 * guards). Refer to the Bluetooth Core specification, Vol 6, Part A, Section 5.
 */
bool ull_cs_chan_is_usable(uint8_t index)
{
	if ((index == 0U) || (index == 1U) || (index == 23U) ||
	    (index == 24U) || (index == 25U) || (index == 77U) ||
	    (index == 78U)) {
		return false;
	}

	return index < ULL_CS_CHAN_COUNT;
}

uint8_t ull_cs_filtered_channels_get(const uint8_t channel_map[10],
				     uint8_t *channels, uint8_t max)
{
	uint8_t count = 0U;

	for (uint8_t index = 0U; index < ULL_CS_CHAN_COUNT; index++) {
		if (count >= max) {
			break;
		}

		/* Skip channels not allowed for Channel Sounding. */
		if (!ull_cs_chan_is_usable(index)) {
			continue;
		}

		/* Skip channels not enabled in the agreed channel map. */
		if ((channel_map[index >> 3] & BIT(index & 0x07)) == 0U) {
			continue;
		}

		channels[count] = index;
		count++;
	}

	return count;
}

/* Return the next channel of the mode-0 channel selection algorithm #3b
 * list, shuffling the filtered channel list with cr1 whenever the list has
 * been exhausted.
 */
static uint8_t cs_chan_mode_0_next(struct ull_cs_proc *proc)
{
	if (proc->mode_0_index >= proc->filtered_count) {
		proc->mode_0_index = 0U;

		ull_cs_drbg_cr1(&proc->drbg, proc->step_counter, ULL_CS_DRBG_TID_HOP_CHAN_MODE_0,
				proc->filtered, proc->mode_0_channels, proc->filtered_count);
	}

	return proc->mode_0_channels[proc->mode_0_index++];
}

/* Get the next channel of the non-mode-0 channel selection algorithm #3b
 * list. The filtered channel list is shuffled with cr1, at the CS step that
 * first needs a channel from it, channel map repetition times in a CS
 * procedure. Returns false when the list has been used the required number of
 * times, which ends the CS procedure.
 */
static bool cs_chan_non_mode_0_next(struct ull_cs_proc *proc, uint8_t *chan)
{
	if (proc->non_mode_0_index >= proc->filtered_count) {
		if (proc->chm_repetition_count == 0U) {
			return false;
		}

		proc->chm_repetition_count--;
		proc->non_mode_0_index = 0U;

		ull_cs_drbg_cr1(&proc->drbg, proc->step_counter,
				ULL_CS_DRBG_TID_HOP_CHAN_NON_MODE_0, proc->filtered,
				proc->non_mode_0_channels, proc->filtered_count);
	}

	*chan = proc->non_mode_0_channels[proc->non_mode_0_index++];

	return true;
}

/* Add a step to the planned subevent. Returns false, without consuming CS
 * DRBG output, if the step does not fit in the subevent or, for a non-mode-0
 * step, the channel map has been used the required number of times.
 */
static bool cs_step_add(struct ull_cs_proc *proc, uint8_t mode)
{
	struct lll_cs *lll = &proc->lll;
	struct lll_cs_step *step;
	uint32_t initiator_aa;
	uint32_t reflector_aa;
	uint32_t duration_us;
	uint8_t chan;

	if (lll->step_count >= LLL_CS_MAX_STEPS) {
		return false;
	}

	/* Every step, including the first of the subevent, starts with T_FCS */
	duration_us = lll->duration_us + LLL_CS_T_FCS_US +
		      lll_cs_step_len_us(mode, lll->n_ap, lll->t_sw_us, lll->phy);

	if ((lll->subevent_len_us != 0U) && (duration_us > lll->subevent_len_us)) {
		return false;
	}

	if (mode == LLL_CS_MODE_0) {
		chan = cs_chan_mode_0_next(proc);
	} else if ((mode == LLL_CS_MODE_1) && (mode == lll->sub_mode) &&
		   (proc->non_mode_0_index != 0U) &&
		   (proc->non_mode_0_index <= proc->filtered_count)) {
		/* A mode-1 sub mode step reuses the channel of the preceding
		 * main mode step, it does not consume a non-mode-0 channel.
		 */
		chan = proc->non_mode_0_channels[proc->non_mode_0_index - 1U];
	} else if (!cs_chan_non_mode_0_next(proc, &chan)) {
		return false;
	}

	step = &lll->steps[lll->step_count];

	ull_cs_drbg_aa_get(&proc->drbg, proc->step_counter, &initiator_aa, &reflector_aa);
	sys_put_le32(initiator_aa, step->access_address);
	sys_put_le32(reflector_aa, step->access_address_r);

	step->mode = mode;
	step->channel_index = chan;
	if (mode == LLL_CS_MODE_2) {
		step->tone_ext = ull_cs_drbg_tone_ext_get(&proc->drbg, proc->step_counter);
	} else {
		step->tone_ext = 0U;
	}

	lll->duration_us = duration_us;
	lll->step_count++;
	proc->step_counter++;

	return true;
}

/* Whether the CS procedure ends with the planned subevent: the non-mode-0
 * channel map has been used channel map repetition times, or the next CS
 * event would exceed the maximum procedure length.
 */
static bool cs_proc_last_get(const struct ull_cs_proc *proc)
{
	uint32_t next_end_us;
	uint16_t events;

	if (proc->is_test || (proc->filtered_count == 0U)) {
		return true;
	}

	if ((proc->non_mode_0_index >= proc->filtered_count) &&
	    (proc->chm_repetition_count == 0U)) {
		return true;
	}

	if (proc->max_procedure_len_us == 0U) {
		return false;
	}

	events = (uint16_t)(proc->instance_event_counter - proc->proc_event_counter) +
		 proc->event_interval;
	next_end_us = ((uint32_t)events * proc->conn_interval_us) + proc->lll.subevent_len_us;

	return next_end_us > proc->max_procedure_len_us;
}

/* Add the steps of a CS subevent until the subevent is full or the non-mode-0
 * channel map has been used channel map repetition times. Each subevent starts
 * with the mode-0 steps followed by a random number (CS DRBG) of main mode
 * steps, each such run followed by one sub mode step when a sub mode is
 * configured.
 */
static void cs_subevent_steps_add(struct ull_cs_proc *proc)
{
	struct lll_cs *lll = &proc->lll;

	for (uint8_t i = 0U; i < lll->mode_0_steps; i++) {
		if (!cs_step_add(proc, LLL_CS_MODE_0)) {
			return;
		}
	}

	while (true) {
		uint8_t main_steps;
		uint8_t repetition;
		uint8_t rep;

		main_steps = ull_cs_drbg_main_mode_steps_get(&proc->drbg, proc->step_counter,
							     proc->min_main_mode_steps,
							     proc->max_main_mode_steps);
		main_steps = MAX(main_steps, 1U);
		repetition = MAX(lll->main_mode_repetition + 1U, 1U);

		for (rep = 0U; rep < repetition; rep++) {
			for (uint8_t i = 0U; i < main_steps; i++) {
				if (!cs_step_add(proc, lll->main_mode)) {
					return;
				}
			}
		}

		if (lll->sub_mode == ULL_CS_SUB_MODE_NONE) {
			continue;
		}

		if (!cs_step_add(proc, lll->sub_mode)) {
			return;
		}
	}
}

/* Plan the steps of a CS subevent into the LLL context. Each CS event has a
 * single CS subevent, and a CS procedure continues in CS events event interval
 * ACL connection events apart. The procedure ends when the non-mode-0 channel
 * map has been used channel map repetition times, when the maximum procedure
 * length is reached, or when a subevent cannot fit a non-mode-0 step. Channels
 * are selected using channel selection algorithm #3b and the CS_SYNC access
 * addresses are generated by the CS DRBG.
 */
static void cs_subevent_plan(struct ull_cs_proc *proc)
{
	struct lll_cs *lll = &proc->lll;
	uint8_t chm_repetition_count;
	uint8_t non_mode_0_index;

	lll->step_count = 0U;
	lll->duration_us = 0U;
	lll->procedure_counter = proc->procedure_counter;
	lll->start_acl_conn_event = proc->instance_event_counter;

	LLL_CS_TRACE(lll, "plan step_counter %u cont %u V_DRBG %08x..%08x", proc->step_counter,
		     proc->proc_continue, sys_get_be32(&proc->drbg.v[12]),
		     sys_get_be32(&proc->drbg.v[0]));

	if (proc->filtered_count == 0U) {
		lll->proc_last = 1U;

		return;
	}

	if (proc->proc_continue == 0U) {
		/* The non-mode-0 channel list is shuffled at the first main
		 * mode step of the procedure.
		 */
		proc->non_mode_0_index = proc->filtered_count;
		proc->chm_repetition_count = proc->chm_repetition;
		proc->proc_event_counter = proc->instance_event_counter;
	}

	non_mode_0_index = proc->non_mode_0_index;
	chm_repetition_count = proc->chm_repetition_count;

	cs_subevent_steps_add(proc);

	if (cs_proc_last_get(proc) ||
	    ((proc->non_mode_0_index == non_mode_0_index) &&
	     (proc->chm_repetition_count == chm_repetition_count))) {
		lll->proc_last = 1U;
	} else {
		lll->proc_last = 0U;
	}
}

/* Prepare the CS DRBG and channel selection state of a CS procedure. */
static void cs_proc_chan_sel_init(struct ull_cs_proc *proc, const uint8_t *iv,
				  const uint8_t *in, const uint8_t *pv, uint8_t chm_repetition)
{
	ull_cs_drbg_init(&proc->drbg, iv, in, pv);

	proc->step_counter = 0U;
	proc->chm_repetition = MAX(chm_repetition, 1U);
	proc->chm_repetition_count = 0U;
	proc->filtered_count = ull_cs_filtered_channels_get(proc->lll.channel_map,
							    proc->filtered,
							    sizeof(proc->filtered));
	/* Force a shuffle of both lists on first use */
	proc->mode_0_index = proc->filtered_count;
	proc->non_mode_0_index = proc->filtered_count;
}

/*
 * CS Subevent Result Reporting
 *
 * The Channel Sounding subevent results are generated by the LLL radio event
 * (see lll_cs.c) which captures the per-step RTT timestamps and IQ/phase (PCT)
 * samples from the radio Channel Sounding hardware. Once a subevent completes
 * the LLL calls ull_cs_subevent_report() which serializes the captured per-step
 * results into a NODE_RX_TYPE_CS_SUBEVENT_RESULT notification and enqueues it
 * towards the ULL. The HCI layer then encodes the LE CS Subevent Result meta
 * event towards the Host so that the sample/application can process it.
 *
 * The serialization helpers below are pure (no allocation) and operate on the
 * planned steps together with the per-step results captured by the LLL.
 */

/* Serialize the step data of a step for the local role into the output
 * buffer. Returns the number of bytes written.
 */
static uint8_t cs_step_data_encode(uint8_t *buf, const struct lll_cs *lll,
				   const struct lll_cs_step *step,
				   const struct lll_cs_step_result *res)
{
	bool initiator = (lll->role == LLL_CS_ROLE_INITIATOR);

	switch (step->mode) {
	case LLL_CS_MODE_0: {
		struct bt_hci_le_cs_step_data_mode_0_initiator *d =
			(struct bt_hci_le_cs_step_data_mode_0_initiator *)buf;

		d->packet_quality_aa_check = res->aa_quality;
		d->packet_quality_bit_errors = 0U;
		d->packet_rssi = (uint8_t)res->rssi;
		d->packet_antenna = 1U;
		if (!initiator) {
			return (uint8_t)sizeof(struct bt_hci_le_cs_step_data_mode_0_reflector);
		}

		d->measured_freq_offset = sys_cpu_to_le16((uint16_t)res->freq_offset);

		return (uint8_t)sizeof(*d);
	}

	case LLL_CS_MODE_1: {
		struct bt_hci_le_cs_step_data_mode_1 *d =
			(struct bt_hci_le_cs_step_data_mode_1 *)buf;

		d->packet_quality_aa_check = res->aa_quality;
		d->packet_quality_bit_errors = 0U;
		d->packet_nadm = 0xFFU; /* Not available */
		d->packet_rssi = (uint8_t)res->rssi;
		/* ToA-ToD on the initiator, ToD-ToA on the reflector; both
		 * share the same field position in the step data.
		 */
		d->toa_tod_initiator = sys_cpu_to_le16((uint16_t)res->time_diff);
		d->packet_antenna = 1U;

		return (uint8_t)sizeof(*d);
	}

	case LLL_CS_MODE_2: {
		struct bt_hci_le_cs_step_data_mode_2 *d =
			(struct bt_hci_le_cs_step_data_mode_2 *)buf;
		uint8_t len = (uint8_t)sizeof(*d);

		d->antenna_permutation_index = 0U;

		/* One tone per antenna path followed by the tone extension
		 * slot, in which no tone is transmitted.
		 */
		for (uint8_t ap = 0U; ap <= lll->n_ap; ap++) {
			struct bt_hci_le_cs_step_data_tone_info *ti =
				(struct bt_hci_le_cs_step_data_tone_info *)&buf[len];
			int16_t i = (ap == 0U) ? res->iq.i : 0;
			int16_t q = (ap == 0U) ? res->iq.q : 0;

			ti->phase_correction_term[0] = (uint8_t)(i & 0xFF);
			ti->phase_correction_term[1] = (uint8_t)(((i >> 8) & 0x0F) |
								 ((q & 0x0F) << 4));
			ti->phase_correction_term[2] = (uint8_t)((q >> 4) & 0xFF);
			if (ap < lll->n_ap) {
				ti->quality_indicator = (ap == 0U) ? res->tone_quality :
						       RADIO_CS_TONE_QUALITY_UNAVAILABLE;
				ti->extension_indicator = 0U;
			} else {
				ti->quality_indicator = RADIO_CS_TONE_QUALITY_UNAVAILABLE;
				ti->extension_indicator = 1U;
			}
			len += (uint8_t)sizeof(*ti);
		}

		return len;
	}

	default:
		return 0U;
	}
}

/* Serialize the results of up to NODE_RX_CS_MAX_STEPS steps, starting at
 * step index first, into the node_rx_csound. Returns the number of steps
 * serialized.
 */
static uint8_t cs_subevent_result_build(struct node_rx_csound *cs, const struct lll_cs *lll,
					uint8_t first, uint8_t count)
{
	uint8_t reported = 0U;
	uint16_t offset = 0U;

	for (uint8_t i = first; (i < count) && (reported < NODE_RX_CS_MAX_STEPS); i++) {
		uint8_t buf[3U + sizeof(struct bt_hci_le_cs_step_data_mode_2) +
			    ((LLL_CS_N_AP_MAX + 1U) *
			     sizeof(struct bt_hci_le_cs_step_data_tone_info))];
		uint8_t data_len;

		data_len = cs_step_data_encode(&buf[3], lll, &lll->steps[i], &lll->results[i]);
		if ((offset + 3U + data_len) > NODE_RX_CS_STEP_DATA_MAX) {
			break;
		}

		buf[0] = lll->steps[i].mode;
		buf[1] = lll->steps[i].channel_index;
		buf[2] = data_len;
		memcpy(&cs->step_data[offset], buf, 3U + data_len);

		offset += 3U + data_len;
		reported++;
	}

	cs->num_steps_reported = reported;
	cs->step_data_len = (uint8_t)offset;

	return reported;
}

uint8_t ull_cs_subevent_report(const struct lll_cs *lll, uint8_t step_count,
			       uint8_t abort_reason)
{
	uint8_t nodes;
	uint8_t first;

	/* Steps of a subevent are reported in a LE CS Subevent Result event
	 * followed by LE CS Subevent Result Continue events. All the receive
	 * nodes are allocated upfront from the LLL receive buffer pool; if not
	 * enough buffers are available the subevent results are dropped.
	 */
	nodes = MAX(DIV_ROUND_UP(step_count, NODE_RX_CS_MAX_STEPS), 1U);
	if (!ull_pdu_rx_alloc_peek(nodes)) {
		return 0U;
	}

	first = 0U;
	for (uint8_t n = 0U; n < nodes; n++) {
		struct node_rx_csound *cs;
		struct node_rx_pdu *ntf;
		bool last;

		ntf = ull_pdu_rx_alloc();
		ntf->hdr.type = NODE_RX_TYPE_CS_SUBEVENT_RESULT;
		ntf->hdr.handle = lll->handle;

		cs = (struct node_rx_csound *)ntf->pdu;
		memset(cs, 0, sizeof(*cs));
		cs->status = BT_HCI_ERR_SUCCESS;
		cs->config_id = lll->config_id;
		cs->start_acl_conn_event = lll->start_acl_conn_event;
		cs->procedure_counter = lll->procedure_counter;
		if (lll->role == LLL_CS_ROLE_INITIATOR) {
			cs->frequency_compensation = 0U;
		} else {
			cs->frequency_compensation =
				BT_HCI_LE_CS_SUBEVENT_RESULT_FREQ_COMPENSATION_NOT_AVAILABLE;
		}
		cs->reference_power_level = RADIO_TXP_DEFAULT;
		cs->num_antenna_paths = lll->n_ap;
		cs->continued = (n != 0U) ? 1U : 0U;

		first += cs_subevent_result_build(cs, lll, first, step_count);

		/* Steps that do not fit in the allocated nodes are dropped */
		last = (n == (nodes - 1U));
		if (!last) {
			cs->procedure_done_status = BT_HCI_LE_CS_PROCEDURE_DONE_STATUS_PARTIAL;
			cs->subevent_done_status = BT_HCI_LE_CS_SUBEVENT_DONE_STATUS_PARTIAL;
		} else if (lll->proc_last == 0U) {
			/* The procedure continues in the next CS event */
			cs->procedure_done_status = BT_HCI_LE_CS_PROCEDURE_DONE_STATUS_PARTIAL;
			if (abort_reason != 0U) {
				cs->subevent_done_status =
					BT_HCI_LE_CS_SUBEVENT_DONE_STATUS_ABORTED;
				cs->abort_reason = (uint8_t)(abort_reason << 4);
			} else {
				cs->subevent_done_status =
					BT_HCI_LE_CS_SUBEVENT_DONE_STATUS_COMPLETE;
			}
		} else if (abort_reason != 0U) {
			cs->procedure_done_status = BT_HCI_LE_CS_PROCEDURE_DONE_STATUS_ABORTED;
			cs->subevent_done_status = BT_HCI_LE_CS_SUBEVENT_DONE_STATUS_ABORTED;
			cs->abort_reason = (uint8_t)((abort_reason << 4) |
					   BT_HCI_LE_CS_PROCEDURE_ABORT_REASON_UNSPECIFIED);
		} else {
			cs->procedure_done_status = BT_HCI_LE_CS_PROCEDURE_DONE_STATUS_COMPLETE;
			cs->subevent_done_status = BT_HCI_LE_CS_SUBEVENT_DONE_STATUS_COMPLETE;
		}

		ull_rx_put(ntf->hdr.link, ntf);
	}

	return 1U;
}

/* Prepare the LLL radio event of the planned procedure instance. Runs in the
 * ULL_HIGH execution context.
 */
static void cs_lll_prepare(struct ull_cs_proc *proc, uint32_t ticks_at_expire,
			   uint32_t remainder, uint16_t lazy, uint8_t force)
{
	struct lll_prepare_param *p;
	uint32_t ret;
	uint8_t ref;

	proc->state = CS_STATE_STARTED;

	/* The LLL prepare reference taken here is released by the LLL done
	 * pipeline when the event completes.
	 */
	ref = ull_ref_inc(&proc->ull);
	LL_ASSERT(ref);

	p = &proc->lll_prepare_param;
	p->ticks_at_expire = ticks_at_expire;
	p->remainder = remainder;
	p->lazy = lazy;
	p->force = force;
	p->param = &proc->lll;
	proc->lll_prepare_mfy.param = p;

	ret = mayfly_enqueue(TICKER_USER_ID_ULL_HIGH, TICKER_USER_ID_LLL,
			     0U, &proc->lll_prepare_mfy);
	LL_ASSERT(!ret);
}

/* Controller ticker timeout for a CS procedure instance. Runs in the ULL_HIGH
 * execution context. For a connection, the ticker is a single shot ticker
 * started from the anchoring ACL connection event; for the CS Test mode it is
 * a periodic ticker.
 */
static void cs_ticker_cb(uint32_t ticks_at_expire, uint32_t ticks_drift,
			 uint32_t remainder, uint16_t lazy, uint8_t force,
			 void *param)
{
	struct ull_cs_proc *proc = param;

	ARG_UNUSED(ticks_drift);

	if (!proc->active) {
		return;
	}

	if (proc->is_test) {
		if (proc->state != CS_STATE_READY) {
			return;
		}

		proc->lll.remainder = remainder;
	} else if (proc->state != CS_STATE_SCHEDULED) {
		return;
	}

	cs_lll_prepare(proc, ticks_at_expire, remainder, lazy, force);
}

static void cs_ticker_op_start_cb(uint32_t status, void *param)
{
	ARG_UNUSED(param);

	LL_ASSERT_ERR(status == TICKER_STATUS_SUCCESS);
}

static void cs_ticker_op_stop_cb(uint32_t status, void *param)
{
	ARG_UNUSED(param);

	LL_ASSERT_ERR((status == TICKER_STATUS_SUCCESS) ||
		      (status == TICKER_STATUS_FAILURE));
}

static void cs_ticker_op_one_shot_cb(uint32_t status, void *param)
{
	/* A CS event that could not be scheduled is handled as a missed
	 * procedure instance by the next ACL event hook.
	 */
	ARG_UNUSED(status);
	ARG_UNUSED(param);
}

#if defined(CONFIG_BT_CTLR_CS_TEST)
static void cs_test_ticker_op_update_cb(uint32_t status, void *param)
{
	ARG_UNUSED(param);

	/* Failure when CS Test was ended before the update was applied */
	LL_ASSERT_ERR((status == TICKER_STATUS_SUCCESS) ||
		      (status == TICKER_STATUS_FAILURE));
}

/* Align the CS Test reflector timing to the initiator CS_SYNC received in the
 * completed subevent. This assumes the reflector is started before the
 * initiator, so that both devices plan the same procedure counter and
 * channels for each subevent.
 */
static void cs_test_timing_update(struct ull_cs_proc *proc)
{
	struct lll_cs *lll = &proc->lll;
	uint32_t ticks_drift_minus;
	uint32_t ticks_drift_plus;
	int32_t offset_us;
	uint32_t ret;

	if (lll->role != LLL_CS_ROLE_REFLECTOR) {
		return;
	}

	if (lll->synced == 0U) {
		if (cs_test_state.timing_ref != 0U) {
			/* Timing reference lost, search again */
			cs_test_state.timing_ref = 0U;
			lll->sync_search = 1U;
			lll->window_us = MAX((proc->procedure_interval_us - lll->subevent_len_us -
					      (CS_LEAD_US << 2)) >> 1, CS_LEAD_US >> 1);
			lll->start_offset_us = CS_LEAD_US + lll->window_us;
		}

		return;
	}

	offset_us = (int32_t)lll->start_offset_us + lll->sync_offset_us - (int32_t)CS_LEAD_US;
	if (offset_us >= 0) {
		ticks_drift_plus = HAL_TICKER_US_TO_TICKS((uint32_t)offset_us);
		ticks_drift_minus = 0U;
	} else {
		ticks_drift_plus = 0U;
		ticks_drift_minus = HAL_TICKER_US_TO_TICKS((uint32_t)-offset_us);
	}

	if ((ticks_drift_plus != 0U) || (ticks_drift_minus != 0U)) {
		ret = ticker_update(TICKER_INSTANCE_ID_CTLR, TICKER_USER_ID_ULL_LOW,
				    proc->ticker_id, ticks_drift_plus, ticks_drift_minus, 0U, 0U,
				    0U, 0U, cs_test_ticker_op_update_cb, proc);
		LL_ASSERT((ret == TICKER_STATUS_SUCCESS) || (ret == TICKER_STATUS_BUSY));
	}

	cs_test_state.timing_ref = 1U;
	lll->sync_search = 0U;
	lll->start_offset_us = CS_LEAD_US;
	lll->window_us = EVENT_TICKER_RES_MARGIN_US +
			 DIV_ROUND_UP(proc->procedure_interval_us *
					      (lll_clock_ppm_local_get() + SCA_500_PPM),
				      USEC_PER_SEC) +
			 CS_WINDOW_MARGIN_US;
}
#endif /* CONFIG_BT_CTLR_CS_TEST */

static void cs_plan_request(struct ull_cs_proc *proc, uint8_t caller_id)
{
	struct mayfly *mfy;
	uint32_t ret;

	mfy = (caller_id == TICKER_USER_ID_LLL) ? &proc->plan_mfy_lll : &proc->plan_mfy_ull;

	ret = mayfly_enqueue(caller_id, TICKER_USER_ID_ULL_LOW, 1U, mfy);
	LL_ASSERT(!ret || (ret == 1U));
}

/* Advance to the next CS event of the procedure, or to the first CS event of
 * the next procedure. Event interval and procedure interval are in units of
 * ACL connection events, the latter from the start of the procedure.
 */
static void cs_instance_next(struct ull_cs_proc *proc)
{
	if (proc->lll.proc_last == 0U) {
		proc->proc_continue = 1U;
		proc->instance_event_counter += proc->event_interval;

		return;
	}

	/* Every CS procedure instance starts with an updated CS DRBG, a zero
	 * CS step counter and freshly shuffled channel lists.
	 */
	ull_cs_drbg_update(&proc->drbg);
	proc->step_counter = 0U;
	proc->mode_0_index = proc->filtered_count;

	proc->proc_continue = 0U;
	proc->procedure_counter++;
	if (proc->is_test) {
		proc->instance_event_counter += proc->procedure_interval;
	} else {
		proc->instance_event_counter = proc->proc_event_counter +
					       proc->procedure_interval;
	}
}

/* End of the CS procedures, the configured procedure count was reached. */
static void cs_proc_end(struct ull_cs_proc *proc)
{
	struct ll_conn *conn;

	proc->state = CS_STATE_IDLE;
	proc->active = 0U;

	if (proc->is_test) {
		return;
	}

	/* A CS procedure instance stopped before its last CS event still
	 * updates the CS DRBG.
	 */
	if (proc->proc_continue != 0U) {
		ull_cs_drbg_update(&proc->drbg);
		proc->proc_continue = 0U;
	}

	/* Preserve the CS DRBG state so that its output is never reused by a
	 * subsequent CS procedure.
	 */
	conn = ll_connected_get(proc->handle);
	if (conn != NULL) {
		(void)memcpy(conn->llcp.cs.drbg_key, proc->drbg.key, sizeof(proc->drbg.key));
		(void)memcpy(conn->llcp.cs.drbg_v, proc->drbg.v, sizeof(proc->drbg.v));
		conn->llcp.cs.drbg_valid = 1U;
	}
}

/* Plan the steps of the next procedure instance. Runs in the ULL_LOW execution
 * context. Each procedure instance is planned exactly once and in order, so
 * that the CS DRBG output of the local and the peer device stays aligned;
 * instances whose anchoring ACL connection event has already passed are
 * planned and skipped.
 */
static void cs_plan(void *param)
{
	struct ull_cs_proc *proc = param;

	if (!proc->active) {
		return;
	}

	if (proc->state == CS_STATE_DONE) {
#if defined(CONFIG_BT_CTLR_CS_TEST)
		if (proc->is_test) {
			cs_test_timing_update(proc);
		}
#endif /* CONFIG_BT_CTLR_CS_TEST */

		cs_instance_next(proc);
		proc->state = CS_STATE_PLAN;
	}

	if (proc->state != CS_STATE_PLAN) {
		return;
	}

	while (true) {
		if ((proc->procedure_count_max != 0U) &&
		    (proc->procedure_counter >= proc->procedure_count_max)) {
			cs_proc_end(proc);

			return;
		}

		cs_subevent_plan(proc);

		if (proc->is_test ||
		    ((int16_t)(proc->instance_event_counter - proc->acl_event_counter) > 0)) {
			break;
		}

		cs_instance_next(proc);
	}

	proc->state = CS_STATE_READY;
}

void ull_cs_lll_done(struct lll_cs *lll)
{
	struct ull_cs_proc *proc = CONTAINER_OF(lll, struct ull_cs_proc, lll);

	proc->state = CS_STATE_DONE;

	cs_plan_request(proc, TICKER_USER_ID_LLL);
}

static struct ull_cs_proc *cs_proc_get(uint16_t handle)
{
	for (uint8_t i = 0U; i < ULL_CS_MAX_PROCEDURES; i++) {
		if (cs_procs[i].active && (cs_procs[i].handle == handle)) {
			return &cs_procs[i];
		}
	}

	return NULL;
}

void ull_cs_conn_prepare(struct ll_conn *conn, uint32_t ticks_at_expire, uint32_t remainder,
			 uint16_t lazy)
{
	/* CS events are anchored per ACL connection with a dedicated ticker.
	 * Global arbitration with other links or CIS is not implemented.
	 */
	struct ull_cs_proc *proc;
	uint16_t event_counter;
	uint32_t ww_offset_us;
	uint32_t ticks_first;
	uint32_t ticks_slot;
	uint32_t peer_ppm;
	uint32_t ww_us;
	uint32_t ret;
	int16_t diff;

	proc = cs_proc_get(conn->lll.handle);
	if (proc == NULL) {
		return;
	}

	event_counter = ull_conn_event_counter_at_prepare(conn);
	proc->acl_event_counter = event_counter;
	diff = (int16_t)(event_counter - proc->instance_event_counter);

	if (proc->state == CS_STATE_SCHEDULED) {
		/* The CS ticker of the instance did not expire before this
		 * ACL connection event, handle it as missed.
		 */
		if (diff > 0) {
			(void)ticker_stop(TICKER_INSTANCE_ID_CTLR, TICKER_USER_ID_ULL_HIGH,
					  proc->ticker_id, cs_ticker_op_stop_cb, proc);
			proc->state = CS_STATE_DONE;
			cs_plan_request(proc, TICKER_USER_ID_ULL_HIGH);
		}

		return;
	}

	if (proc->state != CS_STATE_READY) {
		return;
	}

	if (diff > 0) {
		/* Missed the anchoring ACL connection event */
		proc->state = CS_STATE_DONE;
		cs_plan_request(proc, TICKER_USER_ID_ULL_HIGH);

		return;
	}

	if (diff < 0) {
		return;
	}

	/* Window widening in this ACL connection event. As central, the sleep
	 * clock accuracy of the peripheral is not known and the worst case is
	 * assumed for the window widening the peripheral applies.
	 */
	peer_ppm = 500U;
	ww_us = DIV_ROUND_UP((uint64_t)lll_conn_interval_us(&conn->lll) *
			     (lll_clock_ppm_local_get() + peer_ppm) * (lazy + 1U),
			     USEC_PER_SEC);
	proc->lll.acl_periph = 0U;

#if defined(CONFIG_BT_PERIPHERAL)
	if (conn->lll.role == BT_HCI_ROLE_PERIPHERAL) {
		/* Window widening the peripheral LLL applies in this ACL
		 * connection event, i.e. how early the ACL ticker expires
		 * relative to the estimated central anchor point.
		 */
		ww_us = MIN(conn->lll.periph.window_widening_prepare_us +
			    (conn->lll.periph.window_widening_periodic_us * (lazy + 1U)),
			    conn->lll.periph.window_widening_max_us);
		ww_us = MIN(conn->lll.periph.window_widening_event_us + ww_us,
			    conn->lll.periph.window_widening_max_us);
		proc->lll.acl_periph = 1U;

		/* Sleep clock accuracy of the central */
		peer_ppm = lll_clock_ppm_get(conn->periph.sca);
	}
#endif /* CONFIG_BT_PERIPHERAL */

	/* Drift between the local and the peer clock over the CS offset from
	 * the ACL anchor point.
	 */
	ww_offset_us = DIV_ROUND_UP((uint64_t)proc->offset_us *
				    (lll_clock_ppm_local_get() + peer_ppm), USEC_PER_SEC);

	proc->lll.acl_ww_us = ww_us;
	proc->lll.window_us = EVENT_JITTER_US + EVENT_TICKER_RES_MARGIN_US + ww_us +
			      ww_offset_us + CS_WINDOW_MARGIN_US;
	proc->lll.remainder = remainder;

	/* The CS ticker expires at a tick resolution, the sub-tick part of the
	 * offset is applied by the LLL to the step 0 air time.
	 */
	ticks_first = HAL_TICKER_US_TO_TICKS(proc->offset_us - CS_LEAD_US);
	proc->lll.start_offset_us = CS_LEAD_US + (proc->offset_us - CS_LEAD_US) -
				    HAL_TICKER_TICKS_TO_US(ticks_first);
#if defined(CONFIG_BT_CTLR_PHY)
	proc->lll.acl_phy = (conn->lll.role == BT_HCI_ROLE_PERIPHERAL) ? conn->lll.phy_rx :
									  conn->lll.phy_tx;
#else /* !CONFIG_BT_CTLR_PHY */
	proc->lll.acl_phy = PHY_1M;
#endif /* !CONFIG_BT_CTLR_PHY */

	ticks_slot = HAL_TICKER_US_TO_TICKS(EVENT_OVERHEAD_START_US + CS_LEAD_US +
					    (proc->lll.window_us << 1) + proc->lll.duration_us +
					    EVENT_OVERHEAD_END_US);

	proc->ull.ticks_slot = ticks_slot;
	proc->lll.acl_lll = &conn->lll;
	proc->state = CS_STATE_SCHEDULED;

	/* The CS ticker does not reserve its slot: it expires inside the slot
	 * reserved by the anchoring ACL connection event, where a single shot
	 * ticker with a reservation is skipped by the ticker collision
	 * resolution. Overlap with the following ACL connection events is
	 * resolved in the LLL in favour of the CS subevent.
	 * TODO: Arbitration with other roles and links.
	 */
	ret = ticker_start(TICKER_INSTANCE_ID_CTLR, TICKER_USER_ID_ULL_HIGH, proc->ticker_id,
			   ticks_at_expire, ticks_first, TICKER_NULL_PERIOD, TICKER_NULL_REMAINDER,
			   TICKER_NULL_LAZY, TICKER_NULL_SLOT, cs_ticker_cb, proc,
			   cs_ticker_op_one_shot_cb, proc);
	LL_ASSERT((ret == TICKER_STATUS_SUCCESS) || (ret == TICKER_STATUS_BUSY));
}

/* Antenna switch time selection, Core Specification Vol 6, Part H.
 * No antenna switch period exists when neither device switches
 * antennas, otherwise the switch time of the switching device(s) is used.
 */
static uint8_t cs_t_sw_select(const struct ll_conn_cs_data *cs_data, uint8_t role,
			      uint8_t ant_init, uint8_t ant_refl)
{
	uint8_t t_sw_remote = cs_data->remote_capabilities.t_sw_time_supported;
	uint8_t t_sw_local = local_capabilities.t_sw_time_supported;
	uint8_t ant_remote;
	uint8_t ant_local;

	if (role == LLL_CS_ROLE_INITIATOR) {
		ant_local = ant_init;
		ant_remote = ant_refl;
	} else {
		ant_local = ant_refl;
		ant_remote = ant_init;
	}

	if ((ant_local > 1U) && (ant_remote > 1U)) {
		return MAX(t_sw_local, t_sw_remote);
	} else if (ant_remote > 1U) {
		return t_sw_remote;
	} else if (ant_local > 1U) {
		return t_sw_local;
	}

	return 0U;
}

void ull_cs_procedure_start(uint16_t handle, uint8_t config_id,
			    uint8_t *access_address)
{
	struct ull_cs_proc *proc = NULL;
	struct ll_conn_cs_data *cs_data;
	struct ll_conn *conn;
	struct lll_cs *lll;
	uint32_t offset_us;

	conn = ll_connected_get(handle);
	if (!conn) {
		return;
	}

	cs_data = &conn->llcp.cs;

	/* Find a free procedure slot or reuse existing for this handle */
	for (uint8_t i = 0U; i < ULL_CS_MAX_PROCEDURES; i++) {
		if (cs_procs[i].active && cs_procs[i].handle == handle) {
			/* Already running, update */
			proc = &cs_procs[i];
			break;
		}
		if (!cs_procs[i].active && !proc) {
			proc = &cs_procs[i];
		}
	}

	if (!proc) {
		return;
	}

	/* If reusing an active slot, stop the running ticker first */
	if (proc->active) {
		proc->active = 0U;
		(void)ticker_stop(TICKER_INSTANCE_ID_CTLR,
				  TICKER_USER_ID_ULL_HIGH, proc->ticker_id,
				  cs_ticker_op_stop_cb, proc);
	}

	proc->handle = handle;
	proc->config_id = config_id;
	memcpy(proc->access_address, access_address, sizeof(proc->access_address));
	proc->procedure_counter = 0U;
	proc->procedure_count_max = cs_data->max_procedure_count;

	/* Adopt the scheduling parameters negotiated with the peer in the
	 * LL_CS_REQ/RSP/IND exchange when available, otherwise fall back to
	 * the host-provided procedure parameters.
	 */
	if (cs_data->schedule.valid) {
		proc->procedure_count_max = cs_data->schedule.procedure_count;
		proc->event_interval = cs_data->schedule.event_interval;
		proc->subevents_per_event = cs_data->schedule.subevents_per_event;
		proc->subevent_interval = cs_data->schedule.subevent_interval;
		memcpy(proc->subevent_len, cs_data->schedule.subevent_len,
		       sizeof(proc->subevent_len));
		proc->procedure_interval = cs_data->schedule.procedure_interval;
		proc->instance_event_counter = cs_data->schedule.conn_event_count;
		offset_us = sys_get_le24(cs_data->schedule.offset);
	} else {
		proc->event_interval = 1U;
		proc->subevents_per_event = 1U;
		proc->subevent_interval = 0U;
		memcpy(proc->subevent_len, cs_data->max_subevent_len,
		       sizeof(proc->subevent_len));
		proc->procedure_interval = cs_data->max_procedure_interval;
		proc->instance_event_counter = ull_conn_event_counter(conn) + 6U;
		offset_us = 0U;
	}

	/* Only one CS subevent per CS event is supported, the LL_CS_RSP and
	 * LL_CS_IND carry a single subevent per event.
	 */
	proc->subevents_per_event = 1U;
	proc->subevent_interval = 0U;

	if (proc->event_interval == 0U) {
		proc->event_interval = 1U;
	}

	if (proc->procedure_interval == 0U) {
		proc->procedure_interval = 1U;
	}

	proc->conn_interval_us = lll_conn_interval_us(&conn->lll);
	proc->max_procedure_len_us = (uint32_t)(cs_data->schedule.valid ?
						cs_data->schedule.max_procedure_len :
						cs_data->max_procedure_len) * 625U;
	proc->proc_continue = 0U;

	/* The CS event is started CS_LEAD_US before the first step, after the
	 * ACL connection event.
	 */
	proc->offset_us = MAX(offset_us, CS_LEAD_US + EVENT_OVERHEAD_START_US);
	proc->procedure_interval_us = (uint32_t)proc->procedure_interval *
				      lll_conn_interval_us(&conn->lll);
	proc->acl_event_counter = ull_conn_event_counter(conn);

	/* Populate the LLL radio event context from the negotiated control
	 * procedure configuration. The CS_SYNC PHY is LE 1M.
	 */
	lll = &proc->lll;
	lll->handle = handle;
	lll->config_id = config_id;
	memcpy(lll->access_address, access_address, sizeof(lll->access_address));
	lll->role = (cs_data->config[config_id].role ==
		     BT_HCI_OP_LE_CS_INITIATOR_ROLE) ?
			    LLL_CS_ROLE_INITIATOR : LLL_CS_ROLE_REFLECTOR;
#if defined(CONFIG_BT_CTLR_CS_SYNC_2M)
	if (cs_data->config[config_id].cs_sync_phy == BT_HCI_OP_LE_CS_CS_SYNC_2M) {
		lll->phy = PHY_2M;
	} else {
		lll->phy = PHY_1M;
	}
#else
	lll->phy = PHY_1M;
#endif
	lll->main_mode = cs_data->config[config_id].main_mode_type;
	lll->sub_mode = cs_data->config[config_id].sub_mode_type;
	lll->main_mode_steps = cs_data->config[config_id].max_main_mode_steps;
	lll->main_mode_repetition = cs_data->config[config_id].main_mode_repetition;
	lll->mode_0_steps = cs_data->config[config_id].mode_0_steps;
	lll->rtt_type = cs_data->config[config_id].rtt_type;
	memcpy(lll->channel_map, cs_data->config[config_id].channel_map,
	       sizeof(lll->channel_map));
	{
		/* Initiator and reflector antennas per Antenna Configuration
		 * Index, Core Specification Vol 6, Part H.
		 */
		static const uint8_t aci_ant_init[] = {1U, 2U, 3U, 4U, 1U, 1U, 1U, 2U};
		static const uint8_t aci_ant_refl[] = {1U, 1U, 1U, 1U, 2U, 3U, 4U, 2U};
		uint8_t aci = MIN(cs_data->schedule.aci, ARRAY_SIZE(aci_ant_init) - 1U);
		uint8_t n_ap = aci_ant_init[aci] * aci_ant_refl[aci];

		lll->n_ap = MIN(n_ap, ULL_CS_MAX_ANTENNA_PATHS);
		lll->t_sw_us = cs_t_sw_select(cs_data, lll->role, aci_ant_init[aci],
					      aci_ant_refl[aci]);
	}
	if (cs_data->remote_fae_available) {
		lll->fae_table = cs_data->remote_fae_table;
	} else {
		lll->fae_table = NULL;
	}

	proc->min_main_mode_steps = cs_data->config[config_id].min_main_mode_steps;
	proc->max_main_mode_steps = cs_data->config[config_id].max_main_mode_steps;
	cs_proc_chan_sel_init(proc, cs_data->cs_iv, cs_data->cs_in, cs_data->cs_pv,
			      cs_data->config[config_id].channel_map_repetition);
	if (cs_data->drbg_valid != 0U) {
		(void)memcpy(proc->drbg.key, cs_data->drbg_key, sizeof(proc->drbg.key));
		(void)memcpy(proc->drbg.v, cs_data->drbg_v, sizeof(proc->drbg.v));
	}

	lll->subevents_per_event = proc->subevents_per_event;
	lll->procedure_counter = 0U;
	lll->procedure_count_max = proc->procedure_count_max;

	/* The negotiated subevent length is a 24-bit microsecond value and the
	 * subevent interval is expressed in 0.625 ms units.
	 */
	lll->subevent_len_us = sys_get_le24(proc->subevent_len);
	lll->subevent_interval_us = (uint32_t)proc->subevent_interval * 625U;
	if (lll->subevent_interval_us == 0U) {
		lll->subevent_interval_us = lll->subevent_len_us;
	}

	proc->is_test = 0U;
	proc->active = 1U;
	proc->state = CS_STATE_PLAN;
	cs_plan_request(proc, TICKER_USER_ID_ULL_HIGH);
}

void ull_cs_procedure_stop(uint16_t handle)
{
	struct ull_cs_proc *proc;

	proc = cs_proc_get(handle);
	if (proc == NULL) {
		return;
	}

	cs_proc_end(proc);

	(void)ticker_stop(TICKER_INSTANCE_ID_CTLR, TICKER_USER_ID_ULL_HIGH, proc->ticker_id,
			  cs_ticker_op_stop_cb, proc);
}

int8_t ull_cs_fae_for_channel(const int8_t *fae_table, uint8_t channel_index)
{
	uint8_t table_index;

	if (fae_table == NULL) {
		return 0;
	}

	if (!ull_cs_chan_is_usable(channel_index)) {
		return 0;
	}

	table_index = 0U;
	for (uint8_t index = 0U; index < channel_index; index++) {
		if (ull_cs_chan_is_usable(index)) {
			table_index++;
		}
	}

	if (table_index >= 72U) {
		return 0;
	}

	return fae_table[table_index];
}

void ull_cs_host_ntf(uint8_t type, uint8_t status, uint16_t handle)
{
	struct node_rx_csound *cs;
	struct node_rx_pdu *ntf;

	ntf = ull_pdu_rx_alloc();
	if (ntf == NULL) {
		return;
	}

	ntf->hdr.type = type;
	ntf->hdr.handle = handle;

	cs = (struct node_rx_csound *)ntf->pdu;
	memset(cs, 0, sizeof(*cs));
	cs->status = status;

	ull_rx_put(ntf->hdr.link, ntf);
}
