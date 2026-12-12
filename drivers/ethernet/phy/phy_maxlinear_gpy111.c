/*
 * Copyright (c) 2025 Renesas Electronics Corporation
 *
 * Inspiration from phy_mii.c, which is:
 * Copyright (c) 2021 IP-Logix Inc.
 * Copyright 2022 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT maxlinear_gpy111

#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/mdio.h>
#include <zephyr/net/phy.h>
#include <zephyr/net/mii.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(phy_mxl_gpy111, CONFIG_PHY_LOG_LEVEL);

#include "phy_mii.h"

#define GPY111_MIICTRL                      0x17
#define GPY111_MIICTRL_RX_SKEW_MASK         GENMASK(14, 12)
#define GPY111_MIICTRL_TX_SKEW_MASK         GENMASK(10, 8)
/* The skew has steps of 500 ps */
#define GPY111_MIICTRL_SKEW_STEP_PS         500
#define GPY111_MIICTRL_SKEW_MAX_PS          3500
#define GPY111_MIICTRL_SKEW_DEFAULT_PS      2000
#define GPY111_RESET_ASSERT_DURATION_US     2000
#define GPY111_RESET_DEASSERTION_TIMEOUT_MS 300

#define ANY_RESET_GPIO DT_ANY_INST_HAS_PROP_STATUS_OKAY(reset_gpios)

struct maxlinear_gpy111_dev_config {
	uint8_t phy_addr;
	bool no_reset;
	uint8_t conn_type;
	enum phy_link_speed default_speeds;
	const struct device *const mdio;
	uint8_t rx_skew;
	uint8_t tx_skew;
#if ANY_RESET_GPIO
	const struct gpio_dt_spec reset_gpio;
#endif /* ANY_RESET_GPIO */
};

struct maxlinear_gpy111_dev_data {
	const struct device *dev;
	phy_callback_t cb;
	void *cb_data;
	struct phy_link_state state;
	struct k_sem sem;
	struct k_work_delayable monitor_work;
	bool autoneg_in_progress;
	k_timepoint_t autoneg_timeout;
};

/* Offset to align capabilities bits of 1000BASE-T Control and Status regs */
#define MII_1KSTSR_OFFSET 2

#define GPY111_PHY_ID 0xD565A401

/* How often to poll auto-negotiation status while waiting for it to complete */
#define MII_AUTONEG_POLL_INTERVAL_MS 100

static void invoke_link_cb(const struct device *dev);
static int phy_gpy111_config_link(const struct device *dev, enum phy_link_speed adv_speeds,
				  enum phy_cfg_link_flag flags);

static int check_autonegotiation_completion(const struct device *dev);

static inline int maxlinear_gpy111_reg_read(const struct device *dev, uint16_t reg_addr,
					    uint16_t *value)
{
	const struct maxlinear_gpy111_dev_config *const cfg = dev->config;

	return mdio_read(cfg->mdio, cfg->phy_addr, reg_addr, value);
}

static inline int maxlinear_gpy111_reg_write(const struct device *dev, uint16_t reg_addr,
					     uint16_t value)
{
	const struct maxlinear_gpy111_dev_config *const cfg = dev->config;

	return mdio_write(cfg->mdio, cfg->phy_addr, reg_addr, value);
}

static int phy_gpy111_cfg_rgmii_delay(const struct device *dev, uint8_t conn_type)
{
	const struct maxlinear_gpy111_dev_config *const cfg = dev->config;
	uint8_t rx_skew = 0;
	uint8_t tx_skew = 0;
	uint16_t miictrl;
	int ret;

	if (!phy_conn_type_is_rgmii(conn_type)) {
		/* Keep the delays from the strapping */
		return 0;
	}

	if (phy_conn_type_has_rx_delay(conn_type)) {
		rx_skew = cfg->rx_skew;
	}

	if (phy_conn_type_has_tx_delay(conn_type)) {
		tx_skew = cfg->tx_skew;
	}

	ret = maxlinear_gpy111_reg_read(dev, GPY111_MIICTRL, &miictrl);
	if (ret < 0) {
		return ret;
	}

	miictrl &= ~(GPY111_MIICTRL_RX_SKEW_MASK | GPY111_MIICTRL_TX_SKEW_MASK);
	miictrl |= FIELD_PREP(GPY111_MIICTRL_RX_SKEW_MASK, rx_skew) |
		   FIELD_PREP(GPY111_MIICTRL_TX_SKEW_MASK, tx_skew);

	return maxlinear_gpy111_reg_write(dev, GPY111_MIICTRL, miictrl);
}

