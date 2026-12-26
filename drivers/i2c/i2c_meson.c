/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT amlogic_meson_axg_i2c

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include "i2c-priv.h"

LOG_MODULE_REGISTER(i2c_meson, CONFIG_I2C_LOG_LEVEL);

#define I2C_CTRL  0x00U
#define I2C_ADDR  0x04U
#define I2C_LIST0 0x08U
#define I2C_LIST1 0x0cU
#define I2C_TX0   0x10U
#define I2C_TX1   0x14U
#define I2C_RX0   0x18U
#define I2C_RX1   0x1cU

#define CTRL_RUN        ((uint32_t)BIT(0))
#define CTRL_BUSY       ((uint32_t)BIT(2))
#define CTRL_NACK       ((uint32_t)BIT(3))
#define CTRL_RX_COUNT   ((uint32_t)GENMASK(11, 8))
#define CTRL_HIGH       ((uint32_t)GENMASK(21, 12))
#define CTRL_HIGH_EXT   ((uint32_t)GENMASK(29, 28))
#define ADDR_LOW        ((uint32_t)GENMASK(27, 16))
#define ADDR_LOW_ENABLE ((uint32_t)BIT(28))

#define CMD_START      UINT64_C(1)
#define CMD_ADDR_WRITE UINT64_C(2)
#define CMD_ADDR_READ  UINT64_C(3)
#define CMD_BYTE       UINT64_C(4)
#define CMD_BYTE_NACK  UINT64_C(5)
#define CMD_STOP       UINT64_C(6)

#define MESON_DATA_BYTES    8U
#define MESON_FILTER_CYCLES 15U
#define MESON_ABORT_US      1000U

struct meson_i2c_config {
	DEVICE_MMIO_ROM;
	const struct device *clk_dev;
	clock_control_subsys_t clock_id;
	const struct pinctrl_dev_config *pins;
	uint32_t bitrate;
	unsigned int irq;
	void (*irq_config)(void);
	k_timeout_t timeout;
};

struct meson_i2c_data {
	DEVICE_MMIO_RAM;
	struct k_sem bus;
	struct k_sem done;
	uint32_t config;
	uint32_t ctrl;
	uint32_t addr;
	bool held;
};

static int meson_i2c_configure(const struct device *dev, uint32_t config)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct meson_i2c_config *cfg = dev->config;
	struct meson_i2c_data *data = dev->data;
	uint32_t rate;
	uint32_t high;
	uint32_t low;
	int ret;

	if ((config & ~I2C_SPEED_MASK) != I2C_MODE_CONTROLLER) {
		return -ENOTSUP;
	}
	if (I2C_SPEED_GET(config) == I2C_SPEED_DT) {
		config = I2C_MODE_CONTROLLER | i2c_map_dt_bitrate(cfg->bitrate);
	}
	if ((I2C_SPEED_GET(config) != I2C_SPEED_STANDARD) &&
	    (I2C_SPEED_GET(config) != I2C_SPEED_FAST)) {
		return -ENOTSUP;
	}

	ret = clock_control_get_rate(cfg->clk_dev, cfg->clock_id, &rate);
	if (ret != 0) {
		return ret;
	}

	/* Low period counts pairs of bus clock cycles. Fast mode uses a 60% low phase. */
	if (I2C_SPEED_GET(config) == I2C_SPEED_STANDARD) {
		high = (uint32_t)DIV_ROUND_UP((uint64_t)rate,
					      2ULL * (uint64_t)I2C_BITRATE_STANDARD);
		low = (uint32_t)DIV_ROUND_UP((uint64_t)rate, 4ULL * (uint64_t)I2C_BITRATE_STANDARD);
	} else {
		high = (uint32_t)DIV_ROUND_UP((uint64_t)rate * 2ULL,
					      5ULL * (uint64_t)I2C_BITRATE_FAST);
		low = (uint32_t)DIV_ROUND_UP((uint64_t)rate * 3ULL,
					     10ULL * (uint64_t)I2C_BITRATE_FAST);
	}
	if ((high <= MESON_FILTER_CYCLES) || (high > 4095U + MESON_FILTER_CYCLES) ||
	    (low > 4095U)) {
		return -ERANGE;
	}
	high -= MESON_FILTER_CYCLES;

	ret = k_sem_take(&data->bus, K_FOREVER);
	if (ret != 0) {
		return ret;
	}
	data->config = config;
	data->ctrl = FIELD_PREP(CTRL_HIGH, high & 0x3ffU) | FIELD_PREP(CTRL_HIGH_EXT, high >> 10U);
	data->addr = ADDR_LOW_ENABLE | FIELD_PREP(ADDR_LOW, low);
	k_sem_give(&data->bus);
	return 0;
}

