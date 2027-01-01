/*
 * SPDX-FileCopyrightText: 2026 Basalte bv
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT microchip_ksz8567

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(dsa_ksz9477, CONFIG_ETHERNET_LOG_LEVEL);

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/dt-bindings/ethernet/phy_connection_type.h>
#include <zephyr/kernel.h>
#include <zephyr/net/dsa_core.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/mdio.h>
#include <zephyr/net/mii.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include "dsa_ksz9477.h"
#include "dsa_tag_ksz.h"

/*
 * A SPI transfer starts with a command of 3 bits, an address of 24 bits and 5 turn-around
 * bits. The address then increments with each byte of data.
 */
#define KSZ9477_SPI_CMD_READ   3U
#define KSZ9477_SPI_CMD_WRITE  2U
#define KSZ9477_SPI_CMD_SHIFT  29
#define KSZ9477_SPI_ADDR_SHIFT 5
#define KSZ9477_SPI_ADDR_MASK  GENMASK(23, 0)

/* The reset pulse lasts at least 1 us, 10 ms as in Linux */
#define KSZ9477_RESET_PULSE K_MSEC(10)
/*
 * The data sheet asks for 100 us after a reset, which is not always enough for the
 * switch to answer on SPI. 100 ms as in Linux.
 */
#define KSZ9477_RESET_WAIT  K_MSEC(100)

/* The most ports a switch of the family has */
#define KSZ9477_PORTS_MAX 7

/* An access of the reserved multicast table takes less than 100 us to finish */
#define KSZ9477_STATIC_TABLE_POLLS 10

struct ksz9477_chip_info {
	uint16_t chip_id;
	uint8_t num_ports;
	/* The ports with an integrated PHY, the others have a MAC interface */
	uint8_t phy_ports;
};

struct ksz9477_config {
	struct spi_dt_spec spi;
	struct gpio_dt_spec reset;
	const struct ksz9477_chip_info *info;
	bool synclko_disable;
	bool avddh_3v3;
};

struct ksz9477_data {
	/* The switch, for the ports that share this data through the switch context */
	const struct device *dev;
	/* Serializes the updates of a register */
	struct k_mutex lock;
	uint8_t user_ports;
	/* The user ports whose interface is up */
	uint8_t enabled_ports;
	uint8_t cpu_port;
	bool has_cpu_port;
	bool is_set_up;
	/* The Ethernet bridge each user port is in, NULL for none */
	struct net_if *bridge[KSZ9477_PORTS_MAX];
};

static void ksz9477_spi_cmd(uint8_t *cmd, uint32_t op, uint32_t reg)
{
	sys_put_be32((op << KSZ9477_SPI_CMD_SHIFT) |
		     ((reg & KSZ9477_SPI_ADDR_MASK) << KSZ9477_SPI_ADDR_SHIFT), cmd);
}

static int ksz9477_read(const struct device *dev, uint32_t reg, uint8_t *data, size_t len)
{
	const struct ksz9477_config *config = dev->config;
	uint8_t cmd[sizeof(uint32_t)];
	const struct spi_buf tx_buf = {.buf = cmd, .len = sizeof(cmd)};
	const struct spi_buf rx_bufs[] = {
		{.buf = NULL, .len = sizeof(cmd)},
		{.buf = data, .len = len},
	};
	const struct spi_buf_set tx = {.buffers = &tx_buf, .count = 1};
	const struct spi_buf_set rx = {.buffers = rx_bufs, .count = ARRAY_SIZE(rx_bufs)};

	ksz9477_spi_cmd(cmd, KSZ9477_SPI_CMD_READ, reg);

	return spi_transceive_dt(&config->spi, &tx, &rx);
}

static int ksz9477_write(const struct device *dev, uint32_t reg, const uint8_t *data, size_t len)
{
	const struct ksz9477_config *config = dev->config;
	uint8_t cmd[sizeof(uint32_t)];
	const struct spi_buf tx_bufs[] = {
		{.buf = cmd, .len = sizeof(cmd)},
		{.buf = (uint8_t *)data, .len = len},
	};
	const struct spi_buf_set tx = {.buffers = tx_bufs, .count = ARRAY_SIZE(tx_bufs)};

	ksz9477_spi_cmd(cmd, KSZ9477_SPI_CMD_WRITE, reg);

	return spi_write_dt(&config->spi, &tx);
}

