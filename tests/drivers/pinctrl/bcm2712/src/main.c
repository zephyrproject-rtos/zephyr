/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/drivers/pinctrl.h>
#include <zephyr/ztest.h>

#define TEST_CONSUMER            DT_NODELABEL(test_consumer)
#define TEST_MMIO_BASE           0x10000U
#define TEST_MMIO_STRIDE         0x100U
#define TEST_MMIO_SIZE           0x30U
#define TEST_MMIO_INDEX(node_id) ((DT_REG_ADDR(node_id) - TEST_MMIO_BASE) / TEST_MMIO_STRIDE)

static uint32_t registers[6][TEST_MMIO_SIZE / sizeof(uint32_t)];
static size_t rp1_pin_count;

/* Keep the real Devicetree instances and redirect register access to test RAM. */
#undef DEVICE_MMIO_ROM_INIT
#define DEVICE_MMIO_ROM_INIT(node_id) ._mmio.addr = (mm_reg_t)registers[TEST_MMIO_INDEX(node_id)]
#include "pinctrl_bcm2712.c"

PINCTRL_DT_DEFINE(TEST_CONSUMER);

int raspberrypi_rp1_pinctrl_configure_pin(const struct raspberrypi_rp1_pinctrl_pinconfig *pin)
{
	zassert_equal(pin->pin_num, 14U);
	zassert_equal(pin->alt_func, 4U);
	rp1_pin_count++;

	return 0;
}

ZTEST(bcm2712_pinctrl, test_mixed_controller_state)
{
	const struct pinctrl_dev_config *config = PINCTRL_DT_DEV_CONFIG_GET(TEST_CONSUMER);

	memset(registers, 0x55, sizeof(registers));
	rp1_pin_count = 0U;
	zassert_equal(config->state_cnt, 1U);
	zassert_equal(config->states[0].pin_cnt, 13U);
	zassert_ok(pinctrl_apply_state_direct(config, &config->states[0]));

	/* C0 main GPIO30 uses ALT4. eMMC CMD and DAT7 change only their bias fields. */
	zassert_equal(registers[0][0x0c / 4], 0x54555555U);
	zassert_equal(registers[0][0x2c / 4], 0x55955559U);

	/* C0 AON SGPIO2 shares the first register, and SGPIO4 has its own. */
	zassert_equal(registers[1][0x00 / 4], 0x55555455U);
	zassert_equal(registers[1][0x04 / 4], 0x55555553U);
	zassert_equal(registers[1][0x18 / 4], 0x55555555U);

	/* D0 main GPIO30 moves to a packed slot and uses ALT1. */
	zassert_equal(registers[2][0x08 / 4], 0x51555555U);
	zassert_equal(registers[2][0x18 / 4], 0x59555595U);

	/* D0 AON uses its own layout for GPIO14 and the dedicated SGPIO5 register. */
	zassert_equal(registers[3][0x08 / 4], 0x55555552U);
	zassert_equal(registers[3][0x10 / 4], 0x55558555U);
	zassert_equal(registers[3][0x18 / 4], 0x55555955U);

	/* Both legacy compatibles use the C0 layout. */
	zassert_equal(registers[4][0x0c / 4], 0x54555555U);
	zassert_equal(registers[5][0x04 / 4], 0x55555551U);
	zassert_equal(rp1_pin_count, 1U);
}

ZTEST(bcm2712_pinctrl, test_invalid_pinmux_leaves_registers_untouched)
{
	static const struct {
		const struct device *dev;
		uint32_t pinmux;
	} invalid_pins[] = {
		{DEVICE_DT_GET(DT_NODELABEL(test_c0_main)), BCM2712_PINMUX(2, 0x10)},
		{DEVICE_DT_GET(DT_NODELABEL(test_c0_main)), BCM2712_PINMUX(4, 0xf)},
		{DEVICE_DT_GET(DT_NODELABEL(test_c0_main)), BCM2712_PINMUX(256, 0)},
		{DEVICE_DT_GET(DT_NODELABEL(test_c0_main)), BCM2712_PINMUX_LAYOUT(2, 1, 0x10)},
		{DEVICE_DT_GET(DT_NODELABEL(test_c0_main)), BCM2712_PINMUX(3, 8)},
		{DEVICE_DT_GET(DT_NODELABEL(test_c0_main)), BCM2712_SGPIO_PINMUX(0, 1)},
		{DEVICE_DT_GET(DT_NODELABEL(test_c0_main)), BCM2712_EMMC_PAD(11)},
		{DEVICE_DT_GET(DT_NODELABEL(test_c0_aon)), BCM2712_SGPIO_PINMUX(6, 1)},
		{DEVICE_DT_GET(DT_NODELABEL(test_c0_aon)), BCM2712_EMMC_PAD(BCM2712_EMMC_PAD_CMD)},
	};
	uint32_t before[sizeof(registers) / sizeof(uint32_t)];

	memset(registers, 0x55, sizeof(registers));
	memcpy(before, registers, sizeof(before));

	for (size_t i = 0; i < ARRAY_SIZE(invalid_pins); i++) {
		const struct brcm_bcm2712_pinctrl_pinconfig pin = {
			.dev = invalid_pins[i].dev,
			.pinmux = invalid_pins[i].pinmux,
			.pull = 2,
			.set_pull = true,
		};

		zassert_equal(brcm_bcm2712_pinctrl_configure_pin(&pin), -EINVAL, "pin %zu", i);
		zassert_mem_equal(registers, before, sizeof(registers));
	}
}

ZTEST(bcm2712_pinctrl, test_missing_or_unready_controller)
{
	struct device_state unready_state = {0};
	const struct device unready = {.state = &unready_state};
	struct brcm_bcm2712_pinctrl_pinconfig pin = {0};

	zassert_equal(brcm_bcm2712_pinctrl_configure_pin(NULL), -EINVAL);
	zassert_equal(brcm_bcm2712_pinctrl_configure_pin(&pin), -ENODEV);
	pin.dev = &unready;
	zassert_equal(brcm_bcm2712_pinctrl_configure_pin(&pin), -ENODEV);
}

ZTEST(bcm2712_pinctrl, test_reserved_bias_leaves_registers_untouched)
{
	struct brcm_bcm2712_pinctrl_pinconfig pin = {
		.dev = DEVICE_DT_GET(DT_NODELABEL(test_c0_main)),
		.pinmux = BCM2712_EMMC_PAD(BCM2712_EMMC_PAD_CMD),
		.pull = 3U,
		.set_pull = true,
	};
	uint32_t before[ARRAY_SIZE(registers[0])];

	memset(registers[0], 0x55, sizeof(registers[0]));
	memcpy(before, registers[0], sizeof(before));

	zassert_equal(brcm_bcm2712_pinctrl_configure_pin(&pin), -EINVAL);
	zassert_mem_equal(registers[0], before, sizeof(before));

	pin.set_pull = false;
	zassert_ok(brcm_bcm2712_pinctrl_configure_pin(&pin));
	zassert_mem_equal(registers[0], before, sizeof(before));
}

ZTEST_SUITE(bcm2712_pinctrl, NULL, NULL, NULL, NULL, NULL);
