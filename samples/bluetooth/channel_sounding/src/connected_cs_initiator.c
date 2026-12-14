/*
 * Copyright (c) 2024 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <math.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/cs.h>
#include <zephyr/bluetooth/att.h>
#include <zephyr/bluetooth/gatt.h>
#if defined(CONFIG_BT_RAS_RREQ)
#include <zephyr/bluetooth/services/ras.h>
#endif
#include "distance_estimation.h"
#include "common.h"

#define CS_CONFIG_ID     0
#define NUM_MODE_0_STEPS 1

#if defined(CONFIG_BT_RAS_RREQ)
/* RAS segments the data, so the local steps are not limited to one GATT write */
#define LOCAL_STEP_BUF_LEN CONFIG_BT_RAS_RREQ_BUF_SIZE
#else
#define LOCAL_STEP_BUF_LEN STEP_DATA_BUF_LEN
#endif

static K_SEM_DEFINE(sem_acl_encryption_enabled, 0, 1);
static K_SEM_DEFINE(sem_remote_capabilities_obtained, 0, 1);
static K_SEM_DEFINE(sem_config_created, 0, 1);
static K_SEM_DEFINE(sem_cs_security_enabled, 0, 1);
static K_SEM_DEFINE(sem_procedure_done, 0, 1);
static K_SEM_DEFINE(sem_connected, 0, 1);
static K_SEM_DEFINE(sem_data_received, 0, 1);

#if defined(CONFIG_BT_RAS_RREQ)
static K_SEM_DEFINE(sem_ras_discovered, 0, 1);
static K_SEM_DEFINE(sem_ras_subscribed, 0, 1);
static int ras_err;
static bool peer_pbr_sounding;
#else
static ssize_t on_attr_write_cb(struct bt_conn *conn, const struct bt_gatt_attr *attr,
				const void *buf, uint16_t len, uint16_t offset, uint8_t flags);
#endif
static struct bt_conn *connection;
static uint8_t n_ap;
static uint8_t latest_num_steps_reported;
static uint16_t latest_procedure_counter = UINT16_MAX;
static uint16_t latest_step_data_len;
static uint8_t latest_local_steps[LOCAL_STEP_BUF_LEN];
#if defined(CONFIG_BT_RAS_RREQ)
static uint8_t latest_peer_body[CONFIG_BT_RAS_RREQ_BUF_SIZE];
static uint16_t latest_peer_len;
static uint16_t latest_peer_counter;
static bool latest_local_aborted;
#else
static uint8_t latest_peer_steps[STEP_DATA_BUF_LEN];

static struct bt_gatt_attr gatt_attributes[] = {
	BT_GATT_PRIMARY_SERVICE(&step_data_svc_uuid),
	BT_GATT_CHARACTERISTIC(&step_data_char_uuid.uuid, BT_GATT_CHRC_WRITE,
			       BT_GATT_PERM_WRITE | BT_GATT_PERM_PREPARE_WRITE, NULL,
			       on_attr_write_cb, NULL),
};
static struct bt_gatt_service step_data_gatt_service = BT_GATT_SERVICE(gatt_attributes);
static const char sample_str[] = "CS Sample";

static ssize_t on_attr_write_cb(struct bt_conn *conn, const struct bt_gatt_attr *attr,
				const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
	if (flags & BT_GATT_WRITE_FLAG_PREPARE) {
		return 0;
	}

	if (offset) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
	}

	if (len != sizeof(latest_local_steps)) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	}

	if (flags & BT_GATT_WRITE_FLAG_EXECUTE) {
		uint8_t *data = (uint8_t *)buf;

		memcpy(latest_peer_steps, &data[offset], len);
		k_sem_give(&sem_data_received);
	}

	return len;
}
#endif

