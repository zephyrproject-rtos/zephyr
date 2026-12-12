/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2024 sensry.io
 */

#define DT_DRV_COMPAT microchip_vsc8541

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(microchip_vsc8541, CONFIG_PHY_LOG_LEVEL);

#include <zephyr/kernel.h>
#include <zephyr/net/phy.h>
#include <zephyr/net/mii.h>
#include <zephyr/drivers/mdio.h>
#include <string.h>
#include <zephyr/sys/util_macro.h>
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(reset_gpios) || DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios)
#include <zephyr/drivers/gpio.h>
#endif

#include "phy_mii.h"

/* phy page selectors */
#define PHY_PAGE_0 0x00 /* main registers space active */
#define PHY_PAGE_1 0x01 /* reg 16 - 30 will be redirected to ext. register space 1 */
#define PHY_PAGE_2 0x02 /* reg 16 - 30 will be redirected to ext. register space 2 */
#define PHY_PAGE_3 0x03 /* reg 0 - 30 will be redirected to gpio register space */

/* virtual register, treat higher byte as page selector and lower byte is register */
#define PHY_REG(page, reg) ((page << 8) | (reg << 0))

/* Generic Register */
#define PHY_REG_PAGE0_STAT100               PHY_REG(PHY_PAGE_0, 0x10)
#define PHY_REG_PAGE0_STAT1000_EXT2         PHY_REG(PHY_PAGE_0, 0x11)
#define PHY_REG_PAGE0_EXT_CTRL_STAT         PHY_REG(PHY_PAGE_0, 0x16)
#define PHY_REG_PAGE0_EXT_CONTROL_1         PHY_REG(PHY_PAGE_0, 0x17)
#define PHY_REG_PAGE0_INT_MASK              PHY_REG(PHY_PAGE_0, 0x19)
#define PHY_REG_PAGE0_INT_STAT              PHY_REG(PHY_PAGE_0, 0x1A)
#define PHY_REG_PAGE0_EXT_DEV_AUX           PHY_REG(PHY_PAGE_0, 0x1C)

#define PHY_REG_PAGE_SELECTOR               0x1F

/* Extended Register */
#define PHY_REG_PAGE2_RGMII_CONTROL         PHY_REG(PHY_PAGE_2, 0x14)
#define PHY_REG_PAGE2_WOL_MAC_IF_CONTROL    PHY_REG(PHY_PAGE_2, 0x1B)

#define PHY_REG_PAGE2_WOL_MAC_IF_CONTROL_PAD_EDGE_RATE GENMASK(7, 5)

#define PHY_REG_PAGE0_EXT_DEV_AUX_DUPLEX    BIT(5)
#define PHY_REG_PAGE0_INT_MASK_MDINT_EN     BIT(15)
#define PHY_REG_PAGE0_INT_MASK_SPEED_CHANGE BIT(14)
#define PHY_REG_PAGE0_INT_MASK_LINK_CHANGE  BIT(13)
#define PHY_REG_PAGE0_INT_MASK_FDX_CHANGE   BIT(12)

#define PHY_REG_PAGE2_RGMII_CONTROL_RX_CLK_DELAY GENMASK(6, 4)
#define PHY_REG_PAGE2_RGMII_CONTROL_TX_CLK_DELAY GENMASK(2, 0)

/* Smallest RGMII clock delay of the PHY, 0.2 ns */
#define VSC8541_RGMII_CLK_DELAY_MIN 0

struct mc_vsc8541_config {
	uint8_t addr;
	const struct device *mdio_dev;
	uint8_t conn_type;
	enum phy_link_speed default_speeds;
	uint8_t rgmii_rx_clk_delay;
	uint8_t rgmii_tx_clk_delay;
	uint8_t pad_edge_rate;
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(reset_gpios)
	const struct gpio_dt_spec reset_gpio;
#endif /* DT_ANY_INST_HAS_PROP_STATUS_OKAY(reset_gpios) */
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios)
	const struct gpio_dt_spec interrupt_gpio;
#endif /* DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios) */
};

struct mc_vsc8541_data {
	const struct device *dev;
	struct phy_link_state state;
	int active_page;
	struct k_mutex mutex;
	phy_callback_t cb;
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios)
	struct gpio_callback gpio_callback;
