/**
 * Common functions and helpers for BSIM GATT tests
 *
 * Copyright (c) 2022 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/bluetooth/uuid.h>

#define FORCE_FLAG(flag, val) (void)atomic_set(&flag, (atomic_t)val)

#define CHRC_SIZE 10
#define LONG_CHRC_SIZE 40

#define TEST_SERVICE_UUID                                                                          \
	BT_UUID_DECLARE_128(0x01, 0x23, 0x45, 0x67, 0x89, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06,      \
			    0x07, 0x08, 0x09, 0x00, 0x00)

#define TEST_CHRC_UUID                                                                             \
	BT_UUID_DECLARE_128(0x01, 0x23, 0x45, 0x67, 0x89, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06,      \
			    0x07, 0x08, 0x09, 0xFF, 0x00)

#define TEST_LONG_CHRC_UUID                                                                        \
	BT_UUID_DECLARE_128(0x01, 0x23, 0x45, 0x67, 0x89, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06,      \
			    0x07, 0x08, 0x09, 0xFF, 0x11)

/* Handle and length preceding each value in ATT_MULTIPLE_HANDLE_VALUE_NTF */
#define NOTIFY_MULT_TUPLE_HDR_LEN 4U

#define NOTIFICATION_COUNT          10U
#define FALLBACK_SHORT_LEN          5U
#define FALLBACK_NOTIFICATION_COUNT 4U

/* Multiple Handle Value Notification adds a 2-octet value length field. */
#define NOTIFY_MULT_VALUE_OVERHEAD 2U

BUILD_ASSERT(NOTIFICATION_COUNT % 2U == 0U);