static int ksz9477_write8(const struct device *dev, uint32_t reg, uint8_t value)
{
	return ksz9477_write(dev, reg, &value, sizeof(value));
}

static int ksz9477_write32(const struct device *dev, uint32_t reg, uint32_t value)
{
	uint8_t data[sizeof(value)];

	sys_put_be32(value, data);

	return ksz9477_write(dev, reg, data, sizeof(data));
}

static int ksz9477_update8(const struct device *dev, uint32_t reg, uint8_t mask, uint8_t value)
{
	struct ksz9477_data *data = dev->data;
	uint8_t old;
	int ret;

	(void)k_mutex_lock(&data->lock, K_FOREVER);

	ret = ksz9477_read(dev, reg, &old, sizeof(old));
	if (ret == 0 && (old & mask) != (value & mask)) {
		ret = ksz9477_write8(dev, reg, (old & ~mask) | (value & mask));
	}

	(void)k_mutex_unlock(&data->lock);

	return ret;
}

static int ksz9477_phy_check(const struct device *dev, uint8_t port, uint8_t regad)
{
	const struct ksz9477_config *config = dev->config;

	if (!device_is_ready(dev)) {
		return -ENODEV;
	}

	if (port >= config->info->num_ports || (config->info->phy_ports & BIT(port)) == 0U) {
		return -ENXIO;
	}

	return (regad <= KSZ9477_PHY_REGAD_MAX) ? 0 : -EINVAL;
}

static int ksz9477_phy_reg_read(const struct device *dev, uint8_t port, uint8_t regad,
				uint16_t *data)
{
	uint8_t value[sizeof(*data)];
	int ret;

	ret = ksz9477_read(dev, KSZ9477_PORT_REG(port, KSZ9477_PORT_PHY_REG(regad)), value,
			   sizeof(value));
	if (ret == 0) {
		*data = sys_get_be16(value);
	}

	return ret;
}

static int ksz9477_phy_reg_write(const struct device *dev, uint8_t port, uint8_t regad,
				 uint16_t data)
{
	struct ksz9477_data *dev_data = dev->data;
	uint8_t value[2 * sizeof(data)];
	uint8_t first = regad & ~1U;
	int ret;

	if (regad < KSZ9477_PHY_REGAD_PAIRS) {
		sys_put_be16(data, value);

		return ksz9477_write(dev, KSZ9477_PORT_REG(port, KSZ9477_PORT_PHY_REG(regad)),
				     value, sizeof(data));
	}

	/*
	 * A write to one of these registers also writes zeros to the other register of its
	 * pair, so the two are written together, the other one with the value it has
	 */
	(void)k_mutex_lock(&dev_data->lock, K_FOREVER);

	ret = ksz9477_read(dev, KSZ9477_PORT_REG(port, KSZ9477_PORT_PHY_REG(first)), value,
			   sizeof(value));
	if (ret == 0) {
		sys_put_be16(data, &value[(regad - first) * sizeof(data)]);
		ret = ksz9477_write(dev, KSZ9477_PORT_REG(port, KSZ9477_PORT_PHY_REG(first)),
				    value, sizeof(value));
	}

	(void)k_mutex_unlock(&dev_data->lock);

	return ret;
}

static int ksz9477_phy_mmd_write(const struct device *dev, uint8_t port, uint8_t devad,
				 uint16_t regad, uint16_t data)
{
	int ret;

	ret = ksz9477_phy_reg_write(dev, port, MII_MMD_ACR, devad);
	if (ret == 0) {
		ret = ksz9477_phy_reg_write(dev, port, MII_MMD_AADR, regad);
	}
	if (ret == 0) {
		ret = ksz9477_phy_reg_write(dev, port, MII_MMD_ACR,
					    MII_MMD_ACR_DATA_NO_POS_INC | devad);
	}
	if (ret == 0) {
		ret = ksz9477_phy_reg_write(dev, port, MII_MMD_AADR, data);
	}

	return ret;
}

/*
 * The settings of a PHY that the errata of the switch ask for (KSZ8567R errata DS80000752,
 * the same ones as for the KSZ9477S in DS80000754). A reset of the PHY keeps them.
 */
