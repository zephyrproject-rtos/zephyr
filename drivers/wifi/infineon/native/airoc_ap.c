/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
 * SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The soft AP: a state machine on the driver thread, stepped by its requests,
 * the replies to its control requests, firmware events and its deadline. It
 * runs on the primary interface while there is no station join or, with
 * WIFI_AIROC_AP_STA, on a BSS and interfaces of its own.
 */

#include <string.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>

#include "airoc.h"

LOG_MODULE_DECLARE(airoc, CONFIG_WIFI_LOG_LEVEL);

#define AIROC_AP_START_TIMEOUT K_SECONDS(10)
#define AIROC_AP_CHAN_DEFAULT  1U
#define AIROC_CHSPEC_BW_20     0x1000U
#define AIROC_CHSPEC_5G        0xC000U
#define AIROC_RATE_11MBPS      22U /* in 500 kbit/s */
#define AIROC_PMK_PASSPHRASE   1U
#define AIROC_REASON_LEAVING   3U /* 802.11 reason: deauthenticated, leaving */
/* Index of the AP's BSS next to the station */
#define AIROC_AP_BSSCFG        1U
/* Interface event data: interface index, action, flags, BSS index */
#define AIROC_IF_EV_IFIDX      0U
#define AIROC_IF_EV_ACTION     1U
#define AIROC_IF_EV_BSSCFG     3U
#define AIROC_IF_ADD           1U
#define AIROC_IF_MAX           15U
/* Channel specification: sideband in bits 10:8, bandwidth in 13:11 */
#define AIROC_CHSPEC_SB(s)     (((s) >> 8) & 0x7U)
#define AIROC_CHSPEC_BW(s)     ((s) & 0x3800U)
#define AIROC_CHSPEC_BW_40     0x1800U
#define AIROC_CHSPEC_BW_80     0x2000U

/* Settings of an AP start in the order they are sent, then those of its stop */
enum airoc_ap_step {
	AIROC_AP_STEP_DOWN,
	AIROC_AP_STEP_APSTA,
	AIROC_AP_STEP_UP,
	AIROC_AP_STEP_AP_ON,
	AIROC_AP_STEP_SSID,
	AIROC_AP_STEP_CHANSPEC,
	AIROC_AP_STEP_WSEC,
	AIROC_AP_STEP_MFP,
	AIROC_AP_STEP_WPA_AUTH,
	AIROC_AP_STEP_AUTH,
	AIROC_AP_STEP_KEY,
	AIROC_AP_STEP_MRATE,
	AIROC_AP_STEP_BSS_UP,
	AIROC_AP_STEP_BSS_DOWN,
	AIROC_AP_STEP_AP_OFF,
	/* Only next to a station: the station's channel, read first, and the AP's address */
	AIROC_AP_STEP_STA_CHAN,
	AIROC_AP_STEP_MAC,
};

/* The step after step. Next to a station the radio stays up and in station mode. */
static uint8_t airoc_ap_next(uint8_t step)
{
	if (IS_ENABLED(CONFIG_WIFI_AIROC_AP_STA)) {
		if (step == AIROC_AP_STEP_STA_CHAN) {
			return AIROC_AP_STEP_SSID;
		}
		if (step == AIROC_AP_STEP_SSID) {
			return AIROC_AP_STEP_MAC;
		}
		if (step == AIROC_AP_STEP_MAC) {
			return AIROC_AP_STEP_CHANSPEC;
		}
	}

	return step + 1U;
}

/* The AP's request, buffers and credentials */
static struct airoc_join *airoc_ap_cfg(struct airoc_data *data)
{
#if defined(CONFIG_WIFI_AIROC_AP_STA)
	return &data->ap.cfg;
#else
	return &data->join;
#endif
}

static struct net_if *airoc_ap_iface(struct airoc_data *data)
{
#if defined(CONFIG_WIFI_AIROC_AP_STA)
	return data->ap.iface;
#else
	return data->iface;
#endif
}

static const uint8_t *airoc_ap_mac(struct airoc_data *data)
{
#if defined(CONFIG_WIFI_AIROC_AP_STA)
	return data->ap.mac;
#else
	return data->mac;
#endif
}

