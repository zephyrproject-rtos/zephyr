/*
 * Copyright (c) 2026 Espressif Systems (Shanghai) Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Checks that the espressif,esp32-brownout node programs the VDD brown-out
 * detector as the devicetree describes. After the driver configures the
 * detector at PRE_KERNEL_1, the test reads the detector registers back and
 * checks the threshold code, the enable and reset bits, the flash suspend
 * and RF power-down bits, and that the early analog reset is disabled.
 *
 * The supply voltage is not lowered, so the test does not check that the
 * detector trips. On ESP32-P4 v0.x the hardware uses a fixed threshold and
 * the threshold check is skipped.
 */

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#define BROWNOUT_NODE DT_NODELABEL(brownout)

#if DT_NODE_HAS_STATUS_OKAY(BROWNOUT_NODE)

#if defined(CONFIG_SOC_SERIES_ESP32)
#include <hal/efuse_hal.h>
#include <soc/chip_revision.h>
#include <soc/rtc_cntl_struct.h>
#elif defined(CONFIG_SOC_SERIES_ESP32S2) || defined(CONFIG_SOC_SERIES_ESP32S3) ||                  \
	defined(CONFIG_SOC_SERIES_ESP32C2) || defined(CONFIG_SOC_SERIES_ESP32C3)
#include <hal/regi2c_ctrl.h>
#include <soc/regi2c_brownout.h>
#include <soc/rtc_cntl_struct.h>
#else
#include <hal/regi2c_ctrl.h>
#include <soc/lp_analog_peri_struct.h>
#include <soc/regi2c_brownout.h>
#if defined(CONFIG_SOC_SERIES_ESP32P4)
#include <hal/efuse_hal.h>
#include <soc/chip_revision.h>
#endif
#if defined(CONFIG_SOC_SERIES_ESP32C61)
#define BOD_LP_ANA LP_ANA
#else
#define BOD_LP_ANA LP_ANA_PERI
#endif
#endif

struct threshold_entry {
	uint32_t microvolt;
	uint8_t code;
};

static uint8_t expected_threshold_code(uint32_t microvolt)
{
	static const struct threshold_entry table[] = {
#if defined(CONFIG_SOC_SERIES_ESP32)
		{2430000U, 0U}, {2480000U, 1U}, {2580000U, 2U}, {2620000U, 3U},
		{2670000U, 4U}, {2700000U, 5U}, {2770000U, 6U}, {2800000U, 7U},
#elif defined(CONFIG_SOC_SERIES_ESP32S2) || defined(CONFIG_SOC_SERIES_ESP32S3)
		{3300000U, 1U}, {3190000U, 2U}, {2980000U, 3U}, {2840000U, 4U},
		{2670000U, 5U}, {2560000U, 6U}, {2440000U, 7U},
#elif defined(CONFIG_SOC_SERIES_ESP32C2) || defined(CONFIG_SOC_SERIES_ESP32C3) ||                  \
	defined(CONFIG_SOC_SERIES_ESP32C5) || defined(CONFIG_SOC_SERIES_ESP32C6) ||                \
	defined(CONFIG_SOC_SERIES_ESP32C61)
		{3270000U, 2U}, {3100000U, 3U}, {2920000U, 4U}, {2760000U, 5U},
		{2640000U, 6U}, {2510000U, 7U},
#elif defined(CONFIG_SOC_SERIES_ESP32H2)
		{2570000U, 0U}, {2620000U, 1U}, {2670000U, 2U}, {2730000U, 3U},
		{2780000U, 4U}, {2830000U, 5U}, {2880000U, 6U}, {2940000U, 7U},
#elif defined(CONFIG_SOC_SERIES_ESP32P4)
		{2420000U, 5U}, {2520000U, 6U}, {2600000U, 7U},
#elif defined(CONFIG_SOC_SERIES_ESP32S31)
		{3140000U, 2U}, {2950000U, 3U}, {2790000U, 4U}, {2650000U, 5U},
		{2510000U, 6U}, {2400000U, 7U},
#else
#error Unsupported Espressif SoC
#endif
	};

	for (size_t i = 0U; i < ARRAY_SIZE(table); i++) {
		if (table[i].microvolt == microvolt) {
			return table[i].code;
		}
	}

	zassert_unreachable("unsupported threshold %u uV", microvolt);
	return 0xffU;
}

ZTEST(brownout, test_device_is_ready)
{
	const struct device *dev = DEVICE_DT_GET(BROWNOUT_NODE);

	zassert_true(device_is_ready(dev), "brown-out detector is not ready");
}

