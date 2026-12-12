/*
 * Copyright 2024, PHYTEC America, LLC
 * Author: Florijan Plohl <florijan.plohl@norik.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ti_dp83867

#include <zephyr/kernel.h>
#include <zephyr/net/phy.h>
#include <zephyr/net/mii.h>
#include <zephyr/drivers/mdio.h>
#include <string.h>
#include <zephyr/sys/util_macro.h>
#include <zephyr/drivers/gpio.h>

#define LOG_MODULE_NAME phy_ti_dp83867
#define LOG_LEVEL       CONFIG_PHY_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(LOG_MODULE_NAME, LOG_LEVEL);

#include "phy_mii.h"

#define PHY_TI_DP83867_PHYSTS                 0x11
#define PHY_TI_DP83867_PHYSTS_LINKSTATUS_MASK BIT(10)
#define PHY_TI_DP83867_PHYSTS_LINKDUPLEX_MASK BIT(13)
#define PHY_TI_DP83867_PHYSTS_LINKSPEED_MASK  (BIT(14) | BIT(15))
#define PHY_TI_DP83867_PHYSTS_LINKSPEED_SHIFT (14U)

#define PHY_TI_DP83867_PHYSTS_LINKSPEED_10M   (0U)
#define PHY_TI_DP83867_PHYSTS_LINKSPEED_100M  (1U)
#define PHY_TI_DP83867_PHYSTS_LINKSPEED_1000M (2U)

#define PHY_TI_DP83867_RESET_PULSE_WIDTH 1
#define PHY_TI_DP83867_POR_DELAY         200

#define PHY_TI_DP83867_MICR                    0x0012
#define PHY_TI_DP83867_ISR                     0x0013
#define PHY_TI_DP83867_LINK_STATUS_CHNG_INT_EN BIT(10)
#define PHY_TI_DP83867_CFG3                    0x001e
#define PHY_TI_DP83867_INT_EN                  BIT(7)

#define PHY_TI_DP83867_PHYCR			0x0010
#define PHY_TI_DP83867_FIFO_DEPTH_MASK		(BIT(14) | BIT(15))
#define PHY_TI_DP83867_FIFO_DEPTH_SHIFT	14
#define PHY_TI_DP83867_FIFO_DEPTH_3B		0x0
#define PHY_TI_DP83867_FIFO_DEPTH_4B		0x1
#define PHY_TI_DP83867_FIFO_DEPTH_6B		0x2
#define PHY_TI_DP83867_FIFO_DEPTH_8B		0x3
#define DP83867_CTRL				0x1f
#define DP83867_SWRESET			BIT(15)
#define DP83867_SWRESTART			BIT(14)
#define DP83867_CFG4_REG			0x0031
#define DP83867_CFG4_RX_STRAP_BIT		BIT(7)
#define MMD_CTRL_ADDR				0x0D
#define MMD_CTRL_DATA				0x0E
#define DP83867_REGCR_FUNC_ADDR		(0x0 << 14)
#define DP83867_REGCR_FUNC_DATA_NO_POSTINC	(0x1 << 14)

#define DP83867_RGMIICTL1			0x32
#define DP83867_RGMIIDCTL			0x86

#define DP83867_RGMII_TX_CLK_DELAY_EN		BIT(1)
#define DP83867_RGMII_RX_CLK_DELAY_EN		BIT(0)

#define DP83867_RGMII_TX_CLK_DELAY_MASK		GENMASK(7, 4)
#define DP83867_RGMII_RX_CLK_DELAY_MASK		GENMASK(3, 0)

/* The delay is 250 ps for the value 0 and has steps of 250 ps */
#define DP83867_RGMII_CLK_DELAY_STEP_PS		250
#define DP83867_RGMII_CLK_DELAY_MAX_PS		4000
#define DP83867_RGMII_CLK_DELAY_DEFAULT_PS	2000

struct ti_dp83867_config {
	uint8_t addr;
	const struct device *mdio_dev;
	uint8_t rx_clk_delay;
	uint8_t tx_clk_delay;
	uint8_t conn_type;
	enum phy_link_speed default_speeds;
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(reset_gpios)
	const struct gpio_dt_spec reset_gpio;
#endif
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios)
	const struct gpio_dt_spec interrupt_gpio;