static int meson_i2c_get_config(const struct device *dev, uint32_t *config)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct meson_i2c_data *data = dev->data;
	int ret;

	if (config == NULL) {
		return -EINVAL;
	}
	ret = k_sem_take(&data->bus, K_FOREVER);
	if (ret != 0) {
		return ret;
	}
	*config = data->config;
	k_sem_give(&data->bus);
	return 0;
}

static void meson_i2c_isr(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct meson_i2c_data *data = dev->data;

	/* Completion is edge-triggered. The transfer thread checks BUSY before clearing RUN. */
	k_sem_give(&data->done);
}

static void meson_i2c_clear_pending(const struct device *dev)
{
	const struct meson_i2c_config *cfg = dev->config;

	(void)sys_read32(DEVICE_MMIO_GET(dev) + I2C_CTRL);
	barrier_dsync_fence_full();
	k_irq_clear_pending(cfg->irq);
}

static bool meson_i2c_idle(mm_reg_t base)
{
	return WAIT_FOR((sys_read32(base + I2C_CTRL) & CTRL_BUSY) == 0U, MESON_ABORT_US,
			k_busy_wait(1U));
}

static void meson_i2c_abort(const struct device *dev, bool need_stop)
{
	const struct meson_i2c_config *cfg = dev->config;
	struct meson_i2c_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	bool idle;

	irq_disable(cfg->irq);
	/*
	 * Clearing RUN while active generates STOP. A completed list with a STOP
	 * token has already released the bus. A completed list without one may
	 * still hold SCL, so issue an explicit STOP once idle.
	 */
	sys_write32(data->ctrl, base + I2C_CTRL);
	idle = meson_i2c_idle(base);
	if (idle && need_stop && ((sys_read32(base + I2C_CTRL) & CTRL_NACK) == 0U)) {
		sys_write32((uint32_t)CMD_STOP, base + I2C_LIST0);
		sys_write32(0U, base + I2C_LIST1);
		sys_write32(data->ctrl | CTRL_RUN, base + I2C_CTRL);
		(void)sys_read32(base + I2C_CTRL);
		barrier_dsync_fence_full();
		k_busy_wait(1U);
		idle = meson_i2c_idle(base);
	}
	if (!idle) {
		LOG_ERR("Controller still busy after abort");
	}
	sys_write32(data->ctrl, base + I2C_CTRL);
	meson_i2c_clear_pending(dev);
	data->held = false;
	irq_enable(cfg->irq);
}

static int meson_i2c_run(const struct device *dev, uint64_t tokens, uint32_t rx_count, bool stop,
			 k_timepoint_t deadline)
{
	struct meson_i2c_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	uint32_t status;
	int ret;

	sys_write32((uint32_t)tokens, base + I2C_LIST0);
	sys_write32((uint32_t)(tokens >> 32U), base + I2C_LIST1);
	k_sem_reset(&data->done);
	if (sys_timepoint_expired(deadline)) {
		if (data->held) {
			meson_i2c_abort(dev, true);
		}
		return -ETIMEDOUT;
	}
	sys_write32(data->ctrl | CTRL_RUN, base + I2C_CTRL);
	(void)sys_read32(base + I2C_CTRL);
	barrier_dsync_fence_full();
	/* BUSY and NACK update one bus clock cycle after RUN is set. */
	k_busy_wait(1U);
	/* A stale IRQ may wake the semaphore before the current list completes. */
	do {
		ret = k_sem_take(&data->done, sys_timepoint_timeout(deadline));
		if (ret != 0) {
			meson_i2c_abort(dev, !stop);
			return -ETIMEDOUT;
		}
		status = sys_read32(base + I2C_CTRL);
	} while ((status & CTRL_BUSY) != 0U);

	sys_write32(data->ctrl, base + I2C_CTRL);
	if ((status & CTRL_NACK) != 0U) {
		/* Hardware already sent STOP on NACK. */
		data->held = false;
		return -EIO;
	}
	/* READ_DATA_COUNT reports the bytes received by the completed list. */
	if ((rx_count != 0U) && (FIELD_GET(CTRL_RX_COUNT, status) != rx_count)) {
		meson_i2c_abort(dev, !stop);
		return -EIO;
	}
	data->held = !stop;
	return 0;
}