/* Settings of the steps that only an AP next to a station has */
static bool airoc_ap_sta_setting(struct airoc_data *data, const char **iovar, size_t *len)
{
	struct airoc_join *cfg = airoc_ap_cfg(data);

	if (data->ap.step == AIROC_AP_STEP_STA_CHAN) {
		/* The radio has one channel: a connected station's is the AP's. */
		*iovar = "chanspec";
		return data->join.state == AIROC_JOIN_UP;
	}
	/* Index of the BSS, then the address */
	*iovar = "bsscfg:cur_etheraddr";
	cfg->val.word[0] = sys_cpu_to_le32(AIROC_AP_BSSCFG);
	memcpy(&cfg->val.raw[4], airoc_ap_mac(data), WIFI_MAC_ADDR_LEN);
	*len = sizeof(uint32_t) + WIFI_MAC_ADDR_LEN;

	return true;
}

/* Control channel of a channel specification, whose bits 7:0 are the centre */
static uint8_t airoc_ap_chanspec_chan(uint16_t spec)
{
	uint8_t centre = (uint8_t)spec;

	if (AIROC_CHSPEC_BW(spec) == AIROC_CHSPEC_BW_40) {
		return centre - 2U + 4U * AIROC_CHSPEC_SB(spec);
	}
	if (AIROC_CHSPEC_BW(spec) == AIROC_CHSPEC_BW_80) {
		return centre - 6U + 4U * AIROC_CHSPEC_SB(spec);
	}

	return centre;
}

/*
 * Fill in the setting of the current step. Returns false for a setting the
 * AP does not need.
 */
static bool airoc_ap_setting(struct airoc_data *data, uint32_t *cmd, const char **iovar,
			     size_t *len)
{
	struct airoc_join *cfg = airoc_ap_cfg(data);
	struct airoc_ap *ap = &data->ap;
	bool keyed = cfg->security != WIFI_SECURITY_TYPE_NONE;
	uint32_t val = 0;

	*cmd = 0;
	*iovar = NULL;
	*len = sizeof(uint32_t);
	memset(&cfg->val, 0, sizeof(cfg->val));
	if (IS_ENABLED(CONFIG_WIFI_AIROC_AP_STA) && ap->step >= AIROC_AP_STEP_STA_CHAN) {
		return airoc_ap_sta_setting(data, iovar, len);
	}
	switch (ap->step) {
	case AIROC_AP_STEP_DOWN:
	case AIROC_AP_STEP_UP:
		/* apsta only changes while the radio is down; AP mode follows WLC_UP. */
		*cmd = (ap->step == AIROC_AP_STEP_DOWN) ? AIROC_C_DOWN : AIROC_C_UP;
		*len = 0;
		return true;
	case AIROC_AP_STEP_APSTA:
		*iovar = "apsta";
		break;
	case AIROC_AP_STEP_AP_ON:
	case AIROC_AP_STEP_AP_OFF:
		*cmd = AIROC_C_SET_AP;
		val = (ap->step == AIROC_AP_STEP_AP_ON) ? 1U : 0U;
		break;
	case AIROC_AP_STEP_SSID:
		/* Index of the BSS, 0, then the length and the name */
		*iovar = "bsscfg:ssid";
		if (IS_ENABLED(CONFIG_WIFI_AIROC_AP_STA)) {
			cfg->val.word[0] = sys_cpu_to_le32(AIROC_AP_BSSCFG);
		}
		cfg->val.word[1] = sys_cpu_to_le32(cfg->ssid_len);
		memcpy(&cfg->val.raw[8], cfg->ssid, cfg->ssid_len);
		*len = 2U * sizeof(uint32_t) + WIFI_SSID_MAX_LEN;
		return true;
	case AIROC_AP_STEP_CHANSPEC:
		*iovar = "chanspec";
		val = ap->chan | AIROC_CHSPEC_BW_20 | ((ap->chan > 14U) ? AIROC_CHSPEC_5G : 0U);
		break;
	case AIROC_AP_STEP_WSEC:
		*cmd = AIROC_C_SET_WSEC;
		val = keyed ? AIROC_WSEC_AES : 0U;
		break;
	case AIROC_AP_STEP_MFP:
		/* A station join with SAE leaves it required. */
		*iovar = "mfp";
		break;
	case AIROC_AP_STEP_WPA_AUTH:
		*cmd = AIROC_C_SET_WPA_AUTH;
		val = keyed ? AIROC_WPA2_AUTH_PSK : 0U;
		break;
	case AIROC_AP_STEP_AUTH:
		*cmd = AIROC_C_SET_AUTH;
		break;
	case AIROC_AP_STEP_KEY:
		/* Length, passphrase flag, passphrase */
		*cmd = AIROC_C_SET_WSEC_PMK;
		sys_put_le16(cfg->key_len, &cfg->val.raw[0]);
		sys_put_le16(AIROC_PMK_PASSPHRASE, &cfg->val.raw[2]);
		memcpy(&cfg->val.raw[4], cfg->key, cfg->key_len);
		*len = 4U + WIFI_PSK_MAX_LEN;
		return keyed;
	case AIROC_AP_STEP_MRATE:
		/* Multicast at 11 Mbit/s instead of 1 */
		*iovar = "2g_mrate";
		val = AIROC_RATE_11MBPS;
		cfg->val.word[0] = sys_cpu_to_le32(val);
		return ap->chan <= 14U;
	case AIROC_AP_STEP_BSS_UP:
	case AIROC_AP_STEP_BSS_DOWN:
	default:
		/* Index of the BSS, 0, then up or down */
		*iovar = "bss";
		*len = 2U * sizeof(uint32_t);
		if (IS_ENABLED(CONFIG_WIFI_AIROC_AP_STA)) {
			cfg->val.word[0] = sys_cpu_to_le32(AIROC_AP_BSSCFG);
		}
		cfg->val.word[1] = sys_cpu_to_le32((ap->step == AIROC_AP_STEP_BSS_UP) ? 1U : 0U);
		return true;
	}
	cfg->val.word[0] = sys_cpu_to_le32(val);

	return true;
}

