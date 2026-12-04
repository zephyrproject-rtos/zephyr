/*
 * Copyright (c) 2026 Xiaomi Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef HIDS_TEST_COMMON_H_
#define HIDS_TEST_COMMON_H_

#include <zephyr/bluetooth/services/hids.h>
#include <zephyr/types.h>
#include <zephyr/usb/class/hid.h>

/* One Report of each type, as configured by
 * CONFIG_BT_HIDS_{INPUT,OUTPUT,FEATURE}_REPORT_COUNT.
 */
#define TEST_REPORT_ID_INPUT        0x01U
#define TEST_REPORT_ID_OUTPUT       0x02U
#define TEST_REPORT_ID_FEATURE      0x03U
/* A second Feature Report, long enough to need several ATT Read Blob Requests */
#define TEST_REPORT_ID_FEATURE_LONG 0x04U

/* The server advertises under this name for the second Host only, so that the
 * second Host cannot connect before the first one.
 */
#define TEST_SECOND_HOST_ADV_NAME "HIDS tester 2"

/* Mouse (Input), keyboard LEDs (Output) and a vendor defined byte (Feature).
 * The Report Map has to describe every Report the HID Service exposes.
 */
/* The indentation mirrors the HID collection nesting. */
/* clang-format off */
/* Longer than one ATT PDU at the MTU this test negotiates, so a Host has to
 * use the Read Long Characteristic Value sub-procedure to read it.
 */
#define TEST_LONG_REPORT_LEN 200U

static const uint8_t test_report_map[] = {
	HID_USAGE_PAGE(HID_USAGE_GEN_DESKTOP),
	HID_USAGE(HID_USAGE_GEN_DESKTOP_MOUSE),
	HID_COLLECTION(HID_COLLECTION_APPLICATION),
		HID_REPORT_ID(TEST_REPORT_ID_INPUT),
		HID_USAGE(HID_USAGE_GEN_DESKTOP_POINTER),
		HID_COLLECTION(HID_COLLECTION_PHYSICAL),
			HID_USAGE_PAGE(HID_USAGE_GEN_BUTTON),
			HID_USAGE_MIN8(1),
			HID_USAGE_MAX8(3),
			HID_LOGICAL_MIN8(0),
			HID_LOGICAL_MAX8(1),
			HID_REPORT_SIZE(1),
			HID_REPORT_COUNT(3),
			HID_INPUT(0x02),
			HID_REPORT_SIZE(5),
			HID_REPORT_COUNT(1),
			HID_INPUT(0x03),
			HID_USAGE_PAGE(HID_USAGE_GEN_DESKTOP),
			HID_USAGE(HID_USAGE_GEN_DESKTOP_X),
			HID_USAGE(HID_USAGE_GEN_DESKTOP_Y),
			HID_LOGICAL_MIN8(-127),
			HID_LOGICAL_MAX8(127),
			HID_REPORT_SIZE(8),
			HID_REPORT_COUNT(2),
			HID_INPUT(0x06),
		HID_END_COLLECTION,
	HID_END_COLLECTION,

	HID_USAGE_PAGE(HID_USAGE_GEN_DESKTOP),
	HID_USAGE(HID_USAGE_GEN_DESKTOP_KEYBOARD),
	HID_COLLECTION(HID_COLLECTION_APPLICATION),
		HID_REPORT_ID(TEST_REPORT_ID_OUTPUT),
		HID_USAGE_PAGE(HID_USAGE_GEN_LEDS),
		HID_USAGE_MIN8(1),
		HID_USAGE_MAX8(5),
		HID_LOGICAL_MIN8(0),
		HID_LOGICAL_MAX8(1),
		HID_REPORT_SIZE(1),
		HID_REPORT_COUNT(5),
		HID_OUTPUT(0x02),
		HID_REPORT_SIZE(3),
		HID_REPORT_COUNT(1),
		HID_OUTPUT(0x03),
		HID_REPORT_ID(TEST_REPORT_ID_FEATURE),
		HID_USAGE_PAGE16(0xFF00),
		HID_USAGE(0x01),
		HID_LOGICAL_MIN8(0),
		HID_LOGICAL_MAX16(0xFF, 0x00),
		HID_REPORT_SIZE(8),
		HID_REPORT_COUNT(1),
		HID_FEATURE(0x02),
		HID_REPORT_ID(TEST_REPORT_ID_FEATURE_LONG),
		HID_USAGE_PAGE16(0xFF00),
		HID_USAGE(0x02),
		HID_LOGICAL_MIN8(0),
		HID_LOGICAL_MAX16(0xFF, 0x00),
		HID_REPORT_SIZE(8),
		HID_REPORT_COUNT(TEST_LONG_REPORT_LEN),
		HID_FEATURE(0x02),
	HID_END_COLLECTION,
};
/* clang-format on */

/* HID Information the server registers and the client verifies */
#define TEST_BCD_HID      0x0111U
#define TEST_COUNTRY_CODE 0x00U
#define TEST_HID_FLAGS    BT_HIDS_INFO_FLAG_NORMALLY_CONNECTABLE

/* Input Report payload: buttons (1) + X (1) + Y (1) */
#define TEST_INPUT_REPORT_LEN 3U
static const uint8_t test_input_data[TEST_INPUT_REPORT_LEN] = {0x01, 0x10, 0x20};

/* Output Report payload: the LED bitmap */
#define TEST_OUTPUT_REPORT_LEN 1U
static const uint8_t test_output_data[TEST_OUTPUT_REPORT_LEN] = {0x05};

/* Feature Report payload: the vendor defined byte */
#define TEST_FEATURE_REPORT_LEN 1U
static const uint8_t test_feature_data[TEST_FEATURE_REPORT_LEN] = {0x5A};
/* A Feature Report value the server application rejects */
static const uint8_t test_feature_rejected[TEST_FEATURE_REPORT_LEN] = {0xA5};

/* Feature Report payload the HOGP Host writes */
static const uint8_t test_feature_data_new[TEST_FEATURE_REPORT_LEN] = {0xA5};

/* Every octet of the long Feature Report */
#define TEST_LONG_REPORT_FILL 0x42U

/* Report characteristics of the HID Service, in handle order */
#define TEST_REPORT_COUNT 4U

/* The second HID Device of the HOGP Host test, which notifies and holds other values */
#define TEST_DEVICE_2_NAME "HOGP device 2"
static const uint8_t test_input_data_2[TEST_INPUT_REPORT_LEN] = {0x02, 0x30, 0x40};
static const uint8_t test_feature_data_2[TEST_FEATURE_REPORT_LEN] = {0x3C};

/* The HID Device of the HOGP Host test that registers malformed HID Services, one per
 * connection, in this order
 */
#define TEST_MALFORMED_NAME         "HOGP malformed"
#define TEST_MALFORMED_EMPTY        0U
#define TEST_MALFORMED_REPORT_LAST  1U
#define TEST_MALFORMED_DUPLICATE    2U
#define TEST_MALFORMED_DUPLICATE_ID 3U
#define TEST_MALFORMED_CCC_REFUSED  4U
#define TEST_MALFORMED_COUNT        5U

#endif /* HIDS_TEST_COMMON_H_ */
