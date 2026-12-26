/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
 * SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Station management: the scan and join state machines and the status query.
 * They run on the driver thread, stepped by management requests, replies to
 * their control requests, firmware events and their deadlines.
 */

#include <string.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/dhcpv4.h>
#include <zephyr/random/random.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include "airoc.h"

LOG_MODULE_DECLARE(airoc, CONFIG_WIFI_LOG_LEVEL);

#define AIROC_SCAN_TIMEOUT     K_SECONDS(15)
#define AIROC_JOIN_TIMEOUT     K_SECONDS(8)
/* Frames get through some milliseconds after the firmware reports the join. */
#define AIROC_JOIN_SETTLE_TIME K_MSEC(20)
#define AIROC_JOIN_TRIES       3U
/* The firmware gives up on a key handshake that makes no progress for this long. */
#define AIROC_KEY_TIMEOUT_MS   2500U

#define AIROC_SEEN_LINK BIT(0)
#define AIROC_SEEN_KEYS BIT(1)
#define AIROC_SEEN_SSID BIT(2) /* the firmware reports the join done */

#define AIROC_EV_STATUS_NO_NETWORK  3U
#define AIROC_EV_STATUS_UNSOLICITED 6U
#define AIROC_EV_STATUS_PARTIAL     8U
#define AIROC_EV_FLAG_LINK          BIT(0)
/* Key handshake states and the reason for a handshake timeout */
#define AIROC_SUP_KEYED            6U
#define AIROC_SUP_TIMEOUT          7U
#define AIROC_SUP_WAIT_M3          8U
#define AIROC_SUP_REASON_TMO       15U

#define AIROC_WSEC_TKIP     2U
#define AIROC_WSEC_AES      4U
#define AIROC_WPA_AUTH_PSK  0x4U
#define AIROC_WPA2_AUTH_PSK 0x80U
#define AIROC_WPA3_AUTH_SAE 0x40000U
#define AIROC_AUTH_SAE      3U

/* Scan request fields */
#define AIROC_ESCAN_VERSION  0U
#define AIROC_ESCAN_ACTION   4U
#define AIROC_ESCAN_SYNC_ID  6U
#define AIROC_ESCAN_SSID     8U /* length, then the name */
#define AIROC_ESCAN_BSSID    44U
#define AIROC_ESCAN_BSS_TYPE 50U
#define AIROC_ESCAN_TYPE     51U
#define AIROC_ESCAN_TIMES    52U /* probe count and three dwell times */
#define AIROC_ESCAN_START    1U
#define AIROC_ESCAN_ABORT    3U

/* Join parameters after the SSID of AIROC_C_SET_SSID: one BSSID, then channels */
#define AIROC_ASSOC_BSSID     0U
#define AIROC_ASSOC_BSSID_CNT 6U /* left 0 */
#define AIROC_ASSOC_CHAN_CNT  8U
#define AIROC_ASSOC_CHANSPEC  12U
#define AIROC_ASSOC_LEN       14U

/* Scan result event header, and fields of the network found after it */
#define AIROC_ESCAN_RES_SYNC_ID 8U
#define AIROC_ESCAN_RES_LEN     12U
#define AIROC_BSS_BSSID         8U
#define AIROC_BSS_CAP           16U
#define AIROC_BSS_SSID_LEN      18U
#define AIROC_BSS_SSID          19U
#define AIROC_BSS_CHANSPEC      72U
#define AIROC_BSS_RSSI          78U
#define AIROC_BSS_IE_OFF        116U
#define AIROC_BSS_IE_LEN        120U
#define AIROC_BSS_LEN           128U

/* Channel specification: channel in bits 7:0, sideband in 10:8, bandwidth in 13:11 */
#define AIROC_CHSPEC_SB(s) (((s) >> 8) & 0x7U)
#define AIROC_CHSPEC_BW(s) ((s) & 0x3800U)
#define AIROC_CHSPEC_BW_20 0x1000U
#define AIROC_CHSPEC_BW_40 0x1800U
#define AIROC_CHSPEC_BW_80 0x2000U
#define AIROC_CHSPEC_6G(s) (((s) & 0xC000U) == 0x8000U)
#define AIROC_CHSPEC_BAND_5G 0xC000U
#define AIROC_CHSPEC_BAND_6G 0x8000U

/* Scan */

struct airoc_scan_arg {
	struct wifi_scan_params *params;
	scan_result_cb_t cb;
};

static void airoc_join_scan_result(const struct device *dev, const struct wifi_scan_result *res);
static void airoc_join_scanned(const struct device *dev, int status);

/* A chip with more than 2.4 GHz scans before a join to a band without a channel. */
#define AIROC_BAND_SCAN                                                                            \
	(IS_ENABLED(CONFIG_WIFI_HAS_5_GHZ) || IS_ENABLED(CONFIG_WIFI_HAS_6_GHZ))

/* A scan without a callback is the one a WPA auto or band join runs. */
static bool airoc_scan_for_join(const struct airoc_scan *scan)
{
	return (IS_ENABLED(CONFIG_WIFI_AIROC_HOST_WPA_AUTO) ||
		(IS_ENABLED(CONFIG_WIFI_AIROC_HOST_JOIN_PARAMS) && AIROC_BAND_SCAN)) &&
	       scan->cb == NULL;
}

static void airoc_scan_send(const struct device *dev, uint16_t action, bool passive);

static void airoc_scan_end(const struct device *dev, int status)
{
	struct airoc_data *data = dev->data;

	data->scan.state = AIROC_SCAN_IDLE;
	if (airoc_scan_for_join(&data->scan)) {
		airoc_join_scanned(dev, status);
	} else {
		data->scan.cb(data->iface, status, NULL);
	}
}

static void airoc_scan_ctl_done(const struct device *dev, struct airoc_ctl *ctl)
{
	struct airoc_data *data = dev->data;

	if (data->scan.state == AIROC_SCAN_ABORT && ctl->status == 0 &&
	    sys_get_le16(&data->scan.params[AIROC_ESCAN_ACTION]) == AIROC_ESCAN_START) {
		/* Given up while it started: stop it in the firmware too. */
		airoc_scan_send(dev, AIROC_ESCAN_ABORT, false);
	} else if (data->scan.state == AIROC_SCAN_ABORT) {
		airoc_scan_end(dev, -ETIMEDOUT);
	} else if (ctl->status != 0) {
		airoc_scan_end(dev, ctl->status);
	} else {
		data->scan.state = AIROC_SCAN_RUN;
		data->scan.deadline = sys_timepoint_calc(AIROC_SCAN_TIMEOUT);
	}
}