static const struct {
	uint8_t devad;
	uint8_t regad;
	uint16_t data;
} ksz9477_phy_settings[] = {
	/* Module 1: the receiver has errors with the default settings */
	{0x01, 0x6f, 0xdd0b},
	{0x01, 0x8f, 0x6032},
	{0x01, 0x9d, 0x248c},
	{0x01, 0x75, 0x0060},
	{0x01, 0xd3, 0x7777},
	{0x1c, 0x06, 0x3008},
	{0x1c, 0x08, 0x2000},
	/*
	 * Module 2: the amplitude of the transmitter can be out of specification. With
	 * AVDDH at 3.3 V another register is written before this one.
	 */
	{0x1c, 0x04, 0x00d0},
	/* Module 4: Energy Efficient Ethernet makes the link drop, so it is not advertised */
	{MDIO_MMD_AN, MDIO_AN_EEE_ADV, 0x0000},
	/* Module 9: the supply current of the data sheet */
	{0x1c, 0x13, 0x6eff},
	{0x1c, 0x14, 0xe6ff},
	{0x1c, 0x15, 0x6eff},
	{0x1c, 0x16, 0xe6ff},
	{0x1c, 0x17, 0x00ff},
	{0x1c, 0x18, 0x43ff},
	{0x1c, 0x19, 0xc3ff},
	{0x1c, 0x1a, 0x6fff},
	{0x1c, 0x1b, 0x07ff},
	{0x1c, 0x1c, 0x0fff},
	{0x1c, 0x1d, 0xe7ff},
	{0x1c, 0x1e, 0xefff},
	{0x1c, 0x20, 0xeeee},
};

/* The setting of the transmitter for AVDDH at 3.3 V, from module 2 of the errata */
#define KSZ9477_PHY_MMD_AFE          0x1cU
#define KSZ9477_PHY_AFE_TX_3V3       0x09U
#define KSZ9477_PHY_AFE_TX_3V3_VALUE 0xe214U

static int ksz9477_phy_setup(const struct device *dev, uint8_t port)
{
	const struct ksz9477_config *config = dev->config;
	struct ksz9477_data *data = dev->data;
	uint16_t bmcr = 0;
	int ret;

	(void)k_mutex_lock(&data->lock, K_FOREVER);

	/* Written at 100 Mb/s without auto-negotiation, as the errata ask for */
	ret = ksz9477_phy_reg_read(dev, port, MII_BMCR, &bmcr);
	if (ret == 0) {
		ret = ksz9477_phy_reg_write(dev, port, MII_BMCR,
					    MII_BMCR_SPEED_100 | MII_BMCR_DUPLEX_MODE);
	}

	if (ret == 0 && config->avddh_3v3) {
		ret = ksz9477_phy_mmd_write(dev, port, KSZ9477_PHY_MMD_AFE,
					    KSZ9477_PHY_AFE_TX_3V3, KSZ9477_PHY_AFE_TX_3V3_VALUE);
	}

	ARRAY_FOR_EACH_PTR(ksz9477_phy_settings, setting) {
		if (ret != 0) {
			break;
		}

		ret = ksz9477_phy_mmd_write(dev, port, setting->devad, setting->regad,
					    setting->data);
	}

	if (ret == 0) {
		/* Back to what the PHY was set to, which is negotiated again */
		if ((bmcr & MII_BMCR_AUTONEG_ENABLE) != 0U) {
			bmcr |= MII_BMCR_AUTONEG_RESTART;
		}

		ret = ksz9477_phy_reg_write(dev, port, MII_BMCR, bmcr);
	}

	(void)k_mutex_unlock(&data->lock);

	if (ret != 0) {
		LOG_ERR("Cannot set the PHY of port %u up (%d)", port, ret);
	}

	return ret;
}

int ksz9477_phy_read(const struct device *dev, uint8_t port, uint8_t regad, uint16_t *data)
{
	int ret;

	ret = ksz9477_phy_check(dev, port, regad);
	if (ret != 0) {
		return ret;
	}

	return ksz9477_phy_reg_read(dev, port, regad, data);
}

int ksz9477_phy_write(const struct device *dev, uint8_t port, uint8_t regad, uint16_t data)
{
	int ret;

	ret = ksz9477_phy_check(dev, port, regad);
	if (ret != 0) {
		return ret;
	}

	return ksz9477_phy_reg_write(dev, port, regad, data);
}

