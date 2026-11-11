/*
 * Copyright (c) 2026 ZAL Zentrum für Angewandte Luftfahrtforschung GmbH
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * TI DP83TC811, DP83TC812, DP83TC813 and DP83TC814 100BASE-T1 Ethernet PHYs.
 *
 * The link is always 100 Mbit/s full duplex (100BASE-T1, no auto-negotiation).
 * The MAC interface (MII, RMII, RGMII, SGMII) is selected by strap pins; the
 * master/slave role by strap pins or by the devicetree property master-slave.
 */

#define DT_DRV_COMPAT ti_dp83tc81x

#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/mdio.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/mdio.h>
#include <zephyr/net/mii.h>
#include <zephyr/net/phy.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(phy_ti_dp83tc81x, CONFIG_PHY_LOG_LEVEL);

/* PHY identifier (PHYIDR1/PHYIDR2); the lowest 4 bits are the revision and
 * are ignored when matching
 */
#define DP83TC811_PHY_ID      0x2000A253U
/*
 * The DP83TC812 needs no handling of its own: the registers used here are the
 * same as on the DP83TC813/DP83TC814, whose datasheets also give this ID. TI's
 * Linux driver uses the separate IDs below for those two.
 */
#define DP83TC812_PHY_ID      0x2000A271U
#define DP83TC813_PHY_ID      0x2000A211U
#define DP83TC814_PHY_ID      0x2000A261U
#define DP83TC81X_PHY_ID_MASK 0xFFFFFFF0U

/* Register-compatible PHYs handled by this driver */
static const struct {
	uint32_t id;
	const char *name;
} dp83tc81x_models[] = {
	{DP83TC811_PHY_ID, "DP83TC811"},
	{DP83TC812_PHY_ID, "DP83TC812/813/814"},
	{DP83TC813_PHY_ID, "DP83TC813"},
	{DP83TC814_PHY_ID, "DP83TC814"},
};

/*
 * Power mode register (extended): force the PHY to the normal state. DP83TC811:
 * PWRM, DP83TC812/813/814: LPS_CFG3, all with "Normal command" = 1.
 */
#define DP83TC81X_PWRM        0x018CU
#define DP83TC81X_PWRM_NORMAL BIT(0)

/*
 * PHY reset control: software restart resets the PHY circuitry but keeps the
 * registers and does not resample the straps; self-clearing
 */
#define DP83TC81X_PHYRCR            0x1FU
#define DP83TC81X_PHYRCR_SW_RESTART BIT(14)

/* master-slave property (enum index) */
enum dp83tc81x_role {
	DP83TC81X_ROLE_STRAP,
	DP83TC81X_ROLE_MASTER,
	DP83TC81X_ROLE_SLAVE,
};

/*
 * Interrupt registers: bits 15..8 are the status flags (cleared on read),
 * bits 7..0 the matching enables.
 */
#define DP83TC81X_INT_STAT1         0x12U
#define DP83TC81X_INT_STAT1_LINK_EN BIT(5)
#define DP83TC81X_INT_STAT2         0x13U
#define DP83TC81X_INT_STAT3         0x18U

struct dp83tc81x_config {
	uint8_t addr;
	enum dp83tc81x_role role;
	const struct device *mdio_dev;
	uint32_t reset_deassert_us;
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(reset_gpios)
	struct gpio_dt_spec reset_gpio;
	uint32_t reset_assert_us;
#endif
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios)
	struct gpio_dt_spec int_gpio;
#endif
};

struct dp83tc81x_data {
	const struct device *dev;
	bool link_up;
	phy_callback_t cb;
	void *cb_data;
	struct k_mutex mutex;
	struct k_work_delayable monitor_work;
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios)
	struct gpio_callback gpio_cb;
#endif
};

static int dp83tc81x_read(const struct device *dev, uint16_t reg, uint32_t *value)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct dp83tc81x_config *cfg = dev->config;
	uint16_t v;
	int ret;

	ret = mdio_read(cfg->mdio_dev, cfg->addr, reg, &v);
	if (ret == 0) {
		*value = v;
	}
	return ret;
}