#endif /* DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios) */
	void *cb_data;
	struct k_work_delayable phy_monitor_work;
};

static int phy_mc_vsc8541_read(const struct device *dev, uint16_t reg_addr, uint16_t *data);
static int phy_mc_vsc8541_write(const struct device *dev, uint16_t reg_addr, uint16_t data);

#if CONFIG_PHY_VERIFY_DEVICE_IDENTIFICATION
/**
 * @brief Reads the phy manufacture id and compares to designed, known model version
 */
static int phy_mc_vsc8541_verify_phy_id(const struct device *dev)
{
	uint16_t phy_id_1;
	uint16_t phy_id_2;

	if (phy_mc_vsc8541_read(dev, MII_PHYID1R, &phy_id_1) < 0) {
		return -EINVAL;
	}

	if (phy_mc_vsc8541_read(dev, MII_PHYID2R, &phy_id_2) < 0) {
		return -EINVAL;
	}

	if (phy_id_1 == 0x0007) {
		if (phy_id_2 == 0x0771) {
			LOG_INF("model vsc8541-01 rev b");
			return 0;
		}
		if (phy_id_2 == 0x0772) {
			LOG_INF("model vsc8541-02/-05 rev c");
			return 0;
		}
	}

	LOG_INF("phy id is %#.4x - %#.4x", phy_id_1, phy_id_2);
	return -EINVAL;
}
#endif

static int phy_mc_vsc8541_cfg_rgmii_delay(const struct device *dev, uint8_t conn_type)
{
	const struct mc_vsc8541_config *cfg = dev->config;
	uint8_t rx_clk_delay = VSC8541_RGMII_CLK_DELAY_MIN;
	uint8_t tx_clk_delay = VSC8541_RGMII_CLK_DELAY_MIN;

	if (phy_conn_type_has_rx_delay(conn_type)) {
		rx_clk_delay = cfg->rgmii_rx_clk_delay;
	}

	if (phy_conn_type_has_tx_delay(conn_type)) {
		tx_clk_delay = cfg->rgmii_tx_clk_delay;
	}

	return phy_mc_vsc8541_write(dev, PHY_REG_PAGE2_RGMII_CONTROL,
				    FIELD_PREP(PHY_REG_PAGE2_RGMII_CONTROL_RX_CLK_DELAY,
					       rx_clk_delay) |
				    FIELD_PREP(PHY_REG_PAGE2_RGMII_CONTROL_TX_CLK_DELAY,
					       tx_clk_delay));
}

#if defined(CONFIG_ETH_PHY_API_CONN_TYPE)
static int phy_mc_vsc8541_set_conn_type(const struct device *dev, uint8_t conn_type)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct mc_vsc8541_config *cfg = dev->config;

	/* The MAC interface can only be set before the reset, the delays at any time */
	if (!phy_conn_type_is_rgmii(conn_type) || !phy_conn_type_is_rgmii(cfg->conn_type)) {
		return -ENOTSUP;
	}

	return phy_mc_vsc8541_cfg_rgmii_delay(dev, conn_type);
}
#endif /* CONFIG_ETH_PHY_API_CONN_TYPE */

/**
 * @brief Low level reset procedure that toggles the reset gpio
 */