ZTEST(brownout, test_registers_match_devicetree)
{
	const uint32_t expected_flash_pd =
		(DT_PROP(BROWNOUT_NODE, espressif_no_flash_power_down) == 0) ? 1U : 0U;
	const uint32_t expected_rf_pd =
		(DT_PROP(BROWNOUT_NODE, espressif_no_rf_power_down) == 0) ? 1U : 0U;
	const uint8_t expected_code =
		expected_threshold_code(DT_PROP(BROWNOUT_NODE, brown_out_threshold_microvolt));

#if defined(CONFIG_SOC_SERIES_ESP32)
	zassert_equal(RTCCNTL.brown_out.thres, expected_code, "threshold mismatch");
	zassert_equal(RTCCNTL.brown_out.ena, 1U, "detector is not enabled");
	if (ESP_CHIP_REV_ABOVE(efuse_hal_chip_revision(), 100) == 0) {
		zassert_equal(RTCCNTL.brown_out.rst_ena, 0U, "reset should be off on rev 0");
		zassert_equal(RTCCNTL.int_ena.rtc_brown_out, 1U, "interrupt is not enabled");
	} else {
		zassert_equal(RTCCNTL.brown_out.rst_ena, 1U, "reset is not enabled");
	}
	zassert_equal(RTCCNTL.brown_out.close_flash_ena, expected_flash_pd,
		      "flash suspend mismatch");
	zassert_equal(RTCCNTL.brown_out.pd_rf_ena, expected_rf_pd, "RF power-down mismatch");
#elif defined(CONFIG_SOC_SERIES_ESP32S2) || defined(CONFIG_SOC_SERIES_ESP32S3) ||                  \
	defined(CONFIG_SOC_SERIES_ESP32C2) || defined(CONFIG_SOC_SERIES_ESP32C3)
	zassert_equal(REGI2C_READ_MASK(I2C_BOD, I2C_BOD_THRESHOLD), expected_code,
		      "threshold mismatch");
	zassert_equal(RTCCNTL.brown_out.ena, 1U, "detector is not enabled");
	zassert_equal(RTCCNTL.brown_out.rst_ena, 1U, "reset is not enabled");
	zassert_equal(RTCCNTL.brown_out.close_flash_ena, expected_flash_pd,
		      "flash suspend mismatch");
	zassert_equal(RTCCNTL.brown_out.pd_rf_ena, expected_rf_pd, "RF power-down mismatch");
#if !defined(CONFIG_SOC_SERIES_ESP32S2)
	zassert_equal(RTCCNTL.brown_out.ana_rst_en, 0U, "early analog reset is still enabled");
#endif
#else
#if defined(CONFIG_SOC_SERIES_ESP32H2)
	zassert_equal(REGI2C_READ_MASK(I2C_BOD, I2C_BOD_THRESHOLD_L), expected_code,
		      "low threshold mismatch");
	zassert_equal(REGI2C_READ_MASK(I2C_BOD, I2C_BOD_THRESHOLD_H), expected_code,
		      "high threshold mismatch");
#elif defined(CONFIG_SOC_SERIES_ESP32P4)
	if (ESP_CHIP_REV_ABOVE(efuse_hal_chip_revision(), 100) != 0) {
		zassert_equal(REGI2C_READ_MASK(I2C_BOD, I2C_BOD_THRESHOLD_L), expected_code,
			      "low threshold mismatch");
		zassert_equal(REGI2C_READ_MASK(I2C_BOD, I2C_BOD_THRESHOLD_H), expected_code,
			      "high threshold mismatch");
	}
#else
	zassert_equal(REGI2C_READ_MASK(I2C_BOD, I2C_BOD_THRESHOLD), expected_code,
		      "threshold mismatch");
#endif
	zassert_equal(BOD_LP_ANA.bod_mode0_cntl.bod_mode0_intr_ena, 1U, "detector is not enabled");
	zassert_equal(BOD_LP_ANA.bod_mode0_cntl.bod_mode0_reset_ena, 1U, "reset is not enabled");
	zassert_equal(BOD_LP_ANA.bod_mode0_cntl.bod_mode0_close_flash_ena, expected_flash_pd,
		      "flash suspend mismatch");
	zassert_equal(BOD_LP_ANA.bod_mode0_cntl.bod_mode0_pd_rf_ena, expected_rf_pd,
		      "RF power-down mismatch");
	zassert_equal(BOD_LP_ANA.bod_mode1_cntl.bod_mode1_reset_ena, 0U,
		      "early analog reset is still enabled");
#endif
}

#else

BUILD_ASSERT(!DT_HAS_COMPAT_STATUS_OKAY(espressif_esp32_brownout),
	     "brown-out detector node is enabled");

#endif

ZTEST_SUITE(brownout, NULL, NULL, NULL, NULL, NULL);