#if defined(CONFIG_ETH_PHY_API_CONN_TYPE)
static int phy_gpy111_set_conn_type(const struct device *dev, uint8_t conn_type)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	if (!phy_conn_type_is_rgmii(conn_type) && (conn_type != ETHERNET_PHY_CONN_TYPE_GMII)) {
		return -ENOTSUP;
	}

	return phy_gpy111_cfg_rgmii_delay(dev, conn_type);
}
#endif /* CONFIG_ETH_PHY_API_CONN_TYPE */

static int reset(const struct device *dev)
{
	uint32_t timeout = 12U;
	uint16_t value;

#if ANY_RESET_GPIO
	const struct maxlinear_gpy111_dev_config *const cfg = dev->config;
	int ret;

	if (gpio_is_ready_dt(&cfg->reset_gpio)) {
		/* Issue a hard reset */
		ret = gpio_pin_configure_dt(&cfg->reset_gpio, GPIO_OUTPUT_ACTIVE);
		if (ret < 0) {
			LOG_ERR("Failed to configure RST pin (%d)", ret);
			return ret;
		}

		/* assertion time */
		k_busy_wait(GPY111_RESET_ASSERT_DURATION_US);

		ret = gpio_pin_set_dt(&cfg->reset_gpio, 0);
		if (ret < 0) {
			LOG_ERR("Failed to de-assert RST pin (%d)", ret);
			return ret;
		}

		k_msleep(GPY111_RESET_DEASSERTION_TIMEOUT_MS);

		return 0;
	}
#endif /* ANY_RESET_GPIO */

	/* Issue a soft reset */
	if (maxlinear_gpy111_reg_write(dev, MII_BMCR, MII_BMCR_RESET) < 0) {
		return -EIO;
	}

	/* Wait up to 0.6s for the reset sequence to finish. According to
	 * IEEE 802.3, Section 2, Subsection 22.2.4.1.1 a PHY reset may take
	 * up to 0.5 s.
	 */
	do {
		if (timeout-- == 0U) {
			return -ETIMEDOUT;
		}

		k_sleep(K_MSEC(50));

		if (maxlinear_gpy111_reg_read(dev, MII_BMCR, &value) < 0) {
			return -EIO;
		}
	} while ((value & MII_BMCR_RESET) != 0U);

	return 0;
}

static int get_id(const struct device *dev, uint32_t *phy_id)
{
	uint16_t value;

	if (maxlinear_gpy111_reg_read(dev, MII_PHYID1R, &value) < 0) {
		return -EIO;
	}

	*phy_id = value << 16;

	if (maxlinear_gpy111_reg_read(dev, MII_PHYID2R, &value) < 0) {
		return -EIO;
	}

	*phy_id |= value;

	return 0;
}

