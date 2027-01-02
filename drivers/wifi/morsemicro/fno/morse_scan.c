/*
 * Copyright 2025-2026 Morse Micro
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/minmax.h>
#include <zephyr/sys/util.h>

#include "morsemicro.h"

LOG_MODULE_DECLARE(wifi_morsemicro_fno, CONFIG_WIFI_LOG_LEVEL);

K_MSGQ_DEFINE_STATIC(scan_result_msgq, sizeof(struct wifi_scan_result),
		     MORSEMICRO_SCAN_RESULT_QUEUE_LEN, 4);

/* RSN Capabilities field bits for Management Frame Protection (IEEE 802.11, 9.4.2.24.4). */
#define MORSEMICRO_RSN_CAPA_MFPC BIT(7)
#define MORSEMICRO_RSN_CAPA_MFPR BIT(6)

#define RSN_ELEMENT_ID           48
#define RSN_MAX_AKM_SUITES       2
#define RSN_MAX_PAIRWISE_SUITES  2
#define RSN_SUITE_LEN            4
#define S1G_OPERATION_ELEMENT_ID 232

#define MORSEMICRO_RSNXE_CAPA_SAE_H2E BIT(5)
#define RSNXE_ELEMENT_ID              244

enum akm_suite_oui {
	AKM_SUITE_NONE = 0,
	AKM_SUITE_PSK = 0x000fac02,
	AKM_SUITE_SAE = 0x000fac08,
	AKM_SUITE_OWE = 0x000fac12,
};

struct rsn_information {
	uint32_t group_cipher_suite;
	uint32_t pairwise_cipher_suites[RSN_MAX_PAIRWISE_SUITES];
	uint32_t akm_suites[RSN_MAX_AKM_SUITES];
	uint16_t num_pairwise_cipher_suites;
	uint16_t num_akm_suites;
	uint16_t version;
	uint16_t rsn_capabilities;
};

struct s1g_operation {
	uint8_t operating_class;
	uint8_t operating_channel_width_mhz;
	uint8_t primary_channel_width_mhz;
	uint8_t operating_channel_number;
	uint8_t primary_channel_number;
};

struct s1g_operation_element {
	uint8_t type;
	uint8_t length;
	uint8_t channel_width;
	uint8_t operating_class;
	uint8_t primary_channel_number;
	uint8_t channel_center_freq;
	uint8_t basic_s1g_mcs_nss_set[2];
} __packed;

static int morse_parse_scan_params(const struct wifi_scan_params *params,
				   char ssid[static MMFNO_WLAN_SSID_MAXLEN + 1])
{
	memset(ssid, 0, MMFNO_WLAN_SSID_MAXLEN + 1);

	if (params == NULL) {
		return 0;
	}

	if (params->scan_type != WIFI_SCAN_TYPE_ACTIVE || params->dwell_time_active != 0 ||
	    params->dwell_time_passive != 0 || params->max_bss_cnt != 0 ||
	    params->band_chan[0].channel != 0) {
		return -ENOTSUP;
	}

	if (params->bands != 0U && (params->bands & BIT(WIFI_FREQ_BAND_SUB_1_GHZ)) == 0U) {
		return -ENOTSUP;
	}

	for (int i = 1; i < WIFI_MGMT_SCAN_SSID_FILT_MAX; i++) {
		if (params->ssids[i] != NULL && params->ssids[i][0] != '\0') {
			return -ENOTSUP;
		}
	}

	if (params->ssids[0] != NULL) {
		size_t len = strlen(params->ssids[0]);

		if (len > MMFNO_WLAN_SSID_MAXLEN) {
			return -EINVAL;
		}

		memcpy(ssid, params->ssids[0], len);
	}

	return 0;
}