static int ksz9477_reset(const struct device *dev)
{
	const struct ksz9477_config *config = dev->config;
	int ret;

	if (config->reset.port == NULL) {
		/* Sets the registers to their defaults, and clears by itself */
		ret = ksz9477_write8(dev, KSZ9477_REG_SWITCH_OPERATION,
				     KSZ9477_SOFT_HARDWARE_RESET);
	} else if (!gpio_is_ready_dt(&config->reset)) {
		ret = -ENODEV;
	} else {
		ret = gpio_pin_configure_dt(&config->reset, GPIO_OUTPUT_ACTIVE);
		if (ret == 0) {
			k_sleep(KSZ9477_RESET_PULSE);
			ret = gpio_pin_set_dt(&config->reset, 0);
		}
	}

	if (ret == 0) {
		k_sleep(KSZ9477_RESET_WAIT);
	}

	return ret;
}

static int ksz9477_init(const struct device *dev)
{
	const struct ksz9477_config *config = dev->config;
	struct ksz9477_data *data = dev->data;
	uint8_t id[sizeof(uint32_t)];
	uint16_t chip_id;
	int ret;

	if (!spi_is_ready_dt(&config->spi)) {
		LOG_ERR_DEVICE_NOT_READY(config->spi.bus);
		return -ENODEV;
	}

	(void)k_mutex_init(&data->lock);

	/*
	 * The PHYs of the ports are devices of their own that initialize after the switch,
	 * so this is the only place where the switch is reset.
	 */
	ret = ksz9477_reset(dev);
	if (ret != 0) {
		LOG_ERR("Reset failed (%d)", ret);
		return ret;
	}

	ret = ksz9477_read(dev, KSZ9477_REG_CHIP_ID, id, sizeof(id));
	if (ret != 0) {
		LOG_ERR("Cannot read the chip ID (%d)", ret);
		return ret;
	}

	chip_id = FIELD_GET(KSZ9477_CHIP_ID_MASK, sys_get_be32(id));
	if (chip_id != config->info->chip_id) {
		LOG_ERR("Chip ID is 0x%04x, not 0x%04x", chip_id, config->info->chip_id);
		return -ENODEV;
	}

	/* A strap may have started the switch. No frame is forwarded until it is set up. */
	ret = ksz9477_update8(dev, KSZ9477_REG_SWITCH_OPERATION, KSZ9477_START_SWITCH, 0U);
	if (ret != 0) {
		return ret;
	}

	if (config->synclko_disable) {
		ret = ksz9477_update8(dev, KSZ9477_REG_OUTPUT_CLOCK_CTRL, KSZ9477_SYNCLKO_ENABLE,
				      0U);
	}

	return ret;
}

/*
 * Set up the MAC interface of a port for the connection type of its node. An interface
 * without a type is left as the configuration straps set it, and so is the direction of
 * the reference clock of RMII, which the connection type does not tell.
 */
