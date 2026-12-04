/*
 * SPDX-FileCopyrightText: 2026 Basalte bv
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * MDIO bus of the PHYs integrated in a Microchip KSZ9477 family switch. The PHYs have
 * no MDIO pins: their registers are registers of the switch, which this bus maps the
 * accesses of clause 22 to. The address of a PHY is the number of its port.
 */

#define DT_DRV_COMPAT microchip_ksz9477_mdio

#include <zephyr/device.h>
#include <zephyr/drivers/mdio.h>

#include "../dsa/dsa_ksz9477.h"

struct mdio_ksz9477_config {
	const struct device *dsa_switch;
};

static int mdio_ksz9477_read(const struct device *dev, uint8_t prtad, uint8_t regad,
			     uint16_t *data)
{
	const struct mdio_ksz9477_config *config = dev->config;

	return ksz9477_phy_read(config->dsa_switch, prtad, regad, data);
}

static int mdio_ksz9477_write(const struct device *dev, uint8_t prtad, uint8_t regad,
			      uint16_t data)
{
	const struct mdio_ksz9477_config *config = dev->config;

	return ksz9477_phy_write(config->dsa_switch, prtad, regad, data);
}

static DEVICE_API(mdio, mdio_ksz9477_api) = {
	.read = mdio_ksz9477_read,
	.write = mdio_ksz9477_write,
};

/* The switch is the parent node, which initializes first whatever the priority here is */
#define MDIO_KSZ9477_DEVICE(n)                                                                     \
	static const struct mdio_ksz9477_config mdio_ksz9477_config_##n = {                        \
		.dsa_switch = DEVICE_DT_GET(DT_INST_PARENT(n)),                                    \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(n, NULL, NULL, NULL, &mdio_ksz9477_config_##n, POST_KERNEL,          \
			      CONFIG_MDIO_INIT_PRIORITY, &mdio_ksz9477_api);

DT_INST_FOREACH_STATUS_OKAY(MDIO_KSZ9477_DEVICE)