int morse_mgmt_scan(const struct device *dev, struct net_if *iface, struct wifi_scan_params *params,
		    scan_result_cb_t cb)
{
	struct morse_data *data = dev->data;
	char ssid[MMFNO_WLAN_SSID_MAXLEN + 1];
	int ret;

	if (data == NULL) {
		return -EINVAL;
	}

	ret = morse_parse_scan_params(params, ssid);
	if (ret < 0) {
		return ret;
	}

	if (data->scan_cb != NULL) {
		return -EINPROGRESS;
	}

	if (morse_agent_invalid()) {
		return -EAGAIN;
	}

	if (!net_if_is_carrier_ok(iface)) {
		LOG_ERR("Carrier not ok");
		return -EIO;
	}

	memcpy(data->scan_ssid, ssid, sizeof(data->scan_ssid));
	data->scan_cb = cb;
	k_work_submit_to_queue(&data->workq, &data->scan_work);

	return 0;
}

static int morse_find_element(const uint8_t *elements, uint32_t elements_len, uint8_t element_id)
{
	uint32_t offset = 0;

	while ((offset + 2) <= elements_len) {
		uint8_t type = elements[offset];
		uint8_t length = elements[offset + 1];

		if (type == element_id) {
			if ((offset + 2 + length) > elements_len) {
				return -EINVAL;
			}

			return offset;
		}

		offset += 2 + length;
	}

	return -ENOENT;
}

/* Pulls a count-prefixed suite list and keeps at most max of its suites */
static int morse_pull_suite_list(struct net_buf_simple *buf, uint32_t *suites, uint16_t max,
				 uint16_t *num_suites)
{
	const uint8_t *list;
	uint16_t count;

	if (buf->len < sizeof(count)) {
		return -EINVAL;
	}

	count = net_buf_simple_pull_le16(buf);
	if (buf->len < count * RSN_SUITE_LEN) {
		return -EINVAL;
	}

	list = net_buf_simple_pull_mem(buf, count * RSN_SUITE_LEN);
	*num_suites = MIN(count, max);
	for (int i = 0; i < *num_suites; i++) {
		suites[i] = sys_get_be32(&list[i * RSN_SUITE_LEN]);
	}

	return 0;
}

static int morse_parse_rsn_information(const uint8_t *elements, uint32_t elements_len,
				       struct rsn_information *output)
{
	struct rsn_information info = {0};
	struct net_buf_simple buf;
	int ret;
	int offset = morse_find_element(elements, elements_len, RSN_ELEMENT_ID);

	memset(output, 0, sizeof(*output));

	if (offset < 0) {
		return offset;
	}

	/* morse_find_element() has checked that the element fits */
	net_buf_simple_init_with_data(&buf, (void *)&elements[offset + 2], elements[offset + 1]);
	if (buf.len < sizeof(uint16_t) + RSN_SUITE_LEN) {
		return -EINVAL;
	}

	info.version = net_buf_simple_pull_le16(&buf);
	info.group_cipher_suite = net_buf_simple_pull_be32(&buf);

	ret = morse_pull_suite_list(&buf, info.pairwise_cipher_suites, RSN_MAX_PAIRWISE_SUITES,
				    &info.num_pairwise_cipher_suites);
	if (ret != 0) {
		return ret;
	}

	ret = morse_pull_suite_list(&buf, info.akm_suites, RSN_MAX_AKM_SUITES,
				    &info.num_akm_suites);
	if (ret != 0) {
		return ret;
	}

	if (buf.len < sizeof(uint16_t)) {
		return -EINVAL;
	}

	info.rsn_capabilities = net_buf_simple_pull_le16(&buf);
	*output = info;
	return 0;
}

static int morse_parse_s1g_operation(const uint8_t *elements, uint32_t elements_len,
				     struct s1g_operation *output)
{
	const struct s1g_operation_element *s1g_op;
	int offset = morse_find_element(elements, elements_len, S1G_OPERATION_ELEMENT_ID);

	if (offset < 0) {
		return offset;
	}

	s1g_op = (const void *)(elements + offset);
	if (sizeof(*s1g_op) > ((size_t)s1g_op->length + 2)) {
		return -EINVAL;
	}