static void airoc_ap_ctl_done(const struct device *dev, struct airoc_ctl *ctl);

/* Send the setting of the current step, or the next one that applies. */
static void airoc_ap_send(const struct device *dev)
{
	struct airoc_data *data = dev->data;
	struct airoc_join *cfg = airoc_ap_cfg(data);
	struct airoc_ap *ap = &data->ap;
	const char *iovar;
	uint32_t cmd;
	size_t len;

	while (!airoc_ap_setting(data, &cmd, &iovar, &len)) {
		ap->step = airoc_ap_next(ap->step);
	}
	if (ap->step == AIROC_AP_STEP_KEY) {
		/* As on a join, the firmware can lose a key right behind another request. */
		k_msleep(1);
	}
	cfg->ctl = (struct airoc_ctl){
		.cmd = cmd,
		.iovar = iovar,
		.set = !(IS_ENABLED(CONFIG_WIFI_AIROC_AP_STA) &&
			 ap->step == AIROC_AP_STEP_STA_CHAN),
		.buf = cfg->val.raw,
		.len = (uint16_t)len,
		.done = airoc_ap_ctl_done,
	};
	/* The settings of the AP's own interface go to it, those that name the BSS do not. */
	if (IS_ENABLED(CONFIG_WIFI_AIROC_AP_STA) && ap->step >= AIROC_AP_STEP_CHANSPEC &&
	    ap->step <= AIROC_AP_STEP_MRATE) {
		cfg->ctl.ifidx = ap->ifidx;
	}
	airoc_ctl_submit(dev, &cfg->ctl);
}

