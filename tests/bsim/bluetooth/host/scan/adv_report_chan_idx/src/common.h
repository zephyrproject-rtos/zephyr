/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_TESTS_BSIM_BLUETOOTH_HOST_SCAN_ADV_REPORT_CHAN_IDX_COMMON_H_
#define ZEPHYR_TESTS_BSIM_BLUETOOTH_HOST_SCAN_ADV_REPORT_CHAN_IDX_COMMON_H_

#include <stdint.h>

/* The peer advertises Manufacturer Specific Data with the test Company Identifier, a test
 * magic octet and a marker octet. The marker is the advertising channel index of the legacy
 * advertising, or TEST_MARKER_EXT_ADV for the extended advertising, followed by
 * TEST_EXT_ADV_PAYLOAD_LEN octets of a known payload for the extended advertising.
 */
#define TEST_COMPANY_ID          0xFFFFU
#define TEST_MAGIC               0xC1U
#define TEST_MARKER_EXT_ADV      0xFFU
#define TEST_EXT_ADV_PAYLOAD_LEN 46U

#define TEST_CHAN_IDX_FIRST 37U
#define TEST_CHAN_IDX_LAST  39U

#endif /* ZEPHYR_TESTS_BSIM_BLUETOOTH_HOST_SCAN_ADV_REPORT_CHAN_IDX_COMMON_H_ */