static int update_link_state(const struct device *dev)
{
	const struct maxlinear_gpy111_dev_config *const cfg = dev->config;
	struct maxlinear_gpy111_dev_data *const data = dev->data;
	bool link_up;

	uint16_t bmcr_reg = 0;
	uint16_t bmsr_reg = 0;

	if (maxlinear_gpy111_reg_read(dev, MII_BMSR, &bmsr_reg) < 0) {
		return -EIO;
	}

	link_up = IS_BIT_SET(bmsr_reg, MII_BMSR_LINK_STATUS_BIT);
	/* If link is down, we can stop here. */
	if (!link_up) {
		data->state.speed = 0;
		if (link_up != data->state.is_up) {
			data->state.is_up = false;
			LOG_INF("PHY (%d) is down", cfg->phy_addr);
			return 0;
		}
		return -EAGAIN;
	}

	if (maxlinear_gpy111_reg_read(dev, MII_BMCR, &bmcr_reg) < 0) {
		return -EIO;
	}

	/* If auto-negotiation is not enabled, we only need to check the link speed */
	if (!IS_BIT_SET(bmcr_reg, MII_BMCR_AUTONEG_ENABLE_BIT)) {
		enum phy_link_speed new_speed = phy_mii_get_link_speed_bmcr_reg(dev, bmcr_reg);

		if ((data->state.speed != new_speed) || !data->state.is_up) {
			data->state.is_up = true;
			data->state.speed = new_speed;

			LOG_INF("PHY (%d) Link speed %s Mb, %s duplex", cfg->phy_addr,
				PHY_LINK_IS_SPEED_1000M(data->state.speed)
					? "1000"
					: (PHY_LINK_IS_SPEED_100M(data->state.speed) ? "100"
										     : "10"),
				PHY_LINK_IS_FULL_DUPLEX(data->state.speed) ? "full" : "half");

			return 0;
		}
		return -EAGAIN;
	}

	/* If auto-negotiation is enabled and the link was already up last time we checked,
	 * we can return immediately, as the link state has not changed.
	 * If the link was down, we will start the auto-negotiation sequence.
	 */
	if (data->state.is_up) {
		return -EAGAIN;
	}

	data->state.is_up = true;

	LOG_DBG("PHY (%d) Starting MII PHY auto-negotiate sequence", cfg->phy_addr);

	data->autoneg_timeout = sys_timepoint_calc(K_MSEC(CONFIG_PHY_AUTONEG_TIMEOUT_MS));

	return check_autonegotiation_completion(dev);
}

static int check_autonegotiation_completion(const struct device *dev)
{
	const struct maxlinear_gpy111_dev_config *const cfg = dev->config;
	struct maxlinear_gpy111_dev_data *const data = dev->data;

	uint16_t anar_reg = 0;
	uint16_t bmsr_reg = 0;
	uint16_t anlpar_reg = 0;
	uint16_t c1kt_reg = 0;
	uint16_t s1kt_reg = 0;

	if (maxlinear_gpy111_reg_read(dev, MII_BMSR, &bmsr_reg) < 0) {
		return -EIO;
	}

	if (!IS_BIT_SET(bmsr_reg, MII_BMSR_AUTONEG_COMPLETE_BIT)) {
		if (sys_timepoint_expired(data->autoneg_timeout)) {
			LOG_DBG("PHY (%d) auto-negotiate timeout", cfg->phy_addr);
			return -ETIMEDOUT;
		}
		return -EINPROGRESS;
	}

	/* Link status bit is latched low, so read it again to get current status */
	if (unlikely(!IS_BIT_SET(bmsr_reg, MII_BMSR_LINK_STATUS_BIT))) {
		/* Second read, clears the latched bits and gives the correct status */
		if (maxlinear_gpy111_reg_read(dev, MII_BMSR, &bmsr_reg) < 0) {
			return -EIO;
		}

		if (!IS_BIT_SET(bmsr_reg, MII_BMSR_LINK_STATUS_BIT)) {
			return -EAGAIN;
		}
	}

	LOG_DBG("PHY (%d) auto-negotiate sequence completed", cfg->phy_addr);

	/* Read PHY default advertising parameters */
	if (maxlinear_gpy111_reg_read(dev, MII_ANAR, &anar_reg) < 0) {
		return -EIO;
	}

	/** Read peer device capability */
	if (maxlinear_gpy111_reg_read(dev, MII_ANLPAR, &anlpar_reg) < 0) {
		return -EIO;
	}

	if (maxlinear_gpy111_reg_read(dev, MII_1KTCR, &c1kt_reg) < 0) {
		return -EIO;
	}
	if (maxlinear_gpy111_reg_read(dev, MII_1KSTSR, &s1kt_reg) < 0) {
		return -EIO;
	}
	s1kt_reg = (uint16_t)(s1kt_reg >> MII_1KSTSR_OFFSET);

	if (((c1kt_reg & s1kt_reg & MII_ADVERTISE_1000_FULL) != 0U)) {
		data->state.speed = LINK_FULL_1000BASE;
	} else if (((c1kt_reg & s1kt_reg & MII_ADVERTISE_1000_HALF) != 0U)) {
		data->state.speed = LINK_HALF_1000BASE;
	} else if ((anar_reg & anlpar_reg & MII_ADVERTISE_100_FULL) != 0U) {
		data->state.speed = LINK_FULL_100BASE;
	} else if ((anar_reg & anlpar_reg & MII_ADVERTISE_100_HALF) != 0U) {
		data->state.speed = LINK_HALF_100BASE;
	} else if ((anar_reg & anlpar_reg & MII_ADVERTISE_10_FULL) != 0U) {
		data->state.speed = LINK_FULL_10BASE;
	} else {
		data->state.speed = LINK_HALF_10BASE;
	}

	data->state.is_up = true;

	LOG_INF("PHY (%d) Link speed %s Mb, %s duplex", cfg->phy_addr,
		PHY_LINK_IS_SPEED_1000M(data->state.speed)
			? "1000"
			: (PHY_LINK_IS_SPEED_100M(data->state.speed) ? "100" : "10"),
		PHY_LINK_IS_FULL_DUPLEX(data->state.speed) ? "full" : "half");

	return 0;
}

