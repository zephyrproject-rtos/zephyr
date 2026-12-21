/*
 * Copyright (c) 2026 Baochip contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT baochip_bao1x_i2c

#include <errno.h>
#include <stdbool.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/linker/devicetree_regions.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/minmax.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(i2c_bao1x, CONFIG_I2C_LOG_LEVEL);

#include "i2c-priv.h"

/*
 * Receive, transmit and command channels of the uDMA: buffer address, size in bytes and
 * configuration. The size reads as the number of bytes that are left.
 */
#define I2C_REG_RX_SADDR  0x00
#define I2C_REG_RX_SIZE   0x04
#define I2C_REG_RX_CFG    0x08
#define I2C_REG_TX_SADDR  0x10
#define I2C_REG_TX_SIZE   0x14
#define I2C_REG_TX_CFG    0x18
#define I2C_REG_CMD_SADDR 0x20
#define I2C_REG_CMD_SIZE  0x24
#define I2C_REG_CMD_CFG   0x28

/* The items of the command channel are words of 32 bits */
#define I2C_CFG_DATASIZE_32 (0x2U << 1)
/* A channel runs from the write of this bit until it has moved all bytes */
#define I2C_CFG_EN          BIT(4)

/* Set by a byte that the target did not acknowledge, and cleared by the read */
#define I2C_REG_ACK      0x38
#define I2C_REG_ACK_NACK BIT(0)

/*
 * Commands of the controller, which the command channel feeds it as words of 32 bits.
 * The controller goes on with the commands that follow a byte that the target did not
 * acknowledge.
 */
#define I2C_CMD_START   (0x0U << 28)
#define I2C_CMD_STOP    (0x2U << 28)
/* Read a byte to the receive channel and acknowledge it, or not */
#define I2C_CMD_RD_ACK  (0x4U << 28)
#define I2C_CMD_RD_NACK (0x6U << 28)
/* Write the byte in the low bits of the command */
#define I2C_CMD_WRB     (0x7U << 28)
/* Write a byte of the transmit channel */
#define I2C_CMD_WR      (0x8U << 28)
/* Raise the event of the end of the transfer */
#define I2C_CMD_EOT     (0x9U << 28)
/*
 * Run the next command as many times as the low 16 bits say. The controller skips the
 * next command instead when the low 8 bits are zero.
 */
#define I2C_CMD_RPT     (0xcU << 28)
/* Set the divider of the clock: a bit takes four periods of the divider plus one */
#define I2C_CMD_CFG     (0xeU << 28)

#define I2C_CMD_CFG_DIV_MAX 0xffffU

/* The longest list of commands: RD_ACK, RPT, RD_ACK, RD_NACK, STOP and EOT */
#define I2C_CMD_COUNT 6U

/* The uDMA stores the last byte shortly after the end of the transfer */
#define I2C_RX_SETTLE_US 100U

/* The buffers of a controller, which the uDMA only reaches in the IFRAM */
struct i2c_bao1x_buf {
	uint32_t cmd[I2C_CMD_COUNT];
	uint8_t tx[CONFIG_I2C_BAOCHIP_BAO1X_BUF_SIZE];
	uint8_t rx[CONFIG_I2C_BAOCHIP_BAO1X_BUF_SIZE];
};

struct i2c_bao1x_config {
	DEVICE_MMIO_ROM;
	const struct device *clock_dev;
	clock_control_subsys_t clock_subsys;
	const struct pinctrl_dev_config *pcfg;
	/* The buffers as the uDMA reaches them */
	struct i2c_bao1x_buf *buf;
	void (*irq_config)(void);
	uint32_t bitrate;
};

struct i2c_bao1x_data {
	DEVICE_MMIO_RAM;
	/* The buffers as the CPU reaches them */
	mm_reg_t buf;
	struct k_sem lock;
	struct k_sem eot;
	uint32_t clock_rate;
	uint32_t dev_config;
	uint32_t bitrate;
	/* The CFG command of the current configuration */
	uint32_t cfg_cmd;
	/* A target did not acknowledge a byte */
	volatile bool nack;
	/* A start went out, and no stop since */
	bool bus_active;
};

static void i2c_bao1x_eot_isr(const struct device *dev)
{
	struct i2c_bao1x_data *data = dev->data;

	k_sem_give(&data->eot);
}

static void i2c_bao1x_nack_isr(const struct device *dev)
{
	struct i2c_bao1x_data *data = dev->data;

	data->nack = true;
}

/*
 * Run the commands in the buffer, which end with EOT, with their bytes to write in the
 * buffer and their bytes to read to the buffer.
 */