/* The AP is down: answer the request that waits, or report the AP gone. */
static void airoc_ap_end(const struct device *dev)
{
	struct airoc_data *data = dev->data;
	struct airoc_ap *ap = &data->ap;
	struct net_if *iface = airoc_ap_iface(data);
	struct airoc_req *req = ap->req;

	ap->state = AIROC_AP_IDLE;
	ap->req = NULL;
	memset(airoc_ap_cfg(data)->key, 0, sizeof(data->join.key));
	net_if_dormant_on(iface);
	if (req != NULL && req->type == AIROC_REQ_AP_ENABLE) {
		wifi_mgmt_raise_ap_enable_result_event(iface, WIFI_STATUS_AP_FAIL);
	} else if (ap->status == 0) {
		wifi_mgmt_raise_ap_disable_result_event(iface, WIFI_STATUS_AP_SUCCESS);
	} else {
		wifi_mgmt_raise_ap_disable_result_event(iface, WIFI_STATUS_AP_FAIL);
	}
	if (req != NULL) {
		airoc_req_end(req, ap->status);
	}
}

/* Take the BSS down and leave AP mode. status goes to the request that waits. */
static void airoc_ap_stop(const struct device *dev, int status)
{
	struct airoc_data *data = dev->data;
	struct airoc_ap *ap = &data->ap;

	ap->status = status;
	ap->state = AIROC_AP_STOP;
	if (airoc_is_dead(data)) {
		airoc_ap_end(dev);
		return;
	}
	ap->step = AIROC_AP_STEP_BSS_DOWN;
	airoc_ap_send(dev);
}

static void airoc_ap_up(const struct device *dev)
{
	struct airoc_data *data = dev->data;
	struct airoc_ap *ap = &data->ap;
	struct net_if *iface = airoc_ap_iface(data);

	ap->state = AIROC_AP_UP;
	memset(airoc_ap_cfg(data)->key, 0, sizeof(data->join.key));
	net_if_dormant_off(iface);
	wifi_mgmt_raise_ap_enable_result_event(iface, WIFI_STATUS_AP_SUCCESS);
	airoc_req_end(ap->req, 0);
	ap->req = NULL;
}

static void airoc_ap_ctl_done(const struct device *dev, struct airoc_ctl *ctl)
{
	struct airoc_data *data = dev->data;
	struct airoc_ap *ap = &data->ap;
	/* Not every firmware has these. */
	bool optional = ap->step == AIROC_AP_STEP_APSTA || ap->step == AIROC_AP_STEP_MFP ||
			ap->step == AIROC_AP_STEP_MRATE ||
			(IS_ENABLED(CONFIG_WIFI_AIROC_AP_STA) &&
			 ap->step == AIROC_AP_STEP_STA_CHAN);

	if (ap->state == AIROC_AP_STOP) {
		/* A stop goes on whatever the firmware says. Next to a station AP mode stays. */
		if (ap->step == AIROC_AP_STEP_BSS_DOWN && !airoc_is_dead(data) &&
		    !IS_ENABLED(CONFIG_WIFI_AIROC_AP_STA)) {
			ap->step++;
			airoc_ap_send(dev);
		} else {
			airoc_ap_end(dev);
		}
	} else if (ctl->status != 0 && !optional) {
		LOG_ERR("AP setting %u refused", ap->step);
		airoc_ap_stop(dev, -EIO);
	} else if (IS_ENABLED(CONFIG_WIFI_AIROC_AP_STA) &&
		   ap->step == AIROC_AP_STEP_SSID && ap->ifidx == 0U) {
		/* The BSS is new: its interface comes with an event. */
		ap->state = AIROC_AP_START;
		ap->deadline = sys_timepoint_calc(AIROC_AP_START_TIMEOUT);
	} else if (ap->step < AIROC_AP_STEP_BSS_UP ||
		   (IS_ENABLED(CONFIG_WIFI_AIROC_AP_STA) &&
		    ap->step > AIROC_AP_STEP_AP_OFF)) {
		if (IS_ENABLED(CONFIG_WIFI_AIROC_AP_STA) &&
		    ap->step == AIROC_AP_STEP_STA_CHAN && ctl->status == 0) {
			ap->chan = airoc_ap_chanspec_chan((uint16_t)sys_le32_to_cpu(
				airoc_ap_cfg(data)->val.word[0]));
		}
		ap->step = airoc_ap_next(ap->step);
		airoc_ap_send(dev);
	} else {
		ap->state = AIROC_AP_START;
		ap->deadline = sys_timepoint_calc(AIROC_AP_START_TIMEOUT);
	}
}

