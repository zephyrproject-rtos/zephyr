/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <utils/includes.h>
#include <utils/common.h>

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/net/wifi_nm.h>
#include <zephyr/shell/shell.h>
#include <zephyr/shell/shell_dummy.h>
#include <zephyr/ztest.h>

#include <supp_events.h>

#if defined(CONFIG_WIFI_HWSIM_NAN_SHARED_IFACE)
/* Private driver header: see target_include_directories() in CMakeLists.txt. */
#include "wifi_hwsim.h"
#endif

/*
 * Exercise real net_mgmt and HostAP paths with one STA and one NAN interface.
 * hwsim supplies a delayed cluster event; no NAN frames or peers are simulated.
 */
#define TEST_TIMEOUT_MS 5000

#if defined(CONFIG_WIFI_HWSIM_NAN_SHARED_IFACE)
static struct net_if *sta_iface(void)
{
	return net_if_lookup_by_dev(DEVICE_DT_GET(DT_NODELABEL(radio0)));
}

static struct net_if *nan_iface(void)
{
	return hwsim_get_secondary_iface(DEVICE_DT_GET(DT_NODELABEL(radio0)));
}
#else
static struct net_if *nan_iface(void)
{
	return net_if_lookup_by_dev(DEVICE_DT_GET(DT_NODELABEL(nan)));
}

static struct net_if *sta_iface(void)
{
	return net_if_lookup_by_dev(DEVICE_DT_GET(DT_NODELABEL(sta)));
}
#endif

static int nan_request(enum wifi_nan_operation op, struct wifi_nan_params *params)
{
	params->op = op;
	return net_mgmt(NET_REQUEST_WIFI_NAN, nan_iface(), params, sizeof(*params));
}

static void nan_command(enum wifi_nan_operation op)
{
	struct wifi_nan_params params = {0};

	zassert_ok(nan_request(op, &params), "NAN operation %d failed", op);
	zassert_equal(strncmp(params.resp, "OK", 2), 0, "NAN response: %s", params.resp);
}

static int nan_set_request(const char *name, const char *value, struct wifi_nan_params *params)
{
	snprintk(params->set.param, sizeof(params->set.param), "%s", name);
	snprintk(params->set.value, sizeof(params->set.value), "%s", value);
	return nan_request(WIFI_NAN_OP_SET, params);
}

static void nan_set(const char *name, const char *value)
{
	struct wifi_nan_params params = {0};

	zassert_ok(nan_set_request(name, value, &params), "NAN_SET %s failed", name);
	zassert_equal(strncmp(params.resp, "OK", 2), 0, "NAN response: %s", params.resp);
}

/* Run a shell command on the dummy backend and return its captured output. */
static const char *shell_run(int *ret, const char *fmt, ...)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();
	static char cmd[CONFIG_SHELL_CMD_BUFF_SIZE];
	size_t size;
	va_list ap;

	va_start(ap, fmt);
	vsnprintk(cmd, sizeof(cmd), fmt, ap);
	va_end(ap);

	shell_backend_dummy_clear_output(sh);
	*ret = shell_execute_cmd(sh, cmd);

	return shell_backend_dummy_get_output(sh, &size);
}

static int shell_get_id(const char *output, const char *prefix)
{
	const char *value = strstr(output, prefix);
	int id;

	if (value == NULL || sscanf(value + strlen(prefix), "%d", &id) != 1) {
		return -1;
	}

	return id;
}

struct bootstrap_event_capture {
	struct net_mgmt_event_callback callback;
	struct k_sem event_sem;
	uint64_t event;
	struct net_if *iface;
	struct wifi_nan_bootstrap_event info;
	bool callback_registered;
};

static struct bootstrap_event_capture bootstrap_capture;
static struct bootstrap_event_capture *active_bootstrap_capture;

static void wait_registered(struct net_if *iface)
{
	int64_t deadline = k_uptime_get() + TEST_TIMEOUT_MS;

	zassert_not_null(iface);
	while (wifi_nm_get_instance_iface(iface) == NULL && k_uptime_get() < deadline) {
		k_sleep(K_MSEC(10));
	}
	zassert_not_null(wifi_nm_get_instance_iface(iface), "Interface registration timed out");
}

static void wait_unregistered(struct net_if *iface)
{
	int64_t deadline = k_uptime_get() + TEST_TIMEOUT_MS;

	while (wifi_nm_get_instance_iface(iface) != NULL && k_uptime_get() < deadline) {
		k_sleep(K_MSEC(10));
	}
	zassert_is_null(wifi_nm_get_instance_iface(iface), "Interface removal timed out");
}