static int dp83tc81x_write(const struct device *dev, uint16_t reg, uint32_t value)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct dp83tc81x_config *cfg = dev->config;

	return mdio_write(cfg->mdio_dev, cfg->addr, reg, (uint16_t)value);
}

/*
 * Select an MMD register for data access (datasheet: Extended Register Space
 * Access); the data is then read or written through MII_MMD_AADR
 */
static int dp83tc81x_mmd_select(const struct device *dev, uint16_t devad, uint16_t reg)
{
	int ret;

	ret = dp83tc81x_write(dev, MII_MMD_ACR, devad);
	if (ret == 0) {
		ret = dp83tc81x_write(dev, MII_MMD_AADR, reg);
	}
	if (ret == 0) {
		ret = dp83tc81x_write(dev, MII_MMD_ACR, MII_MMD_ACR_DATA_NO_POS_INC | devad);
	}
	return ret;
}

static int dp83tc81x_read_mmd(const struct device *dev, uint16_t devad, uint16_t reg,
			      uint32_t *value)
{
	int ret = dp83tc81x_mmd_select(dev, devad, reg);

	return ret == 0 ? dp83tc81x_read(dev, MII_MMD_AADR, value) : ret;
}

static int dp83tc81x_write_mmd(const struct device *dev, uint16_t devad, uint16_t reg,
			       uint16_t value)
{
	int ret = dp83tc81x_mmd_select(dev, devad, reg);

	return ret == 0 ? dp83tc81x_write(dev, MII_MMD_AADR, value) : ret;
}

/* Write a register beyond 0x1F (extended registers, device address 0x1F) */
static int dp83tc81x_write_ext(const struct device *dev, uint16_t reg, uint16_t value)
{
	return dp83tc81x_write_mmd(dev, MDIO_MMD_VENDOR_SPECIFIC2, reg, value);
}

static bool dp83tc81x_has_int_gpio(const struct device *dev)
{
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios)
	const struct dp83tc81x_config *cfg = dev->config;

	return cfg->int_gpio.port != NULL;
#else
	ARG_UNUSED(dev);
	return false;
#endif
}

/* Read all interrupt status registers, which clears them */
static void dp83tc81x_ack_interrupts(const struct device *dev)
{
	uint32_t v;

	(void)dp83tc81x_read(dev, DP83TC81X_INT_STAT1, &v);
	(void)dp83tc81x_read(dev, DP83TC81X_INT_STAT2, &v);
	(void)dp83tc81x_read(dev, DP83TC81X_INT_STAT3, &v);
}

/* Read the current link status from the PHY; only for the monitor work */
static int dp83tc81x_read_link(const struct device *dev, bool *link_up)
{
	uint32_t bmsr;
	int ret;

	/* The link status bit latches low: read twice for the current state */
	ret = dp83tc81x_read(dev, MII_BMSR, &bmsr);
	if (ret == 0) {
		ret = dp83tc81x_read(dev, MII_BMSR, &bmsr);
	}
	if (ret == 0) {
		*link_up = (bmsr & MII_BMSR_LINK_STATUS) != 0U;
	}
	return ret;
}

static int dp83tc81x_get_link(const struct device *dev, struct phy_link_state *state)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct dp83tc81x_data *data = dev->data;

	k_mutex_lock(&data->mutex, K_FOREVER);
	state->is_up = data->link_up;
	k_mutex_unlock(&data->mutex);
	state->speed = LINK_FULL_100BASE;
	return 0;
}

static int dp83tc81x_cfg_link(const struct device *dev, enum phy_link_speed adv_speeds,
			      enum phy_cfg_link_flag flags)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	ARG_UNUSED(flags);

	/* 100BASE-T1 only supports 100 Mbit/s full duplex; nothing to configure */
	return ((adv_speeds & LINK_FULL_100BASE) != 0U) ? 0 : -ENOTSUP;
}

static int dp83tc81x_link_cb_set(const struct device *dev, phy_callback_t cb, void *user_data)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct dp83tc81x_data *data = dev->data;
	struct phy_link_state state = {.speed = LINK_FULL_100BASE};

	k_mutex_lock(&data->mutex, K_FOREVER);
	state.is_up = data->link_up;
	data->cb = cb;
	data->cb_data = user_data;
	k_mutex_unlock(&data->mutex);

	if (cb != NULL) {
		cb(dev, &state, user_data);
	}
	return 0;
}