/*
 * Check the network name, security and passphrase of p and take them. The
 * CYW43439 firmware takes an SAE AP, but a station that joined it once fails
 * every later join until the firmware restarts.
 */
static int airoc_ap_params(struct airoc_join *cfg, const struct wifi_connect_req_params *p)
{
	size_t key_len = 0;

	if (p->ssid == NULL || p->ssid_length == 0U || p->ssid_length > WIFI_SSID_MAX_LEN) {
		return -EINVAL;
	}
	if (p->security == WIFI_SECURITY_TYPE_PSK) {
		key_len = p->psk_length;
		if (p->psk == NULL || key_len < WIFI_PSK_MIN_LEN || key_len > WIFI_PSK_MAX_LEN) {
			return -EINVAL;
		}
		memcpy(cfg->key, p->psk, key_len);
	} else if (p->security != WIFI_SECURITY_TYPE_NONE) {
		return -ENOTSUP;
	}
	cfg->security = p->security;
	cfg->key_len = (uint8_t)key_len;
	cfg->ssid_len = p->ssid_length;
	memcpy(cfg->ssid, p->ssid, p->ssid_length);

	return 0;
}

/* Start the AP. The request is answered once it is up. */
static int airoc_ap_enable(const struct device *dev, struct airoc_req *req)
{
	struct airoc_data *data = dev->data;
	struct airoc_ap *ap = &data->ap;
	const struct wifi_connect_req_params *p = req->arg;
	enum airoc_join_state join = data->join.state;
	int ret;

	if (ap->state != AIROC_AP_IDLE) {
		return (ap->state == AIROC_AP_UP) ? -EALREADY : -EBUSY;
	}
	/* Next to a station the AP waits for a join to end, or else for any scan or join. */
	if (IS_ENABLED(CONFIG_WIFI_AIROC_AP_STA)
		    ? (join != AIROC_JOIN_IDLE && join != AIROC_JOIN_UP)
		    : (join != AIROC_JOIN_IDLE || data->scan.state != AIROC_SCAN_IDLE)) {
		return -EBUSY;
	}
	ret = airoc_ap_params(airoc_ap_cfg(data), p);
	if (ret != 0) {
		return ret;
	}
	ap->chan = p->channel;
	if (ap->chan == 0U || ap->chan == WIFI_CHANNEL_ANY) {
		ap->chan = AIROC_AP_CHAN_DEFAULT;
	}
	ap->req = req;
	ap->status = 0;
	ap->step = IS_ENABLED(CONFIG_WIFI_AIROC_AP_STA) ? AIROC_AP_STEP_STA_CHAN
							       : AIROC_AP_STEP_DOWN;
	ap->state = AIROC_AP_CONFIG;
	airoc_ap_send(dev);

	return 0;
}

static int airoc_ap_disable(const struct device *dev, struct airoc_req *req)
{
	struct airoc_data *data = dev->data;
	struct airoc_ap *ap = &data->ap;

	if (ap->state != AIROC_AP_UP || ap->req != NULL) {
		return (ap->state == AIROC_AP_IDLE) ? -EALREADY : -EBUSY;
	}
	ap->req = req;
	airoc_ap_stop(dev, 0);

	return 0;
}

static void airoc_ap_kick_done(const struct device *dev, struct airoc_ctl *ctl)
{
	struct airoc_data *data = dev->data;

	airoc_req_end(data->ap.req, (ctl->status == 0) ? 0 : -EIO);
	data->ap.req = NULL;
}

/* Send a station away: a deauthentication with the reason and its address. */
static int airoc_ap_kick(const struct device *dev, struct airoc_req *req)
{
	struct airoc_data *data = dev->data;
	struct airoc_join *cfg = airoc_ap_cfg(data);
	struct airoc_ap *ap = &data->ap;

	if (ap->state != AIROC_AP_UP) {
		return -ENOTCONN;
	}
	if (ap->req != NULL) {
		return -EBUSY;
	}
	ap->req = req;
	memset(&cfg->val, 0, sizeof(cfg->val));
	cfg->val.word[0] = sys_cpu_to_le32(AIROC_REASON_LEAVING);
	memcpy(&cfg->val.raw[4], req->arg, WIFI_MAC_ADDR_LEN);
	cfg->ctl = (struct airoc_ctl){
		.cmd = AIROC_C_DEAUTH,
		.set = true,
		.buf = cfg->val.raw,
		/* Reason, address and the two bytes that pad them to 12 */
		.len = sizeof(uint32_t) + WIFI_MAC_ADDR_LEN + 2U,
		.ifidx = ap->ifidx,
		.done = airoc_ap_kick_done,
	};
	airoc_ctl_submit(dev, &cfg->ctl);

	return 0;
}