static void expect_status(const char *field)
{
	struct wifi_nan_params params = {0};

	zassert_ok(nan_request(WIFI_NAN_OP_STATUS, &params));
	zassert_not_null(strstr(params.resp, field), "Expected %s in %s", field, params.resp);
}

static void wait_cluster(const char *cluster)
{
	struct wifi_nan_params params = {0};
	int64_t deadline = k_uptime_get() + TEST_TIMEOUT_MS;

	do {
		zassert_ok(nan_request(WIFI_NAN_OP_STATUS, &params));
		if (strstr(params.resp, cluster) != NULL) {
			return;
		}
		k_sleep(K_MSEC(10));
	} while (k_uptime_get() < deadline);

	zassert_unreachable("Cluster event not consumed: %s", params.resp);
}

static void test_before(void *data)
{
	ARG_UNUSED(data);

	wait_registered(sta_iface());
	wait_registered(nan_iface());
	nan_command(WIFI_NAN_OP_STOP);
	nan_set("dual_band", "0");
	nan_set("master_pref", "10");
}

static void test_after(void *data)
{
	ARG_UNUSED(data);

	if (active_bootstrap_capture != NULL && active_bootstrap_capture->callback_registered) {
		net_mgmt_del_event_callback(&active_bootstrap_capture->callback);
		active_bootstrap_capture->callback_registered = false;
	}
	active_bootstrap_capture = NULL;

	if (net_if_is_admin_up(nan_iface())) {
		nan_command(WIFI_NAN_OP_STOP);
	}
}

/* Check separate roles and NAN identity, then verify NAN leaves STA status unchanged. */
ZTEST(nan_hwsim, test_registration_and_sta_isolation)
{
	struct wifi_nan_params params = {.op = WIFI_NAN_OP_START};
	struct wifi_iface_status sta_before = {0};
	struct wifi_iface_status sta_after = {0};
	int ret;

	zassert_not_equal(nan_iface(), sta_iface());
	zassert_equal(wifi_nm_get_instance_iface(nan_iface()),
		      wifi_nm_get_instance_iface(sta_iface()));
	zassert_equal(wifi_nm_get_type_iface(nan_iface()), BIT(WIFI_TYPE_NAN));
	zassert_equal(wifi_nm_get_type_iface(sta_iface()), BIT(WIFI_TYPE_STA));
	expect_status("nan_started=0\n");
	expect_status("nmi=02:00:00:00:00:02\n");
	zassert_ok(net_mgmt(NET_REQUEST_WIFI_IFACE_STATUS, sta_iface(), &sta_before,
			    sizeof(sta_before)));

	/* Synchronized NAN must not be enabled on the ordinary station interface. */
	ret = net_mgmt(NET_REQUEST_WIFI_NAN, sta_iface(), &params, sizeof(params));

	zassert_true(ret != 0 || strncmp(params.resp, "FAIL", 4) == 0,
		     "Station unexpectedly accepted NAN start");
	nan_set("cluster_id", "50:6f:9a:01:10:01");
	nan_command(WIFI_NAN_OP_START);
	wait_cluster("cluster_id=50:6f:9a:01:10:01\n");
	nan_command(WIFI_NAN_OP_STOP);

	zassert_ok(net_mgmt(NET_REQUEST_WIFI_IFACE_STATUS, sta_iface(), &sta_after,
			    sizeof(sta_after)));
	zassert_equal(sta_before.state, sta_after.state);
	zassert_equal(sta_before.iface_mode, sta_after.iface_mode);
	zassert_equal(wifi_nm_get_type_iface(sta_iface()), BIT(WIFI_TYPE_STA));
}

/* Reject duplicate start, tolerate repeated stop, and consume a fresh event after restart. */
ZTEST(nan_hwsim, test_start_cluster_stop_restart)
{
	struct wifi_nan_params params = {0};
	int ret;

	nan_set("cluster_id", "50:6f:9a:01:20:01");
	nan_command(WIFI_NAN_OP_START);
	expect_status("nan_started=1\n");
	wait_cluster("cluster_id=50:6f:9a:01:20:01\n");

	ret = nan_request(WIFI_NAN_OP_START, &params);

	zassert_true(ret != 0 || strncmp(params.resp, "FAIL", 4) == 0,
		     "Duplicate NAN start accepted");
	nan_command(WIFI_NAN_OP_STOP);
	expect_status("nan_started=0\n");
	nan_command(WIFI_NAN_OP_STOP);

	/* A new ID makes a stale status value insufficient to pass the restart. */
	nan_set("cluster_id", "50:6f:9a:01:20:02");
	nan_command(WIFI_NAN_OP_START);
	wait_cluster("cluster_id=50:6f:9a:01:20:02\n");
	nan_command(WIFI_NAN_OP_STOP);
	expect_status("nan_started=0\n");
}