/* Start or abort a scan of all channels, for the network of the join or any network. */
static void airoc_scan_send(const struct device *dev, uint16_t action, bool passive)
{
	struct airoc_data *data = dev->data;
	struct airoc_scan *scan = &data->scan;
	uint8_t *p = scan->params;

	memset(p, 0, sizeof(scan->params));
	sys_put_le32(1, &p[AIROC_ESCAN_VERSION]);
	sys_put_le16(action, &p[AIROC_ESCAN_ACTION]);
	sys_put_le16(scan->sync_id, &p[AIROC_ESCAN_SYNC_ID]);
	if (airoc_scan_for_join(scan)) {
		/* Asks for it by name, so a hidden network answers too. */
		sys_put_le32(data->join.ssid_len, &p[AIROC_ESCAN_SSID]);
		memcpy(&p[AIROC_ESCAN_SSID + 4U], data->join.ssid, data->join.ssid_len);
	}
	memset(&p[AIROC_ESCAN_BSSID], 0xFF, WIFI_MAC_ADDR_LEN); /* any BSSID */
	p[AIROC_ESCAN_BSS_TYPE] = 2;                            /* any BSS type */
	p[AIROC_ESCAN_TYPE] = passive ? 1U : 0U;
	memset(&p[AIROC_ESCAN_TIMES], 0xFF, 16); /* -1: the defaults */
	scan->ctl = (struct airoc_ctl){
		.iovar = "escan",
		.set = true,
		.buf = p,
		.len = sizeof(scan->params),
		.done = airoc_scan_ctl_done,
	};
	airoc_ctl_submit(dev, &scan->ctl);
}

static int airoc_scan_request(const struct device *dev, const struct airoc_scan_arg *arg)
{
	struct airoc_data *data = dev->data;
	struct airoc_scan *scan = &data->scan;

	if (scan->state != AIROC_SCAN_IDLE ||
	    (data->join.state != AIROC_JOIN_IDLE && data->join.state != AIROC_JOIN_UP)) {
		return -EBUSY;
	}
	scan->cb = arg->cb;
	scan->sync_id++;
	memset(scan->seen, 0, sizeof(scan->seen));
	scan->state = AIROC_SCAN_START;
	airoc_scan_send(dev, AIROC_ESCAN_START,
			arg->params != NULL && arg->params->scan_type == WIFI_SCAN_TYPE_PASSIVE);

	return 0;
}

/* Give up a scan. It ends with -ETIMEDOUT once the firmware has stopped it. */
static void airoc_scan_abort(const struct device *dev)
{
	struct airoc_data *data = dev->data;

	if (data->scan.state == AIROC_SCAN_RUN) {
		data->scan.state = AIROC_SCAN_ABORT;
		airoc_scan_send(dev, AIROC_ESCAN_ABORT, false);
	} else if (data->scan.state == AIROC_SCAN_START) {
		data->scan.state = AIROC_SCAN_ABORT;
	} else {
		/* Idle, or stopping already */
	}
}

/* Security of a network from the privacy bit and the elements of its beacon. */
static enum wifi_security_type airoc_bss_security(uint16_t cap, const uint8_t *ie, size_t len)
{
	static const uint8_t wpa_oui[] = {0x00, 0x50, 0xF2, 0x01};
	bool psk = false, psk256 = false, sae = false, eap = false, wpa = false;

	for (; len >= 2U && len >= 2U + ie[1]; len -= 2U + ie[1], ie += 2U + ie[1]) {
		const uint8_t *p = &ie[2];
		size_t n = ie[1];
		size_t akms;

		if (ie[0] == 221U && n >= 4U && memcmp(p, wpa_oui, 4) == 0) {
			wpa = true;
		}
		/* RSN: version, group cipher, pairwise ciphers, then the key managements */
		if (ie[0] != 48U || n < 8U || n < 10U + 4U * sys_get_le16(&p[6])) {
			continue;
		}
		p += 8U + 4U * sys_get_le16(&p[6]);
		akms = sys_get_le16(p);
		n -= (size_t)(p - &ie[2]) + 2U;
		for (p += 2; akms > 0U && n >= 4U; akms--, n -= 4U, p += 4) {
			psk = psk || p[3] == 2U;
			psk256 = psk256 || p[3] == 6U;
			sae = sae || p[3] == 8U;
			eap = eap || p[3] == 1U || p[3] == 5U;
		}
	}
	if (sae) {
		return psk ? WIFI_SECURITY_TYPE_WPA_AUTO_PERSONAL : WIFI_SECURITY_TYPE_SAE;
	}
	if (psk || psk256) {
		return psk ? WIFI_SECURITY_TYPE_PSK : WIFI_SECURITY_TYPE_PSK_SHA256;
	}
	if (eap) {
		return WIFI_SECURITY_TYPE_EAP;
	}
	if (wpa) {
		return WIFI_SECURITY_TYPE_WPA_PSK;
	}

	return ((cap & BIT(4)) != 0U) ? WIFI_SECURITY_TYPE_WEP : WIFI_SECURITY_TYPE_NONE;
}

/* Control channel and band of a channel specification. */
static void airoc_chanspec(uint16_t spec, uint8_t *chan, uint8_t *band)
{
	uint32_t centre = spec & 0xFFU;

	/* A wide channel is given by its centre; the sideband picks the control channel. */
	if (AIROC_CHSPEC_BW(spec) == AIROC_CHSPEC_BW_40) {
		*chan = (uint8_t)(centre - 2U + 4U * AIROC_CHSPEC_SB(spec));
	} else if (AIROC_CHSPEC_BW(spec) == AIROC_CHSPEC_BW_80) {
		*chan = (uint8_t)(centre - 6U + 4U * AIROC_CHSPEC_SB(spec));
	} else {
		*chan = (uint8_t)centre;
	}
	if (AIROC_CHSPEC_6G(spec)) {
		*band = WIFI_FREQ_BAND_6_GHZ;
	} else {
		*band = (*chan <= 14U) ? WIFI_FREQ_BAND_2_4_GHZ : WIFI_FREQ_BAND_5_GHZ;
	}
}

/* Channel specification of a 20 MHz channel */
static uint16_t airoc_chanspec_20(uint8_t chan, uint8_t band)
{
	uint16_t spec = chan | AIROC_CHSPEC_BW_20;

	if (IS_ENABLED(CONFIG_WIFI_HAS_6_GHZ) && band == WIFI_FREQ_BAND_6_GHZ) {
		spec |= AIROC_CHSPEC_BAND_6G;
	} else if (chan > 14U) {
		spec |= AIROC_CHSPEC_BAND_5G;
	} else {
		/* The 2.4 GHz band is 0. */
	}

	return spec;
}