static bool meson_i2c_new_address(const struct i2c_msg *prev, const struct i2c_msg *msg)
{
	return i2c_is_stop_op(prev) || i2c_is_restart_op(msg) ||
	       (i2c_is_read_op(prev) != i2c_is_read_op(msg));
}

static int meson_i2c_message(const struct device *dev, const struct i2c_msg *msg, bool start,
			     bool last, bool stop, k_timepoint_t deadline)
{
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	bool read = i2c_is_read_op(msg);
	uint32_t pos = 0U;

	do {
		uint32_t count = MIN(msg->len - pos, MESON_DATA_BYTES);
		bool end = last && (pos + count == msg->len);
		uint8_t bytes[MESON_DATA_BYTES] = {0};
		uint64_t tokens = 0U;
		uint32_t shift = 0U;
		int ret;

		/* Up to 11 tokens (START, ADDR, 8 DATA, STOP) fit in the 16-entry list. */
		if (start) {
			tokens = CMD_START | ((read ? CMD_ADDR_READ : CMD_ADDR_WRITE) << 4U);
			shift = 8U;
			start = false;
		}
		for (uint32_t i = 0U; i < count; i++) {
			bool nack = read && end && (i + 1U == count);

			tokens |= (nack ? CMD_BYTE_NACK : CMD_BYTE) << shift;
			shift += 4U;
		}
		if (end && stop) {
			tokens |= CMD_STOP << shift;
		}

		if (!read && (count > 0U)) {
			memcpy(bytes, msg->buf + pos, count);
			sys_write32(sys_get_le32(bytes), base + I2C_TX0);
			sys_write32(sys_get_le32(bytes + 4U), base + I2C_TX1);
		}
		ret = meson_i2c_run(dev, tokens, read ? count : 0U, end && stop, deadline);
		if (ret != 0) {
			return ret;
		}
		if (read && (count > 0U)) {
			sys_put_le32(sys_read32(base + I2C_RX0), bytes);
			sys_put_le32(sys_read32(base + I2C_RX1), bytes + 4U);
			memcpy(msg->buf + pos, bytes, count);
		}
		pos += count;
	} while (pos < msg->len);
	return 0;
}

static int meson_i2c_transfer(const struct device *dev, struct i2c_msg *msgs, uint8_t num_msgs,
			      uint16_t addr)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct meson_i2c_config *cfg = dev->config;
	struct meson_i2c_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	k_timepoint_t deadline;
	int ret = 0;

	if (num_msgs == 0U) {
		return 0;
	}
	if ((msgs == NULL) || (addr > 0x7fU)) {
		return -EINVAL;
	}
	if (!i2c_is_stop_op(&msgs[num_msgs - 1U])) {
		return -ENOTSUP;
	}
	for (uint32_t i = 0U; i < num_msgs; i++) {
		if ((msgs[i].flags & I2C_MSG_ADDR_10_BITS) != 0U) {
			return -ENOTSUP;
		}
		if ((msgs[i].len != 0U) && (msgs[i].buf == NULL)) {
			return -EINVAL;
		}
	}

	ret = k_sem_take(&data->bus, K_FOREVER);
	if (ret != 0) {
		return ret;
	}
	if ((sys_read32(base + I2C_CTRL) & CTRL_BUSY) != 0U) {
		k_sem_give(&data->bus);
		return -EBUSY;
	}
	deadline = sys_timepoint_calc(cfg->timeout);
	data->held = false;
	sys_write32(data->ctrl, base + I2C_CTRL);
	sys_write32(data->addr | ((uint32_t)addr << 1U), base + I2C_ADDR);
	for (uint32_t first = 0U; first < num_msgs;) {
		uint32_t last = first;
		uint32_t payload = first;

		/* A continuous read must NACK only the last nonempty fragment. */
		while ((last + 1U < num_msgs) &&
		       !meson_i2c_new_address(&msgs[last], &msgs[last + 1U])) {
			last++;
			if (msgs[last].len != 0U) {
				payload = last;
			}
		}
		for (uint32_t i = first; i <= payload; i++) {
			if ((i != first) && (msgs[i].len == 0U)) {
				continue;
			}
			ret = meson_i2c_message(dev, &msgs[i], i == first, i == payload,
						i2c_is_stop_op(&msgs[last]), deadline);
			if (ret != 0) {
				goto out;
			}
		}
		first = last + 1U;
	}
