/*
 * Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Power save of the station, through the Wi-Fi management API.
 *
 * The network processor takes a profile with all its settings, then changes
 * to a subset of them, then the power save state. The management API sets one
 * parameter at a time, so the driver keeps the settings and gives the
 * processor the profile when the power save is first enabled.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/sys/byteorder.h>

#include "wifi_ncp.h"
#include "wifi_ncp_api.h"
#include "wifi_ncp_ps.h"

LOG_MODULE_DECLARE(wifi_silabs_ncp, CONFIG_WIFI_LOG_LEVEL);

/* Beacons missed in a row that are tolerated while asleep. No equivalent in
 * the management API, the default of the host SDK.
 */
#define WIFI_NCP_PS_BEACON_MISS_IGNORE 1

/* Beacon interval of the joined access point, in time units */
static uint16_t wifi_ncp_ps_beacon_int(const struct device *dev)
{
	struct wifi_ncp_data *data = dev->data;
	struct wifi_ncp_sta *sta = &data->sta;
	uint16_t beacon_int = WIFI_NCP_PS_BEACON_INT_DEFAULT;

	k_mutex_lock(&sta->lock, K_FOREVER);
	if (sta->state == WIFI_NCP_STA_ASSOCIATED && sta->beacon_int > 0) {
		beacon_int = sta->beacon_int;
	}
	k_mutex_unlock(&sta->lock);

	return beacon_int;
}

/* The exit strategy of the management API picks the poll mode: leaving the
 * power save on every TIM is the fast mode, letting the firmware decide is the
 * default of the host SDK, the maximum mode. The profile is named after it.
 */
static uint8_t wifi_ncp_ps_psp_mode(const struct wifi_ps_params *params)
{
	return params->exit_strategy == WIFI_PS_EXIT_EVERY_TIM ? WIFI_NCP_PS_PSP_FAST
							       : WIFI_NCP_PS_PSP_MAX;
}

static uint32_t wifi_ncp_ps_profile(const struct wifi_ps_params *params)
{
	return params->exit_strategy == WIFI_PS_EXIT_EVERY_TIM ? WIFI_NCP_PS_PROFILE_LOW_LATENCY
							       : WIFI_NCP_PS_PROFILE_LOW_POWER;
}

static uint8_t wifi_ncp_ps_wakeup_mode(const struct wifi_ps_params *params)
{
	return params->wakeup_mode == WIFI_PS_WAKEUP_MODE_LISTEN_INTERVAL
		       ? WIFI_NCP_PS_WAKEUP_LISTEN_INTERVAL
		       : WIFI_NCP_PS_WAKEUP_DTIM;
}

/* Send a power save command and check its confirmation. Returns 0, the status
 * of the processor, or a negative error.
 */
static int wifi_ncp_ps_cmd(const struct device *dev, uint16_t subcmd, const void *req,
			   size_t req_len, void *rsp, size_t rsp_len)
{
	struct wifi_ncp_nwp_hdr hdr = {
		.command_id = WIFI_NCP_CMD_POWER_SAVE,
		.iface = SLI_WIFI_STA_MODE,
	};
	struct wifi_ncp_ps_hdr ps_hdr = { .subcmd = sys_cpu_to_le16(subcmd) };
	const struct wifi_ncp_ps_hdr *echo = rsp;
	size_t size = rsp_len;
	int ret;

	if (req == NULL) {
		req = &ps_hdr;
		req_len = sizeof(ps_hdr);
	}

	ret = wifi_ncp_nwp_cmd(dev, &hdr, req, req_len, NULL, 0, rsp, rsp ? &size : NULL);
	if (ret < 0) {
		return ret;
	}
	if (ret > 0) {
		LOG_WRN("%s: power save: sub-command %u: status 0x%04x", dev->name, subcmd, ret);
		return ret;
	}
	if (rsp && (size != rsp_len || sys_le16_to_cpu(echo->subcmd) != subcmd)) {
		LOG_ERR("%s: power save: sub-command %u: unexpected response (%zu bytes, %u)",
			dev->name, subcmd, size, sys_le16_to_cpu(echo->subcmd));
		return -EBADMSG;
	}

	return 0;
}

static void wifi_ncp_ps_fill_profile(const struct device *dev, const struct wifi_ps_params *params,
				     struct wifi_ncp_ps_profile_params *out)
{
	uint32_t listen_interval_tu = params->listen_interval * wifi_ncp_ps_beacon_int(dev);

	memset(out, 0, sizeof(*out));
	out->size = sys_cpu_to_le16(sizeof(*out));
	out->version = sys_cpu_to_le16(WIFI_NCP_PS_PROFILE_PARAMS_VERSION);
	out->psp_mode = wifi_ncp_ps_psp_mode(params);
	out->wakeup_mode = wifi_ncp_ps_wakeup_mode(params);
	out->listen_interval_tu = sys_cpu_to_le16(MIN(listen_interval_tu, UINT16_MAX));
	out->idle_monitor_ms = sys_cpu_to_le16(params->timeout_ms);
	out->beacon_miss_ignore_limit = WIFI_NCP_PS_BEACON_MISS_IGNORE;
}