/* One scan result event: a header with the scan id, then the network found. */
static void airoc_scan_result(const struct device *dev, const struct airoc_event *ev)
{
	struct airoc_data *data = dev->data;
	struct wifi_scan_result res = {0};
	const uint8_t *b = ev->data + AIROC_ESCAN_RES_LEN;
	size_t len = ev->len;
	uint32_t ie_off, ie_len;

	if (len < AIROC_ESCAN_RES_LEN + AIROC_BSS_LEN ||
	    sys_get_le16(&ev->data[AIROC_ESCAN_RES_SYNC_ID]) != data->scan.sync_id) {
		return;
	}
	/* The firmware reports a network once for each frame it hears from it. */
	for (size_t i = 0; i < AIROC_SCAN_SEEN; i++) {
		if (memcmp(data->scan.seen[i], &b[AIROC_BSS_BSSID], WIFI_MAC_ADDR_LEN) == 0) {
			return;
		}
	}
	memcpy(data->scan.seen[data->scan.seen_next++ % AIROC_SCAN_SEEN], &b[AIROC_BSS_BSSID],
	       WIFI_MAC_ADDR_LEN);
	len -= AIROC_ESCAN_RES_LEN;
	res.ssid_length = MIN(b[AIROC_BSS_SSID_LEN], WIFI_SSID_MAX_LEN);
	memcpy(res.ssid, &b[AIROC_BSS_SSID], res.ssid_length);
	memcpy(res.mac, &b[AIROC_BSS_BSSID], WIFI_MAC_ADDR_LEN);
	res.mac_length = WIFI_MAC_ADDR_LEN;
	res.rssi = (int8_t)CLAMP((int16_t)sys_get_le16(&b[AIROC_BSS_RSSI]), INT8_MIN, INT8_MAX);
	airoc_chanspec(sys_get_le16(&b[AIROC_BSS_CHANSPEC]), &res.channel, &res.band);
	ie_off = sys_get_le16(&b[AIROC_BSS_IE_OFF]);
	ie_len = sys_get_le32(&b[AIROC_BSS_IE_LEN]);
	if (ie_off > len || ie_len > len - ie_off) {
		ie_off = 0;
		ie_len = 0;
	}
	res.security = airoc_bss_security(sys_get_le16(&b[AIROC_BSS_CAP]), &b[ie_off], ie_len);
	if (IS_ENABLED(CONFIG_WIFI_AIROC_HOST_SCAN_CACHE)) {
		airoc_cache_add(dev, &res);
	}
	if (airoc_scan_for_join(&data->scan)) {
		airoc_join_scan_result(dev, &res);
	} else {
		data->scan.cb(data->iface, 0, &res);
	}
}

/* Join */

static void airoc_join_ctl_done(const struct device *dev, struct airoc_ctl *ctl);
static void airoc_join_scan(const struct device *dev);

static void airoc_join_ctl(const struct device *dev, uint32_t cmd, const char *iovar, size_t len)
{
	struct airoc_data *data = dev->data;
	struct airoc_join *join = &data->join;

	join->ctl = (struct airoc_ctl){
		.cmd = cmd,
		.iovar = iovar,
		.set = true,
		.buf = join->val.raw,
		.len = (uint16_t)len,
		.done = airoc_join_ctl_done,
	};
	airoc_ctl_submit(dev, &join->ctl);
}

/* The join is over: report how it went and go idle. */
static void airoc_join_end(const struct device *dev)
{
	struct airoc_data *data = dev->data;
	struct airoc_join *join = &data->join;

	join->state = AIROC_JOIN_IDLE;
	memset(join->key, 0, sizeof(join->key));
	if (join->was_up) {
		net_if_dormant_on(data->iface);
		wifi_mgmt_raise_disconnect_result_event(data->iface, join->status);
	} else {
		wifi_mgmt_raise_connect_result_event(data->iface, join->status);
		/* A disconnect that was accepted gets its result too. */
		if (join->user_left) {
			wifi_mgmt_raise_disconnect_result_event(data->iface,
								WIFI_REASON_DISCONN_USER_REQUEST);
		}
	}
}

/* Leave the network now. No control request is in flight. */
static void airoc_join_disassoc(const struct device *dev, int status)
{
	struct airoc_data *data = dev->data;
	struct airoc_join *join = &data->join;

	join->status = status;
	if (airoc_is_dead(data)) {
		airoc_join_end(dev);
		return;
	}
	join->state = AIROC_JOIN_LEAVE;
	airoc_join_ctl(dev, AIROC_C_DISASSOC, NULL, 0);
}

/* Leave the network, after the control request in flight if there is one. */
static void airoc_join_leave(const struct device *dev, int status)
{
	struct airoc_data *data = dev->data;
	struct airoc_join *join = &data->join;

	if (join->state == AIROC_JOIN_CONFIG || join->state == AIROC_JOIN_RETRY) {
		join->status = status;
		join->state = AIROC_JOIN_ABORT;
	} else {
		/* Otherwise its scan keeps the next scan or join waiting. */
		if (join->state == AIROC_JOIN_SCAN) {
			airoc_scan_abort(dev);
		}
		airoc_join_disassoc(dev, status);
	}
}

/* Settings of a join, sent in this order */
enum airoc_join_step {
	AIROC_STEP_INFRA,
	AIROC_STEP_AUTH,
	AIROC_STEP_WSEC,
	AIROC_STEP_SUP_WPA,
	AIROC_STEP_SUP_EAPVER,
	AIROC_STEP_SUP_TMO,
	AIROC_STEP_PMK,
	AIROC_STEP_KEY,
	AIROC_STEP_MFP,
	AIROC_STEP_WPA_AUTH,
	AIROC_STEP_SSID,
};

/*
 * The MFP setting of a join, in the values of enum wifi_mfp_options, which the
 * firmware takes too. SAE needs MFP, and WPA-PSK and open joins cannot have it.
 */
static uint8_t airoc_join_mfp(const struct airoc_join *join)
{
	if (join->security == WIFI_SECURITY_TYPE_SAE) {
		return WIFI_MFP_REQUIRED;
	}
	if (join->security == WIFI_SECURITY_TYPE_NONE ||
	    join->security == WIFI_SECURITY_TYPE_WPA_PSK) {
		return WIFI_MFP_DISABLE;
	}
	/*
	 * With MFP capable, the CYW55500 firmware often stalls a join until it is
	 * retried. Why is not known, so optional stays off there.
	 */
	if (IS_ENABLED(CONFIG_CYW55500) && join->mfp == WIFI_MFP_OPTIONAL) {
		return WIFI_MFP_DISABLE;
	}

	return join->mfp;
}

/*
 * Fill in setting number step of a join. Returns false for a setting the
 * security type does not need.
 */