static int phy_mc_vsc8541_reset(const struct device *dev)
{
	const struct mc_vsc8541_config *cfg = dev->config;
	int ret;
	uint16_t reg = 0U;
	int count = 0;

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(reset_gpios)

	if (!cfg->reset_gpio.port) {
		LOG_WRN("missing reset port definition");
		return -EINVAL;
	}

	/* configure the reset pin */
	ret = gpio_pin_configure_dt(&cfg->reset_gpio, GPIO_OUTPUT_INACTIVE);
	if (ret < 0) {
		return ret;
	}

	for (uint32_t i = 0; i < 2; i++) {
		/* Start reset */
		ret = gpio_pin_set_dt(&cfg->reset_gpio, 1);
		if (ret < 0) {
			LOG_WRN("failed to set reset gpio");
			return -EINVAL;
		}

		/* Wait as specified by datasheet */
		k_sleep(K_MSEC(200));

		/* Reset over */
		gpio_pin_set_dt(&cfg->reset_gpio, 0);

		/* After de-asserting reset, must wait before using the config interface */
		k_sleep(K_MSEC(200));
	}
#endif /* DT_ANY_INST_HAS_PROP_STATUS_OKAY(reset_gpios) */

	/* According to IEEE 802.3, Section 2, Subsection 22.2.4.1.1,
	 * a PHY reset may take up to 0.5 s.
	 */
	k_sleep(K_MSEC(500));

#if CONFIG_PHY_VERIFY_DEVICE_IDENTIFICATION
	/* confirm phy organizationally unique identifier, if enabled */
	if (phy_mc_vsc8541_verify_phy_id(dev) < 0) {
		LOG_ERR("failed to verify phy id");
		return -EINVAL;
	}
#endif

	/* set RGMII mode (must be executed BEFORE software reset -- see datasheet) */
	if (phy_conn_type_is_rgmii(cfg->conn_type)) {
		ret = phy_mc_vsc8541_write(dev, PHY_REG_PAGE0_EXT_CONTROL_1,
					   (0x0 << 13) | (0x2 << 11));
		if (ret < 0) {
			return ret;
		}
	}

	/* software reset */
	ret = phy_mc_vsc8541_write(dev, MII_BMCR, MII_BMCR_RESET);
	if (ret < 0) {
		return ret;
	}

	/* wait for phy finished software reset */
	do {
		ret = phy_mc_vsc8541_read(dev, MII_BMCR, &reg);
		if (ret < 0) {
			return ret;
		}
		if (count++ > 1000) {
			LOG_ERR("phy reset timed out");
			return -ETIMEDOUT;
		}
	} while ((reg & MII_BMCR_RESET) != 0U);

	/* Configure the MAC interface pad edge rate. */
	ret = phy_mc_vsc8541_read(dev, PHY_REG_PAGE2_WOL_MAC_IF_CONTROL, &reg);
	if (ret < 0) {
		return ret;
	}
	if (FIELD_GET(PHY_REG_PAGE2_WOL_MAC_IF_CONTROL_PAD_EDGE_RATE, reg) != cfg->pad_edge_rate) {
		reg &= ~PHY_REG_PAGE2_WOL_MAC_IF_CONTROL_PAD_EDGE_RATE;
		reg |= FIELD_PREP(PHY_REG_PAGE2_WOL_MAC_IF_CONTROL_PAD_EDGE_RATE,
				  cfg->pad_edge_rate);
		ret = phy_mc_vsc8541_write(dev, PHY_REG_PAGE2_WOL_MAC_IF_CONTROL, reg);
		if (ret < 0) {
			return ret;
		}
	}

	if (!phy_conn_type_is_rgmii(cfg->conn_type)) {
		return 0;
	}

	return phy_mc_vsc8541_cfg_rgmii_delay(dev, cfg->conn_type);
}

/**
 * @brief Update the phy state with current speed given by readings of the phy
 *
 * @param dev device structure of the phy
 * @param state being updated (we only update speed here)
 */
static int phy_mc_vsc8541_get_speed(const struct device *dev, struct phy_link_state *state)
{
	int ret;
	uint16_t aux_status;
	uint16_t link10_status;
	uint16_t link100_status;
	uint16_t link1000_status;
	bool is_duplex;

	ret = phy_mc_vsc8541_read(dev, PHY_REG_PAGE0_EXT_DEV_AUX, &aux_status);
	if (ret < 0) {
		return ret;
	}

	is_duplex = (aux_status & PHY_REG_PAGE0_EXT_DEV_AUX_DUPLEX) != 0U;

	ret = phy_mc_vsc8541_read(dev, PHY_REG_PAGE0_STAT1000_EXT2, &link1000_status);
	if (ret < 0) {
		return ret;
	}

	if ((link1000_status & BIT(12)) != 0U) {
		state->speed = is_duplex ? LINK_FULL_1000BASE : LINK_HALF_1000BASE;
		return 0; /* no need to check lower speeds */
	}

	ret = phy_mc_vsc8541_read(dev, PHY_REG_PAGE0_STAT100, &link100_status);
	if (ret < 0) {
		return ret;
	}

	if ((link100_status & BIT(12)) != 0U) {
		state->speed = is_duplex ? LINK_FULL_100BASE : LINK_HALF_100BASE;
		return 0; /* no need to check lower speeds */
	}

	ret = phy_mc_vsc8541_read(dev, PHY_REG_PAGE0_EXT_CTRL_STAT, &link10_status);
	if (ret < 0) {
		return ret;
	}

	if ((link10_status & BIT(6)) != 0U) {
		state->speed = is_duplex ? LINK_FULL_10BASE : LINK_HALF_10BASE;
	} else {
		state->speed = 0; /* no link */
	}

	return 0;
}