static int wifi_ncp_ps_send_profile(const struct device *dev, const struct wifi_ps_params *params)
{
	struct wifi_ncp_ps_set_profile_req req = {
		.hdr.subcmd = sys_cpu_to_le16(WIFI_NCP_PS_SET_PROFILE),
		.profile = sys_cpu_to_le32(wifi_ncp_ps_profile(params)),
	};

	wifi_ncp_ps_fill_profile(dev, params, &req.params);

	return wifi_ncp_ps_cmd(dev, WIFI_NCP_PS_SET_PROFILE, &req, sizeof(req), NULL, 0);
}

static int wifi_ncp_ps_send_configure(const struct device *dev, const struct wifi_ps_params *params)
{
	struct wifi_ncp_ps_configure_req req = {
		.hdr.subcmd = sys_cpu_to_le16(WIFI_NCP_PS_CONFIGURE_PROFILE),
	};
	struct wifi_ncp_ps_profile_params profile;

	wifi_ncp_ps_fill_profile(dev, params, &profile);
	req.params.wakeup_mode = profile.wakeup_mode;
	req.params.listen_interval_tu = profile.listen_interval_tu;
	req.params.beacon_miss_ignore_limit = profile.beacon_miss_ignore_limit;

	return wifi_ncp_ps_cmd(dev, WIFI_NCP_PS_CONFIGURE_PROFILE, &req, sizeof(req), NULL, 0);
}

static int wifi_ncp_ps_send_state(const struct device *dev, bool enabled)
{
	struct wifi_ncp_ps_set_state_req req = {
		.hdr.subcmd = sys_cpu_to_le16(WIFI_NCP_PS_SET_STATE),
		.state = sys_cpu_to_le32(enabled ? WIFI_NCP_PS_ON : WIFI_NCP_PS_OFF),
	};

	return wifi_ncp_ps_cmd(dev, WIFI_NCP_PS_SET_STATE, &req, sizeof(req), NULL, 0);
}

/* Turn the outcome of a command into the failure reason of the management
 * API. Returns the error to report.
 */
static int wifi_ncp_ps_failed(int ret, struct wifi_ps_params *params)
{
	if (ret < 0) {
		params->fail_reason = WIFI_PS_PARAM_FAIL_CMD_EXEC_FAIL;
		return ret;
	}

	switch (ret) {
	case WIFI_NCP_PS_STATUS_EUNSUP:
	case WIFI_NCP_PS_STATUS_NOT_SUPPORTED:
		params->fail_reason = WIFI_PS_PARAM_FAIL_OPERATION_NOT_SUPPORTED;
		return -ENOTSUP;
	case WIFI_NCP_PS_STATUS_EINVAL:
		params->fail_reason = WIFI_PS_PARAM_FAIL_UNSPECIFIED;
		return -EINVAL;
	default:
		params->fail_reason = WIFI_PS_PARAM_FAIL_CMD_EXEC_FAIL;
		return -EIO;
	}
}

/* Give the processor its profile on the first enable, then the state */
static int wifi_ncp_ps_enable(const struct device *dev, struct wifi_ncp_ps *ps)
{
	int ret;

	if (!ps->profile_set) {
		ret = wifi_ncp_ps_send_profile(dev, &ps->params);
		if (ret) {
			return ret;
		}
		ps->profile_set = true;
	}

	return wifi_ncp_ps_send_state(dev, true);
}

/* Apply a changed setting to a processor that already holds the profile: the
 * wakeup mode and the listen interval are configurable, the others need the
 * profile to be sent again.
 */
static int wifi_ncp_ps_apply(const struct device *dev, struct wifi_ncp_ps *ps, bool configurable)
{
	if (!ps->profile_set) {
		return 0;
	}
	if (configurable) {
		return wifi_ncp_ps_send_configure(dev, &ps->params);
	}

	return wifi_ncp_ps_send_profile(dev, &ps->params);
}