static void monitor_work_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct maxlinear_gpy111_dev_data *const data =
		CONTAINER_OF(dwork, struct maxlinear_gpy111_dev_data, monitor_work);
	const struct device *dev = data->dev;

	DEVICE_DT_INST_ASSUME_ANY(dev);

	int rc;

	if (k_sem_take(&data->sem, K_NO_WAIT) == 0) {
		if (data->autoneg_in_progress) {
			rc = check_autonegotiation_completion(dev);
		} else {
			/* If autonegotiation is not in progress, just update the link state */
			rc = update_link_state(dev);
		}

		data->autoneg_in_progress = (rc == -EINPROGRESS);

		k_sem_give(&data->sem);

		/* If link state has changed and a callback is set, invoke callback */
		if (rc == 0) {
			invoke_link_cb(dev);
		}
	}

	k_work_reschedule(&data->monitor_work, data->autoneg_in_progress
						       ? K_MSEC(MII_AUTONEG_POLL_INTERVAL_MS)
						       : K_MSEC(CONFIG_PHY_MONITOR_PERIOD));
}

static int maxlinear_gpy111_read(const struct device *dev, uint16_t reg_addr, uint32_t *data)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	return maxlinear_gpy111_reg_read(dev, reg_addr, (uint16_t *)data);
}

static int maxlinear_gpy111_write(const struct device *dev, uint16_t reg_addr, uint32_t data)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	return maxlinear_gpy111_reg_write(dev, reg_addr, (uint16_t)data);
}