static bool airoc_join_setting(struct airoc_join *join, uint32_t *cmd, const char **iovar,
			       size_t *len)
{
	bool keyed = join->security != WIFI_SECURITY_TYPE_NONE;
	bool sae = join->security == WIFI_SECURITY_TYPE_SAE;
	bool wpa = join->security == WIFI_SECURITY_TYPE_WPA_PSK;
	uint32_t val = 0;

	*iovar = NULL;
	*len = sizeof(uint32_t);
	memset(&join->val, 0, sizeof(join->val));
	switch (join->step) {
	case AIROC_STEP_INFRA:
		*cmd = AIROC_C_SET_INFRA;
		val = 1;
		break;
	case AIROC_STEP_AUTH:
		*cmd = AIROC_C_SET_AUTH;
		val = sae ? AIROC_AUTH_SAE : 0U;
		break;
	case AIROC_STEP_WSEC:
		*cmd = AIROC_C_SET_WSEC;
		if (keyed) {
			val = wpa ? (AIROC_WSEC_TKIP | AIROC_WSEC_AES) : AIROC_WSEC_AES;
		}
		break;
	/* The next three take the index of the BSS, 0, before the value. */
	case AIROC_STEP_SUP_WPA:
		/* The firmware does the key handshake. */
		*iovar = "bsscfg:sup_wpa";
		*len = 2U * sizeof(uint32_t);
		join->val.word[1] = sys_cpu_to_le32(keyed ? 1U : 0U);
		return true;
	case AIROC_STEP_SUP_EAPVER:
		/* It takes any EAPOL version from the access point. */
		*iovar = "bsscfg:sup_wpa2_eapver";
		*len = 2U * sizeof(uint32_t);
		join->val.word[1] = sys_cpu_to_le32(UINT32_MAX);
		return keyed;
	case AIROC_STEP_SUP_TMO:
		*iovar = "bsscfg:sup_wpa_tmo";
		*len = 2U * sizeof(uint32_t);
		join->val.word[1] = sys_cpu_to_le32(AIROC_KEY_TIMEOUT_MS);
		return keyed;
	case AIROC_STEP_PMK: {
		uint8_t rnd[WIFI_PSK_MAX_LEN / 2U];

		if (!sae) {
			return false;
		}
		/*
		 * On an SAE join to a network without SAE, the firmware falls back to WPA2
		 * with the passphrase it last got. A random one here makes that fail.
		 */
		*cmd = AIROC_C_SET_WSEC_PMK;
		if (!IS_ENABLED(CONFIG_CSPRNG_ENABLED) || sys_csrand_get(rnd, sizeof(rnd)) != 0) {
			/* A WPA2 access point with the same SSID must not guess it. */
			LOG_WRN_ONCE("no CSPRNG, SAE joins can fall back to WPA2");
			sys_rand_get(rnd, sizeof(rnd));
		}
		(void)bin2hex(rnd, sizeof(rnd), (char *)&join->val.raw[4], 2U * sizeof(rnd) + 1U);
		sys_put_le16(2U * sizeof(rnd), &join->val.raw[0]);
		sys_put_le16(1U, &join->val.raw[2]);
		*len = 4U + WIFI_PSK_MAX_LEN;
		return true;
	}
	case AIROC_STEP_KEY:
		/* Both key formats start with the length; the passphrase one adds a flag. */
		sys_put_le16(join->key_len, &join->val.raw[0]);
		if (sae) {
			*iovar = "sae_password";
			memcpy(&join->val.raw[2], join->key, join->key_len);
			*len = 2U + WIFI_SAE_PSWD_MAX_LEN;
		} else {
			*cmd = AIROC_C_SET_WSEC_PMK;
			sys_put_le16(1, &join->val.raw[2]);
			memcpy(&join->val.raw[4], join->key, join->key_len);
			*len = 4U + WIFI_PSK_MAX_LEN;
		}
		return keyed;
	case AIROC_STEP_MFP:
		/* Sent on every join, so an earlier SAE join does not leave it required. */
		*iovar = "mfp";
		val = airoc_join_mfp(join);
		break;
	case AIROC_STEP_WPA_AUTH:
		*cmd = AIROC_C_SET_WPA_AUTH;
		if (keyed) {
			val = sae ? AIROC_WPA3_AUTH_SAE
				  : (wpa ? AIROC_WPA_AUTH_PSK : AIROC_WPA2_AUTH_PSK);
		}
		break;
	case AIROC_STEP_SSID:
	default:
		/* The network name starts the join. */
		*cmd = AIROC_C_SET_SSID;
		val = join->ssid_len;
		memcpy(&join->val.raw[4], join->ssid, join->ssid_len);
		*len = sizeof(uint32_t) + WIFI_SSID_MAX_LEN;
		if (IS_ENABLED(CONFIG_WIFI_AIROC_HOST_JOIN_PARAMS) && join->pin) {
			/* Then the BSSID and a 20 MHz channel */
			uint8_t *a = &join->val.raw[*len];

			/* join->bssid holds the access point of an attempt that got a link. */
			memset(&a[AIROC_ASSOC_BSSID], 0xFF, WIFI_MAC_ADDR_LEN);
			if (join->pin_bssid) {
				memcpy(&a[AIROC_ASSOC_BSSID], join->bssid, WIFI_MAC_ADDR_LEN);
			}
			if (join->channel != WIFI_CHANNEL_ANY) {
				sys_put_le32(1U, &a[AIROC_ASSOC_CHAN_CNT]);
				sys_put_le16(airoc_chanspec_20(join->channel, join->band),
					     &a[AIROC_ASSOC_CHANSPEC]);
			}
			*len += AIROC_ASSOC_LEN;
		}
		break;
	}
	join->val.word[0] = sys_cpu_to_le32(val);

	return true;
}

/* Send the setting of the current step, or the next one that applies. */
static void airoc_join_config(const struct device *dev)
{
	struct airoc_data *data = dev->data;
	struct airoc_join *join = &data->join;
	const char *iovar;
	uint32_t cmd = 0;
	size_t len;

	while (!airoc_join_setting(join, &cmd, &iovar, &len)) {
		join->step++;
	}
	if (join->step == AIROC_STEP_PMK || join->step == AIROC_STEP_KEY) {
		/*
		 * The firmware can lose a key that comes right behind another request.
		 * A 1 ms sleep is simpler than another state.
		 */
		k_msleep(1);
	}
	join->state = AIROC_JOIN_CONFIG;
	airoc_join_ctl(dev, cmd, iovar, len);
}

/* This attempt did not get there: leave what there is of it and try again. */
static void airoc_join_retry(const struct device *dev, int status)
{
	struct airoc_data *data = dev->data;
	struct airoc_join *join = &data->join;
	bool last = false;

	/* The end of the join cutting an attempt short says less than an earlier failure. */
	if (status != WIFI_STATUS_CONN_TIMEOUT) {
		join->status = status;
	}
	if (join->tries_left > 0U) {
		join->tries_left--;
		last = join->tries_left == 0U;
	}
	/* A retry does not fix a wrong passphrase or find a missing access point asked for. */
	if (sys_timepoint_expired(join->end) || status == WIFI_STATUS_CONN_WRONG_PASSWORD ||
	    (join->pin_asked && status == WIFI_STATUS_CONN_AP_NOT_FOUND) || last) {
		airoc_join_leave(dev, join->status);
		return;
	}
	LOG_DBG("join attempt failed: %d", status);
	if (IS_ENABLED(CONFIG_WIFI_AIROC_HOST_SCAN_CACHE) && join->cached) {
		/*
		 * The cache was wrong or old: scan, then send every setting again. The
		 * request named no access point, so the scan counts any of the network.
		 */
		join->cached = false;
		airoc_cache_drop(dev);
		join->pin = false;
		join->pin_bssid = false;
		join->channel = WIFI_CHANNEL_ANY;
		join->band = WIFI_FREQ_BAND_UNKNOWN;
		join->step = AIROC_STEP_INFRA;
	}
	join->state = AIROC_JOIN_RETRY;
	airoc_join_ctl(dev, AIROC_C_DISASSOC, NULL, 0);
}