/* Stop before the delayed notification and check that its cluster never reaches status. */
ZTEST(nan_hwsim, test_stop_cancels_pending_cluster)
{
	struct wifi_nan_params params = {0};

	nan_set("cluster_id", "50:6f:9a:01:30:01");
	nan_command(WIFI_NAN_OP_START);
	nan_command(WIFI_NAN_OP_STOP);

	/* Observe the entire notification window after stopping. */
	k_sleep(K_MSEC(2 * CONFIG_WIFI_HWSIM_NAN_CLUSTER_EVENT_DELAY_MS));
	expect_status("nan_started=0\n");
	zassert_ok(nan_request(WIFI_NAN_OP_STATUS, &params));
	zassert_is_null(strstr(params.resp, "cluster_id=50:6f:9a:01:30:01\n"),
			"Stopped operation delivered a cluster event");
}

/* Remove NAN with a pending event, reject requests while absent, then register and start again. */
ZTEST(nan_hwsim, test_remove_cancels_pending_cluster)
{
	struct wifi_nan_params params = {0};

	nan_set("cluster_id", "50:6f:9a:01:40:01");
	nan_command(WIFI_NAN_OP_START);
	zassert_ok(net_if_down(nan_iface()));
	wait_unregistered(nan_iface());
	/* Without an NM registration, the NAN device has no nan_cfg provider. */
	zassert_equal(nan_request(WIFI_NAN_OP_START, &params), -ENOTSUP);
	zassert_equal(nan_request(WIFI_NAN_OP_STATUS, &params), -ENOTSUP);
	k_sleep(K_MSEC(2 * CONFIG_WIFI_HWSIM_NAN_CLUSTER_EVENT_DELAY_MS));
	zassert_equal(wifi_nm_get_type_iface(sta_iface()), BIT(WIFI_TYPE_STA));

	zassert_ok(net_if_up(nan_iface()));
	wait_registered(nan_iface());
	expect_status("nan_started=0\n");
	expect_status("cluster_id=00:00:00:00:00:00\n");
	nan_set("dual_band", "0");
	nan_command(WIFI_NAN_OP_START);
	wait_cluster("cluster_id=50:6f:9a:01:00:02\n");
	nan_command(WIFI_NAN_OP_STOP);
	nan_set("cluster_id", "50:6f:9a:01:40:02");
	nan_command(WIFI_NAN_OP_START);
	wait_cluster("cluster_id=50:6f:9a:01:40:02\n");
}

/* Reject malformed management requests without preventing a subsequent valid start. */
ZTEST(nan_hwsim, test_invalid_management_requests)
{
	struct wifi_nan_params params = {0};

	zassert_equal(net_mgmt(NET_REQUEST_WIFI_NAN, nan_iface(), NULL, 0), -EINVAL);
	zassert_equal(nan_set_request("", "10", &params), -EINVAL);
	zassert_equal(nan_set_request("master_pref", "", &params), -EINVAL);
	zassert_equal(nan_request((enum wifi_nan_operation)-1, &params), -EINVAL);
	expect_status("nan_started=0\n");

	/* Rejected requests must leave the command path usable. */
	nan_set("cluster_id", "50:6f:9a:01:50:01");
	nan_command(WIFI_NAN_OP_START);
	wait_cluster("cluster_id=50:6f:9a:01:50:01\n");
}

/* HostAP must reject invalid settings while retaining the previously accepted configuration. */
ZTEST(nan_hwsim, test_rejected_configuration_preserves_valid_config)
{
	static const struct {
		const char *name;
		const char *value;
	} invalid[] = {
		{"master_pref", "0"},
		{"master_pref", "255"},
		{"cluster_id", "not-a-mac"},
		{"cluster_id", "02:00:00:00:00:02"},
	};

	nan_set("cluster_id", "50:6f:9a:01:60:01");
	for (size_t i = 0; i < ARRAY_SIZE(invalid); i++) {
		struct wifi_nan_params params = {0};
		int ret = nan_set_request(invalid[i].name, invalid[i].value, &params);

		zassert_true(ret != 0 || strncmp(params.resp, "FAIL", 4) == 0,
			     "Accepted invalid %s=%s", invalid[i].name, invalid[i].value);
	}
	expect_status("nan_started=0\n");
	/* Use the previous valid values without setting them again. */
	nan_command(WIFI_NAN_OP_START);
	wait_cluster("cluster_id=50:6f:9a:01:60:01\n");
}