#endif
	bool rxctrl_strap_quirk;
};

struct ti_dp83867_data {
	const struct device *dev;
	struct phy_link_state state;
	phy_callback_t cb;
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios)
	struct gpio_callback gpio_callback;
#endif
	void *cb_data;
	struct k_mutex mutex;
	struct k_work_delayable phy_monitor_work;
};

static int phy_ti_dp83867_read(const struct device *dev, uint16_t reg_addr, uint32_t *data)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct ti_dp83867_config *config = dev->config;
	int ret;

	/* Make sure excessive bits 16-31 are reset */
	*data = 0U;

	ret = mdio_read(config->mdio_dev, config->addr, reg_addr, (uint16_t *)data);
	if (ret) {
		return ret;
	}

	return 0;
}

static int phy_ti_dp83867_write(const struct device *dev, uint16_t reg_addr, uint32_t data)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct ti_dp83867_config *config = dev->config;
	int ret;

	ret = mdio_write(config->mdio_dev, config->addr, reg_addr, (uint16_t)data);
	if (ret) {
		return ret;
	}

	return 0;
}

static int phy_ti_dp83867_indirect_read(const struct device *dev, uint16_t reg_addr,
					uint32_t *data)
{
	const struct ti_dp83867_config *config = dev->config;
	int ret;

	ret = mdio_write(config->mdio_dev, config->addr, MMD_CTRL_ADDR,
			 DP83867_REGCR_FUNC_ADDR | DP83867_CTRL);

	if (ret) {
		return ret;
	}

	ret = mdio_write(config->mdio_dev, config->addr, MMD_CTRL_DATA, reg_addr);
	if (ret) {
		return ret;
	}

	ret = mdio_write(config->mdio_dev, config->addr, MMD_CTRL_ADDR,
			 DP83867_REGCR_FUNC_DATA_NO_POSTINC | DP83867_CTRL);
	if (ret) {
		return ret;
	}

	ret = mdio_read(config->mdio_dev, config->addr, MMD_CTRL_DATA, (uint16_t *)data);
	return ret;
}

static int phy_ti_dp83867_indirect_write(const struct device *dev, uint16_t reg_addr,
					 uint32_t data)
{
	const struct ti_dp83867_config *config = dev->config;
	int ret;

	ret = mdio_write(config->mdio_dev, config->addr, MMD_CTRL_ADDR,
			 DP83867_REGCR_FUNC_ADDR | DP83867_CTRL);
	if (ret) {
		return ret;
	}

	ret = mdio_write(config->mdio_dev, config->addr, MMD_CTRL_DATA, reg_addr);
	if (ret) {
		return ret;
	}

	ret = mdio_write(config->mdio_dev, config->addr, MMD_CTRL_ADDR,
			 DP83867_REGCR_FUNC_DATA_NO_POSTINC | DP83867_CTRL);
	if (ret) {
		return ret;
	}

	ret = mdio_write(config->mdio_dev, config->addr, MMD_CTRL_DATA, (uint16_t)data);
	return ret;
}

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios)
static int phy_ti_dp83867_clear_interrupt(struct ti_dp83867_data *data)
{
	const struct device *dev = data->dev;
	const struct ti_dp83867_config *config = dev->config;
	uint32_t reg_val;
	int ret;

	/* Lock mutex */
	ret = k_mutex_lock(&data->mutex, K_FOREVER);
	if (ret) {
		LOG_ERR("PHY mutex lock error");
		return ret;
	}

	/* Read/clear PHY interrupt status register */
	ret = phy_ti_dp83867_read(dev, PHY_TI_DP83867_ISR, &reg_val);
	if (ret) {
		LOG_ERR("Error reading phy (%d) interrupt status register", config->addr);
	}

	/* Unlock mutex */
	(void)k_mutex_unlock(&data->mutex);

	return ret;
}

static void phy_ti_dp83867_interrupt_handler(const struct device *port, struct gpio_callback *cb,
					     gpio_port_pins_t pins)
{
	struct ti_dp83867_data *data = CONTAINER_OF(cb, struct ti_dp83867_data, gpio_callback);
	int ret;

	ret = k_work_reschedule(&data->phy_monitor_work, K_NO_WAIT);
	if (ret < 0) {
		LOG_ERR("Failed to schedule phy_monitor_work from ISR");
	}
}
#endif /* DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios) */

