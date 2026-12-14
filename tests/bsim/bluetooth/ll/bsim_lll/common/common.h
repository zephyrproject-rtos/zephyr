/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_TESTS_BSIM_BLUETOOTH_LL_BSIM_LLL_COMMON_COMMON_H_
#define ZEPHYR_TESTS_BSIM_BLUETOOTH_LL_BSIM_LLL_COMMON_COMMON_H_

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/sys/byteorder.h>

/* The advertising and scan response data carry the step as Manufacturer
 * Specific Data of the company ID reserved for tests, so that the scanner
 * can tell the steps and the two kinds of data apart.
 */
#define TEST_COMPANY_ID    0xFFFFU
#define TEST_DATA_ADV      0x01U
#define TEST_DATA_SCAN_RSP 0x02U
#define TEST_DATA_LEN      4U

/* The scanner scans with this identity, which the advertiser puts on its
 * Filter Accept List.
 */
#define SCANNER_ADDR "C0:00:00:00:00:02"

/* The advertiser uses this identity in the steps in which the scanner filters
 * the advertisers.
 */
#define ADVERTISER_ADDR "C0:00:00:00:00:01"

/* The advertiser moves to the next step once the scanner has seen the
 * current one.
 */
enum test_step {
	/* ADV_NONCONN_IND */
	STEP_NONCONN,
	/* ADV_SCAN_IND, answered with a SCAN_RSP */
	STEP_SCAN,
	/* The advertising and scan response data updated while advertising */
	STEP_SCAN_UPDATE,
	/* Scan requests filtered, from a scanner on the Filter Accept List */
	STEP_FAL_ACCEPT,
	/* Scan requests filtered, from a scanner not on the Filter Accept List */
	STEP_FAL_REJECT,
	/* Advertisers filtered by the scanner, the advertiser not on its Filter Accept List */
	STEP_SCAN_FAL_REJECT,
	/* Advertisers filtered by the scanner, the advertiser on its Filter Accept List */
	STEP_SCAN_FAL_ACCEPT,
	/* Connectable advertising, with a connection that the central ends */
	STEP_CONN,
	/* High duty cycle directed advertising, with a connection that the peripheral ends */
	STEP_CONN_DIRECT,
	STEP_COUNT,
};

static inline void test_data_init(uint8_t *data, uint8_t kind, uint8_t step)
{
	sys_put_le16(TEST_COMPANY_ID, data);
	data[2] = kind;
	data[3] = step;
}

/* Registers what both ends of a connection of the test need */
void test_conn_init(void);

/* Runs one end of a connection that is being set up until it is disconnected:
 * data in both directions, encryption started by the central, and over the
 * encrypted link data again, a connection parameter update and a PHY update
 * to the 2M PHY by the central, a data length update by each end and data
 * once more, then a PHY update to the Coded PHY by the central and data again.
 * The end with is_disconnect ends the connection, once the other end has told
 * it over the backchannel that it has received everything.
 */
void test_conn_run(bool is_central, bool is_disconnect);

#endif /* ZEPHYR_TESTS_BSIM_BLUETOOTH_LL_BSIM_LLL_COMMON_COMMON_H_ */