static int phy_mc_vsc8541_cfg_link(const struct device *dev, enum phy_link_speed adv_speeds,
				   enum phy_cfg_link_flag flags)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios)
	const struct mc_vsc8541_config *cfg = dev->config;
#endif /* DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios) */
	struct mc_vsc8541_data *data = dev->data;
	int ret;

	k_mutex_lock(&data->mutex, K_FOREVER);

	/* Stop monitor during reconfiguration */
	if (UTIL_OR(UTIL_NOT(DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios)),
			(!cfg->interrupt_gpio.port))) {
		k_work_cancel_delayable(&data->phy_monitor_work);
	}

	if ((flags & PHY_FLAG_AUTO_NEGOTIATION_DISABLED) != 0U) {
		ret = phy_mii_set_bmcr_reg_autoneg_disabled(dev, adv_speeds);
	} else {
		ret = phy_mii_cfg_link_autoneg(dev, adv_speeds, true);
	}

	/* Start monitoring */
	if (UTIL_OR(UTIL_NOT(DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios)),
			(!cfg->interrupt_gpio.port))) {
		k_work_reschedule(&data->phy_monitor_work, K_MSEC(CONFIG_PHY_MONITOR_PERIOD));
	}

	k_mutex_unlock(&data->mutex);

	return ret;
}

/**
 * @brief Update the link status with readings from phy
 *
 * @param dev device structure to phy
 * @param state which is being updated
 */
static int phy_mc_vsc8541_get_link(const struct device *dev, struct phy_link_state *state)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	int ret;
	uint16_t reg_sr;
	uint16_t reg_cr;
	bool hasLink;
	bool auto_negotiation_finished = true;

	ret = phy_mc_vsc8541_read(dev, MII_BMSR, &reg_sr);
	if (ret < 0) {
		return ret;
	}

	ret = phy_mc_vsc8541_read(dev, MII_BMCR, &reg_cr);
	if (ret < 0) {
		return ret;
	}

	hasLink = (reg_sr & MII_BMSR_LINK_STATUS) != 0;

	if ((reg_cr & MII_BMCR_AUTONEG_ENABLE) != 0U) {
		/* auto negotiation active; update status */
		auto_negotiation_finished = (reg_sr & MII_BMSR_AUTONEG_COMPLETE) != 0;
	}

	if (hasLink && auto_negotiation_finished) {
		state->is_up = true;
		ret = phy_mc_vsc8541_get_speed(dev, state);
		if (ret < 0) {
			return ret;
		}
	} else {
		state->is_up = false;
		state->speed = 0;
	}

	return 0;
}

/**
 * @brief Set callback which is used to announce link status changes
 *
 * @param dev device structure to phy device
 * @param cb
 * @param user_data
 */
static int phy_mc_vsc8541_link_cb_set(const struct device *dev, phy_callback_t cb, void *user_data)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct mc_vsc8541_data *data = dev->data;

	data->cb = cb;
	data->cb_data = user_data;

	data->cb(dev, &data->state, data->cb_data);

	return 0;
}

/**
 * @brief Reading of phy register content at given address via mdio interface
 *
 * - high byte of register address defines page
 * - low byte of register address defines the address within selected page
 * - to speed up, we store the last used page and only swap page if needed
 *
 */
static int phy_mc_vsc8541_read(const struct device *dev, uint16_t reg_addr, uint16_t *data)
{
	const struct mc_vsc8541_config *cfg = dev->config;
	struct mc_vsc8541_data *dev_data = dev->data;
	int ret;

	*data = 0U;

	/* decode page */
	uint16_t page = reg_addr >> 8;

	/* mask out lower byte */
	reg_addr &= 0x00ff;

	k_mutex_lock(&dev_data->mutex, K_FOREVER);

	/* select page, given by register upper byte */
	if (dev_data->active_page != page) {
		ret = mdio_write(cfg->mdio_dev, cfg->addr, PHY_REG_PAGE_SELECTOR, page);
		if (ret < 0) {
			goto read_end;
		}
		dev_data->active_page = (int)page;
	}

	/* select register, given by register lower byte */
	ret = mdio_read(cfg->mdio_dev, cfg->addr, reg_addr, data);

read_end:
	k_mutex_unlock(&dev_data->mutex);

	return ret;
}