static int phy_ti_dp83867_autonegotiate(const struct device *dev)
{
	const struct ti_dp83867_config *config = dev->config;
	int ret;
	uint32_t bmcr = 0;

	/* Read control register to write back with autonegotiation bit */
	ret = phy_ti_dp83867_read(dev, MII_BMCR, &bmcr);
	if (ret) {
		LOG_ERR("Error reading phy (%d) basic control register", config->addr);
		return ret;
	}

	/* (re)start autonegotiation */
	LOG_DBG("PHY (%d) is entering autonegotiation sequence", config->addr);
	bmcr |= MII_BMCR_AUTONEG_ENABLE | MII_BMCR_AUTONEG_RESTART;

	ret = phy_ti_dp83867_write(dev, MII_BMCR, bmcr);
	if (ret) {
		LOG_ERR("Error writing phy (%d) basic control register", config->addr);
		return ret;
	}

	return 0;
}

static int phy_ti_dp83867_get_link(const struct device *dev, struct phy_link_state *state)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct ti_dp83867_config *config = dev->config;
	struct ti_dp83867_data *data = dev->data;
	int ret;
	uint32_t physr = 0;
	uint32_t duplex = 0;
	struct phy_link_state old_state = data->state;
	struct phy_link_state new_state = {};

	/* Lock mutex */
	ret = k_mutex_lock(&data->mutex, K_FOREVER);
	if (ret) {
		LOG_ERR("PHY mutex lock error");
		return ret;
	}

	/* Read PHY status register */
	ret = phy_ti_dp83867_read(dev, PHY_TI_DP83867_PHYSTS, &physr);
	if (ret) {
		LOG_ERR("Error reading phy (%d) specific status register", config->addr);
		(void)k_mutex_unlock(&data->mutex);
		return ret;
	}

	/* Unlock mutex */
	(void)k_mutex_unlock(&data->mutex);

	new_state.is_up = physr & PHY_TI_DP83867_PHYSTS_LINKSTATUS_MASK;

	if (new_state.is_up) {
		duplex = (physr & PHY_TI_DP83867_PHYSTS_LINKDUPLEX_MASK);
		switch ((physr & PHY_TI_DP83867_PHYSTS_LINKSPEED_MASK) >>
			PHY_TI_DP83867_PHYSTS_LINKSPEED_SHIFT) {
		case PHY_TI_DP83867_PHYSTS_LINKSPEED_1000M:
			if (duplex) {
				new_state.speed = LINK_FULL_1000BASE;
			} else {
				new_state.speed = LINK_HALF_1000BASE;
			}
			break;
		case PHY_TI_DP83867_PHYSTS_LINKSPEED_100M:
			if (duplex) {
				new_state.speed = LINK_FULL_100BASE;
			} else {
				new_state.speed = LINK_HALF_100BASE;
			}
			break;
		case PHY_TI_DP83867_PHYSTS_LINKSPEED_10M:
		default:
			if (duplex) {
				new_state.speed = LINK_FULL_10BASE;
			} else {
				new_state.speed = LINK_HALF_10BASE;
			}
			break;
		}
	}

	if (memcmp(&old_state, &new_state, sizeof(struct phy_link_state)) != 0) {
		LOG_INF("PHY %d is %s", config->addr, new_state.is_up ? "up" : "down");
		if (new_state.is_up) {
			LOG_INF("PHY (%d) Link speed %s Mb, %s duplex", config->addr,
				(PHY_LINK_IS_SPEED_1000M(new_state.speed)
					 ? "1000"
					 : (PHY_LINK_IS_SPEED_100M(new_state.speed) ? "100"
										    : "10")),
				PHY_LINK_IS_FULL_DUPLEX(new_state.speed) ? "full" : "half");
		}
	}

	memcpy(state, &new_state, sizeof(struct phy_link_state));

	return ret;
}