/* True while the PHY still asserts INT (the pin is level-triggered) */
static bool dp83tc81x_int_pending(const struct device *dev)
{
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios)
	const struct dp83tc81x_config *cfg = dev->config;

	return cfg->int_gpio.port != NULL && gpio_pin_get_dt(&cfg->int_gpio) > 0;
#else
	ARG_UNUSED(dev);
	return false;
#endif
}

static void dp83tc81x_monitor_work(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct dp83tc81x_data *data = CONTAINER_OF(dwork, struct dp83tc81x_data, monitor_work);
	const struct device *dev = data->dev;

	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct phy_link_state state = {.speed = LINK_FULL_100BASE};
	phy_callback_t cb = NULL;
	void *cb_data = NULL;
	bool changed = false;
	int ret;

	if (dp83tc81x_has_int_gpio(dev)) {
		dp83tc81x_ack_interrupts(dev);
	}

	ret = dp83tc81x_read_link(dev, &state.is_up);

	k_mutex_lock(&data->mutex, K_FOREVER);
	if (ret == 0 && state.is_up != data->link_up) {
		data->link_up = state.is_up;
		cb = data->cb;
		cb_data = data->cb_data;
		changed = true;
	}
	k_mutex_unlock(&data->mutex);

	if (changed) {
		LOG_INF("PHY %u link %s", ((const struct dp83tc81x_config *)dev->config)->addr,
			state.is_up ? "up (100 Mbit/s full duplex)" : "down");
		if (cb != NULL) {
			cb(dev, &state, cb_data);
		}
	}

	if (!dp83tc81x_has_int_gpio(dev) || ret != 0) {
		/* Poll without an interrupt GPIO, or retry after a failed MDIO read */
		k_work_reschedule(&data->monitor_work, K_MSEC(CONFIG_PHY_MONITOR_PERIOD));
	} else if (dp83tc81x_int_pending(dev)) {
		/*
		 * An event arrived while the status registers were being read: INT
		 * never deasserted, so no new edge will be generated. Run again,
		 * delayed so that a stuck INT line cannot monopolize the work queue.
		 */
		k_work_reschedule(&data->monitor_work, K_MSEC(1));
	} else {
		/* Wait for the next interrupt */
	}
}

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios)
static void dp83tc81x_int_handler(const struct device *port, struct gpio_callback *cb,
				  gpio_port_pins_t pins)
{
	struct dp83tc81x_data *data = CONTAINER_OF(cb, struct dp83tc81x_data, gpio_cb);

	ARG_UNUSED(port);
	ARG_UNUSED(pins);

	k_work_reschedule(&data->monitor_work, K_NO_WAIT);
}

static int dp83tc81x_int_init(const struct device *dev)
{
	const struct dp83tc81x_config *cfg = dev->config;
	struct dp83tc81x_data *data = dev->data;
	uint32_t v;
	int ret;

	/* Enable the link status change interrupt in the PHY */
	ret = dp83tc81x_read(dev, DP83TC81X_INT_STAT1, &v);
	if (ret == 0) {
		ret = dp83tc81x_write(dev, DP83TC81X_INT_STAT1,
				      (v & 0xFFU) | DP83TC81X_INT_STAT1_LINK_EN);
	}
	if (ret != 0) {
		return ret;
	}
	dp83tc81x_ack_interrupts(dev);

	if (!gpio_is_ready_dt(&cfg->int_gpio)) {
		return -ENODEV;
	}
	ret = gpio_pin_configure_dt(&cfg->int_gpio, GPIO_INPUT);
	if (ret != 0) {
		return ret;
	}
	gpio_init_callback(&data->gpio_cb, dp83tc81x_int_handler, BIT(cfg->int_gpio.pin));
	ret = gpio_add_callback_dt(&cfg->int_gpio, &data->gpio_cb);
	if (ret != 0) {
		return ret;
	}
	return gpio_pin_interrupt_configure_dt(&cfg->int_gpio, GPIO_INT_EDGE_TO_ACTIVE);
}
#endif