/**
 * @brief Reading of phy register content at given address via mdio interface
 * For external API using uint32_t as data type
 */
static int phy_mc_vsc8541_read_ext(const struct device *dev, uint16_t reg_addr, uint32_t *data)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	return phy_mc_vsc8541_read(dev, reg_addr, (uint16_t *)data);
}

/**
 * @brief Writing of new value to phy register at given address via mdio interface
 *
 * - high byte of register address defines page
 * - low byte of register address defines the address within selected page
 * - to speed up, we store the last used page and only swap page if needed
 *
 */
static int phy_mc_vsc8541_write(const struct device *dev, uint16_t reg_addr, uint16_t data)
{
	const struct mc_vsc8541_config *cfg = dev->config;
	struct mc_vsc8541_data *dev_data = dev->data;
	int ret;

	/* decode page */
	uint16_t page = reg_addr >> 8;

	/* mask out lower byte */
	reg_addr &= 0x00ff;

	k_mutex_lock(&dev_data->mutex, K_FOREVER);

	/* select page, given by register upper byte */
	if (dev_data->active_page != page) {
		ret = mdio_write(cfg->mdio_dev, cfg->addr, PHY_REG_PAGE_SELECTOR, (uint16_t)page);
		if (ret < 0) {
			goto write_end;
		}
		dev_data->active_page = (int)page;
	}

	/* write register, given by lower byte */
	ret = mdio_write(cfg->mdio_dev, cfg->addr, reg_addr, data);

write_end:
	k_mutex_unlock(&dev_data->mutex);

	return ret;
}

/**
 * @brief Writing of new value to phy register at given address via mdio interface
 * For external API using uint32_t as data type
 */
static int phy_mc_vsc8541_write_ext(const struct device *dev, uint16_t reg_addr, uint32_t data)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	return phy_mc_vsc8541_write(dev, reg_addr, (uint16_t)data);
}

static DEVICE_API(ethphy, mc_vsc8541_phy_api) = {
	.get_link = phy_mc_vsc8541_get_link,
	.cfg_link = phy_mc_vsc8541_cfg_link,
	.link_cb_set = phy_mc_vsc8541_link_cb_set,
	.read = phy_mc_vsc8541_read_ext,
	.write = phy_mc_vsc8541_write_ext,
#if defined(CONFIG_ETH_PHY_API_CONN_TYPE)
	.set_conn_type = phy_mc_vsc8541_set_conn_type,
#endif /* CONFIG_ETH_PHY_API_CONN_TYPE */
};

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios)
static int phy_mc_vsc8541_clear_interrupt(struct mc_vsc8541_data *data)
{
	const struct device *dev = data->dev;
	uint16_t reg;
	int ret;

	k_mutex_lock(&data->mutex, K_FOREVER);

	/* Read/clear PHY interrupt status register */
	ret = phy_mc_vsc8541_read(dev, PHY_REG_PAGE0_INT_STAT, &reg);

	k_mutex_unlock(&data->mutex);

	return ret;
}

static void phy_mc_vsc8541_interrupt_handler(const struct device *port,
						struct gpio_callback *cb,
						gpio_port_pins_t pins)
{
	struct mc_vsc8541_data *data = CONTAINER_OF(cb, struct mc_vsc8541_data, gpio_callback);

	k_work_reschedule(&data->phy_monitor_work, K_NO_WAIT);
}

