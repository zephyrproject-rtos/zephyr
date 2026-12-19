/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Check that genphy_get_plca_cfg() decodes the OPEN Alliance TC14 PLCA
 * registers, using a fake PHY whose registers are held in memory.
 */

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/net/mdio.h>
#include <zephyr/net/phy.h>
#include <zephyr/ztest.h>

#include "phy_oa_tc14_plca.h"

#define PLCA_REG_BASE 0xca00

/* IDVER, CTRL0, CTRL1, STATUS, TOTMR, BURST */
static uint16_t plca_regs[6];

static int fake_phy_read_c45(const struct device *dev, uint8_t devad, uint16_t regad,
			     uint16_t *data)
{
	ARG_UNUSED(dev);

	if (devad != MDIO_MMD_VENDOR_SPECIFIC2 || regad < PLCA_REG_BASE ||
	    regad >= PLCA_REG_BASE + ARRAY_SIZE(plca_regs)) {
		return -EIO;
	}

	*data = plca_regs[regad - PLCA_REG_BASE];

	return 0;
}

static DEVICE_API(ethphy, fake_phy_api) = {
	.read_c45 = fake_phy_read_c45,
};

DEVICE_DEFINE(fake_phy, "fake_phy", NULL, NULL, NULL, NULL, POST_KERNEL,
	      CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &fake_phy_api);

static void set_regs(uint16_t idver)
{
	plca_regs[0] = idver;
	plca_regs[1] = 0x8000; /* enabled */
	plca_regs[2] = 0x0803; /* node count 8, node ID 3 */
	plca_regs[3] = 0x8000; /* PLCA active */
	plca_regs[4] = 0x0020; /* TO timer 32 */
	plca_regs[5] = 0x0280; /* burst count 2, burst timer 128 */
}

ZTEST(oa_tc14_plca, test_get_plca_cfg)
{
	struct phy_plca_cfg cfg = {0};

	set_regs(0x0a10);

	zassert_ok(genphy_get_plca_cfg(DEVICE_GET(fake_phy), &cfg));
	zexpect_equal(cfg.version, 0x10);
	zexpect_true(cfg.enable);
	zexpect_equal(cfg.node_id, 3);
	zexpect_equal(cfg.node_count, 8);
	zexpect_equal(cfg.burst_count, 2);
	zexpect_equal(cfg.burst_timer, 128);
	zexpect_equal(cfg.to_timer, 32);
}

ZTEST(oa_tc14_plca, test_get_plca_cfg_wrong_map_id)
{
	struct phy_plca_cfg cfg = {0};

	set_regs(0x0b10);

	zassert_equal(genphy_get_plca_cfg(DEVICE_GET(fake_phy), &cfg), -ENODEV);
}

ZTEST_SUITE(oa_tc14_plca, NULL, NULL, NULL, NULL, NULL);