static int dp83tc81x_reset(const struct device *dev)
{
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(reset_gpios)
	const struct dp83tc81x_config *cfg = dev->config;
	int ret;

	if (cfg->reset_gpio.port == NULL) {
		return 0;
	}
	if (!gpio_is_ready_dt(&cfg->reset_gpio)) {
		return -ENODEV;
	}
	ret = gpio_pin_configure_dt(&cfg->reset_gpio, GPIO_OUTPUT_ACTIVE);
	if (ret != 0) {
		return ret;
	}
	k_busy_wait(cfg->reset_assert_us);
	return gpio_pin_set_dt(&cfg->reset_gpio, 0);
#else
	ARG_UNUSED(dev);
	return 0;
#endif
}

/* Check that the PHY identifier is one of the supported models */
static int dp83tc81x_check_id(const struct device *dev)
{
	const struct dp83tc81x_config *cfg = dev->config;
	uint32_t id1;
	uint32_t id2;
	uint32_t id;
	int ret;

	ret = dp83tc81x_read(dev, MII_PHYID1R, &id1);
	if (ret == 0) {
		ret = dp83tc81x_read(dev, MII_PHYID2R, &id2);
	}
	if (ret != 0) {
		LOG_ERR("PHY %u: reading the ID failed (%d)", cfg->addr, ret);
		return ret;
	}

	id = (id1 << 16) | id2;
	ARRAY_FOR_EACH(dp83tc81x_models, i) {
		if ((id & DP83TC81X_PHY_ID_MASK) ==
		    (dp83tc81x_models[i].id & DP83TC81X_PHY_ID_MASK)) {
			LOG_INF("PHY %u: %s (ID 0x%08x)", cfg->addr, dp83tc81x_models[i].name, id);
			return 0;
		}
	}

	LOG_ERR("PHY %u: unsupported or no PHY (ID 0x%08x)", cfg->addr, id);
	return -ENODEV;
}

/*
 * Apply the master-slave property (if not "default") and log the role in use.
 * The DP83TC812/813/814 datasheets list the role register as 0x1834, where the
 * leading 1 only denotes MMD1 and is not part of the address.
 * A changed role takes effect with a software restart, which keeps the
 * registers.
 */
static int dp83tc81x_set_role(const struct device *dev)
{
	const struct dp83tc81x_config *cfg = dev->config;
	uint32_t ctrl;
	uint32_t rcr;
	bool is_master;
	int ret;

	ret = dp83tc81x_read_mmd(dev, MDIO_MMD_PMAPMD, MDIO_PMA_PMD_BT1_CTRL, &ctrl);
	if (ret != 0) {
		return ret;
	}

	is_master = (ctrl & MDIO_PMA_PMD_BT1_CTRL_CFG_MST) != 0U;
	if ((cfg->role == DP83TC81X_ROLE_MASTER && !is_master) ||
	    (cfg->role == DP83TC81X_ROLE_SLAVE && is_master)) {
		ctrl ^= MDIO_PMA_PMD_BT1_CTRL_CFG_MST;
		ret = dp83tc81x_write_mmd(dev, MDIO_MMD_PMAPMD, MDIO_PMA_PMD_BT1_CTRL,
					  (uint16_t)ctrl);
		if (ret != 0) {
			return ret;
		}
		ret = dp83tc81x_write(dev, DP83TC81X_PHYRCR, DP83TC81X_PHYRCR_SW_RESTART);
		if (ret != 0) {
			return ret;
		}
		/* Self-clearing; the PHY answers again on MDIO within 1 ms */
		for (int i = 0; i < 10; i++) {
			k_msleep(1);
			ret = dp83tc81x_read(dev, DP83TC81X_PHYRCR, &rcr);
			if (ret != 0) {
				return ret;
			}
			if ((rcr & DP83TC81X_PHYRCR_SW_RESTART) == 0U) {
				break;
			}
		}
		if ((rcr & DP83TC81X_PHYRCR_SW_RESTART) != 0U) {
			LOG_ERR("PHY %u: software restart timed out", cfg->addr);
			return -ETIMEDOUT;
		}
		ret = dp83tc81x_read_mmd(dev, MDIO_MMD_PMAPMD, MDIO_PMA_PMD_BT1_CTRL, &ctrl);
		if (ret != 0) {
			return ret;
		}
		is_master = (ctrl & MDIO_PMA_PMD_BT1_CTRL_CFG_MST) != 0U;
	}

	LOG_INF("PHY %u: 100BASE-T1 %s (%s)", cfg->addr, is_master ? "master" : "slave",
		cfg->role == DP83TC81X_ROLE_STRAP ? "strap" : "devicetree master-slave");
	return 0;
}