static int phy_mc_vsc8541_init_interrupt(const struct device *dev)
{
	struct mc_vsc8541_data *data = dev->data;
	const struct mc_vsc8541_config *cfg = dev->config;
	uint16_t reg;
	int ret;

	if (cfg->interrupt_gpio.port == NULL) {
		return 0;
	}

	/* Clear any previously inactive interrupts pending */
	ret = phy_mc_vsc8541_clear_interrupt(data);
	if (ret < 0) {
		return ret;
	}

	/* Enable MDINT pin in interrupt mask register */
	ret = phy_mc_vsc8541_read(dev, PHY_REG_PAGE0_INT_MASK, &reg);
	if (ret < 0) {
		return ret;
	}

	reg |= (PHY_REG_PAGE0_INT_MASK_MDINT_EN |
		PHY_REG_PAGE0_INT_MASK_SPEED_CHANGE |
		PHY_REG_PAGE0_INT_MASK_LINK_CHANGE |
		PHY_REG_PAGE0_INT_MASK_FDX_CHANGE);
	ret = phy_mc_vsc8541_write(dev, PHY_REG_PAGE0_INT_MASK, reg);
	if (ret < 0) {
		return ret;
	}

	/* Configure interrupt GPIO */
	ret = gpio_pin_configure_dt(&cfg->interrupt_gpio, GPIO_INPUT);
	if (ret < 0) {
		return ret;
	}

	gpio_init_callback(&data->gpio_callback, phy_mc_vsc8541_interrupt_handler,
				BIT(cfg->interrupt_gpio.pin));
	ret = gpio_add_callback_dt(&cfg->interrupt_gpio, &data->gpio_callback);
	if (ret < 0) {
		return ret;
	}

	ret = gpio_pin_interrupt_configure_dt(&cfg->interrupt_gpio, GPIO_INT_EDGE_TO_ACTIVE);
	if (ret < 0) {
		return ret;
	}

	return 0;
}
#endif /* DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios) */

/**
 * @brief Performs periodic monitoring
 *
 */
static void phy_mc_vsc8541_monitor_work_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct mc_vsc8541_data *data =
		CONTAINER_OF(dwork, struct mc_vsc8541_data, phy_monitor_work);
	const struct device *dev = data->dev;

	DEVICE_DT_INST_ASSUME_ANY(dev);

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios)
	const struct mc_vsc8541_config *cfg = dev->config;
#endif /* DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios) */
	struct phy_link_state state = {};
	int ret;

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios)
	if (cfg->interrupt_gpio.port) {
		ret = phy_mc_vsc8541_clear_interrupt(data);
		if (ret < 0) {
			return;
		}
	}
#endif /* DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios) */

	ret = phy_mc_vsc8541_get_link(dev, &state);

	if ((ret == 0) && ((state.is_up != data->state.is_up) ||
			(state.speed != data->state.speed))) {
		memcpy(&data->state, &state, sizeof(struct phy_link_state));
		if (data->cb) {
			data->cb(dev, &data->state, data->cb_data);
		}
	}

	if (UTIL_OR(UTIL_NOT(DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios)),
			(!cfg->interrupt_gpio.port))) {
		k_work_reschedule(&data->phy_monitor_work, K_MSEC(CONFIG_PHY_MONITOR_PERIOD));
	}
}

/**
 * @brief Initializes the phy and starts the link monitor
 *
 */
static int phy_mc_vsc8541_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct mc_vsc8541_data *data = dev->data;
	const struct mc_vsc8541_config *cfg = dev->config;
	int ret;

	data->dev = dev;
	data->active_page = -1;

	ret = k_mutex_init(&data->mutex);
	if (ret < 0) {
		return ret;
	}

	/* Reset PHY */
	ret = phy_mc_vsc8541_reset(dev);
	if (ret < 0) {
		LOG_ERR("initialize failed");
		return ret;
	}

	k_work_init_delayable(&data->phy_monitor_work, phy_mc_vsc8541_monitor_work_handler);

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios)
	/* Initialize GPIO interrupt pin and configure PHY for interrupt mode */
	ret = phy_mc_vsc8541_init_interrupt(dev);
	if (ret < 0) {
		return ret;
	}
#endif /* DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios) */

	phy_mc_vsc8541_cfg_link(dev, cfg->default_speeds, 0);

	return 0;
}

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

/*
 * The macro expands to the register setting (0 through 7) for slowdown percentage sd.
 * If sd matches none of sd7 through sd0, the macro expands to -1.
 */
#define VSC8541_EDGE_RATE_LOOKUP(sd, sd7, sd6, sd5, sd4, sd3, sd2, sd1, sd0) \
	COND_CASE_1(IS_EQ(sd, sd7), (7),                                  \
		    IS_EQ(sd, sd6), (6),                                  \
		    IS_EQ(sd, sd5), (5),                                  \
		    IS_EQ(sd, sd4), (4),                                  \
		    IS_EQ(sd, sd3), (3),                                  \
		    IS_EQ(sd, sd2), (2),                                  \
		    IS_EQ(sd, sd1), (1),                                  \
		    IS_EQ(sd, sd0), (0), (-1))