/* Exercise a driver refusal, check for stray events, and retry with supported settings. */
ZTEST(nan_hwsim, test_failed_start_recovery)
{
	struct wifi_nan_params params = {0};
	int ret;

	nan_set("cluster_id", "50:6f:9a:01:70:01");
	/* HostAP accepts this setting, but the hwsim model supports one band. */
	nan_set("dual_band", "1");
	ret = nan_request(WIFI_NAN_OP_START, &params);
	zassert_true(ret != 0 || strncmp(params.resp, "FAIL", 4) == 0,
		     "Unsupported dual-band start accepted");
	expect_status("nan_started=0\n");
	k_sleep(K_MSEC(2 * CONFIG_WIFI_HWSIM_NAN_CLUSTER_EVENT_DELAY_MS));
	zassert_ok(nan_request(WIFI_NAN_OP_STATUS, &params));
	zassert_is_null(strstr(params.resp, "cluster_id=50:6f:9a:01:70:01\n"),
			"Failed start delivered a cluster event");
	nan_command(WIFI_NAN_OP_STOP);
	nan_set("dual_band", "0");
	nan_command(WIFI_NAN_OP_START);
	wait_cluster("cluster_id=50:6f:9a:01:70:01\n");
	expect_status("nan_started=1\n");
}

/* Removing and re-registering STA must preserve the active NAN context and cluster. */
ZTEST(nan_hwsim, test_sta_reregistration_preserves_nan)
{
	struct wifi_iface_status sta_status = {0};

	nan_set("cluster_id", "50:6f:9a:01:80:01");
	nan_command(WIFI_NAN_OP_START);
	wait_cluster("cluster_id=50:6f:9a:01:80:01\n");
	zassert_ok(net_if_down(sta_iface()));
	wait_unregistered(sta_iface());
	zassert_equal(wifi_nm_get_type_iface(nan_iface()), BIT(WIFI_TYPE_NAN));
	expect_status("nan_started=1\n");
	expect_status("cluster_id=50:6f:9a:01:80:01\n");

	zassert_ok(net_if_up(sta_iface()));
	wait_registered(sta_iface());
	zassert_equal(wifi_nm_get_instance_iface(sta_iface()),
		      wifi_nm_get_instance_iface(nan_iface()));
	zassert_equal(wifi_nm_get_type_iface(sta_iface()), BIT(WIFI_TYPE_STA));
	zassert_ok(net_mgmt(NET_REQUEST_WIFI_IFACE_STATUS, sta_iface(), &sta_status,
			    sizeof(sta_status)));
	zassert_equal(sta_status.iface_mode, WIFI_MODE_INFRA);
	expect_status("nan_started=1\n");
	expect_status("cluster_id=50:6f:9a:01:80:01\n");
	expect_status("nmi=02:00:00:00:00:02\n");
}

/*
 * This test covers below:
 * "wifi nan ..." shell commands must resolve to the dedicated NAN interface, not silently
 * fall back to the station interface (which rejects NAN operations, see
 * test_registration_and_sta_isolation above).
 */
ZTEST(nan_hwsim, test_shell_nan_start_stop_status)
{
	const char *out;
	int ret;

	shell_run(&ret, "wifi nan set cluster_id 50:6f:9a:01:90:01");
	zassert_ok(ret, "shell: NAN set cluster_id failed");
	shell_run(&ret, "wifi nan set dual_band 0");
	zassert_ok(ret, "shell: NAN set dual_band failed");
	shell_run(&ret, "wifi nan set master_pref 10");
	zassert_ok(ret, "shell: NAN set master_pref failed");

	shell_run(&ret, "wifi nan start");
	zassert_ok(ret, "shell: NAN start failed");

	out = shell_run(&ret, "wifi nan status");
	zassert_ok(ret, "shell: NAN status failed");
	zassert_not_null(strstr(out, "nan_started=1"),
			  "Shell NAN start did not reach the NAN interface: %s", out);

	wait_cluster("cluster_id=50:6f:9a:01:90:01\n");

	out = shell_run(&ret, "wifi nan status");
	zassert_ok(ret, "shell: NAN status failed");
	zassert_not_null(strstr(out, "cluster_id=50:6f:9a:01:90:01"),
			  "Unexpected cluster in shell NAN status: %s", out);

	shell_run(&ret, "wifi nan stop");
	zassert_ok(ret, "shell: NAN stop failed");

	out = shell_run(&ret, "wifi nan status");
	zassert_ok(ret, "shell: NAN status failed");
	zassert_not_null(strstr(out, "nan_started=0"),
			  "Shell NAN stop did not reach the NAN interface: %s", out);
}