static void subevent_result_cb(struct bt_conn *conn, struct bt_conn_le_cs_subevent_result *result)
{
	latest_num_steps_reported = result->header.num_steps_reported;
	n_ap = result->header.num_antenna_paths;

	if (result->header.procedure_counter == latest_procedure_counter) {
		printk("The sample does not handle CS procedures with multiple CS subevents.\n");
		latest_procedure_counter = result->header.procedure_counter;
		return;
	}
	latest_procedure_counter = result->header.procedure_counter;

	if (result->step_data_buf) {
		if (result->step_data_buf->len <= LOCAL_STEP_BUF_LEN) {
			memcpy(latest_local_steps, result->step_data_buf->data,
			       result->step_data_buf->len);
			latest_step_data_len = result->step_data_buf->len;
		} else {
			printk("Not enough memory to store step data. (%d > %d)\n",
			       result->step_data_buf->len, LOCAL_STEP_BUF_LEN);
			latest_num_steps_reported = 0;
		}
	}

#if defined(CONFIG_BT_RAS_RREQ)
	/* An aborted procedure also wakes the main loop, so it can resync with the peer data */
	latest_local_aborted =
		result->header.procedure_done_status == BT_CONN_LE_CS_PROCEDURE_ABORTED;

	if (result->header.procedure_done_status == BT_CONN_LE_CS_PROCEDURE_COMPLETE ||
	    latest_local_aborted) {
		k_sem_give(&sem_procedure_done);
	}
#else
	if (result->header.procedure_done_status == BT_CONN_LE_CS_PROCEDURE_COMPLETE) {
		k_sem_give(&sem_procedure_done);
	}
#endif
}

static void mtu_exchange_cb(struct bt_conn *conn, uint8_t err,
			    struct bt_gatt_exchange_params *params)
{
	printk("MTU exchange %s (%u)\n", err == 0U ? "success" : "failed", bt_gatt_get_mtu(conn));
}

static void connected_cb(struct bt_conn *conn, uint8_t err)
{
	printk("Connected to %s (err 0x%02X)\n", bt_conn_dst_str(conn), err);

	__ASSERT(connection == conn, "Unexpected connected callback");

	if (err) {
		bt_conn_drop(&connection);
	}

	static struct bt_gatt_exchange_params mtu_exchange_params = {.func = mtu_exchange_cb};

	err = bt_gatt_exchange_mtu(connection, &mtu_exchange_params);
	if (err) {
		printk("%s: MTU exchange failed (err %d)\n", __func__, err);
	}

	k_sem_give(&sem_connected);
}

static void disconnected_cb(struct bt_conn *conn, uint8_t reason)
{
	printk("Disconnected (reason 0x%02X)\n", reason);

	bt_conn_drop(&connection);
}

static void security_changed_cb(struct bt_conn *conn, bt_security_t level, enum bt_security_err err)
{
	if (err) {
		printk("Encryption failed. (err %d)\n", err);
	} else {
		printk("Security changed to level %d.\n", level);
	}

	k_sem_give(&sem_acl_encryption_enabled);
}

static void remote_capabilities_cb(struct bt_conn *conn,
				   uint8_t status,
				   struct bt_conn_le_cs_capabilities *params)
{
#if !defined(CONFIG_BT_RAS_RREQ)
	ARG_UNUSED(params);
#endif

	if (status == BT_HCI_ERR_SUCCESS) {
#if defined(CONFIG_BT_RAS_RREQ)
		peer_pbr_sounding = params->pbr_from_rtt_sounding_seq_supported;
#endif
		printk("CS capability exchange completed.\n");
		k_sem_give(&sem_remote_capabilities_obtained);
	} else {
		printk("CS capability exchange failed. (HCI status 0x%02x)\n", status);
	}
}

static void config_create_cb(struct bt_conn *conn,
			     uint8_t status,
			     struct bt_conn_le_cs_config *config)
{
	if (status == BT_HCI_ERR_SUCCESS) {
		printk("CS config creation complete. ID: %d\n", config->id);
		k_sem_give(&sem_config_created);
	} else {
		printk("CS config creation failed. (HCI status 0x%02x)\n", status);
	}
}

static void security_enable_cb(struct bt_conn *conn, uint8_t status)
{
	if (status == BT_HCI_ERR_SUCCESS) {
		printk("CS security enabled.\n");
		k_sem_give(&sem_cs_security_enabled);
	} else {
		printk("CS security enable failed. (HCI status 0x%02x)\n", status);
	}
}

static void procedure_enable_cb(struct bt_conn *conn,
				 uint8_t status,
				 struct bt_conn_le_cs_procedure_enable_complete *params)
{
	if (status == BT_HCI_ERR_SUCCESS) {
		if (params->state == 1) {
			printk("CS procedures enabled.\n");
		} else {
			printk("CS procedures disabled.\n");
		}
	} else {
		printk("CS procedures enable failed. (HCI status 0x%02x)\n", status);
	}
}