static int phy_ti_dp83867_reset(const struct device *dev)
{
	const struct ti_dp83867_config *config = dev->config;
	struct ti_dp83867_data *data = dev->data;
	int ret;

	/* Lock mutex */
	ret = k_mutex_lock(&data->mutex, K_FOREVER);
	if (ret) {
		LOG_ERR("PHY mutex lock error");
		return ret;
	}

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(reset_gpios)
	if (config->reset_gpio.port) {
		ret = gpio_pin_set_dt(&config->reset_gpio, 1);
		if (ret >= 0) {
			/* Reset pulse (minimum specified width is T1=1us) */
			k_busy_wait(PHY_TI_DP83867_RESET_PULSE_WIDTH);

			ret = gpio_pin_set_dt(&config->reset_gpio, 0);
			if (ret >= 0) {
				goto done;
			}
		}
	}
#endif /* DT_ANY_INST_HAS_PROP_STATUS_OKAY(reset_gpios) */

	ret = phy_ti_dp83867_write(dev, DP83867_CTRL, DP83867_SWRESET);
	if (ret < 0) {
		LOG_ERR("Error writing phy (%d) control register", config->addr);
		return ret;
	}

	ret = phy_ti_dp83867_write(dev, DP83867_CTRL, DP83867_SWRESTART);
	if (ret) {
		LOG_ERR("Error writing phy (%d) control register", config->addr);
		return ret;
	}
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(reset_gpios)
done:
#endif /* DT_ANY_INST_HAS_PROP_STATUS_OKAY(reset_gpios) */

	/* POR release time (minimum specified is T4=195us) */
	k_busy_wait(PHY_TI_DP83867_POR_DELAY);

	/* Unlock mutex */
	k_mutex_unlock(&data->mutex);
	LOG_DBG("PHY (%d) reset completed", config->addr);

	return ret;
}

static int phy_ti_dp83867_cfg_link(const struct device *dev, enum phy_link_speed speeds,
				   enum phy_cfg_link_flag flags)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct ti_dp83867_config *config = dev->config;
	struct ti_dp83867_data *data = dev->data;
	int ret;
	__maybe_unused uint32_t val;

	if (flags & PHY_FLAG_AUTO_NEGOTIATION_DISABLED) {
		LOG_ERR("Disabling auto-negotiation is not supported by this driver");
		return -ENOTSUP;
	}

	/* Lock mutex */
	ret = k_mutex_lock(&data->mutex, K_FOREVER);
	if (ret) {
		LOG_ERR("PHY mutex lock error");
		goto done;
	}

	/* We are going to reconfigure the phy, don't need to monitor until done */
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios)
	if (config->interrupt_gpio.port) {
		/* Enable interrupt output register */
		ret = phy_ti_dp83867_read(dev, PHY_TI_DP83867_CFG3, &val);
		if (ret) {
			LOG_ERR("Error reading phy (%d) CFG3 register", config->addr);
			goto done;
		}

		val |= PHY_TI_DP83867_INT_EN;
		ret = phy_ti_dp83867_write(dev, PHY_TI_DP83867_CFG3, val);
		if (ret) {
			LOG_ERR("Error writing phy (%d) CFG3 register", config->addr);
			goto done;
		}

		/* Enable link status change interrupt */
		ret = phy_ti_dp83867_read(dev, PHY_TI_DP83867_MICR, &val);
		if (ret) {
			LOG_ERR("Error reading phy (%d) MICR register", config->addr);
			goto done;
		}

		val |= PHY_TI_DP83867_LINK_STATUS_CHNG_INT_EN;
		ret = phy_ti_dp83867_write(dev, PHY_TI_DP83867_MICR, val);
		if (ret) {
			LOG_ERR("Error writing phy (%d) MICR register", config->addr);
			goto done;
		}

	} else {
		k_work_cancel_delayable(&data->phy_monitor_work);
	}
#else
	k_work_cancel_delayable(&data->phy_monitor_work);
#endif /* DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios) */

	ret = phy_mii_set_anar_reg(dev, speeds);
	if ((ret < 0) && (ret != -EALREADY)) {
		LOG_ERR("Error setting ANAR register for phy (%d)", config->addr);
		goto done;
	}

	ret = phy_mii_set_c1kt_reg(dev, speeds);
	if ((ret < 0) && (ret != -EALREADY)) {
		LOG_ERR("Error setting C1KT register for phy (%d)", config->addr);
		goto done;
	}

	/* (re)do autonegotiation */
	ret = phy_ti_dp83867_autonegotiate(dev);
	if (ret && (ret != -ENETDOWN)) {
		LOG_ERR("Error in autonegotiation");
		goto done;
	}