/* The status of the interface while the AP has it */
static void airoc_ap_status(const struct device *dev, struct airoc_req *req)
{
	struct airoc_data *data = dev->data;
	struct airoc_join *cfg = airoc_ap_cfg(data);
	struct airoc_ap *ap = &data->ap;
	struct wifi_iface_status *out = req->arg;

	memset(out, 0, sizeof(*out));
	out->iface_mode = WIFI_MODE_AP;
	out->link_mode = WIFI_LINK_MODE_UNKNOWN;
	out->state = WIFI_STATE_DISCONNECTED;
	if (ap->state == AIROC_AP_UP && !airoc_is_dead(data)) {
		out->state = WIFI_STATE_COMPLETED;
		out->security = cfg->security;
		out->ssid_len = cfg->ssid_len;
		memcpy(out->ssid, cfg->ssid, cfg->ssid_len);
		memcpy(out->bssid, airoc_ap_mac(data), WIFI_MAC_ADDR_LEN);
		out->channel = ap->chan;
		out->band = (ap->chan <= 14U) ? WIFI_FREQ_BAND_2_4_GHZ : WIFI_FREQ_BAND_5_GHZ;
	}
	airoc_req_end(req, 0);
}

bool airoc_ap_busy(const struct device *dev)
{
	struct airoc_data *data = dev->data;

	return !IS_ENABLED(CONFIG_WIFI_AIROC_AP_STA) && data->ap.state != AIROC_AP_IDLE;
}

bool airoc_ap_request(const struct device *dev, struct airoc_req *req)
{
	struct airoc_data *data = dev->data;
	int ret;

	/* Next to a station the AP's interface has a status of its own. */
	if (req->type == (IS_ENABLED(CONFIG_WIFI_AIROC_AP_STA) ? AIROC_REQ_AP_STATUS
								      : AIROC_REQ_STATUS)) {
		if (!IS_ENABLED(CONFIG_WIFI_AIROC_AP_STA) &&
		    data->ap.state == AIROC_AP_IDLE) {
			return false;
		}
		airoc_ap_status(dev, req);
		return true;
	}
	if (req->type != AIROC_REQ_AP_ENABLE && req->type != AIROC_REQ_AP_DISABLE &&
	    req->type != AIROC_REQ_AP_KICK) {
		return false;
	}
	if (airoc_is_dead(data)) {
		ret = -EIO;
	} else if (req->type == AIROC_REQ_AP_ENABLE) {
		ret = airoc_ap_enable(dev, req);
	} else if (req->type == AIROC_REQ_AP_KICK) {
		ret = airoc_ap_kick(dev, req);
	} else {
		ret = airoc_ap_disable(dev, req);
	}
	/* A started request is answered when it is done. */
	if (ret != 0) {
		airoc_req_end(req, ret);
	}

	return true;
}

/* The firmware made an interface: the AP's when it is for the AP's BSS. */
static void airoc_ap_if_event(const struct device *dev, const struct airoc_event *ev)
{
	struct airoc_data *data = dev->data;
	struct airoc_ap *ap = &data->ap;

	/* A wider index does not fit the interface field of requests and frames. */
	if (ev->len <= AIROC_IF_EV_BSSCFG || ev->data[AIROC_IF_EV_ACTION] != AIROC_IF_ADD ||
	    ev->data[AIROC_IF_EV_BSSCFG] != AIROC_AP_BSSCFG ||
	    ev->data[AIROC_IF_EV_IFIDX] > AIROC_IF_MAX) {
		return;
	}
	ap->ifidx = ev->data[AIROC_IF_EV_IFIDX];
	if (ap->state == AIROC_AP_START && ap->step == AIROC_AP_STEP_SSID) {
		ap->state = AIROC_AP_CONFIG;
		ap->step = airoc_ap_next(ap->step);
		airoc_ap_send(dev);
	}
}