static bool data_cb(struct bt_data *data, void *user_data)
{
	char *name = user_data;
	uint8_t len;

	switch (data->type) {
	case BT_DATA_NAME_SHORTENED:
	case BT_DATA_NAME_COMPLETE:
		len = MIN(data->data_len, NAME_LEN - 1);
		memcpy(name, data->data, len);
		name[len] = '\0';
		return false;
	default:
		return true;
	}
}

#if defined(CONFIG_BT_RAS_RREQ)
static bool ras_uuid_cb(struct bt_data *data, void *user_data)
{
	bool *found = user_data;

	if (data->type != BT_DATA_UUID16_ALL && data->type != BT_DATA_UUID16_SOME) {
		return true;
	}

	for (uint8_t i = 0; i + 1 < data->data_len; i += 2) {
		if (sys_get_le16(&data->data[i]) == BT_UUID_RAS_VAL) {
			*found = true;
			return false;
		}
	}

	return true;
}

static void rreq_discovered(struct bt_conn *conn, int err, uint32_t features)
{
	ras_err = err;
	if (err) {
		printk("RAS discovery failed (err %d)\n", err);
	} else {
		printk("RAS discovered, features 0x%08x\n", features);
	}
	k_sem_give(&sem_ras_discovered);
}

static void rreq_subscribed(struct bt_conn *conn, int err)
{
	ras_err = err;
	if (err) {
		printk("RAS subscribe failed (err %d)\n", err);
	} else {
		printk("RAS subscribed\n");
	}
	k_sem_give(&sem_ras_subscribed);
}

static void rreq_ranging_data(struct bt_conn *conn, uint16_t ranging_counter, const uint8_t *body,
			      uint16_t len, int err)
{
	if (err || body == NULL || len > sizeof(latest_peer_body)) {
		printk("RAS ranging data %u failed (err %d, len %u)\n", ranging_counter, err, len);
		return;
	}

	memcpy(latest_peer_body, body, len);
	latest_peer_len = len;
	latest_peer_counter = ranging_counter;
	k_sem_give(&sem_data_received);
}

static void rreq_overwritten(struct bt_conn *conn, uint16_t ranging_counter)
{
	printk("RAS ranging data %u overwritten\n", ranging_counter);
}

static const struct bt_rreq_cb rreq_cb = {
	.discovered = rreq_discovered,
	.subscribed = rreq_subscribed,
	.ranging_data = rreq_ranging_data,
	.overwritten = rreq_overwritten,
};
#endif

static void device_found(const bt_addr_le_t *addr, int8_t rssi, uint8_t type,
			 struct net_buf_simple *ad)
{
	char name[NAME_LEN] = {};
	int err;

	if (connection) {
		return;
	}

	/* We're only interested in connectable events */
	if (type != BT_GAP_ADV_TYPE_ADV_IND && type != BT_GAP_ADV_TYPE_ADV_DIRECT_IND) {
		return;
	}

#if defined(CONFIG_BT_RAS_RREQ)
	struct net_buf_simple_state state;
	bool has_ras = false;

	/* bt_data_parse() consumes the buffer, restore it for the name lookup */
	net_buf_simple_save(ad, &state);
	bt_data_parse(ad, ras_uuid_cb, &has_ras);
	net_buf_simple_restore(ad, &state);

	if (!has_ras) {
		return;
	}

	bt_data_parse(ad, data_cb, name);
#else
	bt_data_parse(ad, data_cb, name);

	if (strcmp(name, sample_str)) {
		return;
	}
#endif

	if (bt_le_scan_stop()) {
		return;
	}

	printk("Found device with name %s, connecting...\n", name);

	err = bt_conn_le_create(addr, BT_CONN_LE_CREATE_CONN, BT_LE_CONN_PARAM_DEFAULT,
				&connection);
	if (err) {
		printk("Create conn to %s failed (%u)\n", bt_addr_le_str(addr), err);
	}
}

