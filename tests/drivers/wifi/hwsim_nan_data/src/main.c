/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/net/wifi_nm.h>
#include <zephyr/ztest.h>

#define TEST_TIMEOUT_MS 5000

#if !defined(CONFIG_WIFI_HWSIM_NAN_SHARED_IFACE)
/* ndi_separate / ndi_merged both declare a plain "sta" node; ndi_shared_iface has no
 * STA role at all (see ndi_shared_iface.overlay), so it skips this helper entirely.
 */
static struct net_if *sta_iface(void)
{
	return net_if_lookup_by_dev(DEVICE_DT_GET(DT_NODELABEL(sta)));
}
#endif

ZTEST(nan_hwsim_data, test_nan_data_iface_capability)
{
	int64_t deadline = k_uptime_get() + TEST_TIMEOUT_MS;
	struct net_if *ndi = NULL;
	struct net_if *nmi = NULL;

	/*
	 * net_if_get_wifi_nan()/net_if_get_wifi_nan_data() only resolve once
	 * wpa_supplicant has finished registering the role with wifi_nm, so
	 * poll rather than resolving once.
	 */
	do {
		ndi = net_if_get_wifi_nan_data();
		nmi = net_if_get_wifi_nan();
		if (ndi != NULL && nmi != NULL) {
			break;
		}
		k_sleep(K_MSEC(10));
	} while (k_uptime_get() < deadline);

	zassert_not_null(ndi, "No NAN data interface registered");
	zassert_not_null(nmi, "No NAN management interface registered");
	zassert_true((wifi_nm_get_type_iface(ndi) & BIT(WIFI_TYPE_NAN_DATA)) != 0,
		     "NDI missing NAN_DATA role bit");
	zassert_true((wifi_nm_get_type_iface(nmi) & BIT(WIFI_TYPE_NAN)) != 0,
		     "NMI missing NAN role bit");

	if (ndi == nmi) {
		/* Single-vdev topology (ndi_merged): one net_if serves both roles. */
		zassert_equal(wifi_nm_get_type_iface(ndi),
			      BIT(WIFI_TYPE_NAN) | BIT(WIFI_TYPE_NAN_DATA),
			      "Merged interface role mask incomplete");
	} else {
		/* ndi_separate / ndi_shared_iface: distinct net_ifs per role. */
		zassert_false((wifi_nm_get_type_iface(ndi) & BIT(WIFI_TYPE_NAN)) != 0,
			      "Dedicated NDI must not also carry the NAN role");
		zassert_false((wifi_nm_get_type_iface(nmi) & BIT(WIFI_TYPE_NAN_DATA)) != 0,
			      "Dedicated NMI must not also carry the NAN_DATA role");
	}

#if !defined(CONFIG_WIFI_HWSIM_NAN_SHARED_IFACE)
	/*
	 * A plain STA interface also registers with wpa_supplicant alongside the
	 * NAN-family interface(s) above. This must succeed too: with 3+ real net_ifs
	 * live at once, a wpa_supplicant interface_add can fail (eloop/select resource
	 * exhaustion) without affecting the NAN-only assertions above, so check it
	 * explicitly rather than relying on the NAN checks to catch it.
	 */
	struct net_if *sta = sta_iface();
	int64_t sta_deadline = k_uptime_get() + TEST_TIMEOUT_MS;

	zassert_not_null(sta, "No STA interface found");
	while (wifi_nm_get_type_iface(sta) == 0 && k_uptime_get() < sta_deadline) {
		k_sleep(K_MSEC(10));
	}
	zassert_equal(wifi_nm_get_type_iface(sta), BIT(WIFI_TYPE_STA),
		      "STA interface failed to register with wpa_supplicant");
#endif
}

ZTEST_SUITE(nan_hwsim_data, NULL, NULL, NULL, NULL, NULL);