static int phy_gpy111_config_link(const struct device *dev, enum phy_link_speed adv_speeds,
				  enum phy_cfg_link_flag flags)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct maxlinear_gpy111_dev_data *const data = dev->data;
	const struct maxlinear_gpy111_dev_config *const cfg = dev->config;
	int ret = 0;

	k_sem_take(&data->sem, K_FOREVER);

	if ((flags & PHY_FLAG_AUTO_NEGOTIATION_DISABLED) != 0U) {
		ret = phy_mii_set_bmcr_reg_autoneg_disabled(dev, adv_speeds);
		if (ret >= 0) {
			data->autoneg_in_progress = false;
			k_work_reschedule(&data->monitor_work, K_NO_WAIT);
		}
	} else {
		ret = phy_mii_cfg_link_autoneg(dev, adv_speeds, true);
		if (ret >= 0) {
			LOG_DBG("PHY (%d) Starting MII PHY auto-negotiate sequence", cfg->phy_addr);
			data->autoneg_in_progress = true;
			data->autoneg_timeout =
				sys_timepoint_calc(K_MSEC(CONFIG_PHY_AUTONEG_TIMEOUT_MS));
			k_work_reschedule(&data->monitor_work,
					  K_MSEC(MII_AUTONEG_POLL_INTERVAL_MS));
		}
	}

	if (ret == -EALREADY) {
		LOG_DBG("PHY (%d) Link already configured", cfg->phy_addr);
	}
	k_sem_give(&data->sem);

	return ret;
}

static int maxlinear_gpy111_get_link_state(const struct device *dev, struct phy_link_state *state)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct maxlinear_gpy111_dev_data *const data = dev->data;

	k_sem_take(&data->sem, K_FOREVER);

	memcpy(state, &data->state, sizeof(struct phy_link_state));

	if (state->speed == 0) {
		/* If speed is 0, then link is also down, happens when autonegotiation is in
		 * progress
		 */
		state->is_up = false;
	}

	k_sem_give(&data->sem);

	return 0;
}

static void invoke_link_cb(const struct device *dev)
{
	struct maxlinear_gpy111_dev_data *const data = dev->data;
	struct phy_link_state state;

	if (data->cb == NULL) {
		return;
	}

	maxlinear_gpy111_get_link_state(dev, &state);

	data->cb(dev, &state, data->cb_data);
}

static int maxlinear_gpy111_link_cb_set(const struct device *dev, phy_callback_t cb,
					void *user_data)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct maxlinear_gpy111_dev_data *const data = dev->data;

	data->cb = cb;
	data->cb_data = user_data;

	/**
	 * Immediately invoke the callback to notify the caller of the
	 * current link status.
	 */
	invoke_link_cb(dev);

	return 0;
}

static int maxlinear_gpy111_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct maxlinear_gpy111_dev_config *const cfg = dev->config;
	struct maxlinear_gpy111_dev_data *const data = dev->data;
	uint32_t phy_id;
	int ret = 0;

	if (cfg->no_reset == false) {
		ret = reset(dev);
		if (ret < 0) {
			LOG_ERR("Failed to reset PHY (%d): %d", cfg->phy_addr, ret);
			return ret;
		}
	}

	if (get_id(dev, &phy_id) == 0) {
		if (phy_id != GPY111_PHY_ID) {
			LOG_ERR("PHY (%d) ID 0x%X not as expected, expected PHY ID: 0x%X",
				cfg->phy_addr, phy_id, GPY111_PHY_ID);

			return -EINVAL;
		}
	}

	ret = phy_gpy111_cfg_rgmii_delay(dev, cfg->conn_type);
	if (ret < 0) {
		LOG_ERR("Failed to configure the RGMII delays (%d)", ret);
		return ret;
	}

	k_work_init_delayable(&data->monitor_work, monitor_work_handler);

	/* Advertise default speeds */
	ret = phy_gpy111_config_link(dev, cfg->default_speeds, 0);
	if (ret == -EALREADY) {
		data->autoneg_in_progress = true;
		data->autoneg_timeout = sys_timepoint_calc(K_MSEC(CONFIG_PHY_AUTONEG_TIMEOUT_MS));
	}

	/* This will schedule the monitor work, if not already scheduled by phy_mii_cfg_link(). */
	k_work_schedule(&data->monitor_work, K_NO_WAIT);

	return 0;
}