/* Drive the extended NAN shell parsers and HostAP control-command parsers. */
ZTEST(nan_hwsim, test_shell_nan_hostap_args)
{
	static const char nd_pmk[] =
		"00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff";
	static const char srf_macs[] = "02:00:00:00:00:10,02:00:00:00:00:11,02:00:00:00:00:12,"
				       "02:00:00:00:00:13,02:00:00:00:00:14,02:00:00:00:00:15,"
				       "02:00:00:00:00:16";
	static const char *const invalid_commands[] = {
		"wifi nan publish -s nan.test --ttl 4294967296",
		"wifi nan publish -s nan.test --srv_proto_type 256",
		"wifi nan publish -s nan.test --pbm 65536",
		"wifi nan publish -s nan.test --sync 2",
		"wifi nan publish -s nan.test --match_filter_tx a1b2x",
		"wifi nan publish -s nan.test --nd_pmk 001122",
		"wifi nan publish -s nan.test --cipher_suites 1,,2",
		"wifi nan publish -s nan.test --cipher_suites 16",
		"wifi nan publish -s nan.test --forced_addr invalid",
		"wifi nan subscribe -s nan.test --srf_bf_len 256",
		"wifi nan subscribe -s nan.test --srf_bf_idx 4",
		"wifi nan subscribe -s nan.test --srf_mac_list 02:11:22:33:44:55,invalid",
		"wifi nan bootstrap -a 02:11:22:33:44:55 --handle 256 --method 1",
		"wifi nan bootstrap -a 02:11:22:33:44:55 --handle 1 --method 65536",
		"wifi nan bootstrap -a 02:11:22:33:44:55 --handle 1 --method 512",
	};
	const char *output;
	uint8_t full_filter[WIFI_NAN_MAX_MATCH_FILTER_LEN];
	struct wifi_nan_params typed_params = {0};
	struct wifi_nan_params cancel_params = {0};
	int publish_id;
	int subscribe_id;
	int ret;

	nan_command(WIFI_NAN_OP_START);

	output = shell_run(&ret, "wifi nan publish --service_name nan.test.publish "
				 "--srv_proto_type 2 --ttl 60 --freq 2437 "
				 "--freq_list 2437,5180 --ssi a1b2 --unsolicited 0 "
				 "--fsd 0 --close_proximity 1 --pbm 1 "
				 "--match_filter_tx a1b2 --match_filter_rx c3d4");
	zassert_ok(ret, "publish shell command failed (%d): %s", ret, output);
	publish_id = shell_get_id(output, "NAN publish ID: ");
	zassert_true(publish_id > 0, "HostAP rejected publish arguments: %s", output);

	shell_run(&ret, "wifi nan cancel_publish --publish_id %d", publish_id);
	zassert_ok(ret, "cancel publish shell command failed");

	/* Exercise the typed management API at the full 255-byte binary-filter limit. */
	for (size_t i = 0U; i < sizeof(full_filter); i++) {
		full_filter[i] = (uint8_t)i;
	}
	typed_params.op = WIFI_NAN_OP_PUBLISH;
	snprintk(typed_params.publish.service_name, sizeof(typed_params.publish.service_name),
		"nan.test.typed");
	typed_params.publish.srv_proto_type = WIFI_NAN_SRV_PROTO_GENERIC;
	typed_params.publish.unsolicited = true;
	typed_params.publish.solicited = true;
	typed_params.publish.fsd = true;
	typed_params.publish.match_filter_tx = full_filter;
	typed_params.publish.match_filter_tx_len = (uint8_t)sizeof(full_filter);
	typed_params.publish.match_filter_rx = full_filter;
	typed_params.publish.match_filter_rx_len = (uint8_t)sizeof(full_filter);
	ret = nan_request(WIFI_NAN_OP_PUBLISH, &typed_params);
	zassert_ok(ret, "HostAP rejected typed NAN publish parameters");
	publish_id = shell_get_id(typed_params.resp, "");
	zassert_true(publish_id > 0, "No publish ID in typed API response: %s",
		     typed_params.resp);
	cancel_params.op = WIFI_NAN_OP_CANCEL_PUBLISH;
	cancel_params.cancel_id = (uint8_t)publish_id;
	zassert_ok(nan_request(WIFI_NAN_OP_CANCEL_PUBLISH, &cancel_params),
		   "cancel typed publish failed");

	/* All publish options require 47 shell arguments including the command path.
	 * Use an invalid protocol so the test stops in the NAN parser without
	 * starting a publish operation.
	 */
	output = shell_run(&ret,
			   "wifi nan publish -s nan.test.full -p 99 -t 60 -f 2437 "
			   "-l 2437,5180 -d a1b2 -u 0 -o 1 -g 0 -y 0 -P 0 -R 0 "
			   "-C 0 -B 1 --match_filter_tx a1b2 --match_filter_rx c3d4 "
			   "-K 0 -N 0 --forced_addr 02:11:22:33:44:55 --nd_pmk %s "
			   "--cipher_suites 1 -S 0",
			   nd_pmk);
	zassert_equal(ret, -EINVAL, "full publish did not reach NAN argument validation: %s",
		      output);
	zassert_not_null(strstr(output, "srv_proto_type must"),
			 "full publish was rejected before NAN argument validation: %s", output);

	/* Exercise the P2P publish path separately. */
	output = shell_run(&ret, "wifi nan publish --service_name nan.test.p2p --srv_proto_type 2 "
				 "--p2p 1");
	zassert_ok(ret, "P2P publish shell command failed: %s", output);
	publish_id = shell_get_id(output, "NAN publish ID: ");
	zassert_true(publish_id > 0, "HostAP rejected p2p publish arguments: %s", output);
	shell_run(&ret, "wifi nan cancel_publish --publish_id %d", publish_id);
	zassert_ok(ret, "cancel P2P publish shell command failed");

	/* HostAP only supports the explicit security_required=0 form. */
	output = shell_run(&ret,
			   "wifi nan publish --service_name nan.test.security --cipher_suites 1 "
			   "--security_optional 1");
	zassert_ok(ret, "security publish shell command failed: %s", output);
	publish_id = shell_get_id(output, "NAN publish ID: ");
	zassert_true(publish_id > 0, "HostAP rejected security arguments: %s", output);
	shell_run(&ret, "wifi nan cancel_publish --publish_id %d", publish_id);
	zassert_ok(ret, "cancel security publish shell command failed");

	/* Security is required by default; optional security is not requested. HWSIM
	 * does not advertise random management-frame source-address support, so do
	 * not set forced_addr on this successful publish path.
	 */
	output = shell_run(&ret,
			   "wifi nan publish --service_name nan.test.ndp "
			   "--cipher_suites 1,2 --nd_pmk %s --data_path 1",
			   nd_pmk);
	zassert_ok(ret, "NDP publish shell command failed: %s", output);
	publish_id = shell_get_id(output, "NAN publish ID: ");
	zassert_true(publish_id > 0, "HostAP rejected NDP publish arguments: %s", output);
	shell_run(&ret, "wifi nan cancel_publish --publish_id %d", publish_id);
	zassert_ok(ret, "cancel NDP publish shell command failed");

	/* HWSIM lacks user-space synchronized discovery; HostAP must parse sync=1
	 * before rejecting the unsupported operation.
	 */
	output = shell_run(&ret, "wifi nan publish --service_name nan.test.sync --sync 1");
	zassert_equal(ret, -ENOEXEC, "sync publish should be rejected by HostAP: %s", output);

	/* The shell rejects malformed MACs before building a control command. */
	output = shell_run(&ret,
			   "wifi nan publish --service_name nan.test.addr --forced_addr invalid");
	zassert_equal(ret, -EINVAL, "Shell should reject an invalid forced address: %s", output);

	shell_run(&ret, "wifi nan publish --service_name nan.test.addr --forced_addr "
			"02:11:22:33:44:556");
	zassert_equal(ret, -EINVAL, "Overlong forced address was not rejected");
	output =
		shell_run(&ret,
			  "wifi nan subscribe --service_name nan.test.subscribe --srv_proto_type 2 "
			  "--active 1 --ttl 60 --freq 2437 --ssi a1b2 "
			  "--match_filter_tx a1b2 --match_filter_rx c3d4 --pbm 1 "
			  "--srf_include 1 --srf_mac_list %s --srf_bf_len 8 --srf_bf_idx 2",
			  srf_macs);
	zassert_ok(ret, "subscribe shell command failed: %s", output);
	subscribe_id = shell_get_id(output, "NAN subscribe ID: ");
	zassert_true(subscribe_id > 0, "HostAP rejected subscribe args / seven-MAC SRF list: %s",
		     output);
	shell_run(&ret, "wifi nan cancel_subscribe --subscribe_id %d", subscribe_id);
	zassert_ok(ret, "cancel subscribe shell command failed");

	/* Exercise shell parsing and dispatch through Wi-Fi management to the
	 * supplicant control-command path. HWSIM has no NAN peers or NDP support, so
	 * this checks error propagation only; it does not validate HostAP parsing or
	 * a bootstrap exchange.
	 */
	output = shell_run(&ret, "wifi nan bootstrap --peer_nmi 02:11:22:33:44:55 --handle 7 "
				 "--req_instance_id 9 --method 1 --auth");
	zassert_equal(ret, -ENOEXEC, "bootstrap shell arguments were not dispatched: %s", output);

	output = shell_run(&ret, "wifi nan bootstrap_reset --peer_nmi 02:11:22:33:44:55");
	zassert_equal(ret, -ENOEXEC, "bootstrap-reset shell arguments were not dispatched: %s",
		      output);

	for (size_t i = 0; i < ARRAY_SIZE(invalid_commands); i++) {
		shell_run(&ret, "%s", invalid_commands[i]);
		zassert_true(ret != 0, "Accepted out-of-range shell command: %s",
			     invalid_commands[i]);
	}
}