done:
	/* Unlock mutex */
	k_mutex_unlock(&data->mutex);

	/* Start monitoring */
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios)
	if (config->interrupt_gpio.port) {
		return ret;
	}
#endif /* DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios) */
	k_work_reschedule(&data->phy_monitor_work, K_MSEC(CONFIG_PHY_MONITOR_PERIOD));

	return ret;
}

static int phy_ti_dp83867_link_cb_set(const struct device *dev, phy_callback_t cb, void *user_data)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct ti_dp83867_data *data = dev->data;

	data->cb = cb;
	data->cb_data = user_data;

	phy_ti_dp83867_get_link(dev, &data->state);

	data->cb(dev, &data->state, data->cb_data);

	return 0;
}

static void phy_ti_dp83867_monitor_work_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct ti_dp83867_data *data =
		CONTAINER_OF(dwork, struct ti_dp83867_data, phy_monitor_work);
	const struct device *dev = data->dev;

	DEVICE_DT_INST_ASSUME_ANY(dev);

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios)
	const struct ti_dp83867_config *config = dev->config;
#endif /* DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios) */
	struct phy_link_state state = {};
	int ret;

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios)
	if (config->interrupt_gpio.port) {
		ret = phy_ti_dp83867_clear_interrupt(data);
		if (ret) {
			return;
		}
	}
#endif /* DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios) */

	ret = phy_ti_dp83867_get_link(dev, &state);

	if (ret == 0 && memcmp(&state, &data->state, sizeof(struct phy_link_state)) != 0) {
		memcpy(&data->state, &state, sizeof(struct phy_link_state));
		if (data->cb) {
			data->cb(dev, &data->state, data->cb_data);
		}
	}

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios)
	if (config->interrupt_gpio.port) {
		return;
	}
#endif /* DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios) */
	k_work_reschedule(&data->phy_monitor_work, K_MSEC(CONFIG_PHY_MONITOR_PERIOD));
}

static int phy_ti_dp83867_cfg_rgmii_delay(const struct device *dev, uint8_t conn_type)
{
	const struct ti_dp83867_config *config = dev->config;
	uint32_t rgmii_ctl_val = 0;
	uint32_t rgmii_dctl_val = 0;
	int ret;

	if (!phy_conn_type_is_rgmii(conn_type)) {
		/* Keep the delays from the strapping */
		return 0;
	}

	/* Set the delay values before the delays are enabled */
	ret = phy_ti_dp83867_indirect_read(dev, DP83867_RGMIIDCTL, &rgmii_dctl_val);
	if (ret) {
		LOG_ERR("Error reading DP83867_RGMIIDCTL");
		return ret;
	}

	if (phy_conn_type_has_tx_delay(conn_type)) {
		rgmii_dctl_val &= ~DP83867_RGMII_TX_CLK_DELAY_MASK;
		rgmii_dctl_val |= FIELD_PREP(DP83867_RGMII_TX_CLK_DELAY_MASK, config->tx_clk_delay);
	}

	if (phy_conn_type_has_rx_delay(conn_type)) {
		rgmii_dctl_val &= ~DP83867_RGMII_RX_CLK_DELAY_MASK;
		rgmii_dctl_val |= FIELD_PREP(DP83867_RGMII_RX_CLK_DELAY_MASK, config->rx_clk_delay);
	}

	ret = phy_ti_dp83867_indirect_write(dev, DP83867_RGMIIDCTL, rgmii_dctl_val);
	if (ret) {
		LOG_ERR("Error writing DP83867_RGMIIDCTL");
		return ret;
	}

	ret = phy_ti_dp83867_indirect_read(dev, DP83867_RGMIICTL1, &rgmii_ctl_val);
	if (ret) {
		LOG_ERR("Error reading DP83867_RGMIICTL1");
		return ret;
	}

	rgmii_ctl_val &= ~(DP83867_RGMII_TX_CLK_DELAY_EN | DP83867_RGMII_RX_CLK_DELAY_EN);

	if (phy_conn_type_has_tx_delay(conn_type)) {
		rgmii_ctl_val |= DP83867_RGMII_TX_CLK_DELAY_EN;
	}

	if (phy_conn_type_has_rx_delay(conn_type)) {
		rgmii_ctl_val |= DP83867_RGMII_RX_CLK_DELAY_EN;
	}

	ret = phy_ti_dp83867_indirect_write(dev, DP83867_RGMIICTL1, rgmii_ctl_val);
	if (ret) {
		LOG_ERR("Failed to write DP83867_RGMIICTL1");
	}

	return ret;
}