out:
	k_sem_give(&data->bus);
	return ret;
}

static int meson_i2c_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct meson_i2c_config *cfg = dev->config;
	struct meson_i2c_data *data = dev->data;
	int ret;

	if (!device_is_ready(cfg->clk_dev)) {
		LOG_ERR_DEVICE_NOT_READY(cfg->clk_dev);
		return -ENODEV;
	}
	ret = pinctrl_apply_state(cfg->pins, PINCTRL_STATE_DEFAULT);
	if (ret != 0) {
		return ret;
	}
	/* Multiple controllers may share a clock gate. */
	ret = clock_control_on(cfg->clk_dev, cfg->clock_id);
	if ((ret != 0) && (ret != -EALREADY)) {
		return ret;
	}
	ret = meson_i2c_configure(dev, I2C_MODE_CONTROLLER | I2C_SPEED_SET(I2C_SPEED_DT));
	if (ret != 0) {
		return ret;
	}
	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);
	irq_disable(cfg->irq);
	sys_write32(data->ctrl, DEVICE_MMIO_GET(dev) + I2C_CTRL);
	if (!meson_i2c_idle(DEVICE_MMIO_GET(dev))) {
		return -EBUSY;
	}
	sys_write32(data->addr, DEVICE_MMIO_GET(dev) + I2C_ADDR);
	cfg->irq_config();
	meson_i2c_clear_pending(dev);
	irq_enable(cfg->irq);
	return 0;
}

static DEVICE_API(i2c, meson_i2c_api) = {
	.configure = meson_i2c_configure,
	.get_config = meson_i2c_get_config,
	.transfer = meson_i2c_transfer,
#ifdef CONFIG_I2C_RTIO
	.iodev_submit = i2c_iodev_submit_fallback,
#endif
};

#define MESON_I2C_DEFAULT_FIRST(n)                                                                 \
	COND_CODE_1(DT_INST_PINCTRL_HAS_NAME(n, default),                                         \
		    (IS_EQ(DT_INST_PINCTRL_NAME_TO_IDX(n, default), 0)), (0))

#define MESON_I2C_FLAGS(n) COND_CODE_1(DT_INST_IRQ_HAS_CELL(n, flags), (DT_INST_IRQ(n, flags)), (0))

#define MESON_I2C_DEFINE(n)                                                                        \
	BUILD_ASSERT(DT_INST_REG_SIZE(n) >= 0x20, "Incomplete I2C register window");               \
	BUILD_ASSERT(I2C_DT_INST_TRANSFER_TIMEOUT_MS(n) >= 0, "Invalid I2C timeout");              \
	BUILD_ASSERT(MESON_I2C_DEFAULT_FIRST(n),                                                   \
		     DT_NODE_PATH(DT_DRV_INST(n)) " requires default as the first pinctrl state"); \
	PINCTRL_DT_INST_DEFINE(n);                                                                 \
	static void meson_i2c_irq_config_##n(void)                                                 \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), meson_i2c_isr,              \
			    DEVICE_DT_INST_GET(n), MESON_I2C_FLAGS(n));                            \
	}                                                                                          \
	static struct meson_i2c_data meson_i2c_data_##n = {                                        \
		.bus = Z_SEM_INITIALIZER(meson_i2c_data_##n.bus, 1, 1),                            \
		.done = Z_SEM_INITIALIZER(meson_i2c_data_##n.done, 0, 1),                          \
	};                                                                                         \
	static const struct meson_i2c_config meson_i2c_config_##n = {                              \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),                                              \
		.clk_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),                                  \
		.clock_id = UINT_TO_POINTER(DT_INST_CLOCKS_CELL(n, id)),                           \
		.pins = PINCTRL_DT_INST_DEV_CONFIG_GET(n),                                         \
		.bitrate = (uint32_t)DT_INST_PROP(n, clock_frequency),                             \
		.irq = (unsigned int)DT_INST_IRQN(n),                                              \
		.irq_config = meson_i2c_irq_config_##n,                                            \
		.timeout = I2C_DT_INST_TRANSFER_TIMEOUT(n),                                        \
	};                                                                                         \
	I2C_DEVICE_DT_INST_DEFINE(n, meson_i2c_init, NULL, &meson_i2c_data_##n,                    \
				  &meson_i2c_config_##n, POST_KERNEL, CONFIG_I2C_INIT_PRIORITY,    \
				  &meson_i2c_api);

DT_INST_FOREACH_STATUS_OKAY(MESON_I2C_DEFINE)