static int dp83tc81x_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct dp83tc81x_config *cfg = dev->config;
	struct dp83tc81x_data *data = dev->data;
	int ret;

	data->dev = dev;
	k_mutex_init(&data->mutex);
	k_work_init_delayable(&data->monitor_work, dp83tc81x_monitor_work);

	if (!device_is_ready(cfg->mdio_dev)) {
		return -ENODEV;
	}

	ret = dp83tc81x_reset(dev);
	if (ret != 0) {
		return ret;
	}

	/* Also needed without a reset GPIO: the PHY may have just been powered up */
	k_usleep(cfg->reset_deassert_us);

	ret = dp83tc81x_check_id(dev);
	if (ret != 0) {
		return ret;
	}

	ret = dp83tc81x_set_role(dev);
	if (ret != 0) {
		return ret;
	}

	/*
	 * A 100BASE-T1 master in managed operation stays in standby (no link)
	 * after power-up and reset until it is commanded to the normal state.
	 * Slaves and autonomous masters are already in the normal state; the
	 * command has no effect on them.
	 */
	ret = dp83tc81x_write_ext(dev, DP83TC81X_PWRM, DP83TC81X_PWRM_NORMAL);
	if (ret != 0) {
		return ret;
	}

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios)
	if (dp83tc81x_has_int_gpio(dev)) {
		ret = dp83tc81x_int_init(dev);
		if (ret != 0) {
			return ret;
		}
	}
#endif

	/* Initial link state; continues polling if there is no interrupt GPIO */
	k_work_reschedule(&data->monitor_work, K_NO_WAIT);
	return 0;
}

static DEVICE_API(ethphy, dp83tc81x_api) = {
	.get_link = dp83tc81x_get_link,
	.cfg_link = dp83tc81x_cfg_link,
	.link_cb_set = dp83tc81x_link_cb_set,
	.read = dp83tc81x_read,
	.write = dp83tc81x_write,
};

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(reset_gpios)
#define DP83TC81X_RESET_GPIO(n)                                                                    \
	.reset_gpio = GPIO_DT_SPEC_INST_GET_OR(n, reset_gpios, {0}),                               \
	.reset_assert_us = DT_INST_PROP(n, reset_assert_us),
#else
#define DP83TC81X_RESET_GPIO(n)
#endif

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(int_gpios)
#define DP83TC81X_INT_GPIO(n) .int_gpio = GPIO_DT_SPEC_INST_GET_OR(n, int_gpios, {0}),
#else
#define DP83TC81X_INT_GPIO(n)
#endif

#define DP83TC81X_DEFINE(n)                                                                        \
	static const struct dp83tc81x_config dp83tc81x_config_##n = {                              \
		.addr = DT_INST_REG_ADDR(n),                                                       \
		.role = DT_INST_ENUM_IDX(n, master_slave),                                         \
		.mdio_dev = DEVICE_DT_GET(DT_INST_PARENT(n)),                                      \
		.reset_deassert_us = DT_INST_PROP(n, reset_deassert_us),                           \
		DP83TC81X_RESET_GPIO(n) DP83TC81X_INT_GPIO(n)};                                    \
	static struct dp83tc81x_data dp83tc81x_data_##n;                                           \
	DEVICE_DT_INST_DEFINE(n, dp83tc81x_init, NULL, &dp83tc81x_data_##n, &dp83tc81x_config_##n, \
			      POST_KERNEL, CONFIG_PHY_INIT_PRIORITY, &dp83tc81x_api);

DT_INST_FOREACH_STATUS_OKAY(DP83TC81X_DEFINE)