	output->operating_class = s1g_op->operating_class;
	output->operating_channel_number = s1g_op->channel_center_freq;
	output->operating_channel_width_mhz = ((s1g_op->channel_width >> 1) & 0x0f) + 1;
	output->primary_channel_number = s1g_op->primary_channel_number;
	output->primary_channel_width_mhz = 2 - (s1g_op->channel_width & 0x01);

	return 0;
}

static enum wifi_security_type morse_akm_to_security(const struct rsn_information *rsn)
{
	if (rsn->num_akm_suites == 0) {
		return WIFI_SECURITY_TYPE_NONE;
	}

	switch (rsn->akm_suites[0]) {
	case AKM_SUITE_NONE:
		return WIFI_SECURITY_TYPE_NONE;
	case AKM_SUITE_PSK:
		return WIFI_SECURITY_TYPE_PSK;
	case AKM_SUITE_SAE:
		return WIFI_SECURITY_TYPE_SAE;
	case AKM_SUITE_OWE:
		return WIFI_SECURITY_TYPE_OWE;
	default:
		return WIFI_SECURITY_TYPE_UNKNOWN;
	}
}

static bool morse_sae_h2e_advertised(const uint8_t *elements, uint32_t elements_len)
{
	int offset = morse_find_element(elements, elements_len, RSNXE_ELEMENT_ID);

	if (offset < 0 || elements[offset + 1] < 1) {
		return false;
	}

	return (elements[offset + 2] & MORSEMICRO_RSNXE_CAPA_SAE_H2E) != 0U;
}

static enum wifi_mfp_options morse_rsn_to_mfp(const struct rsn_information *rsn)
{
	if ((rsn->rsn_capabilities & MORSEMICRO_RSN_CAPA_MFPR) != 0U) {
		return WIFI_MFP_REQUIRED;
	}

	if ((rsn->rsn_capabilities & MORSEMICRO_RSN_CAPA_MFPC) != 0U) {
		return WIFI_MFP_OPTIONAL;
	}

	return WIFI_MFP_DISABLE;
}

static void morse_scan_result_to_wifi(const struct mmfno_scan_result *scan_result,
				      struct wifi_scan_result *out)
{
	struct wifi_scan_result scan = {0};
	struct s1g_operation s1g_op = {0};
	struct rsn_information rsn = {0};

	scan.ssid_length = min(strnlen(scan_result->ssid, sizeof(scan_result->ssid)),
			       (size_t)WIFI_SSID_MAX_LEN);
	memcpy(scan.ssid, scan_result->ssid, scan.ssid_length);
	scan.ssid[scan.ssid_length] = '\0';

	memcpy(scan.mac, scan_result->bssid.addr, sizeof(scan_result->bssid.addr));
	scan.mac_length = sizeof(scan_result->bssid.addr);

	scan.rssi = scan_result->rssi;

	scan.band = WIFI_FREQ_BAND_SUB_1_GHZ;

	if (morse_parse_s1g_operation(scan_result->ies, scan_result->ies_len, &s1g_op) == 0) {
		scan.channel = s1g_op.primary_channel_number;
	}

	morse_parse_rsn_information(scan_result->ies, scan_result->ies_len, &rsn);
	scan.security = morse_akm_to_security(&rsn);
	if (scan.security == WIFI_SECURITY_TYPE_SAE &&
	    morse_sae_h2e_advertised(scan_result->ies, scan_result->ies_len)) {
		scan.security = WIFI_SECURITY_TYPE_SAE_H2E;
	}

	scan.mfp = morse_rsn_to_mfp(&rsn);

	*out = scan;
}

static void morse_scan_result_deferred(struct k_work *work)
{
	struct wifi_scan_result scan;

	ARG_UNUSED(work);

	while (k_msgq_get(&scan_result_msgq, &scan, K_NO_WAIT) == 0) {
		struct morse_data *data = morse_get_data();

		if (morse_agent_invalid() || data->scan_cb == NULL) {
			continue;
		}

		data->scan_cb(data->iface, 0, &scan);
	}
}

