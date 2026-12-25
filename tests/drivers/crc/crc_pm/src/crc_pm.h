/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef TESTS_DRIVERS_CRC_CRC_PM_H_
#define TESTS_DRIVERS_CRC_CRC_PM_H_

#include <zephyr/device.h>
#include <zephyr/drivers/crc.h>
#include <zephyr/pm/device.h>
#include <zephyr/sys/crc.h>
#include <zephyr/ztest.h>

#define CRC_PM_NODE  DT_CHOSEN(zephyr_crc)
#define CRC_PM_SPLIT 7U

BUILD_ASSERT(DT_NODE_HAS_STATUS_OKAY(CRC_PM_NODE), "Missing zephyr,crc device");
BUILD_ASSERT(DT_NODE_HAS_COMPAT(CRC_PM_NODE, nxp_crc), "CRC PM tests require nxp,crc");

static const struct device *const crc_pm_dev = DEVICE_DT_GET(CRC_PM_NODE);
static const uint8_t crc_pm_input[] = {
	0x10, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef, 0x5a, 0xa5, 0x00, 0xff, 0x38,
};
/* CRC-32/ISO-HDLC of crc_pm_input. */
static const uint32_t crc_pm_expected = 0x84c12297U;
static struct crc_ctx crc_pm_ctx;

static inline struct crc_ctx crc_pm_initial_context(void)
{
	return (struct crc_ctx){
		.type = CRC32_IEEE,
		.polynomial = CRC32_IEEE_POLY,
		.seed = CRC32_IEEE_INIT_VAL,
		.reversed = CRC_FLAG_REVERSE_INPUT | CRC_FLAG_REVERSE_OUTPUT,
	};
}

static inline void crc_pm_cleanup(void)
{
	if (crc_pm_ctx.state == CRC_STATE_IN_PROGRESS) {
		(void)crc_finish(crc_pm_dev, &crc_pm_ctx);
	}
}

static inline void crc_pm_begin_open(void)
{
	int ret;

	crc_pm_ctx = crc_pm_initial_context();
	ret = crc_begin(crc_pm_dev, &crc_pm_ctx);
	zassert_ok(ret, "CRC begin returned %d", ret);

	ret = crc_update(crc_pm_dev, &crc_pm_ctx, crc_pm_input, CRC_PM_SPLIT);
	if (ret != 0) {
		crc_pm_cleanup();
	}
	zassert_ok(ret, "CRC first update returned %d", ret);
}

static inline void crc_pm_finish_open(void)
{
	int ret;

	ret = crc_update(crc_pm_dev, &crc_pm_ctx, &crc_pm_input[CRC_PM_SPLIT],
			 sizeof(crc_pm_input) - CRC_PM_SPLIT);
	if (ret != 0) {
		crc_pm_cleanup();
	}
	zassert_ok(ret, "CRC second update returned %d", ret);

	ret = crc_finish(crc_pm_dev, &crc_pm_ctx);
	zassert_ok(ret, "CRC finish returned %d", ret);
	zassert_equal(crc_pm_ctx.result, crc_pm_expected, "Incorrect CRC-32/IEEE result");
}

static inline void crc_pm_calculate(void)
{
	crc_pm_begin_open();
	crc_pm_finish_open();
}

static inline void crc_pm_expect_state(enum pm_device_state expected)
{
	enum pm_device_state state;

	zassert_ok(pm_device_state_get(crc_pm_dev, &state), "Read CRC PM state");
	zassert_equal(state, expected, "CRC state %d, expected %d", state, expected);
}

#endif /* TESTS_DRIVERS_CRC_CRC_PM_H_ */