#if defined(CONFIG_ETH_PHY_API_CONN_TYPE)
static int phy_ti_dp83867_set_conn_type(const struct device *dev, uint8_t conn_type)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	if (!phy_conn_type_is_rgmii(conn_type) && (conn_type != ETHERNET_PHY_CONN_TYPE_GMII)) {
		return -ENOTSUP;
	}

	return phy_ti_dp83867_cfg_rgmii_delay(dev, conn_type);
}
#endif /* CONFIG_ETH_PHY_API_CONN_TYPE */

static int phy_ti_dp83867_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct ti_dp83867_config *config = dev->config;
	struct ti_dp83867_data *data = dev->data;
	int ret;
	uint32_t cfg4_val = 0, phycr_val = 0;
	uint8_t fifo_depth;

	data->dev = dev;

	ret = k_mutex_init(&data->mutex);
	if (ret) {
		return ret;
	}

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(reset_gpios)
	if (config->reset_gpio.port) {
		ret = gpio_pin_configure_dt(&config->reset_gpio, GPIO_OUTPUT_INACTIVE);
		if (ret) {
			return ret;
		}
	}
#endif /* DT_ANY_INST_HAS_PROP_STATUS_OKAY(reset_gpios) */

	/* Reset PHY */
	ret = phy_ti_dp83867_reset(dev);
	if (ret) {
		LOG_ERR("Failed to reset phy (%d)", config->addr);
		return ret;
	}

	if (config->rxctrl_strap_quirk) {
		/* Read the Strap quirk bit to configure it to 0 */
		ret = phy_ti_dp83867_indirect_read(dev, DP83867_CFG4_REG, &cfg4_val);
		if (ret) {
			LOG_ERR("Error reading DP83867_CFG4");
			return ret;
		}

		cfg4_val &= ~DP83867_CFG4_RX_STRAP_BIT;
		ret = phy_ti_dp83867_indirect_write(dev, DP83867_CFG4_REG, cfg4_val);
		if (ret) {
			LOG_ERR("Error writing DP83867_CFG4");
			return ret;
		}
	}

	ret = phy_ti_dp83867_cfg_rgmii_delay(dev, config->conn_type);
	if (ret) {
		return ret;
	}

	/* Verify fifo depth value */
	ret = phy_ti_dp83867_read(dev, PHY_TI_DP83867_PHYCR, &phycr_val);
	if (ret) {
		LOG_ERR("Error reading DP83867_PHYCR");
		return ret;
	}

	fifo_depth = (phycr_val & PHY_TI_DP83867_FIFO_DEPTH_MASK) >>
					PHY_TI_DP83867_FIFO_DEPTH_SHIFT;
	if (fifo_depth == PHY_TI_DP83867_FIFO_DEPTH_4B) {
		LOG_DBG("TX FIFO depth is set to 4 bytes/nibbles");
	} else {
		LOG_WRN("TX FIFO depth is not set to 4 bytes/nibbles (actual: %u)", fifo_depth);
	}

	k_work_init_delayable(&data->phy_monitor_work, phy_ti_dp83867_monitor_work_handler);

	LOG_INF("PHY addr %d initialized", config->addr);

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios)
	if (!config->interrupt_gpio.port) {
		goto skip_int_gpio;
	}

	/* Configure interrupt pin */
	ret = gpio_pin_configure_dt(&config->interrupt_gpio, GPIO_INPUT);
	if (ret < 0) {
		return ret;
	}

	gpio_init_callback(&data->gpio_callback, phy_ti_dp83867_interrupt_handler,
			   BIT(config->interrupt_gpio.pin));
	ret = gpio_add_callback_dt(&config->interrupt_gpio, &data->gpio_callback);
	if (ret < 0) {
		return ret;
	}

	ret = gpio_pin_interrupt_configure_dt(&config->interrupt_gpio, GPIO_INT_EDGE_TO_ACTIVE);
	if (ret < 0) {
		return ret;
	}