static void airoc_join_ctl_done(const struct device *dev, struct airoc_ctl *ctl)
{
	struct airoc_data *data = dev->data;
	struct airoc_join *join = &data->join;

	switch (join->state) {
	case AIROC_JOIN_CONFIG:
		/* Not every firmware has the handshake timeout, or MFP. Some joins need MFP. */
		if (ctl->status != 0 && join->step != AIROC_STEP_SUP_TMO &&
		    (join->step != AIROC_STEP_MFP || airoc_join_mfp(join) == WIFI_MFP_REQUIRED)) {
			airoc_join_disassoc(dev, WIFI_STATUS_CONN_FAIL);
		} else if (join->step < AIROC_STEP_SSID) {
			join->step++;
			airoc_join_config(dev);
		} else {
			join->seen = 0;
			join->state = AIROC_JOIN_ASSOC;
			join->deadline = sys_timepoint_calc(AIROC_JOIN_TIMEOUT);
			if (sys_timepoint_cmp(join->end, join->deadline) < 0) {
				join->deadline = join->end;
			}
		}
		break;
	case AIROC_JOIN_RETRY:
		if (IS_ENABLED(CONFIG_WIFI_AIROC_HOST_SCAN_CACHE) &&
		    join->step == AIROC_STEP_INFRA) {
			/* The cache led nowhere: look again. */
			airoc_join_scan(dev);
			break;
		}
		join->step = AIROC_STEP_SSID;
		airoc_join_config(dev);
		break;
	case AIROC_JOIN_ABORT:
		airoc_join_disassoc(dev, join->status);
		break;
	case AIROC_JOIN_LEAVE:
		airoc_join_end(dev);
		break;
	default:
		break;
	}
}

/*
 * A scan finds the access point to pin the join to, and for WPA auto the
 * security. No scan or control request is in flight.
 */
static void airoc_join_scan(const struct device *dev)
{
	static const struct airoc_scan_arg join_scan; /* no callback */
	struct airoc_data *data = dev->data;
	struct airoc_join *join = &data->join;

	if (join->auto_sec) {
		join->security = WIFI_SECURITY_TYPE_UNKNOWN;
	}
	memset(&join->val, 0, sizeof(join->val));
	join->state = AIROC_JOIN_IDLE; /* the scan request checks it */
	(void)airoc_scan_request(dev, &join_scan);
	join->state = AIROC_JOIN_SCAN;
}

static int airoc_join_request(const struct device *dev, const struct wifi_connect_req_params *p)
{
	struct airoc_data *data = dev->data;
	struct airoc_join *join = &data->join;
	static const uint8_t any[WIFI_MAC_ADDR_LEN];
	bool bssid = memcmp(p->bssid, any, sizeof(any)) != 0;
	/* Zeroed parameters name channel 0, which no channel has: it means any. */
	bool channel = p->channel != WIFI_CHANNEL_ANY && p->channel != 0U;
	/*
	 * A band without a channel needs a scan for an access point in it. A chip
	 * with only 2.4 GHz keeps to it anyway, which is what zeroed parameters ask.
	 */
	bool band_scan = AIROC_BAND_SCAN && !channel && p->band != WIFI_FREQ_BAND_UNKNOWN;
	bool refuse;
	const uint8_t *key = p->psk;
	size_t key_len = p->psk_length;
	size_t key_max = WIFI_PSK_MAX_LEN;

	if (join->state != AIROC_JOIN_IDLE || data->scan.state != AIROC_SCAN_IDLE) {
		return -EBUSY;
	}
	if (p->psk_is_pbkdf2 || p->ft_used || p->ssid_protection != 0U) {
		return -ENOTSUP;
	}
	if ((p->timeout < 0 && p->timeout != SYS_FOREVER_MS) || p->mfp > WIFI_MFP_REQUIRED) {
		return -EINVAL;
	}
	/* No MFP without CCMP */
	if (p->mfp == WIFI_MFP_REQUIRED &&
	    (p->security == WIFI_SECURITY_TYPE_NONE || p->security == WIFI_SECURITY_TYPE_WPA_PSK)) {
		return -ENOTSUP;
	}
	switch (p->security) {
	case WIFI_SECURITY_TYPE_NONE:
		key_len = 0;
		break;
	case WIFI_SECURITY_TYPE_SAE:
		/* The CYW55500 firmware leaves the SAE handshake to the host. */
		if (IS_ENABLED(CONFIG_CYW55500)) {
			return -ENOTSUP;
		}
		key_max = WIFI_SAE_PSWD_MAX_LEN;
		if (p->sae_password != NULL) {
			key = p->sae_password;
			key_len = p->sae_password_length;
		}
		__fallthrough;
	case WIFI_SECURITY_TYPE_PSK:
	case WIFI_SECURITY_TYPE_WPA_PSK:
		if (key == NULL || key_len < WIFI_PSK_MIN_LEN || key_len > key_max) {
			return -EINVAL;
		}
		break;
	case WIFI_SECURITY_TYPE_WPA_AUTO_PERSONAL:
		if (IS_ENABLED(CONFIG_WIFI_AIROC_HOST_WPA_AUTO)) {
			if (key == NULL || key_len < WIFI_PSK_MIN_LEN || key_len > key_max) {
				return -EINVAL;
			}
			break;
		}
		__fallthrough;
	default:
		return -ENOTSUP;
	}
	if (p->ssid == NULL || p->ssid_length == 0U || p->ssid_length > WIFI_SSID_MAX_LEN) {
		return -EINVAL;
	}
	if (p->band > WIFI_FREQ_BAND_MAX && p->band != WIFI_FREQ_BAND_UNKNOWN) {
		return -EINVAL;
	}
	/* Without the option only the SSID goes to the firmware. */
	refuse = !IS_ENABLED(CONFIG_WIFI_AIROC_HOST_JOIN_PARAMS) && (bssid || channel || band_scan);
	/* Bands the chip does not have */
	refuse = refuse || p->band == WIFI_FREQ_BAND_SUB_1_GHZ;
	refuse = refuse || (p->band == WIFI_FREQ_BAND_5_GHZ && !IS_ENABLED(CONFIG_WIFI_HAS_5_GHZ));
	refuse = refuse || (p->band == WIFI_FREQ_BAND_6_GHZ && !IS_ENABLED(CONFIG_WIFI_HAS_6_GHZ));
	if (refuse) {
		return -ENOTSUP;
	}
	join->security = p->security;
	join->ssid_len = p->ssid_length;
	memcpy(join->ssid, p->ssid, p->ssid_length);
	join->key_len = (uint8_t)key_len;
	if (key_len > 0U) {
		memcpy(join->key, key, key_len);
	}
	join->step = AIROC_STEP_INFRA;
	join->mfp = p->mfp;
	/*
	 * Without a timeout, three attempts; with one, as many as fit. With
	 * SYS_FOREVER_MS they repeat until a disconnect request, so a join to a
	 * network that is not there never reports a failure.
	 */
	join->tries_left = (p->timeout == 0) ? AIROC_JOIN_TRIES : 0U;
	join->end = sys_timepoint_calc((p->timeout > 0) ? K_SECONDS(p->timeout) : K_FOREVER);
	join->status = WIFI_STATUS_CONN_TIMEOUT;
	join->was_up = false;
	join->user_left = false;
	/* A scan of an earlier join may have pinned the last access point. */
	memcpy(join->bssid, p->bssid, sizeof(join->bssid));
	join->pin_bssid = bssid;
	join->channel = channel ? p->channel : WIFI_CHANNEL_ANY;
	join->band = p->band;
	join->pin = bssid || channel;
	join->pin_asked = join->pin;
	join->auto_sec = IS_ENABLED(CONFIG_WIFI_AIROC_HOST_WPA_AUTO) &&
			 p->security == WIFI_SECURITY_TYPE_WPA_AUTO_PERSONAL;
	if (IS_ENABLED(CONFIG_WIFI_AIROC_HOST_SCAN_CACHE)) {
		join->cached = false;
	}
	/* The cache knows only the strongest access points, not the ones asked for. */
	if (IS_ENABLED(CONFIG_WIFI_AIROC_HOST_SCAN_CACHE) && join->auto_sec && !join->pin &&
	    !band_scan && airoc_cache_find(dev)) {
		join->cached = true;
		join->security = WIFI_SECURITY_TYPE_NONE;
		join->state = AIROC_JOIN_SCAN;
		airoc_join_scanned(dev, 0);
	} else if (join->auto_sec || band_scan) {
		airoc_join_scan(dev);
	} else {
		airoc_join_config(dev);
	}

	return 0;
}