static int ksz9477_xmii_setup(const struct device *dev, uint8_t port, uint8_t phy_conn_type)
{
	uint8_t ctrl1_mask = KSZ9477_XMII_TYPE_MASK;
	uint8_t ctrl0 = KSZ9477_XMII_FULL_DUPLEX | KSZ9477_XMII_SPEED_100;
	uint8_t ctrl1;
	int ret;

	switch (phy_conn_type) {
	case DSA_PHY_CONN_TYPE_NONE:
		/* Left as the configuration straps set it */
		return 0;
	case ETHERNET_PHY_CONN_TYPE_RGMII:
		ctrl1 = 0U;
		break;
	case ETHERNET_PHY_CONN_TYPE_RGMII_ID:
		ctrl1 = KSZ9477_XMII_RGMII_DELAY_INGRESS | KSZ9477_XMII_RGMII_DELAY_EGRESS;
		break;
	case ETHERNET_PHY_CONN_TYPE_RGMII_RXID:
		ctrl1 = KSZ9477_XMII_RGMII_DELAY_INGRESS;
		break;
	case ETHERNET_PHY_CONN_TYPE_RGMII_TXID:
		ctrl1 = KSZ9477_XMII_RGMII_DELAY_EGRESS;
		break;
	case ETHERNET_PHY_CONN_TYPE_RMII:
		ctrl1 = FIELD_PREP(KSZ9477_XMII_TYPE_MASK, KSZ9477_XMII_TYPE_RMII);
		break;
	case ETHERNET_PHY_CONN_TYPE_MII:
		/* The switch is the MAC, and receives the clocks */
		ctrl1_mask |= KSZ9477_XMII_MII_MAC_MODE;
		ctrl1 = FIELD_PREP(KSZ9477_XMII_TYPE_MASK, KSZ9477_XMII_TYPE_MII) |
			KSZ9477_XMII_MII_MAC_MODE;
		break;
	case ETHERNET_PHY_CONN_TYPE_REV_MII:
		/* The switch takes the place of the PHY, and drives the clocks */
		ctrl1_mask |= KSZ9477_XMII_MII_MAC_MODE;
		ctrl1 = FIELD_PREP(KSZ9477_XMII_TYPE_MASK, KSZ9477_XMII_TYPE_MII);
		break;
	default:
		return -ENOTSUP;
	}

	if (phy_conn_type == ETHERNET_PHY_CONN_TYPE_RGMII ||
	    phy_conn_type == ETHERNET_PHY_CONN_TYPE_RGMII_ID ||
	    phy_conn_type == ETHERNET_PHY_CONN_TYPE_RGMII_RXID ||
	    phy_conn_type == ETHERNET_PHY_CONN_TYPE_RGMII_TXID) {
		/* 1000 Mb/s, with the delays the type asks for */
		ctrl1_mask |= KSZ9477_XMII_SPEED_NOT_1000 | KSZ9477_XMII_RGMII_DELAY_INGRESS |
			      KSZ9477_XMII_RGMII_DELAY_EGRESS;
		ctrl1 |= FIELD_PREP(KSZ9477_XMII_TYPE_MASK, KSZ9477_XMII_TYPE_RGMII);
	}

	ret = ksz9477_update8(dev, KSZ9477_PORT_REG(port, KSZ9477_PORT_XMII_CTRL1), ctrl1_mask,
			      ctrl1);
	if (ret != 0) {
		return ret;
	}

	/* The other end is a MAC, so there is no negotiation: full duplex at the top speed */
	return ksz9477_update8(dev, KSZ9477_PORT_REG(port, KSZ9477_PORT_XMII_CTRL0), ctrl0,
			       ctrl0);
}

static int ksz9477_port_init(const struct device *dev)
{
	const struct dsa_port_config *port_config = dev->config;
	const struct dsa_switch_context *dsa_switch_ctx = dev->data;
	struct ksz9477_data *data = dsa_switch_ctx->prv_data;
	const struct ksz9477_config *config = data->dev->config;
	uint8_t port = (uint8_t)port_config->port_idx;
	int ret;

	if (!device_is_ready(data->dev)) {
		return -ENODEV;
	}

	if (port_config->port_idx < 0 || port_config->port_idx >= config->info->num_ports) {
		LOG_ERR("The switch has no port %d", port_config->port_idx);
		return -EINVAL;
	}

	if ((config->info->phy_ports & BIT(port)) == 0U) {
		ret = ksz9477_xmii_setup(data->dev, port, port_config->phy_conn_type);
		if (ret != 0) {
			LOG_ERR("Port %u cannot be set up for its phy-connection-type (%d)", port,
				ret);
			return ret;
		}
	} else {
		ret = ksz9477_phy_setup(data->dev, port);
		if (ret != 0) {
			return ret;
		}
	}

	if (port_config->ethernet_connection == NULL) {
		data->user_ports |= BIT(port);
	} else if (!data->has_cpu_port) {
		data->cpu_port = port;
		data->has_cpu_port = true;
	} else {
		LOG_ERR("Port %u is a second CPU port", port);
		return -EINVAL;
	}

	return 0;
}

/*
 * Set where each port forwards to. A user port that is not in a bridge is kept apart from
 * the other user ports: a frame received on it goes to the CPU port only. Without address
 * learning the destination of such a frame is never found on another port, which the
 * switch would drop the frame for. The user ports in the same bridge also forward to each
 * other, to the port the address of the destination was learned on. A user port whose
 * interface is down neither receives nor transmits.
 */