int wifi_ncp_ps_set(const struct device *dev, struct net_if *iface, struct wifi_ps_params *params)
{
	struct wifi_ncp_data *data = dev->data;
	struct wifi_ncp_ps *ps = &data->ps;
	struct wifi_ps_params saved;
	uint32_t listen_interval_tu;
	int ret = 0;

	ARG_UNUSED(iface);

	k_mutex_lock(&ps->lock, K_FOREVER);
	saved = ps->params;

	switch (params->type) {
	case WIFI_PS_PARAM_STATE:
		if (params->enabled == WIFI_PS_ENABLED) {
			ret = wifi_ncp_ps_enable(dev, ps);
		} else if (ps->profile_set) {
			ret = wifi_ncp_ps_send_state(dev, false);
		}
		ps->params.enabled = params->enabled;
		break;
	case WIFI_PS_PARAM_LISTEN_INTERVAL:
		listen_interval_tu = params->listen_interval * wifi_ncp_ps_beacon_int(dev);
		if (listen_interval_tu < WIFI_NCP_PS_LISTEN_INTERVAL_MIN_TU ||
		    listen_interval_tu > WIFI_NCP_PS_LISTEN_INTERVAL_MAX_TU) {
			params->fail_reason = WIFI_PS_PARAM_LISTEN_INTERVAL_RANGE_INVALID;
			ret = -EINVAL;
			goto out;
		}
		ps->params.listen_interval = params->listen_interval;
		ret = wifi_ncp_ps_apply(dev, ps, true);
		break;
	case WIFI_PS_PARAM_WAKEUP_MODE:
		ps->params.wakeup_mode = params->wakeup_mode;
		ret = wifi_ncp_ps_apply(dev, ps, true);
		break;
	case WIFI_PS_PARAM_TIMEOUT:
		if (params->timeout_ms > UINT16_MAX) {
			params->fail_reason = WIFI_PS_PARAM_FAIL_UNSPECIFIED;
			ret = -EINVAL;
			goto out;
		}
		ps->params.timeout_ms = params->timeout_ms;
		ret = wifi_ncp_ps_apply(dev, ps, false);
		break;
	case WIFI_PS_PARAM_EXIT_STRATEGY:
		ps->params.exit_strategy = params->exit_strategy;
		ret = wifi_ncp_ps_apply(dev, ps, false);
		break;
	case WIFI_PS_PARAM_MODE:
		/* The processor knows no WMM power save */
		if (params->mode != WIFI_PS_MODE_LEGACY) {
			params->fail_reason = WIFI_PS_PARAM_FAIL_OPERATION_NOT_SUPPORTED;
			ret = -ENOTSUP;
			goto out;
		}
		break;
	default:
		params->fail_reason = WIFI_PS_PARAM_FAIL_OPERATION_NOT_SUPPORTED;
		ret = -ENOTSUP;
		goto out;
	}

	if (ret) {
		ps->params = saved;
		ret = wifi_ncp_ps_failed(ret, params);
	}
out:
	k_mutex_unlock(&ps->lock);

	return ret;
}

int wifi_ncp_ps_get_config(const struct device *dev, struct net_if *iface,
			   struct wifi_ps_config *config)
{
	struct wifi_ncp_data *data = dev->data;
	struct wifi_ncp_ps *ps = &data->ps;
	struct wifi_ps_params *params = &config->ps_params;
	struct wifi_ncp_ps_get_state_rsp state;
	struct wifi_ncp_ps_get_profile_rsp profile;
	uint16_t beacon_int = wifi_ncp_ps_beacon_int(dev);
	int ret;

	ARG_UNUSED(iface);

	memset(config, 0, sizeof(*config));

	k_mutex_lock(&ps->lock, K_FOREVER);
	/* What the processor does not report comes from the settings kept */
	*params = ps->params;

	ret = wifi_ncp_ps_cmd(dev, WIFI_NCP_PS_GET_STATE, NULL, 0, &state, sizeof(state));
	if (ret == 0) {
		params->enabled = sys_le32_to_cpu(state.state) == WIFI_NCP_PS_ON ? WIFI_PS_ENABLED
										 : WIFI_PS_DISABLED;
	} else if (ret != WIFI_NCP_PS_STATUS_NO_PROFILE) {
		goto out;
	}

	ret = wifi_ncp_ps_cmd(dev, WIFI_NCP_PS_GET_PROFILE, NULL, 0, &profile, sizeof(profile));
	if (ret == 0) {
		const struct wifi_ncp_ps_profile_params *p = &profile.params;

		params->wakeup_mode = p->wakeup_mode == WIFI_NCP_PS_WAKEUP_LISTEN_INTERVAL
					      ? WIFI_PS_WAKEUP_MODE_LISTEN_INTERVAL
					      : WIFI_PS_WAKEUP_MODE_DTIM;
		params->listen_interval =
			DIV_ROUND_UP(sys_le16_to_cpu(p->listen_interval_tu), beacon_int);
		params->timeout_ms = sys_le16_to_cpu(p->idle_monitor_ms);
		params->exit_strategy = p->psp_mode == WIFI_NCP_PS_PSP_FAST
						? WIFI_PS_EXIT_EVERY_TIM
						: WIFI_PS_EXIT_CUSTOM_ALGO;
	} else if (ret != WIFI_NCP_PS_STATUS_NO_PROFILE) {
		goto out;
	}
	ret = 0;

out:
	k_mutex_unlock(&ps->lock);

	return ret > 0 ? -EIO : ret;
}