static const enum wifi_security_type airoc_auto_sec[AIROC_AUTO_SECS] = {
	WIFI_SECURITY_TYPE_WPA_PSK,
	WIFI_SECURITY_TYPE_PSK,
	WIFI_SECURITY_TYPE_SAE,
};

/* Count an access point and keep it when it is the strongest so far. */
static void airoc_bss_keep(struct airoc_auto_bss *f, const struct wifi_scan_result *res)
{
	if (f->count == 0U || res->rssi > f->rssi) {
		f->rssi = res->rssi;
		f->channel = res->channel;
		f->band = res->band;
		memcpy(f->bssid, res->mac, sizeof(f->bssid));
	}
	f->count++;
}

/* Slot of found[] for a join with this security; an open join keeps slot 0. */
static size_t airoc_auto_slot(enum wifi_security_type security)
{
	for (size_t i = 0; i < AIROC_AUTO_SECS; i++) {
		if (airoc_auto_sec[i] == security) {
			return i;
		}
	}

	return 0U;
}

/* Count an access point under each security of airoc_auto_sec it takes. */
void airoc_auto_count(struct airoc_auto_bss *found, const struct wifi_scan_result *res)
{
	/* The CYW55500 firmware has no SAE. */
	uint8_t sae = IS_ENABLED(CONFIG_CYW55500) ? 0U : BIT(2);
	uint8_t take;

	switch (res->security) {
	case WIFI_SECURITY_TYPE_WPA_AUTO_PERSONAL:
		take = BIT(1) | sae;
		break;
	case WIFI_SECURITY_TYPE_SAE:
		take = sae;
		break;
	case WIFI_SECURITY_TYPE_PSK:
		take = BIT(1);
		break;
	case WIFI_SECURITY_TYPE_WPA_PSK:
		take = BIT(0);
		break;
	default:
		take = 0U;
		break;
	}
	for (size_t i = 0; i < AIROC_AUTO_SECS; i++) {
		if ((take & BIT(i)) != 0U) {
			airoc_bss_keep(&found[i], res);
		}
	}
}

/*
 * Access points with the same name can differ. Pick the strongest security any
 * of them takes, so beacons of a weaker one cannot pull the join down to it,
 * and return the strongest access point with it, or NULL when none takes a
 * security the driver can use. WPA-PSK cannot have the MFP a join requires.
 */
static const struct airoc_auto_bss *airoc_auto_pick(const struct airoc_auto_bss *found,
						    uint8_t mfp, enum wifi_security_type *security)
{
	const struct airoc_auto_bss *best = NULL;

	/* airoc_auto_sec goes from the weakest security to the strongest. */
	for (size_t i = 0; i < AIROC_AUTO_SECS; i++) {
		if (mfp == WIFI_MFP_REQUIRED && airoc_auto_sec[i] == WIFI_SECURITY_TYPE_WPA_PSK) {
			continue;
		}
		if (found[i].count > 0U) {
			best = &found[i];
			*security = airoc_auto_sec[i];
		}
	}

	return best;
}

static void airoc_join_scan_result(const struct device *dev, const struct wifi_scan_result *res)
{
	struct airoc_data *data = dev->data;
	struct airoc_join *join = &data->join;

	/* Only access points the request allows count. */
	bool match = res->ssid_length == join->ssid_len &&
		     memcmp(res->ssid, join->ssid, join->ssid_len) == 0;

	match = match && (!join->pin_bssid || memcmp(res->mac, join->bssid, sizeof(res->mac)) == 0);
	match = match && (join->channel == WIFI_CHANNEL_ANY || res->channel == join->channel);
	/* 6 GHz reuses channel numbers: a channel alone means 2.4 or 5 GHz. */
	match = match &&
		((join->band == WIFI_FREQ_BAND_UNKNOWN)
			 ? (join->channel == WIFI_CHANNEL_ANY || res->band != WIFI_FREQ_BAND_6_GHZ)
			 : (res->band == join->band));
	if (!match) {
		return;
	}
	if (join->auto_sec) {
		join->security = WIFI_SECURITY_TYPE_NONE; /* the network is there */
		airoc_auto_count(join->val.found, res);
	} else if (join->security != WIFI_SECURITY_TYPE_NONE) {
		/* Only access points that take the security asked for count. */
		airoc_auto_count(join->val.found, res);
	} else if (res->security == WIFI_SECURITY_TYPE_NONE) {
		airoc_bss_keep(&join->val.found[0], res);
	} else {
		/* A secured access point does not take an open join. */
	}
}