static int ksz9477_forwarding_setup(const struct device *dev)
{
	const struct ksz9477_config *config = dev->config;
	const struct ksz9477_data *data = dev->data;
	bool bridged = false;
	int ret;

	for (uint8_t port = 0; port < config->info->num_ports; port++) {
		uint8_t state = 0;
		uint32_t members = 0;

		if ((data->enabled_ports & BIT(port)) != 0U) {
			members = BIT(data->cpu_port);
			state = KSZ9477_PORT_TX_ENABLE | KSZ9477_PORT_RX_ENABLE;

			if (data->bridge[port] == NULL) {
				state |= KSZ9477_PORT_LEARNING_DIS;
			} else {
				bridged = true;
			}

			for (uint8_t other = 0; other < config->info->num_ports; other++) {
				if (other != port && data->bridge[port] != NULL &&
				    (data->enabled_ports & BIT(other)) != 0U &&
				    data->bridge[other] == data->bridge[port]) {
					members |= BIT(other);
				}
			}
		} else if (port != data->cpu_port) {
			/* Down, or not in the devicetree: neither receives nor transmits */
			state = KSZ9477_PORT_LEARNING_DIS;
		} else {
			/* The CPU port is set up last */
			continue;
		}

		ret = ksz9477_write32(dev, KSZ9477_PORT_REG(port, KSZ9477_PORT_CTRL1), members);
		if (ret != 0) {
			return ret;
		}

		ret = ksz9477_write8(dev, KSZ9477_PORT_REG(port, KSZ9477_PORT_MSTP_STATE), state);
		if (ret != 0) {
			return ret;
		}
	}

	/*
	 * The address of the host is learned on the CPU port for the bridged ports, so that
	 * a frame for the host is not flooded to all of them
	 */
	ret = ksz9477_write32(dev, KSZ9477_PORT_REG(data->cpu_port, KSZ9477_PORT_CTRL1),
			      data->enabled_ports);
	if (ret != 0) {
		return ret;
	}

	return ksz9477_write8(dev, KSZ9477_PORT_REG(data->cpu_port, KSZ9477_PORT_MSTP_STATE),
			      KSZ9477_PORT_TX_ENABLE | KSZ9477_PORT_RX_ENABLE |
			      (bridged ? 0U : KSZ9477_PORT_LEARNING_DIS));
}

/* Runs once all the ports are initialized */
/* Write the entry registers to the reserved multicast table */
static int ksz9477_reserved_table_write(const struct device *dev, uint8_t index)
{
	uint8_t ctrl[sizeof(uint32_t)];
	int ret;

	ret = ksz9477_write32(dev, KSZ9477_REG_STATIC_TABLE_CTRL,
			      FIELD_PREP(KSZ9477_RESERVED_TABLE_INDEX_MASK, index) |
				      KSZ9477_RESERVED_TABLE_SELECT | KSZ9477_STATIC_TABLE_START);
	if (ret != 0) {
		return ret;
	}

	for (int i = 0; i < KSZ9477_STATIC_TABLE_POLLS; i++) {
		ret = ksz9477_read(dev, KSZ9477_REG_STATIC_TABLE_CTRL, ctrl, sizeof(ctrl));
		if (ret != 0) {
			return ret;
		}

		if ((sys_get_be32(ctrl) & KSZ9477_STATIC_TABLE_START) == 0U) {
			return 0;
		}

		k_sleep(K_USEC(100));
	}

	return -ETIMEDOUT;
}

/*
 * Set where the frames to the reserved group addresses 01:80:C2:00:00:00 to
 * 01:80:C2:00:00:2F go. Without the table they are forwarded as any other multicast
 * frame, also between the bridged ports, and the ports of the table are by default for
 * a host on the last port of the switch.
 *
 * The frames for the protocols of a port, such as LLDP, IEEE 802.1X and the peer delay
 * of gPTP, go to the host only, which is told the port they were received on. The
 * frames of a flow control are dropped.
 *
 * The BPDUs are forwarded although a bridge is not to forward them, as the switch does
 * not take part in a spanning tree. The bridges around it then still find a loop that
 * goes through the switch.
 *
 * The frames to the addresses from 01:80:C2:00:00:10 on, such as those of MMRP and MVRP,
 * are forwarded as a bridge forwards them, and passed to the host.
 *
 * A port forwards them to the ports it forwards to only, so that a port outside of a
 * bridge passes them to the host.
 */