static void morse_scan_result_handler(const struct mmfno_wlan_scan_result_event_args *event_args,
				      void *arg)
{
	struct morse_data *data = morse_get_data();
	struct wifi_scan_result scan;

	ARG_UNUSED(arg);

	morse_scan_result_to_wifi(&event_args->scan_result, &scan);
	if (k_msgq_put(&scan_result_msgq, &scan, K_NO_WAIT) != 0) {
		LOG_WRN("Scan result dropped");
		return;
	}

	k_work_submit_to_queue(&data->workq, &data->scan_result_work);
}

void morse_scan_finish(int status)
{
	struct morse_data *data = morse_get_data();
	scan_result_cb_t cb = data->scan_cb;

	if (cb == NULL) {
		return;
	}

	k_work_cancel_delayable(&data->scan_timeout_work);

	/* scan_cb blocks new scan requests while set */
	data->scan_cb = NULL;

	/* Wi-Fi L2 turns final NULL result into NET_EVENT_WIFI_SCAN_DONE */
	cb(data->iface, status, NULL);
}

static void morse_scan_done_deferred(struct k_work *work)
{
	struct morse_data *data = morse_get_data();

	ARG_UNUSED(work);

	if (morse_agent_invalid() || data->scan_cb == NULL) {
		return;
	}

	if (data->scan_done_args.status != MMFNO_STATUS_OK) {
		LOG_ERR("Scan finished with status %d", data->scan_done_args.status);
	}

	morse_scan_finish(data->scan_done_args.status == MMFNO_STATUS_OK ? 0 : -EIO);
}

static void morse_scan_done_handler(const struct mmfno_wlan_scan_done_event_args *event_args,
				    void *arg)
{
	struct morse_data *data = morse_get_data();

	ARG_UNUSED(arg);

	data->scan_done_args = *event_args;
	k_work_submit_to_queue(&data->workq, &data->scan_done_work);
}

static void morse_scan_timeout_work(struct k_work *work)
{
	ARG_UNUSED(work);

	LOG_WRN("Scan timed out");
	morse_scan_finish(-ETIMEDOUT);
}

static void morse_scan_work(struct k_work *work)
{
	struct mmfno *ctrl = morsemicro_fno_get_controller();
	struct morse_data *data = morse_get_data();
	const struct mmfno_wlan_scan_cmd_args cmd_args = {
		.ssid = data->scan_ssid,
	};
	enum mmfno_status status;

	ARG_UNUSED(work);

	if (morse_agent_invalid()) {
		morse_scan_finish(-EIO);
		return;
	}

	status = mmfno_wlan_scan(ctrl, &cmd_args);
	if (status != MMFNO_STATUS_OK) {
		LOG_ERR("mmfno_wlan_scan: %d", status);
		morse_scan_finish(-EIO);
		return;
	}

	/* Results arrive via the scan_result/scan_done events. */
	k_work_reschedule_for_queue(&data->workq, &data->scan_timeout_work,
				    K_MSEC(CONFIG_WIFI_MORSEMICRO_FNO_SCAN_TIMEOUT));
}

void morse_scan_init(void)
{
	struct mmfno *ctrl = morsemicro_fno_get_controller();
	struct morse_data *data = morse_get_data();

	k_work_init(&data->scan_work, morse_scan_work);
	k_work_init_delayable(&data->scan_timeout_work, morse_scan_timeout_work);
	k_work_init(&data->scan_result_work, morse_scan_result_deferred);
	k_work_init(&data->scan_done_work, morse_scan_done_deferred);

	mmfno_register_wlan_scan_result_event_handler(ctrl, morse_scan_result_handler, NULL);
	mmfno_register_wlan_scan_done_event_handler(ctrl, morse_scan_done_handler, NULL);
}