static void airoc_join_scanned(const struct device *dev, int status)
{
	struct airoc_data *data = dev->data;
	struct airoc_join *join = &data->join;
	const struct airoc_auto_bss *best;
	bool seen;

	if (join->state != AIROC_JOIN_SCAN) {
		/* A disconnect request ended the join. */
		return;
	}
	if (join->auto_sec) {
		best = airoc_auto_pick(join->val.found, join->mfp, &join->security);
	} else {
		best = &join->val.found[airoc_auto_slot(join->security)];
		best = (best->count > 0U) ? best : NULL;
	}
	if (status == 0 && best != NULL && !sys_timepoint_expired(join->end)) {
		/* Join the strongest access point with that security. */
		memcpy(join->bssid, best->bssid, sizeof(join->bssid));
		join->pin_bssid = true;
		join->channel = best->channel;
		join->band = best->band;
		join->pin = true;
		airoc_join_config(dev);
		return;
	}
	/* WPA auto can see the network and find no security it can use. */
	seen = join->auto_sec ? join->security != WIFI_SECURITY_TYPE_UNKNOWN : best != NULL;
	if (sys_timepoint_expired(join->end)) {
		join->status = WIFI_STATUS_CONN_TIMEOUT;
	} else if (status == 0 && !seen) {
		join->status = WIFI_STATUS_CONN_AP_NOT_FOUND;
	} else {
		join->status = WIFI_STATUS_CONN_FAIL;
	}
	airoc_join_end(dev);
}

static void airoc_join_event(const struct device *dev, const struct airoc_event *ev)
{
	struct airoc_data *data = dev->data;
	struct airoc_join *join = &data->join;
	bool keyed = join->security != WIFI_SECURITY_TYPE_NONE;
	bool linked = (join->seen & AIROC_SEEN_LINK) != 0U;
	uint8_t need = AIROC_SEEN_LINK | AIROC_SEEN_SSID | (keyed ? AIROC_SEEN_KEYS : 0U);
	bool lost = false;

	LOG_DBG("event %u status %u reason %u flags 0x%x", ev->type, ev->status, ev->reason,
		ev->flags);
	switch (ev->type) {
	case AIROC_E_SET_SSID:
		if (ev->status == 0U) {
			join->seen |= AIROC_SEEN_SSID;
		} else {
			lost = true;
		}
		break;
	case AIROC_E_LINK:
		if ((ev->flags & AIROC_EV_FLAG_LINK) != 0U) {
			join->seen |= AIROC_SEEN_LINK;
			memcpy(join->bssid, ev->addr, sizeof(join->bssid));
		} else {
			lost = linked;
		}
		break;
	case AIROC_E_PSK_SUP:
		if (ev->status == AIROC_SUP_KEYED) {
			join->seen |= AIROC_SEEN_KEYS;
		} else {
			lost = join->state == AIROC_JOIN_ASSOC &&
			       (ev->status == AIROC_SUP_TIMEOUT ||
				ev->reason == AIROC_SUP_REASON_TMO);
		}
		break;
	case AIROC_E_AUTH:
		/* The access point refused us; unsolicited frames say nothing. */
		lost = join->state != AIROC_JOIN_UP && ev->status != 0U &&
		       ev->status != AIROC_EV_STATUS_UNSOLICITED;
		break;
	case AIROC_E_ROAM:
		/* The firmware moved the station to another access point of the network. */
		if (join->state == AIROC_JOIN_UP && ev->status == 0U) {
			memcpy(join->bssid, ev->addr, sizeof(join->bssid));
		}
		break;
	case AIROC_E_DEAUTH_IND:
	case AIROC_E_DISASSOC_IND:
		lost = true;
		break;
	case AIROC_E_DEAUTH:
	case AIROC_E_DISASSOC:
		/* The station left. Before the link is up that was an earlier attempt. */
		lost = linked;
		break;
	default:
		return;
	}
	if (join->state == AIROC_JOIN_UP) {
		if (lost) {
			LOG_DBG("link lost: event %u reason %u", ev->type, ev->reason);
			airoc_join_leave(dev, WIFI_REASON_DISCONN_AP_LEAVING);
		}
		return;
	}
	if (join->state != AIROC_JOIN_ASSOC && join->state != AIROC_JOIN_SETTLE) {
		return;
	}
	if (lost) {
		int status = WIFI_STATUS_CONN_FAIL;

		/* No third handshake message: the access point did not take the key. */
		if (ev->type == AIROC_E_PSK_SUP && ev->status == AIROC_SUP_WAIT_M3 &&
		    ev->reason == AIROC_SUP_REASON_TMO) {
			status = WIFI_STATUS_CONN_WRONG_PASSWORD;
		} else if (ev->status == AIROC_EV_STATUS_NO_NETWORK) {
			status = WIFI_STATUS_CONN_AP_NOT_FOUND;
		}
		airoc_join_retry(dev, status);
	} else if (join->state == AIROC_JOIN_ASSOC && (join->seen & need) == need) {
		/* A DHCP request sent right away would be lost. */
		join->state = AIROC_JOIN_SETTLE;
		join->deadline = sys_timepoint_calc(AIROC_JOIN_SETTLE_TIME);
	}
}

static void airoc_join_up(const struct device *dev)
{
	struct airoc_data *data = dev->data;
	struct airoc_join *join = &data->join;

	join->state = AIROC_JOIN_UP;
	join->was_up = true;
	memset(join->key, 0, sizeof(join->key));
	data->tx.pace_end = sys_timepoint_calc(K_MSEC(CONFIG_WIFI_AIROC_NATIVE_TX_PACE_MS));
	net_if_dormant_off(data->iface);
#if defined(CONFIG_WIFI_STA_AUTO_DHCPV4)
	/* A running client restarts by itself when the interface comes up. */
	if (!IS_ENABLED(CONFIG_NET_DHCPV4_RESTART_ON_IF_UP) ||
	    data->iface->config.dhcpv4.state == NET_DHCPV4_DISABLED) {
		net_dhcpv4_restart(data->iface);
	}
#endif
	wifi_mgmt_raise_connect_result_event(data->iface, 0);
}

/* Status */

static void airoc_req_end(struct airoc_req *req, int result)
{
	req->result = result;
	k_sem_give(&req->done);
}

static void airoc_status_ctl_done(const struct device *dev, struct airoc_ctl *ctl)
{
	struct airoc_data *data = dev->data;
	struct airoc_status *st = &data->status;
	struct wifi_iface_status *out = st->req->arg;
	uint32_t val = sys_le32_to_cpu(st->val);
	uint8_t chan = 0, band = 0;

	if (ctl->status == 0 && ctl->iovar == NULL) {
		out->rssi = (int32_t)val;
		st->val = 0;
		st->ctl.iovar = "chanspec";
		airoc_ctl_submit(dev, &st->ctl);
		return;
	}
	if (ctl->status == 0) {
		airoc_chanspec((uint16_t)val, &chan, &band);
		out->channel = chan;
		out->band = band;
	}
	airoc_req_end(st->req, 0);
	st->req = NULL;
}