/* Events of the AP. ev->addr is the station a station event is about. */
bool airoc_ap_event(const struct device *dev, const struct airoc_event *ev)
{
	struct airoc_data *data = dev->data;
	struct airoc_ap *ap = &data->ap;
	struct net_if *iface = airoc_ap_iface(data);
	struct wifi_ap_sta_info sta = {.mac_length = WIFI_MAC_ADDR_LEN};

	if (IS_ENABLED(CONFIG_WIFI_AIROC_AP_STA)) {
		if (ev->type == AIROC_E_IF) {
			airoc_ap_if_event(dev, ev);
			return true;
		}
		/* The AP's BSS: its events, even those after it stopped, are not the station's. */
		if (ev->bsscfg != AIROC_AP_BSSCFG) {
			return false;
		}
	}
	if (ap->state == AIROC_AP_IDLE) {
		return IS_ENABLED(CONFIG_WIFI_AIROC_AP_STA);
	}
	if (ev->type == AIROC_E_LINK) {
		if (ap->state == AIROC_AP_START &&
		    (!IS_ENABLED(CONFIG_WIFI_AIROC_AP_STA) ||
		     ap->step == AIROC_AP_STEP_BSS_UP) &&
		    (ev->flags & AIROC_EV_FLAG_LINK) != 0U) {
			airoc_ap_up(dev);
		}
		return true;
	}
	if (ap->state != AIROC_AP_UP) {
		return true;
	}
	memcpy(sta.mac, ev->addr, sizeof(sta.mac));
	switch (ev->type) {
	case AIROC_E_ASSOC_IND:
	case AIROC_E_REASSOC_IND:
		if (ev->status == 0U) {
			wifi_mgmt_raise_ap_sta_connected_event(iface, &sta);
		}
		break;
	case AIROC_E_DEAUTH_IND:
	case AIROC_E_DISASSOC_IND:
	case AIROC_E_DEAUTH:
	case AIROC_E_DISASSOC:
		/* An _IND: the station left. Otherwise the AP sent it away. */
		wifi_mgmt_raise_ap_sta_disconnected_event(iface, &sta);
		break;
	default:
		break;
	}

	return true;
}

k_timepoint_t airoc_ap_deadline(const struct device *dev, k_timepoint_t t)
{
	struct airoc_data *data = dev->data;

	if (data->ap.state == AIROC_AP_START && sys_timepoint_cmp(data->ap.deadline, t) < 0) {
		return data->ap.deadline;
	}

	return t;
}

void airoc_ap_timeout(const struct device *dev)
{
	struct airoc_data *data = dev->data;

	if (data->ap.state == AIROC_AP_START && sys_timepoint_expired(data->ap.deadline)) {
		LOG_ERR("AP did not come up");
		airoc_ap_stop(dev, -ETIMEDOUT);
	}
}

/* The device is gone. Control requests in flight have failed already. */
void airoc_ap_dead(const struct device *dev)
{
	struct airoc_data *data = dev->data;

	if (data->ap.state == AIROC_AP_START || data->ap.state == AIROC_AP_UP) {
		airoc_ap_stop(dev, -EIO);
	}
}

/* Wi-Fi management API, called from other threads */

int airoc_mgmt_ap_enable(const struct device *dev, struct net_if *iface,
			 struct wifi_connect_req_params *params)
{
	ARG_UNUSED(iface);

	return airoc_request(dev, AIROC_REQ_AP_ENABLE, params);
}

int airoc_mgmt_ap_disable(const struct device *dev, struct net_if *iface)
{
	ARG_UNUSED(iface);

	return airoc_request(dev, AIROC_REQ_AP_DISABLE, NULL);
}

int airoc_mgmt_ap_kick(const struct device *dev, struct net_if *iface, const uint8_t *mac)
{
	ARG_UNUSED(iface);

	return airoc_request(dev, AIROC_REQ_AP_KICK, (void *)mac);
}