struct bt_le_cs_create_config_params get_cs_config_params(void)
{
	/* Create config parameters that result in a limited number of CS steps per CS procedure.
	 * This is achieved by setting channel_map_repetition = 1 and only enabling a limited set
	 * of channels in the channel_map. This is required due to a limitation in the sample:
	 *	The reflector uses a single GATT write operation to transfer all of the step data
	 *	from one CS procedure to the initiator. This limits the amount of CS step data per
	 *	CS procedure that will allow the sample to function to 512 bytes.
	 * This method for limiting the amount of CS steps per CS procedure is chosen because it
	 * will result in the same number of CS steps regardless of controller capabilities.
	 * Other possible methods such as limiting the max_procedure_len in the procedure params
	 * would yield different number of CS steps per CS procedure depending on the
	 * timing parameters supported by the local and peer controller.
	 */
	struct bt_le_cs_create_config_params config_params = {
		.id = CS_CONFIG_ID,
		.mode = BT_CONN_LE_CS_MAIN_MODE_2_SUB_MODE_1,
		.min_main_mode_steps = 2,
		.max_main_mode_steps = 10,
		.main_mode_repetition = 0,
		.mode_0_steps = NUM_MODE_0_STEPS,
		.role = BT_CONN_LE_CS_ROLE_INITIATOR,
		.rtt_type = BT_CONN_LE_CS_RTT_TYPE_AA_ONLY,
		.cs_sync_phy = BT_CONN_LE_CS_SYNC_1M_PHY,
		.channel_map_repetition = 1,
		.channel_selection_type = BT_CONN_LE_CS_CHSEL_TYPE_3B,
		.ch3c_shape = BT_CONN_LE_CS_CH3C_SHAPE_HAT,
		.ch3c_jump = 2,
	};

	memset(config_params.channel_map, 0, 10);
	/* Enable 32 consecutive CS channels.
	 * Start at i = 26 since channels 23, 24 and 25 are disallowed by spec.
	 */
	for (uint8_t i = 26; i < 62; i++) {
		BT_LE_CS_CHANNEL_BIT_SET_VAL(config_params.channel_map, i, 1);
	}

	return config_params;
}

BT_CONN_CB_DEFINE(conn_cb) = {
	.connected = connected_cb,
	.disconnected = disconnected_cb,
	.security_changed = security_changed_cb,
	.le_cs_read_remote_capabilities_complete = remote_capabilities_cb,
	.le_cs_config_complete = config_create_cb,
	.le_cs_security_enable_complete = security_enable_cb,
	.le_cs_procedure_enable_complete = procedure_enable_cb,
	.le_cs_subevent_data_available = subevent_result_cb,
};