/* What the driver knows goes in at once; signal and channel are read while connected. */
static void airoc_status_request(const struct device *dev, struct airoc_req *req)
{
	struct airoc_data *data = dev->data;
	struct airoc_join *join = &data->join;
	struct airoc_status *st = &data->status;
	struct wifi_iface_status *out = req->arg;

	if (st->req != NULL) {
		airoc_req_end(req, -EBUSY);
		return;
	}
	memset(out, 0, sizeof(*out));
	out->iface_mode = WIFI_MODE_INFRA;
	out->link_mode = WIFI_LINK_MODE_UNKNOWN;
	out->state = (data->scan.state != AIROC_SCAN_IDLE) ? WIFI_STATE_SCANNING
							   : WIFI_STATE_DISCONNECTED;
	if (join->state != AIROC_JOIN_IDLE && join->state != AIROC_JOIN_UP) {
		out->state = WIFI_STATE_ASSOCIATING;
	}
	if (join->state != AIROC_JOIN_UP || airoc_is_dead(data)) {
		airoc_req_end(req, 0);
		return;
	}
	out->state = WIFI_STATE_COMPLETED;
	out->security = join->security;
	out->mfp = airoc_join_mfp(join);
	out->ssid_len = join->ssid_len;
	memcpy(out->ssid, join->ssid, join->ssid_len);
	memcpy(out->bssid, join->bssid, sizeof(join->bssid));
	st->req = req;
	st->val = 0;
	st->ctl = (struct airoc_ctl){
		.cmd = AIROC_C_GET_RSSI,
		.buf = &st->val,
		.len = sizeof(st->val),
		.done = airoc_status_ctl_done,
	};
	airoc_ctl_submit(dev, &st->ctl);
}

/* Entry points from the driver thread */

void airoc_mgmt_request(const struct device *dev, struct airoc_req *req)
{
	struct airoc_data *data = dev->data;
	struct airoc_join *join = &data->join;
	int ret = 0;

	if (airoc_is_dead(data) && req->type != AIROC_REQ_STATUS) {
		airoc_req_end(req, -EIO);
		return;
	}
	switch (req->type) {
	case AIROC_REQ_SCAN:
		ret = airoc_scan_request(dev, req->arg);
		break;
	case AIROC_REQ_CONNECT:
		ret = airoc_join_request(dev, req->arg);
		break;
	case AIROC_REQ_DISCONNECT:
		if (join->state == AIROC_JOIN_IDLE) {
			ret = -EALREADY;
			break;
		}
		join->user_left = true;
		if (join->state != AIROC_JOIN_LEAVE && join->state != AIROC_JOIN_ABORT) {
			airoc_join_leave(dev, join->was_up ? WIFI_REASON_DISCONN_USER_REQUEST
							   : WIFI_STATUS_CONN_FAIL);
		}
		break;
	default:
		airoc_status_request(dev, req);
		return;
	}
	airoc_req_end(req, ret);
}

void airoc_mgmt_event(const struct device *dev, const struct airoc_event *ev)
{
	struct airoc_data *data = dev->data;

	if (ev->type != AIROC_E_ESCAN_RESULT) {
		airoc_join_event(dev, ev);
	} else if (data->scan.state != AIROC_SCAN_RUN) {
		/* Left over from a scan that was given up */
	} else if (ev->status == AIROC_EV_STATUS_PARTIAL) {
		airoc_scan_result(dev, ev);
	} else {
		airoc_scan_end(dev, ev->status == 0U ? 0 : -EIO);
	}
}

k_timepoint_t airoc_mgmt_deadline(const struct device *dev)
{
	struct airoc_data *data = dev->data;
	k_timepoint_t t = sys_timepoint_calc(K_FOREVER);

	if (data->scan.state == AIROC_SCAN_RUN) {
		t = data->scan.deadline;
	}
	/* The connect timeout bounds the scan of a join too. */
	if (data->join.state == AIROC_JOIN_SCAN && sys_timepoint_cmp(data->join.end, t) < 0) {
		t = data->join.end;
	}
	if ((data->join.state == AIROC_JOIN_ASSOC || data->join.state == AIROC_JOIN_SETTLE) &&
	    sys_timepoint_cmp(data->join.deadline, t) < 0) {
		t = data->join.deadline;
	}

	return t;
}

void airoc_mgmt_timeout(const struct device *dev)
{
	struct airoc_data *data = dev->data;

	if ((data->scan.state == AIROC_SCAN_RUN && sys_timepoint_expired(data->scan.deadline)) ||
	    (data->join.state == AIROC_JOIN_SCAN && sys_timepoint_expired(data->join.end))) {
		airoc_scan_abort(dev);
	}
	if (!sys_timepoint_expired(data->join.deadline)) {
		return;
	}
	if (data->join.state == AIROC_JOIN_ASSOC) {
		airoc_join_retry(dev, WIFI_STATUS_CONN_TIMEOUT);
	} else if (data->join.state == AIROC_JOIN_SETTLE) {
		airoc_join_up(dev);
	}
}

/* The device is gone. Control requests in flight have failed already. */
void airoc_mgmt_dead(const struct device *dev)
{
	struct airoc_data *data = dev->data;

	if (data->scan.state == AIROC_SCAN_RUN) {
		airoc_scan_end(dev, -EIO);
	}
	if (data->join.state == AIROC_JOIN_ASSOC || data->join.state == AIROC_JOIN_SETTLE ||
	    data->join.state == AIROC_JOIN_UP) {
		airoc_join_leave(dev, data->join.was_up ? WIFI_REASON_DISCONN_UNSPECIFIED
							: WIFI_STATUS_CONN_FAIL);
	}
}

/* Wi-Fi management API, called from other threads */

static int airoc_mgmt_scan(const struct device *dev, struct net_if *iface,
			   struct wifi_scan_params *params, scan_result_cb_t cb)
{
	struct airoc_scan_arg arg = {.params = params, .cb = cb};

	ARG_UNUSED(iface);

	return airoc_request(dev, AIROC_REQ_SCAN, &arg);
}

static int airoc_mgmt_connect(const struct device *dev, struct net_if *iface,
			      struct wifi_connect_req_params *params)
{
	ARG_UNUSED(iface);

	return airoc_request(dev, AIROC_REQ_CONNECT, params);
}

static int airoc_mgmt_disconnect(const struct device *dev, struct net_if *iface)
{
	ARG_UNUSED(iface);

	return airoc_request(dev, AIROC_REQ_DISCONNECT, NULL);
}

static int airoc_mgmt_status(const struct device *dev, struct net_if *iface,
			     struct wifi_iface_status *status)
{
	ARG_UNUSED(iface);

	return airoc_request(dev, AIROC_REQ_STATUS, status);
}

const struct wifi_mgmt_ops airoc_mgmt_ops = {
	.scan = airoc_mgmt_scan,
	.connect = airoc_mgmt_connect,
	.disconnect = airoc_mgmt_disconnect,
	.iface_status = airoc_mgmt_status,
};
