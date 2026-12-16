/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stddef.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/otp.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/ztest.h>
#include <soc.h>

#define OCOTP_NODE DT_NODELABEL(ocotp)
#define OCOTP_SHADOW_BASE (DT_REG_ADDR(OCOTP_NODE) + offsetof(OCOTP_Type, OTP_SHADOW))

#if DT_NODE_HAS_COMPAT(OCOTP_NODE, nxp_rt7xx_ocotp)
#define OCOTP_SHADOW_SIZE 0x7a0U
#else
#define OCOTP_SHADOW_SIZE 0x7c0U
#endif

static const struct device *const otp_dev = DEVICE_DT_GET(OCOTP_NODE);

static void *ocotp_setup(void)
{
	zassert_true(device_is_ready(otp_dev));
	return NULL;
}

static void check_read(off_t offset, const uint8_t *expected, size_t len)
{
	uint8_t buffer[2 * sizeof(uint32_t)];

	for (size_t i = 0; i < len; i++) {
		buffer[i] = (uint8_t)~expected[i];
	}

	zassert_ok(otp_read(otp_dev, offset, buffer, len));
	zassert_mem_equal(buffer, expected, len);
}

ZTEST(nxp_rtxxx_ocotp, test_read)
{
	const uint32_t expected[] = {
		sys_read32(OCOTP_SHADOW_BASE),
		sys_read32(OCOTP_SHADOW_BASE + sizeof(uint32_t)),
	};
	uint8_t buffer;

	check_read(0, (const uint8_t *)expected, sizeof(expected));
	check_read(1, (const uint8_t *)expected + 1, sizeof(uint32_t) + 1);
	zassert_ok(otp_read(otp_dev, OCOTP_SHADOW_SIZE, &buffer, 0));
}

ZTEST(nxp_rtxxx_ocotp, test_read_at_end)
{
	const uint32_t expected =
		sys_read32(OCOTP_SHADOW_BASE + OCOTP_SHADOW_SIZE - sizeof(expected));

	check_read(OCOTP_SHADOW_SIZE - 1, (const uint8_t *)&expected + sizeof(expected) - 1, 1);
}

ZTEST(nxp_rtxxx_ocotp, test_invalid_read)
{
	uint8_t buffer[2];

	zassert_equal(otp_read(otp_dev, -1, buffer, 1), -EINVAL, "negative offset");
	zassert_equal(otp_read(otp_dev, 0, NULL, 1), -EINVAL, "null buffer");
	zassert_equal(otp_read(otp_dev, OCOTP_SHADOW_SIZE, buffer, 1), -EINVAL,
		      "offset at end of OTP");
	zassert_equal(otp_read(otp_dev, OCOTP_SHADOW_SIZE - 1, buffer, sizeof(buffer)), -EINVAL,
		      "read crosses end of OTP");
}

ZTEST_SUITE(nxp_rtxxx_ocotp, NULL, ocotp_setup, NULL, NULL, NULL);
