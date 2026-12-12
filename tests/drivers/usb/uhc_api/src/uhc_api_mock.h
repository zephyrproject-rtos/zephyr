/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef UHC_API_MOCK_H_
#define UHC_API_MOCK_H_

#include <zephyr/drivers/usb/uhc.h>

/** Hook invocation order tokens for uhc_api_mock_call_order[] */
enum uhc_api_mock_hook_id {
	UHC_API_MOCK_HOOK_ROOT_PORT_RESET = 1,
	UHC_API_MOCK_HOOK_DEVICE_PREPARE,
	UHC_API_MOCK_HOOK_BUS_RESET,
	UHC_API_MOCK_HOOK_DEVICE_ALLOC,
	UHC_API_MOCK_HOOK_DEVICE_ADDRESS,
	UHC_API_MOCK_HOOK_DEVICE_FREE,
	UHC_API_MOCK_HOOK_ENDPOINTS_COMMIT,
	UHC_API_MOCK_HOOK_ENDPOINT_RECOVER,
};

#define UHC_API_MOCK_MAX_CALL_ORDER 16

struct uhc_api_mock_stats {
	int root_port_reset_calls;
	int device_prepare_calls;
	int bus_reset_calls;
	int device_alloc_calls;
	int device_address_calls;
	int device_free_calls;
	int endpoints_commit_calls;
	int endpoint_recover_calls;

	int root_port_reset_ret;
	int device_prepare_ret;
	int bus_reset_ret;
	int device_alloc_ret;
	int device_address_ret;
	int device_free_ret;
	int endpoints_commit_ret;
	int endpoint_recover_ret;

	uint8_t assigned_addr;
	uint8_t last_recover_ep;
	enum uhc_ep_recovery_reason last_recover_reason;

	int call_order[UHC_API_MOCK_MAX_CALL_ORDER];
	int call_order_count;
};

/** Per-mock-device statistics for the lifecycle ztests. */
struct uhc_api_mock_stats *uhc_api_mock_stats_get(const struct device *dev);

void uhc_api_mock_stats_reset(const struct device *dev);

#endif /* UHC_API_MOCK_H_ */