static int ksz9477_reserved_mcast_setup(const struct device *dev)
{
	const struct ksz9477_config *config = dev->config;
	const struct ksz9477_data *data = dev->data;
	const uint32_t host = BIT(data->cpu_port);
	const uint32_t all = BIT_MASK(config->info->num_ports);
	/* An address of each group of the table, which is indexed by the last byte */
	const struct {
		uint8_t index;
		uint32_t ports;
	} groups[] = {
		{0x00, all},
		{0x01, 0U},
		{0x03, host},
		{0x10, all},
		{0x20, all},
		{0x21, all},
		{0x02, host},
		{0x11, all},
	};
	int ret;

	ARRAY_FOR_EACH_PTR(groups, group) {
		ret = ksz9477_write32(dev, KSZ9477_REG_STATIC_ENTRY2, group->ports);
		if (ret != 0) {
			return ret;
		}

		ret = ksz9477_reserved_table_write(dev, group->index);
		if (ret != 0) {
			return ret;
		}
	}

	return ksz9477_update8(dev, KSZ9477_REG_LUE_CTRL0, KSZ9477_RESERVED_MCAST_ENABLE,
			       KSZ9477_RESERVED_MCAST_ENABLE);
}

static int ksz9477_switch_setup(const struct dsa_switch_context *dsa_switch_ctx)
{
	struct ksz9477_data *data = dsa_switch_ctx->prv_data;
	const struct device *dev = data->dev;
	int ret;

	if (!device_is_ready(dev)) {
		return -ENODEV;
	}

	if (!data->has_cpu_port) {
		LOG_ERR("No CPU port");
		return -EINVAL;
	}

	ret = ksz9477_forwarding_setup(dev);
	if (ret != 0) {
		return ret;
	}

	ret = ksz9477_reserved_mcast_setup(dev);
	if (ret != 0) {
		return ret;
	}

	ret = ksz9477_update8(dev, KSZ9477_PORT_REG(data->cpu_port, KSZ9477_PORT_OPERATION_CTRL0),
			      KSZ9477_TAIL_TAG_ENABLE, KSZ9477_TAIL_TAG_ENABLE);
	if (ret != 0) {
		return ret;
	}

	ret = ksz9477_update8(dev, KSZ9477_REG_SWITCH_OPERATION, KSZ9477_START_SWITCH,
			      KSZ9477_START_SWITCH);
	if (ret == 0) {
		data->is_set_up = true;
	}

	return ret;
}

/* Forget the addresses the switch has learned */
static int ksz9477_flush_learned(const struct device *dev)
{
	int ret;

	ret = ksz9477_update8(dev, KSZ9477_REG_LUE_CTRL2, KSZ9477_FLUSH_OPTION_MASK,
			      FIELD_PREP(KSZ9477_FLUSH_OPTION_MASK, KSZ9477_FLUSH_OPTION_DYNAMIC));
	if (ret != 0) {
		return ret;
	}

	/* Clears by itself */
	return ksz9477_update8(dev, KSZ9477_REG_LUE_CTRL1, KSZ9477_FLUSH_ADDRESS_TABLE,
			       KSZ9477_FLUSH_ADDRESS_TABLE);
}

/* The interface of a port is brought up or down */
static int ksz9477_port_set_enabled(const struct device *dev, bool enabled)
{
	const struct dsa_port_config *port_config = dev->config;
	const struct dsa_switch_context *dsa_switch_ctx = dev->data;
	struct ksz9477_data *data = dsa_switch_ctx->prv_data;
	int ret = 0;

	if (port_config->ethernet_connection != NULL) {
		/* The CPU port follows the user ports */
		return 0;
	}

	(void)k_mutex_lock(&data->lock, K_FOREVER);

	WRITE_BIT(data->enabled_ports, port_config->port_idx, enabled);

	/* The setup of the switch applies the ports enabled before it */
	if (data->is_set_up) {
		ret = ksz9477_forwarding_setup(data->dev);
		if (ret == 0 && !enabled) {
			ret = ksz9477_flush_learned(data->dev);
		}
	}

	(void)k_mutex_unlock(&data->lock);

	return ret;
}

static int ksz9477_port_enable(const struct device *dev)
{
	return ksz9477_port_set_enabled(dev, true);
}

static int ksz9477_port_disable(const struct device *dev)
{
	return ksz9477_port_set_enabled(dev, false);
}

/*
 * A port joins or leaves an Ethernet bridge. The addresses learned so far are forgotten,
 * as one of them on a port that is no longer reachable would have its frames dropped
 * until it ages out.
 */