int main(void)
{
	int err;

	printk("Starting Channel Sounding Demo\n");

	/* Initialize the Bluetooth Subsystem */
	err = bt_enable(NULL);
	if (err) {
		printk("Bluetooth init failed (err %d)\n", err);
		return 0;
	}

#if defined(CONFIG_BT_RAS_RREQ)
	ARG_UNUSED(step_data_char_uuid);
	ARG_UNUSED(step_data_svc_uuid);

	err = bt_rreq_cb_register(&rreq_cb);
	if (err) {
		printk("bt_rreq_cb_register() returned err %d\n", err);
		return 0;
	}
#else
	err = bt_gatt_service_register(&step_data_gatt_service);
	if (err) {
		printk("bt_gatt_service_register() returned err %d\n", err);
		return 0;
	}
#endif

	err = bt_le_scan_start(BT_LE_SCAN_ACTIVE_CONTINUOUS, device_found);
	if (err) {
		printk("Scanning failed to start (err %d)\n", err);
		return 0;
	}

	k_sem_take(&sem_connected, K_FOREVER);

	const struct bt_le_cs_set_default_settings_param default_settings = {
		.enable_initiator_role = true,
		.enable_reflector_role = false,
		.cs_sync_antenna_selection = BT_LE_CS_ANTENNA_SELECTION_OPT_REPETITIVE,
		.max_tx_power = BT_HCI_OP_LE_CS_MAX_MAX_TX_POWER,
	};

	err = bt_le_cs_set_default_settings(connection, &default_settings);
	if (err) {
		printk("Failed to configure default CS settings (err %d)\n", err);
	}

	err = bt_conn_set_security(connection, BT_SECURITY_L2);
	if (err) {
		printk("Failed to encrypt connection (err %d)\n", err);
		return 0;
	}

	k_sem_take(&sem_acl_encryption_enabled, K_FOREVER);

#if defined(CONFIG_BT_RAS_RREQ)
	err = bt_rreq_discover(connection);
	if (err) {
		printk("Failed to start RAS discovery (err %d)\n", err);
		return 0;
	}

	k_sem_take(&sem_ras_discovered, K_FOREVER);
	if (ras_err) {
		return 0;
	}

	err = bt_rreq_subscribe(connection);
	if (err) {
		printk("Failed to subscribe to RAS (err %d)\n", err);
		return 0;
	}

	k_sem_take(&sem_ras_subscribed, K_FOREVER);
	if (ras_err) {
		return 0;
	}
#endif

	err = bt_le_cs_read_remote_supported_capabilities(connection);
	if (err) {
		printk("Failed to exchange CS capabilities (err %d)\n", err);
		return 0;
	}

	k_sem_take(&sem_remote_capabilities_obtained, K_FOREVER);

	struct bt_le_cs_create_config_params config_params = get_cs_config_params();

	err = bt_le_cs_create_config(connection, &config_params,
				     BT_LE_CS_CREATE_CONFIG_CONTEXT_LOCAL_AND_REMOTE);

	if (err) {
		printk("Failed to create CS config (err %d)\n", err);
		return 0;
	}

	k_sem_take(&sem_config_created, K_FOREVER);

	err = bt_le_cs_security_enable(connection);
	if (err) {
		printk("Failed to start CS Security (err %d)\n", err);
		return 0;
	}

	k_sem_take(&sem_cs_security_enabled, K_FOREVER);
	const struct bt_le_cs_set_procedure_parameters_param procedure_params = {
		.config_id = CS_CONFIG_ID,
		.max_procedure_len = 0xffff,
		.min_procedure_interval = 100,
		.max_procedure_interval = 100,
		.max_procedure_count = 0,
		/* Use a relatively large subevent_len to make sure the CS procedure
		 * will terminate due to running out of unused channels in the channel map
		 * (and channel map repetitions) in the first CS subevent of the CS procedure.
		 * This will limit the number of CS subevents per CS procedure to 1, which is
		 * required by the design of the sample.
		 */
		.min_subevent_len = 50000,
		.max_subevent_len = 50000,
		.tone_antenna_config_selection = BT_LE_CS_TONE_ANTENNA_CONFIGURATION_A1_B1,
		.phy = BT_LE_CS_PROCEDURE_PHY_1M,
		.tx_power_delta = 0x80,
		.preferred_peer_antenna = BT_LE_CS_PROCEDURE_PREFERRED_PEER_ANTENNA_1,
		.snr_control_initiator = BT_LE_CS_SNR_CONTROL_NOT_USED,
		.snr_control_reflector = BT_LE_CS_SNR_CONTROL_NOT_USED,
	};

	err = bt_le_cs_set_procedure_parameters(connection, &procedure_params);
	if (err) {
		printk("Failed to set procedure parameters (err %d)\n", err);
		return 0;
	}

	struct bt_le_cs_procedure_enable_param params = {
		.config_id = CS_CONFIG_ID,
		.enable = 1,
	};

	err = bt_le_cs_procedure_enable(connection, &params);
	if (err) {
		printk("Failed to enable CS procedures (err %d)\n", err);
		return 0;
	}

	while (true) {
#if defined(CONFIG_BT_RAS_RREQ)
		uint16_t local_counter;
		uint16_t diff;

		k_sem_take(&sem_procedure_done, K_FOREVER);

		/* An aborted subevent reports no steps, the stored steps are from an older one */
		if (latest_local_aborted || latest_num_steps_reported == 0) {
			printk("Procedure %u has no local steps, skipped\n",
			       latest_procedure_counter);
			continue;
		}

		local_counter = latest_procedure_counter & 0x0FFF;

		/* Drop peer records older than the local procedure (modulo 4096) */
		do {
			k_sem_take(&sem_data_received, K_FOREVER);
			diff = (local_counter - latest_peer_counter) & 0x0FFF;
		} while (diff != 0U && diff < 0x0800U);

		if (diff != 0U) {
			/* The peer record is newer: keep it for the next local procedure */
			printk("Peer data %u is ahead of local %u, local skipped\n",
			       latest_peer_counter, local_counter);
			k_sem_give(&sem_data_received);
			continue;
		}

		estimate_distance_ras(latest_local_steps, latest_step_data_len, latest_peer_body,
				      latest_peer_len, n_ap, BT_CONN_LE_CS_ROLE_INITIATOR,
				      peer_pbr_sounding);
#else
		k_sem_take(&sem_procedure_done, K_FOREVER);
		k_sem_take(&sem_data_received, K_FOREVER);

		estimate_distance(
			latest_local_steps, latest_step_data_len, latest_peer_steps,
			latest_step_data_len -
				NUM_MODE_0_STEPS *
					(sizeof(struct bt_hci_le_cs_step_data_mode_0_initiator) -
					 sizeof(struct bt_hci_le_cs_step_data_mode_0_reflector)),
			n_ap, BT_CONN_LE_CS_ROLE_INITIATOR);
#endif
	}

	return 0;
}