static int i2c_bao1x_run(const struct device *dev, uint32_t count, size_t tx_len, size_t rx_len)
{
	const struct i2c_bao1x_config *cfg = dev->config;
	struct i2c_bao1x_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	/* The time that the bytes and the address take, and the time to spare */
	uint32_t timeout_ms = CONFIG_I2C_BAOCHIP_BAO1X_TIMEOUT_MS +
			      (((tx_len + rx_len + 1U) * 9U * MSEC_PER_SEC) / data->bitrate);
	bool nack;

	/* Forget what a transfer that did not end may have left */
	k_sem_reset(&data->eot);
	data->nack = false;
	(void)sys_read32(base + I2C_REG_ACK);

	barrier_dmem_fence_full();

	if (rx_len > 0U) {
		sys_write32((uint32_t)(uintptr_t)cfg->buf->rx, base + I2C_REG_RX_SADDR);
		sys_write32(rx_len, base + I2C_REG_RX_SIZE);
		sys_write32(I2C_CFG_EN, base + I2C_REG_RX_CFG);
	}

	if (tx_len > 0U) {
		sys_write32((uint32_t)(uintptr_t)cfg->buf->tx, base + I2C_REG_TX_SADDR);
		sys_write32(tx_len, base + I2C_REG_TX_SIZE);
		sys_write32(I2C_CFG_EN, base + I2C_REG_TX_CFG);
	}

	sys_write32((uint32_t)(uintptr_t)cfg->buf->cmd, base + I2C_REG_CMD_SADDR);
	sys_write32(count * sizeof(uint32_t), base + I2C_REG_CMD_SIZE);
	sys_write32(I2C_CFG_DATASIZE_32 | I2C_CFG_EN, base + I2C_REG_CMD_CFG);

	if (k_sem_take(&data->eot, K_MSEC(timeout_ms)) != 0) {
		LOG_ERR("%s: no end of transfer", dev->name);
		return -ETIMEDOUT;
	}

	if ((rx_len > 0U) &&
	    !WAIT_FOR(sys_read32(base + I2C_REG_RX_SIZE) == 0U, I2C_RX_SETTLE_US, k_busy_wait(1))) {
		LOG_ERR("%s: the receive channel is still running", dev->name);
		return -ETIMEDOUT;
	}

	barrier_dmem_fence_full();

	/* The register and the interrupt report the same byte */
	nack = (sys_read32(base + I2C_REG_ACK) & I2C_REG_ACK_NACK) != 0U;
	if (nack || data->nack) {
		return -EIO;
	}

	return 0;
}

/* Fill in commands that run a command a number of times. Returns their number. */
static uint32_t i2c_bao1x_repeat(uint32_t *cmd, uint32_t op, size_t times)
{
	uint32_t count = 0U;

	if (times == 0U) {
		return 0U;
	}

	/* The controller takes a count whose low byte is zero for no count at all */
	if ((times & 0xffU) == 0U) {
		cmd[count++] = op;
		times--;
	}

	if (times > 1U) {
		cmd[count++] = I2C_CMD_RPT | (uint32_t)times;
	}
	cmd[count++] = op;

	return count;
}

/* Send a stop on its own */
static int i2c_bao1x_stop(const struct device *dev)
{
	struct i2c_bao1x_data *data = dev->data;
	struct i2c_bao1x_buf *buf = (struct i2c_bao1x_buf *)data->buf;

	buf->cmd[0] = I2C_CMD_STOP;
	buf->cmd[1] = I2C_CMD_EOT;
	data->bus_active = false;

	return i2c_bao1x_run(dev, 2U, 0U, 0U);
}

/* Send a start, or a repeated start, and the address */
static int i2c_bao1x_start(const struct device *dev, uint16_t addr, bool read)
{
	struct i2c_bao1x_data *data = dev->data;
	struct i2c_bao1x_buf *buf = (struct i2c_bao1x_buf *)data->buf;

	buf->cmd[0] = data->cfg_cmd;
	buf->cmd[1] = I2C_CMD_START;
	buf->cmd[2] = I2C_CMD_WRB | ((uint32_t)addr << 1) | (read ? 1U : 0U);
	buf->cmd[3] = I2C_CMD_EOT;
	data->bus_active = true;

	return i2c_bao1x_run(dev, 4U, 0U, 0U);
}