static DEVICE_API(ethphy, maxlinear_gpy111_driver_api) = {
	.get_link = maxlinear_gpy111_get_link_state,
	.link_cb_set = maxlinear_gpy111_link_cb_set,
	.cfg_link = phy_gpy111_config_link,
	.read = maxlinear_gpy111_read,
	.write = maxlinear_gpy111_write,
#if defined(CONFIG_ETH_PHY_API_CONN_TYPE)
	.set_conn_type = phy_gpy111_set_conn_type,
#endif /* CONFIG_ETH_PHY_API_CONN_TYPE */
};

#if ANY_RESET_GPIO
#define RESET_GPIO(n) .reset_gpio = GPIO_DT_SPEC_INST_GET_OR(n, reset_gpios, {0}),
#else
#define RESET_GPIO(n)
#endif /* ANY_RESET_GPIO */

#define PHY_GPY111_SKEW_PS(n, prop) DT_INST_PROP_OR(n, prop, GPY111_MIICTRL_SKEW_DEFAULT_PS)

#define PHY_GPY111_SKEW_CHECK(n, prop)                                                             \
	BUILD_ASSERT((PHY_GPY111_SKEW_PS(n, prop) <= GPY111_MIICTRL_SKEW_MAX_PS) &&                \
		     ((PHY_GPY111_SKEW_PS(n, prop) % GPY111_MIICTRL_SKEW_STEP_PS) == 0),           \
		     "The internal delay has to be 0 ps to 3500 ps in steps of 500 ps")

#define PHY_GPY111_SKEW(n, prop) (PHY_GPY111_SKEW_PS(n, prop) / GPY111_MIICTRL_SKEW_STEP_PS)

#define PHY_GPY111_CONFIG(n)                                                                       \
	BUILD_ASSERT(PHY_INST_GENERATE_DEFAULT_SPEEDS(n) != 0,                                     \
		     "At least one valid speed must be configured for this driver");               \
	PHY_GPY111_SKEW_CHECK(n, rx_internal_delay_ps);                                            \
	PHY_GPY111_SKEW_CHECK(n, tx_internal_delay_ps);                                            \
                                                                                                   \
	static const struct maxlinear_gpy111_dev_config maxlinear_gpy111_dev_config_##n = {        \
		.phy_addr = DT_INST_REG_ADDR(n),                                                   \
		.no_reset = DT_INST_PROP(n, no_reset),                                             \
		.conn_type = ETH_PHY_DT_INST_CONN_TYPE(n, PHY_CONN_TYPE_UNKNOWN),                  \
		.rx_skew = PHY_GPY111_SKEW(n, rx_internal_delay_ps),                               \
		.tx_skew = PHY_GPY111_SKEW(n, tx_internal_delay_ps),                               \
		.default_speeds = PHY_INST_GENERATE_DEFAULT_SPEEDS(n),                             \
		.mdio = DEVICE_DT_GET(DT_INST_BUS(n)),                                             \
		RESET_GPIO(n)};

#define PHY_GPY111_DATA(n)                                                                         \
	static struct maxlinear_gpy111_dev_data maxlinear_gpy111_dev_data_##n = {                  \
		.dev = DEVICE_DT_INST_GET(n),                                                      \
		.cb = NULL,                                                                        \
		.sem = Z_SEM_INITIALIZER(maxlinear_gpy111_dev_data_##n.sem, 1, 1),                 \
		.state = {0},                                                                      \
	};

#define PHY_GPY111_DEVICE(n)                                                                       \
	PHY_GPY111_CONFIG(n);                                                                      \
	PHY_GPY111_DATA(n);                                                                        \
	DEVICE_DT_INST_DEFINE(n, &maxlinear_gpy111_init, NULL, &maxlinear_gpy111_dev_data_##n,     \
			      &maxlinear_gpy111_dev_config_##n, POST_KERNEL,                       \
			      CONFIG_PHY_INIT_PRIORITY, &maxlinear_gpy111_driver_api);

DT_INST_FOREACH_STATUS_OKAY(PHY_GPY111_DEVICE)