static int ksz9477_set_config(const struct device *dev, enum ethernet_config_type type,
			      const struct ethernet_config *config)
{
	const struct dsa_port_config *port_config = dev->config;
	const struct dsa_switch_context *dsa_switch_ctx = dev->data;
	struct ksz9477_data *data = dsa_switch_ctx->prv_data;
	int ret;

	if (type != ETHERNET_CONFIG_TYPE_BRIDGE_PORT) {
		return -ENOTSUP;
	}

	if (!data->is_set_up) {
		return -ENODEV;
	}

	(void)k_mutex_lock(&data->lock, K_FOREVER);

	data->bridge[port_config->port_idx] = config->bridge;

	ret = ksz9477_forwarding_setup(data->dev);
	if (ret == 0) {
		ret = ksz9477_flush_learned(data->dev);
	}

	if (ret != 0 && config->bridge != NULL) {
		/* The bridge forwards in software for a port the switch did not take */
		data->bridge[port_config->port_idx] = NULL;
		(void)ksz9477_forwarding_setup(data->dev);
	}

	(void)k_mutex_unlock(&data->lock);

	return ret;
}

static enum ethernet_hw_caps ksz9477_get_capabilities(const struct device *dev)
{
	ARG_UNUSED(dev);

	return ETHERNET_LINK_10BASE | ETHERNET_LINK_100BASE | ETHERNET_HW_BRIDGE_OFFLOAD;
}

static const struct dsa_api ksz9477_api = {
	.port_init = ksz9477_port_init,
	.switch_setup = ksz9477_switch_setup,
	.get_capabilities = ksz9477_get_capabilities,
	.set_config = ksz9477_set_config,
	.port_enable = ksz9477_port_enable,
	.port_disable = ksz9477_port_disable,
};

static const struct ksz9477_chip_info ksz8567_info = {
	.chip_id = KSZ9477_CHIP_ID_KSZ8567,
	.num_ports = 7,
	.phy_ports = BIT_MASK(5),
};

#define KSZ9477_PORT_INST_INIT(port, n)                                                            \
	BUILD_ASSERT(DT_REG_ADDR(port) < CONFIG_DSA_PORT_MAX_COUNT,                                \
		     "CONFIG_DSA_PORT_MAX_COUNT is too low for the port numbers of the switch");   \
	static const struct dsa_port_config ksz9477_##n##_##port##_config = {                      \
		.mcfg = NET_ETH_MAC_DT_CONFIG_INIT(port),                                          \
		.port_idx = DT_REG_ADDR(port),                                                     \
		.phy_dev = DEVICE_DT_GET_OR_NULL(DT_PHANDLE(port, phy_handle)),                    \
		.phy_conn_type = DSA_PORT_PHY_CONN_TYPE(port),                                     \
		.tag = COND_CODE_1(DT_NODE_HAS_PROP(port, ethernet),                               \
				   (DSA_TAG_GET(ksz9477)), (NULL)),                                \
		.ethernet_connection = DEVICE_DT_GET_OR_NULL(DT_PHANDLE(port, ethernet)),          \
	};                                                                                         \
	DSA_PORT_INST_INIT(port, n, &ksz9477_##n##_##port##_config)

#define KSZ9477_DEVICE(n)                                                                          \
	static const struct ksz9477_config ksz9477_config_##n = {                                  \
		.spi = SPI_DT_SPEC_INST_GET(n, SPI_WORD_SET(8) | SPI_TRANSFER_MSB),                \
		.reset = GPIO_DT_SPEC_INST_GET_OR(n, reset_gpios, {0}),                            \
		.info = &ksz8567_info,                                                             \
		.synclko_disable = DT_INST_PROP(n, microchip_synclko_disable),                     \
		.avddh_3v3 = DT_INST_PROP(n, microchip_avddh_microvolt) == 3300000,                \
	};                                                                                         \
	static struct ksz9477_data ksz9477_data_##n = {                                            \
		.dev = DEVICE_DT_INST_GET(n),                                                      \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(n, ksz9477_init, NULL, &ksz9477_data_##n, &ksz9477_config_##n,       \
			      POST_KERNEL, CONFIG_ETH_INIT_PRIORITY, NULL);                        \
	DSA_SWITCH_INST_INIT(n, &ksz9477_api, &ksz9477_data_##n, KSZ9477_PORT_INST_INIT)

DT_INST_FOREACH_STATUS_OKAY(KSZ9477_DEVICE)