static int i2c_bao1x_write(const struct device *dev, const struct i2c_msg *msg)
{
	struct i2c_bao1x_data *data = dev->data;
	struct i2c_bao1x_buf *buf = (struct i2c_bao1x_buf *)data->buf;
	bool stop = (msg->flags & I2C_MSG_STOP) != 0U;
	size_t done = 0U;
	int ret = 0;

	if ((msg->len == 0U) && stop) {
		return i2c_bao1x_stop(dev);
	}

	while ((done < msg->len) && (ret == 0)) {
		size_t len = min(msg->len - done, (size_t)CONFIG_I2C_BAOCHIP_BAO1X_BUF_SIZE);
		uint32_t count;

		memcpy(buf->tx, &msg->buf[done], len);
		done += len;

		count = i2c_bao1x_repeat(buf->cmd, I2C_CMD_WR, len);
		if ((done == msg->len) && stop) {
			buf->cmd[count++] = I2C_CMD_STOP;
			data->bus_active = false;
		}
		buf->cmd[count++] = I2C_CMD_EOT;

		ret = i2c_bao1x_run(dev, count, len, 0U);
	}

	return ret;
}

/*
 * Read a message. The last byte is not acknowledged, unless the next message goes on
 * reading.
 */
static int i2c_bao1x_read(const struct device *dev, struct i2c_msg *msg, bool nack_last)
{
	struct i2c_bao1x_data *data = dev->data;
	struct i2c_bao1x_buf *buf = (struct i2c_bao1x_buf *)data->buf;
	bool stop = (msg->flags & I2C_MSG_STOP) != 0U;
	size_t done = 0U;
	int ret = 0;

	if ((msg->len == 0U) && stop) {
		return i2c_bao1x_stop(dev);
	}

	while ((done < msg->len) && (ret == 0)) {
		size_t len = min(msg->len - done, (size_t)CONFIG_I2C_BAOCHIP_BAO1X_BUF_SIZE);
		bool last = (done + len) == msg->len;
		uint32_t count;

		if (last && nack_last) {
			count = i2c_bao1x_repeat(buf->cmd, I2C_CMD_RD_ACK, len - 1U);
			buf->cmd[count++] = I2C_CMD_RD_NACK;
		} else {
			count = i2c_bao1x_repeat(buf->cmd, I2C_CMD_RD_ACK, len);
		}
		if (last && stop) {
			buf->cmd[count++] = I2C_CMD_STOP;
			data->bus_active = false;
		}
		buf->cmd[count++] = I2C_CMD_EOT;

		ret = i2c_bao1x_run(dev, count, 0U, len);
		if (ret == 0) {
			memcpy(&msg->buf[done], buf->rx, len);
			done += len;
		}
	}

	return ret;
}

static bool i2c_bao1x_is_read(const struct i2c_msg *msg)
{
	return (msg->flags & I2C_MSG_RW_MASK) == I2C_MSG_READ;
}

static int i2c_bao1x_transfer(const struct device *dev, struct i2c_msg *msgs, uint8_t num_msgs,
			      uint16_t addr)
{
	struct i2c_bao1x_data *data = dev->data;
	int ret = 0;

	for (uint8_t i = 0U; i < num_msgs; i++) {
		if ((msgs[i].flags & I2C_MSG_ADDR_10_BITS) != 0U) {
			return -ENOTSUP;
		}
	}

	(void)k_sem_take(&data->lock, K_FOREVER);

	for (uint8_t i = 0U; (i < num_msgs) && (ret == 0); i++) {
		struct i2c_msg *msg = &msgs[i];
		bool read = i2c_bao1x_is_read(msg);
		/* A message goes on from the one before it, if that had the same direction */
		bool start = (i == 0U) || ((msg->flags & I2C_MSG_RESTART) != 0U) ||
			     (read != i2c_bao1x_is_read(&msgs[i - 1U]));

		if (start) {
			ret = i2c_bao1x_start(dev, addr, read);
		}

		if (ret != 0) {
			/* Nothing follows an address that no target acknowledged */
		} else if (read) {
			bool goes_on = ((i + 1U) < num_msgs) &&
				       ((msg->flags & I2C_MSG_STOP) == 0U) &&
				       ((msgs[i + 1U].flags & I2C_MSG_RESTART) == 0U) &&
				       i2c_bao1x_is_read(&msgs[i + 1U]);

			ret = i2c_bao1x_read(dev, msg, !goes_on);
		} else {
			ret = i2c_bao1x_write(dev, msg);
		}
	}

	/* Free the bus after a byte that the target did not acknowledge */
	if ((ret == -EIO) && data->bus_active) {
		(void)i2c_bao1x_stop(dev);
	}

	if (ret == -ETIMEDOUT) {
		data->bus_active = false;
	}

	k_sem_give(&data->lock);

	return ret;
}