/* Datasheet MAC Interface Edge Rate Control table, fastest setting first. */
#define VSC8541_EDGE_RATE_3300(sd) VSC8541_EDGE_RATE_LOOKUP(sd, 0, 2, 4, 7, 10, 17, 29, 53)
#define VSC8541_EDGE_RATE_2500(sd) VSC8541_EDGE_RATE_LOOKUP(sd, 0, 3, 6, 10, 14, 23, 37, 63)
#define VSC8541_EDGE_RATE_1800(sd) VSC8541_EDGE_RATE_LOOKUP(sd, 0, 5, 9, 16, 23, 35, 52, 76)
#define VSC8541_EDGE_RATE_1500(sd) VSC8541_EDGE_RATE_LOOKUP(sd, 0, 6, 14, 21, 29, 42, 58, 77)

#define VSC8541_EDGE_RATE(vddmac, sd) CONCAT(VSC8541_EDGE_RATE_, vddmac)(sd)

#define VSC8541_INST_EDGE_RATE(n)                           \
	VSC8541_EDGE_RATE(DT_INST_PROP(n, vsc8531_vddmac),   \
			  DT_INST_PROP(n, vsc8531_edge_slowdown))

/* The macro expands to the register setting for an RGMII clock delay, or to -1. */
#define VSC8541_RGMII_CLK_DELAY(ps)                                                               \
	(((ps) == 200) ? 0 : ((ps) == 800) ? 1 : ((ps) == 1100) ? 2 : ((ps) == 1700) ? 3 :        \
	 ((ps) == 2000) ? 4 : ((ps) == 2300) ? 5 : ((ps) == 2600) ? 6 : ((ps) == 3400) ? 7 : -1)

#define VSC8541_INST_RGMII_CLK_DELAY(n, prop)                                                     \
	VSC8541_RGMII_CLK_DELAY(DT_INST_PROP_OR(n, prop, 2000))

#define MICROCHIP_VSC8541_INIT(n)                                                                 \
	BUILD_ASSERT(VSC8541_INST_EDGE_RATE(n) >= 0,                                              \
		     "Invalid vsc8531,edge-slowdown for vsc8531,vddmac");                         \
	BUILD_ASSERT(VSC8541_INST_RGMII_CLK_DELAY(n, rx_internal_delay_ps) >= 0,                  \
		     "Invalid rx-internal-delay-ps");                                             \
	BUILD_ASSERT(VSC8541_INST_RGMII_CLK_DELAY(n, tx_internal_delay_ps) >= 0,                  \
		     "Invalid tx-internal-delay-ps");                                             \
	static const struct mc_vsc8541_config mc_vsc8541_##n##_config = {                         \
		.addr = DT_INST_REG_ADDR(n),                                                      \
		.mdio_dev = DEVICE_DT_GET(DT_INST_PARENT(n)),                                     \
		.conn_type = ETH_PHY_DT_INST_CONN_TYPE(n, PHY_CONN_TYPE_UNKNOWN),                 \
		.rgmii_rx_clk_delay = VSC8541_INST_RGMII_CLK_DELAY(n, rx_internal_delay_ps),      \
		.rgmii_tx_clk_delay = VSC8541_INST_RGMII_CLK_DELAY(n, tx_internal_delay_ps),      \
		.pad_edge_rate = VSC8541_INST_EDGE_RATE(n),                                       \
		.default_speeds = PHY_INST_GENERATE_DEFAULT_SPEEDS(n),                            \
		RESET_GPIO(n)                                                                     \
		INTERRUPT_GPIO(n)};                                                               \
                                                                                                  \
	static struct mc_vsc8541_data mc_vsc8541_##n##_data;                                      \
                                                                                                  \
	DEVICE_DT_INST_DEFINE(n, &phy_mc_vsc8541_init, NULL, &mc_vsc8541_##n##_data,              \
			      &mc_vsc8541_##n##_config, POST_KERNEL, CONFIG_PHY_INIT_PRIORITY,    \
			      &mc_vsc8541_phy_api);

DT_INST_FOREACH_STATUS_OKAY(MICROCHIP_VSC8541_INIT)
