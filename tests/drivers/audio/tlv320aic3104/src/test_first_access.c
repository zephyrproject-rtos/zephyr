/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/audio/codec.h>
#include <zephyr/device.h>
#include <zephyr/drivers/audio/tlv320aic3104.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/ztest.h>

#include "tlv320aic3104_emul.h"

/* No other suite may use this node: its driver must not have reached the bus yet */
#define NODE  DT_NODELABEL(tlv320aic3104_first_access)
#define CODEC DEVICE_DT_GET(NODE)
#define EMUL  EMUL_DT_GET(NODE)

#define REG_PAGE_SELECT         0x00U
#define REG_LINE1L_TO_LADC_CTRL 0x13U

ZTEST_SUITE(tlv320_first_access, NULL, NULL, NULL, NULL, NULL);

ZTEST(tlv320_first_access, test_first_access_selects_the_page)
{
	/* A warm boot can leave the codec on page 1 */
	zassert_ok(i2c_reg_write_byte(DEVICE_DT_GET(DT_BUS(NODE)), DT_REG_ADDR(NODE),
				      REG_PAGE_SELECT, 1U));

	zassert_ok(audio_codec_route_input(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_INPUT_LINE1));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_LINE1L_TO_LADC_CTRL), 0x00,
		      "R19 must be written on page 0");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 1, REG_LINE1L_TO_LADC_CTRL), 0x00,
		      "page 1 must stay untouched");
}