static int i2c_bao1x_configure(const struct device *dev, uint32_t dev_config)
{
	struct i2c_bao1x_data *data = dev->data;
	uint32_t bitrate;
	uint32_t divider;

	if ((dev_config & I2C_MODE_CONTROLLER) == 0U) {
		return -ENOTSUP;
	}

	if ((dev_config & I2C_ADDR_10_BITS) != 0U) {
		return -ENOTSUP;
	}

	switch (I2C_SPEED_GET(dev_config)) {
	case I2C_SPEED_STANDARD:
		bitrate = I2C_BITRATE_STANDARD;
		break;
	case I2C_SPEED_FAST:
		bitrate = I2C_BITRATE_FAST;
		break;
	default:
		return -ENOTSUP;
	}

	divider = DIV_ROUND_UP(data->clock_rate, 4U * bitrate);
	if ((divider == 0U) || ((divider - 1U) > I2C_CMD_CFG_DIV_MAX)) {
		return -EINVAL;
	}

	(void)k_sem_take(&data->lock, K_FOREVER);
	data->cfg_cmd = I2C_CMD_CFG | (divider - 1U);
	data->bitrate = bitrate;
	data->dev_config = dev_config;
	k_sem_give(&data->lock);

	return 0;
}

static int i2c_bao1x_get_config(const struct device *dev, uint32_t *dev_config)
{
	struct i2c_bao1x_data *data = dev->data;

	*dev_config = data->dev_config;

	return 0;
}

static DEVICE_API(i2c, i2c_bao1x_api) = {
	.configure = i2c_bao1x_configure,
	.get_config = i2c_bao1x_get_config,
	.transfer = i2c_bao1x_transfer,
#ifdef CONFIG_I2C_RTIO
	.iodev_submit = i2c_iodev_submit_fallback,
#endif
};

static int i2c_bao1x_init(const struct device *dev)
{
	const struct i2c_bao1x_config *cfg = dev->config;
	struct i2c_bao1x_data *data = dev->data;
	int ret;

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);
	device_map(&data->buf, (uintptr_t)cfg->buf, sizeof(struct i2c_bao1x_buf),
		   K_MEM_CACHE_NONE);

	k_sem_init(&data->lock, 1, 1);
	k_sem_init(&data->eot, 0, 1);

	if (!device_is_ready(cfg->clock_dev)) {
		LOG_ERR_DEVICE_NOT_READY(cfg->clock_dev);
		return -ENODEV;
	}

	ret = clock_control_on(cfg->clock_dev, cfg->clock_subsys);
	if (ret == 0) {
		ret = clock_control_get_rate(cfg->clock_dev, cfg->clock_subsys,
					     &data->clock_rate);
	}
	if (ret == 0) {
		ret = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT);
	}
	if (ret == 0) {
		ret = i2c_bao1x_configure(dev, I2C_MODE_CONTROLLER |
						       i2c_map_dt_bitrate(cfg->bitrate));
	}
	if (ret != 0) {
		return ret;
	}

	cfg->irq_config();

	return 0;
}

#define I2C_BAO1X_INIT(n)                                                                          \
	PINCTRL_DT_INST_DEFINE(n);                                                                 \
	static struct i2c_bao1x_buf i2c_bao1x_buf_##n Z_GENERIC_SECTION(                           \
		LINKER_DT_NODE_REGION_NAME(DT_INST_PHANDLE(n, memory_regions)));                   \
	static void i2c_bao1x_irq_config_##n(void)                                                 \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN_BY_NAME(n, eot), 0, i2c_bao1x_eot_isr,                    \
			    DEVICE_DT_INST_GET(n), 0);                                             \
		IRQ_CONNECT(DT_INST_IRQN_BY_NAME(n, nack), 0, i2c_bao1x_nack_isr,                  \
			    DEVICE_DT_INST_GET(n), 0);                                             \
		irq_enable(DT_INST_IRQN_BY_NAME(n, eot));                                          \
		irq_enable(DT_INST_IRQN_BY_NAME(n, nack));                                         \
	}                                                                                          \
	static const struct i2c_bao1x_config i2c_bao1x_config_##n = {                             \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),                                              \
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),                                \
		.clock_subsys = (clock_control_subsys_t)DT_INST_CLOCKS_CELL(n, bit),               \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),                                         \
		.buf = &i2c_bao1x_buf_##n,                                                         \
		.irq_config = i2c_bao1x_irq_config_##n,                                            \
		.bitrate = DT_INST_PROP_OR(n, clock_frequency, I2C_BITRATE_STANDARD),              \
	};                                                                                         \
	static struct i2c_bao1x_data i2c_bao1x_data_##n;                                           \
	I2C_DEVICE_DT_INST_DEFINE(n, i2c_bao1x_init, NULL, &i2c_bao1x_data_##n,                    \
				  &i2c_bao1x_config_##n, POST_KERNEL, CONFIG_I2C_INIT_PRIORITY,    \
				  &i2c_bao1x_api);

DT_INST_FOREACH_STATUS_OKAY(I2C_BAO1X_INIT)