skip_int_gpio:
#endif /* DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios) */
	phy_ti_dp83867_monitor_work_handler(&data->phy_monitor_work.work);

	/* Advertise default speeds */
	phy_ti_dp83867_cfg_link(dev, config->default_speeds, 0);

	return 0;
}

static DEVICE_API(ethphy, ti_dp83867_phy_api) = {
	.get_link = phy_ti_dp83867_get_link,
	.cfg_link = phy_ti_dp83867_cfg_link,
	.link_cb_set = phy_ti_dp83867_link_cb_set,
	.read = phy_ti_dp83867_read,
	.write = phy_ti_dp83867_write,
#if defined(CONFIG_ETH_PHY_API_CONN_TYPE)
	.set_conn_type = phy_ti_dp83867_set_conn_type,
#endif /* CONFIG_ETH_PHY_API_CONN_TYPE */
};

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(reset_gpios)
#define RESET_GPIO(n) .reset_gpio = GPIO_DT_SPEC_INST_GET_OR(n, reset_gpios, {0}),
#else
#define RESET_GPIO(n)
#endif /* reset gpio */

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios)
#define INTERRUPT_GPIO(n) .interrupt_gpio = GPIO_DT_SPEC_INST_GET_OR(n, int_gpios, {0}),
#else
#define INTERRUPT_GPIO(n)
#endif /* interrupt gpio */

#define TI_DP83867_DELAY_PS(n, prop)                                                               \
	DT_INST_PROP_OR(n, prop, DP83867_RGMII_CLK_DELAY_DEFAULT_PS)

#define TI_DP83867_DELAY_CHECK(n, prop)                                                            \
	BUILD_ASSERT((TI_DP83867_DELAY_PS(n, prop) >= DP83867_RGMII_CLK_DELAY_STEP_PS) &&          \
		     (TI_DP83867_DELAY_PS(n, prop) <= DP83867_RGMII_CLK_DELAY_MAX_PS) &&           \
		     ((TI_DP83867_DELAY_PS(n, prop) % DP83867_RGMII_CLK_DELAY_STEP_PS) == 0),      \
		     "The internal delay has to be 250 ps to 4000 ps in steps of 250 ps")

#define TI_DP83867_DELAY(n, prop)                                                                  \
	((TI_DP83867_DELAY_PS(n, prop) / DP83867_RGMII_CLK_DELAY_STEP_PS) - 1)

#define TI_DP83867_INIT(n)                                                                         \
	TI_DP83867_DELAY_CHECK(n, rx_internal_delay_ps);                                           \
	TI_DP83867_DELAY_CHECK(n, tx_internal_delay_ps);                                           \
                                                                                                   \
	static const struct ti_dp83867_config ti_dp83867_##n##_config = {                          \
		.addr = DT_INST_REG_ADDR(n),                                                       \
		.mdio_dev = DEVICE_DT_GET(DT_INST_PARENT(n)),                                      \
		.rx_clk_delay = TI_DP83867_DELAY(n, rx_internal_delay_ps),                         \
		.tx_clk_delay = TI_DP83867_DELAY(n, tx_internal_delay_ps),                         \
		.conn_type = ETH_PHY_DT_INST_CONN_TYPE(n, PHY_CONN_TYPE_UNKNOWN),                  \
		.default_speeds = PHY_INST_GENERATE_DEFAULT_SPEEDS(n),				   \
		.rxctrl_strap_quirk = DT_INST_PROP(n, ti_dp83867_rxctrl_strap_quirk),              \
		RESET_GPIO(n) INTERRUPT_GPIO(n)};                                                  \
                                                                                                   \
	static struct ti_dp83867_data ti_dp83867_##n##_data;                                       \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, &phy_ti_dp83867_init, NULL, &ti_dp83867_##n##_data,               \
			      &ti_dp83867_##n##_config, POST_KERNEL, CONFIG_PHY_INIT_PRIORITY,     \
			      &ti_dp83867_phy_api);

DT_INST_FOREACH_STATUS_OKAY(TI_DP83867_INIT)