static void capture_bootstrap_event(struct net_mgmt_event_callback *callback, uint64_t event,
				    struct net_if *iface)
{
	struct bootstrap_event_capture *capture = active_bootstrap_capture;

	ARG_UNUSED(callback);
	if (capture == NULL) {
		return;
	}

	capture->event = event;
	capture->iface = iface;
	memcpy(&capture->info, callback->info, sizeof(capture->info));
	k_sem_give(&capture->event_sem);
}

ZTEST(nan_hwsim, test_shell_nan_bootstrap_event_translation)
{
	static const uint8_t expected_peer[WIFI_MAC_ADDR_LEN] = {0x02, 0x11, 0x22,
								 0x33, 0x44, 0x55};
	struct bootstrap_event_capture *capture = &bootstrap_capture;
	static const uint64_t event_mask = NET_EVENT_WIFI_NAN_BOOTSTRAP;
	char ifname[NET_IFNAMSIZ];
	char request[] = "NAN-BOOTSTRAP-REQUEST peer_nmi=02:11:22:33:44:55 "
			 "pbm=0x1234 handle=7 requestor_instance_id=9";
	char success[] = "NAN-BOOTSTRAP-SUCCESS peer_nmi=02:11:22:33:44:55 "
			 "pbm=0x1234 handle=7 requestor_instance_id=9";
	char failure[] = "NAN-BOOTSTRAP-FAILURE peer_nmi=02:11:22:33:44:55 "
			 "pbm=0x1234 reason=3 handle=7 requestor_instance_id=9";
	char invalid_pbm[] = "NAN-BOOTSTRAP-REQUEST peer_nmi=02:11:22:33:44:55 "
			     "pbm=0x10000 handle=7 requestor_instance_id=9";
	char invalid_reason[] = "NAN-BOOTSTRAP-FAILURE peer_nmi=02:11:22:33:44:55 "
				"pbm=0x1234 reason=256 handle=7 requestor_instance_id=9";
	char invalid_handle[] = "NAN-BOOTSTRAP-REQUEST peer_nmi=02:11:22:33:44:55 "
				"pbm=0x1234 handle=256 requestor_instance_id=9";
	char invalid_requestor[] = "NAN-BOOTSTRAP-REQUEST peer_nmi=02:11:22:33:44:55 "
				   "pbm=0x1234 handle=7 requestor_instance_id=256";

	zassert_true(net_if_get_name(nan_iface(), ifname, sizeof(ifname)) > 0);
	memset(capture, 0, sizeof(*capture));
	k_sem_init(&capture->event_sem, 0, 1);
	active_bootstrap_capture = capture;
	net_mgmt_init_event_callback(&capture->callback, capture_bootstrap_event, event_mask);
	net_mgmt_add_event_callback(&capture->callback);
	capture->callback_registered = true;

	zassert_ok(supplicant_send_wifi_mgmt_event(ifname, NET_EVENT_WIFI_CMD_NAN_BOOTSTRAP,
						   request, sizeof(request)));
	zassert_ok(k_sem_take(&capture->event_sem, K_SECONDS(1)));
	zassert_equal(capture->event, NET_EVENT_WIFI_NAN_BOOTSTRAP);
	zassert_equal(capture->iface, nan_iface());
	zassert_equal(capture->info.type, WIFI_NAN_BOOTSTRAP_REQUEST);
	zassert_mem_equal(capture->info.peer_nmi, expected_peer, sizeof(expected_peer));
	zassert_equal(capture->info.pbm, 0x1234);
	zassert_equal(capture->info.handle, 7);
	zassert_equal(capture->info.requestor_instance_id, 9);

	zassert_ok(supplicant_send_wifi_mgmt_event(ifname, NET_EVENT_WIFI_CMD_NAN_BOOTSTRAP,
						   success, sizeof(success)));
	zassert_ok(k_sem_take(&capture->event_sem, K_SECONDS(1)));
	zassert_equal(capture->event, NET_EVENT_WIFI_NAN_BOOTSTRAP);
	zassert_equal(capture->info.type, WIFI_NAN_BOOTSTRAP_SUCCESS);
	zassert_equal(capture->info.reason, 0);

	zassert_ok(supplicant_send_wifi_mgmt_event(ifname, NET_EVENT_WIFI_CMD_NAN_BOOTSTRAP,
						   failure, sizeof(failure)));
	zassert_ok(k_sem_take(&capture->event_sem, K_SECONDS(1)));
	zassert_equal(capture->event, NET_EVENT_WIFI_NAN_BOOTSTRAP);
	zassert_equal(capture->info.type, WIFI_NAN_BOOTSTRAP_FAILURE);
	zassert_equal(capture->info.reason, 3);

	zassert_ok(supplicant_send_wifi_mgmt_event(ifname, NET_EVENT_WIFI_CMD_NAN_BOOTSTRAP,
						   invalid_pbm, sizeof(invalid_pbm)));
	zassert_equal(k_sem_take(&capture->event_sem, K_MSEC(20)), -EAGAIN,
		      "Out-of-range PBM emitted a bootstrap event");
	zassert_ok(supplicant_send_wifi_mgmt_event(ifname, NET_EVENT_WIFI_CMD_NAN_BOOTSTRAP,
						   invalid_reason, sizeof(invalid_reason)));
	zassert_equal(k_sem_take(&capture->event_sem, K_MSEC(20)), -EAGAIN,
		      "Out-of-range failure reason emitted a bootstrap event");
	zassert_ok(supplicant_send_wifi_mgmt_event(ifname, NET_EVENT_WIFI_CMD_NAN_BOOTSTRAP,
							  invalid_handle, sizeof(invalid_handle)));
	zassert_equal(k_sem_take(&capture->event_sem, K_MSEC(20)), -EAGAIN,
		      "Out-of-range bootstrap handle emitted an event");
	zassert_ok(supplicant_send_wifi_mgmt_event(
			ifname, NET_EVENT_WIFI_CMD_NAN_BOOTSTRAP,
			invalid_requestor, sizeof(invalid_requestor)));
	zassert_equal(k_sem_take(&capture->event_sem, K_MSEC(20)), -EAGAIN,
		      "Out-of-range requestor instance ID emitted an event");

	net_mgmt_del_event_callback(&capture->callback);
	capture->callback_registered = false;
	active_bootstrap_capture = NULL;
}

ZTEST(nan_hwsim, test_nan_api_rejects_invalid_typed_parameters)
{
	struct wifi_nan_params params = {0};

	params.bootstrap.handle = 1U;
	params.bootstrap.method = WIFI_NAN_PBM_OPPORTUNISTIC << 9;

	zassert_equal(nan_request(WIFI_NAN_OP_BOOTSTRAP, &params), -EINVAL,
		      "Bootstrap forwarded reserved PBM bits");

	memset(&params, 0, sizeof(params));
	params.publish.match_filter_tx_len = 1U;
	params.publish.match_filter_tx = NULL;
	zassert_equal(nan_request(WIFI_NAN_OP_PUBLISH, &params), -EINVAL,
		      "Publish accepted a nonzero filter length with a NULL pointer");

	memset(&params, 0, sizeof(params));
	params.subscribe.srf_mac_count = WIFI_NAN_MAX_SRF_MAC_COUNT + 1U;
	zassert_equal(nan_request(WIFI_NAN_OP_SUBSCRIBE, &params), -EINVAL,
		      "Subscribe accepted too many SRF MAC addresses");

	memset(&params, 0, sizeof(params));
	memcpy(params.subscribe.service_name, "nan.test", sizeof("nan.test"));
	params.subscribe.srf_bf_idx = 4U;
	zassert_equal(nan_request(WIFI_NAN_OP_SUBSCRIBE, &params), -EINVAL,
		      "Subscribe accepted an out-of-range SRF bloom filter index");
}

ZTEST_SUITE(nan_hwsim, NULL, NULL, test_before, test_after, NULL);
