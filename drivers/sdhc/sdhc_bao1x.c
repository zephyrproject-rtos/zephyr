/*
 * Copyright (c) 2026 Baochip contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT baochip_bao1x_sdhc

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/drivers/sdhc.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/linker/devicetree_regions.h>
#include <zephyr/logging/log.h>
#include <zephyr/sd/sd_spec.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/minmax.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(sdhc_bao1x, CONFIG_SDHC_LOG_LEVEL);

/* Receive and transmit channels of the uDMA: buffer address, size and configuration */
#define SDHC_RX_SADDR 0x00
#define SDHC_RX_SIZE  0x04
#define SDHC_RX_CFG   0x08
#define SDHC_TX_SADDR 0x10
#define SDHC_TX_SIZE  0x14
#define SDHC_TX_CFG   0x18

/* A channel runs from the write of EN until it has moved all bytes, or until CLR */
#define SDHC_CFG_EN  BIT(4)
#define SDHC_CFG_CLR BIT(6)

#define SDHC_CMD_OP          0x20
#define SDHC_CMD_OP_RSP      GENMASK(2, 0)
#define SDHC_CMD_OP_RSP_NONE 0U
/* 48 bits. The controller does not check the CRC of a response. */
#define SDHC_CMD_OP_RSP_48   1U
/*
 * A response of 48 bits without a CRC is type 2, which is not used: the controller stops
 * the SD clock before the last eight bits of the response, and the card then takes the
 * start of the next command for the rest of it.
 */
#define SDHC_CMD_OP_RSP_136  3U
#define SDHC_CMD_OP_RSP_BUSY 4U
#define SDHC_CMD_OP_INDEX    GENMASK(13, 8)
/*
 * Bits 17:16 make the controller send CMD12 by itself, and delay the end of transfer
 * event until the data has moved. They stay zero: the controller would send CMD12 as
 * soon as the last block begins.
 */

#define SDHC_CMD_ARG 0x24

#define SDHC_DATA_SETUP            0x28
#define SDHC_DATA_SETUP_EN         BIT(0)
#define SDHC_DATA_SETUP_READ       BIT(1)
#define SDHC_DATA_SETUP_QUAD       BIT(2)
/* One less than the number of blocks */
#define SDHC_DATA_SETUP_BLOCK_NUM  GENMASK(15, 8)
/* One less than the number of bytes of a block */
#define SDHC_DATA_SETUP_BLOCK_SIZE GENMASK(25, 16)

#define SDHC_START    0x2c
#define SDHC_START_GO BIT(0)

/* Bits 31:0 of the response. The others follow in the next three registers. */
#define SDHC_RSP0 0x30

/* The SD clock is the clock of the peripheral divided by twice the divider */
#define SDHC_CLK_DIV       0x40
#define SDHC_CLK_DIV_VALUE GENMASK(7, 0)
/* Set with a new divider, and read as one until the divider has taken it */
#define SDHC_CLK_DIV_VALID BIT(8)
#define SDHC_CLK_DIV_MAX   255U

#define SDHC_STATUS                   0x44
/* Both are cleared by a write of one */
#define SDHC_STATUS_EOT               BIT(0)
#define SDHC_STATUS_ERR               BIT(1)
#define SDHC_STATUS_CMD_ERR           GENMASK(21, 16)
#define SDHC_STATUS_CMD_ERR_DIRECTION BIT(17)
#define SDHC_STATUS_DATA_ERR          GENMASK(29, 24)

/*
 * SD clock cycles that the controller waits for the start of a block that it reads, and
 * for the card to be ready after a block that it wrote
 */
#define SDHC_DATA_TIMEOUT        0x48
#define SDHC_DATA_TIMEOUT_CYCLES GENMASK(19, 0)
/* The state of the part of the controller that moves the data, which is zero when idle */
#define SDHC_DATA_TIMEOUT_STATE  GENMASK(25, 20)

#define SDHC_BLOCK_SIZE_MAX 1024U
#define SDHC_BLOCK_NUM_MAX  256U

/* A command and its response take less than 250 cycles of an SD clock of 195 kHz or more */
#define SDHC_CMD_TIMEOUT_MS 10

#define SDHC_CLK_DIV_TIMEOUT_US 1000U

/* The data part is polled without sleep for this long, which covers most writes */
#define SDHC_IDLE_SPIN_US 2000U
#define SDHC_IDLE_POLL_US 10U

#define SDHC_EVENT_RX  BIT(0)
#define SDHC_EVENT_TX  BIT(1)
#define SDHC_EVENT_EOT BIT(2)
#define SDHC_EVENT_ERR BIT(3)

struct sdhc_bao1x_config {
	DEVICE_MMIO_ROM;
	const struct device *clock_dev;
	clock_control_subsys_t clock_subsys;
	struct reset_dt_spec reset;
	const struct pinctrl_dev_config *pcfg;
	struct gpio_dt_spec cd_gpio;
	/* The buffer that the uDMA moves the data through, which must be in the IFRAM */
	uint8_t *buf;
	void (*irq_config)(void);
	uint32_t max_bus_freq;
	uint32_t min_bus_freq;
	uint32_t power_delay_ms;
	uint8_t bus_width;
};

struct sdhc_bao1x_data {
	DEVICE_MMIO_RAM;
	/* The buffer as the CPU reaches it */
	mm_reg_t buf;
	struct k_mutex lock;
	struct k_event events;
	/* Clock of the peripheral, in Hz */
	uint32_t rate;
	uint32_t divider;
	bool quad;
	/* The card takes the number of a block, not of a byte, as the address of data */
	bool block_addressed;
};

static uint32_t sdhc_bao1x_clock(const struct device *dev)
{
	struct sdhc_bao1x_data *data = dev->data;

	return data->rate / (2U * data->divider);
}

static int sdhc_bao1x_write_divider(const struct device *dev)
{
	struct sdhc_bao1x_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);

	sys_write32(SDHC_CLK_DIV_VALID | FIELD_PREP(SDHC_CLK_DIV_VALUE, data->divider),
		    base + SDHC_CLK_DIV);

	if (!WAIT_FOR((sys_read32(base + SDHC_CLK_DIV) & SDHC_CLK_DIV_VALID) == 0U,
		      SDHC_CLK_DIV_TIMEOUT_US, k_busy_wait(1U))) {
		LOG_ERR("The clock divider did not take its value");
		return -ETIMEDOUT;
	}

	return 0;
}

/*
 * Bring the controller back to its state after reset. Only this empties its FIFOs and
 * stops a transfer of data that the card does not complete.
 */
static int sdhc_bao1x_recover(const struct device *dev)
{
	const struct sdhc_bao1x_config *cfg = dev->config;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	int ret;

	sys_write32(SDHC_CFG_CLR, base + SDHC_RX_CFG);
	sys_write32(SDHC_CFG_CLR, base + SDHC_TX_CFG);

	ret = reset_line_toggle_dt(&cfg->reset);
	if (ret != 0) {
		return ret;
	}

	return sdhc_bao1x_write_divider(dev);
}

static bool sdhc_bao1x_data_idle(const struct device *dev)
{
	mm_reg_t reg = DEVICE_MMIO_GET(dev) + SDHC_DATA_TIMEOUT;

	/* The state is not synchronized to the clock of the bus: it must be seen twice */
	return ((sys_read32(reg) & SDHC_DATA_TIMEOUT_STATE) == 0U) &&
	       ((sys_read32(reg) & SDHC_DATA_TIMEOUT_STATE) == 0U);
}

static int sdhc_bao1x_wait_data_idle(const struct device *dev, k_timeout_t timeout)
{
	k_timepoint_t end = sys_timepoint_calc(timeout);

	if (WAIT_FOR(sdhc_bao1x_data_idle(dev), SDHC_IDLE_SPIN_US,
		     k_busy_wait(SDHC_IDLE_POLL_US))) {
		return 0;
	}

	while (!sdhc_bao1x_data_idle(dev)) {
		if (sys_timepoint_expired(end)) {
			return -ETIMEDOUT;
		}
		k_sleep(K_TICKS(1));
	}

	return 0;
}

static k_timeout_t sdhc_bao1x_timeout(int timeout_ms)
{
	return (timeout_ms == SDHC_TIMEOUT_FOREVER) ? K_FOREVER : K_MSEC(timeout_ms);
}

static void sdhc_bao1x_set_data_timeout(const struct device *dev, int timeout_ms)
{
	const uint64_t cycles_max = FIELD_GET(SDHC_DATA_TIMEOUT_CYCLES, UINT32_MAX);
	uint64_t cycles = cycles_max;

	if (timeout_ms != SDHC_TIMEOUT_FOREVER) {
		cycles = ((uint64_t)timeout_ms * sdhc_bao1x_clock(dev)) / MSEC_PER_SEC;
		cycles = CLAMP(cycles, 1U, cycles_max);
	}

	sys_write32(FIELD_PREP(SDHC_DATA_TIMEOUT_CYCLES, (uint32_t)cycles),
		    DEVICE_MMIO_GET(dev) + SDHC_DATA_TIMEOUT);
}

static int sdhc_bao1x_response_type(uint32_t response_type, uint32_t *rsp)
{
	switch (response_type & SDHC_NATIVE_RESPONSE_MASK) {
	case SD_RSP_TYPE_NONE:
		*rsp = SDHC_CMD_OP_RSP_NONE;
		break;
	case SD_RSP_TYPE_R1:
	case SD_RSP_TYPE_R3:
	case SD_RSP_TYPE_R4:
	case SD_RSP_TYPE_R5:
	case SD_RSP_TYPE_R6:
	case SD_RSP_TYPE_R7:
		*rsp = SDHC_CMD_OP_RSP_48;
		break;
	case SD_RSP_TYPE_R1b:
	case SD_RSP_TYPE_R5b:
		*rsp = SDHC_CMD_OP_RSP_BUSY;
		break;
	case SD_RSP_TYPE_R2:
		*rsp = SDHC_CMD_OP_RSP_136;
		break;
	default:
		return -ENOTSUP;
	}

	return 0;
}

/*
 * Send a command and wait for the end of its response. The controller starts to move
 * data, as setup tells, at the end of the command if it reads and after the response if
 * it writes.
 */
static int sdhc_bao1x_command(const struct device *dev, uint32_t opcode, uint32_t arg, uint32_t rsp,
			      uint32_t setup, uint32_t *response)
{
	struct sdhc_bao1x_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	uint32_t events;
	uint32_t status;

	k_event_clear(&data->events, SDHC_EVENT_EOT | SDHC_EVENT_ERR);
	sys_write32(SDHC_STATUS_EOT | SDHC_STATUS_ERR, base + SDHC_STATUS);

	sys_write32(FIELD_PREP(SDHC_CMD_OP_INDEX, opcode) | FIELD_PREP(SDHC_CMD_OP_RSP, rsp),
		    base + SDHC_CMD_OP);
	sys_write32(arg, base + SDHC_CMD_ARG);
	sys_write32(setup, base + SDHC_DATA_SETUP);
	sys_write32(SDHC_START_GO, base + SDHC_START);

	/*
	 * There is no end of transfer after a command that failed, and no error event
	 * either if the error of an earlier transfer of data is still there
	 */
	events = k_event_wait(&data->events, SDHC_EVENT_EOT | SDHC_EVENT_ERR, false,
			      K_MSEC(SDHC_CMD_TIMEOUT_MS));
	status = sys_read32(base + SDHC_STATUS);

	if (((events & SDHC_EVENT_ERR) != 0U) && ((status & SDHC_STATUS_CMD_ERR) != 0U)) {
		LOG_DBG("CMD%u failed, status 0x%08x", opcode, status);
		return ((status & SDHC_STATUS_CMD_ERR_DIRECTION) != 0U) ? -EIO : -ETIMEDOUT;
	}

	if ((events & SDHC_EVENT_EOT) == 0U) {
		/* The error is one of the data, which began before the response ended */
		events = k_event_wait(&data->events, SDHC_EVENT_EOT, false,
				      K_MSEC(SDHC_CMD_TIMEOUT_MS));
		if (events == 0U) {
			LOG_DBG("CMD%u did not end", opcode);
			return -ETIMEDOUT;
		}
	}

	if (response != NULL) {
		response[0] = sys_read32(base + SDHC_RSP0);
		if (rsp == SDHC_CMD_OP_RSP_136) {
			for (size_t i = 1; i < 4; i++) {
				response[i] = sys_read32(base + SDHC_RSP0 + (i * sizeof(uint32_t)));
			}
		}
	}

	return 0;
}

static uint32_t sdhc_bao1x_data_setup(const struct device *dev, size_t block_size, size_t blocks)
{
	struct sdhc_bao1x_data *data = dev->data;

	return SDHC_DATA_SETUP_EN | (data->quad ? SDHC_DATA_SETUP_QUAD : 0U) |
	       FIELD_PREP(SDHC_DATA_SETUP_BLOCK_NUM, blocks - 1U) |
	       FIELD_PREP(SDHC_DATA_SETUP_BLOCK_SIZE, block_size - 1U);
}

/* Read blocks into the buffer in the IFRAM */
static int sdhc_bao1x_read(const struct device *dev, uint32_t opcode, uint32_t arg, uint32_t rsp,
			   uint32_t *response, size_t block_size, size_t blocks,
			   k_timeout_t timeout)
{
	const struct sdhc_bao1x_config *cfg = dev->config;
	struct sdhc_bao1x_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	uint32_t events;
	int ret;

	k_event_clear(&data->events, SDHC_EVENT_RX);
	sys_write32((uint32_t)(uintptr_t)cfg->buf, base + SDHC_RX_SADDR);
	sys_write32(block_size * blocks, base + SDHC_RX_SIZE);
	sys_write32(SDHC_CFG_EN, base + SDHC_RX_CFG);

	ret = sdhc_bao1x_command(
		dev, opcode, arg, rsp,
		sdhc_bao1x_data_setup(dev, block_size, blocks) | SDHC_DATA_SETUP_READ, response);
	if (ret == 0) {
		events =
			k_event_wait(&data->events, SDHC_EVENT_RX | SDHC_EVENT_ERR, false, timeout);
		if ((events & SDHC_EVENT_RX) == 0U) {
			LOG_DBG("No data for CMD%u, status 0x%08x", opcode,
				sys_read32(base + SDHC_STATUS));
			ret = -ETIMEDOUT;
		}
	}

	if (ret != 0) {
		(void)sdhc_bao1x_recover(dev);
	}

	return ret;
}

/* Write blocks from the buffer in the IFRAM, starting at offset */
static int sdhc_bao1x_write(const struct device *dev, uint32_t opcode, uint32_t arg, uint32_t rsp,
			    uint32_t *response, size_t offset, size_t block_size, size_t blocks,
			    k_timeout_t timeout)
{
	const struct sdhc_bao1x_config *cfg = dev->config;
	struct sdhc_bao1x_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	uint32_t events;
	int ret;

	/* The controller takes the data from its FIFO without a check that there is any */
	k_event_clear(&data->events, SDHC_EVENT_TX);
	sys_write32((uint32_t)(uintptr_t)&cfg->buf[offset], base + SDHC_TX_SADDR);
	sys_write32(block_size * blocks, base + SDHC_TX_SIZE);
	sys_write32(SDHC_CFG_EN, base + SDHC_TX_CFG);

	ret = sdhc_bao1x_command(dev, opcode, arg, rsp,
				 sdhc_bao1x_data_setup(dev, block_size, blocks), response);
	if (ret == 0) {
		events =
			k_event_wait(&data->events, SDHC_EVENT_TX | SDHC_EVENT_ERR, false, timeout);
		if ((events & SDHC_EVENT_TX) == 0U) {
			ret = -ETIMEDOUT;
		}
	}

	/*
	 * The uDMA is done when the last bytes are in the FIFO. The controller then sends
	 * them, and waits after each block for the card to be ready.
	 */
	if (ret == 0) {
		ret = sdhc_bao1x_wait_data_idle(dev, timeout);
	}

	if ((ret == 0) && (k_event_test(&data->events, SDHC_EVENT_ERR) != 0U)) {
		ret = -ETIMEDOUT;
	}

	if (ret != 0) {
		LOG_DBG("No end of data for CMD%u, status 0x%08x", opcode,
			sys_read32(base + SDHC_STATUS));
		(void)sdhc_bao1x_recover(dev);
	}

	return ret;
}

static int sdhc_bao1x_transfer(const struct device *dev, struct sdhc_command *cmd, uint32_t rsp,
			       struct sdhc_data *xfer)
{
	struct sdhc_bao1x_data *data = dev->data;
	/* Reads and writes of blocks of the card, which can be split and joined at will */
	bool block_read =
		(cmd->opcode == SD_READ_SINGLE_BLOCK) || (cmd->opcode == SD_READ_MULTIPLE_BLOCK);
	bool block_write =
		(cmd->opcode == SD_WRITE_SINGLE_BLOCK) || (cmd->opcode == SD_WRITE_MULTIPLE_BLOCK);
	bool write = block_write || ((cmd->opcode == SDIO_RW_EXTENDED) &&
				     ((cmd->arg & BIT(SDIO_CMD_ARG_RW_SHIFT)) != 0U));
	k_timeout_t timeout = sdhc_bao1x_timeout(xfer->timeout_ms);
	size_t block_size = xfer->block_size;
	size_t chunk_max;
	size_t blocks = xfer->blocks;
	uint32_t step = data->block_addressed ? 1U : block_size;
	uint32_t arg = cmd->arg;
	uint8_t *ptr = xfer->data;
	int ret = 0;

	/* The controller moves the data in words */
	if ((block_size == 0U) || (block_size > SDHC_BLOCK_SIZE_MAX) ||
	    ((block_size % sizeof(uint32_t)) != 0U) ||
	    (block_size > CONFIG_SDHC_BAO1X_BUFFER_SIZE) || (blocks == 0U)) {
		LOG_ERR("No transfer of %u blocks of %zu bytes", xfer->blocks, block_size);
		return -ENOTSUP;
	}

	chunk_max = min(CONFIG_SDHC_BAO1X_BUFFER_SIZE / block_size, (size_t)SDHC_BLOCK_NUM_MAX);
	if (!block_read && !block_write && (blocks > chunk_max)) {
		LOG_ERR("%zu blocks of CMD%u do not fit in the buffer", blocks, cmd->opcode);
		return -ENOTSUP;
	}

	sdhc_bao1x_set_data_timeout(dev, xfer->timeout_ms);
	xfer->bytes_xfered = 0U;

	while ((blocks > 0U) && (ret == 0)) {
		size_t chunk = min(blocks, chunk_max);
		size_t bytes = chunk * block_size;

		if (block_write) {
			/*
			 * One block for each command: the controller waits for the card
			 * to be ready after a block, but cannot after the CMD12 that
			 * would end several
			 */
			memcpy((void *)data->buf, ptr, bytes);
			barrier_dmem_fence_full();
			for (size_t i = 0; (i < chunk) && (ret == 0); i++) {
				ret = sdhc_bao1x_write(dev, SD_WRITE_SINGLE_BLOCK, arg + (i * step),
						       rsp, cmd->response, i * block_size,
						       block_size, 1U, timeout);
			}
		} else if (write) {
			memcpy((void *)data->buf, ptr, bytes);
			barrier_dmem_fence_full();
			ret = sdhc_bao1x_write(dev, cmd->opcode, arg, rsp, cmd->response, 0U,
					       block_size, chunk, timeout);
		} else if (block_read) {
			ret = sdhc_bao1x_read(
				dev, (chunk == 1U) ? SD_READ_SINGLE_BLOCK : SD_READ_MULTIPLE_BLOCK,
				arg, rsp, cmd->response, block_size, chunk, timeout);
			if (chunk > 1U) {
				/* The card sends blocks until it is told to stop */
				int stop = sdhc_bao1x_command(dev, SD_STOP_TRANSMISSION, 0U,
							      SDHC_CMD_OP_RSP_BUSY, 0U, NULL);

				ret = (ret == 0) ? stop : ret;
			}
		} else {
			ret = sdhc_bao1x_read(dev, cmd->opcode, arg, rsp, cmd->response, block_size,
					      chunk, timeout);
		}

		if (ret != 0) {
			break;
		}

		if (!write) {
			barrier_dmem_fence_full();
			memcpy(ptr, (const void *)data->buf, bytes);
		}

		ptr += bytes;
		arg += chunk * step;
		blocks -= chunk;
		xfer->bytes_xfered += bytes;
	}

	return ret;
}

static int sdhc_bao1x_request(const struct device *dev, struct sdhc_command *cmd,
			      struct sdhc_data *xfer)
{
	struct sdhc_bao1x_data *data = dev->data;
	unsigned int tries = cmd->retries + 1U;
	uint32_t rsp;
	int ret;

	ret = sdhc_bao1x_response_type(cmd->response_type, &rsp);
	if (ret != 0) {
		LOG_ERR("Unknown response type 0x%x", cmd->response_type);
		return ret;
	}

	(void)k_mutex_lock(&data->lock, K_FOREVER);

	do {
		if (xfer != NULL) {
			ret = sdhc_bao1x_transfer(dev, cmd, rsp, xfer);
		} else {
			ret = sdhc_bao1x_command(dev, cmd->opcode, cmd->arg, rsp, 0U,
						 cmd->response);
		}
		tries--;
	} while ((ret != 0) && (ret != -ENOTSUP) && (tries > 0U));

	/*
	 * The card tells with its operating conditions how it wants the address of
	 * data, which the driver needs to split a transfer
	 */
	if ((ret == 0) &&
	    ((cmd->opcode == SD_APP_SEND_OP_COND) || (cmd->opcode == MMC_SEND_OP_COND)) &&
	    ((cmd->response_type & SDHC_NATIVE_RESPONSE_MASK) == SD_RSP_TYPE_R3) &&
	    ((cmd->response[0] & SD_OCR_PWR_BUSY_FLAG) != 0U)) {
		data->block_addressed = (cmd->response[0] & SD_OCR_CARD_CAP_FLAG) != 0U;
	}

	(void)k_mutex_unlock(&data->lock);

	return ret;
}

static int sdhc_bao1x_set_io(const struct device *dev, struct sdhc_io *ios)
{
	const struct sdhc_bao1x_config *cfg = dev->config;
	struct sdhc_bao1x_data *data = dev->data;
	uint32_t divider;
	int ret = 0;

	if ((ios->bus_width != SDHC_BUS_WIDTH1BIT) &&
	    !((ios->bus_width == SDHC_BUS_WIDTH4BIT) && (cfg->bus_width == SDHC_BUS_WIDTH4BIT))) {
		return -ENOTSUP;
	}

	if ((ios->signal_voltage != SD_VOL_3_3_V) && (ios->signal_voltage != 0)) {
		return -ENOTSUP;
	}

	if ((ios->timing != SDHC_TIMING_LEGACY) && (ios->timing != SDHC_TIMING_HS) &&
	    (ios->timing != 0)) {
		return -ENOTSUP;
	}

	(void)k_mutex_lock(&data->lock, K_FOREVER);

	data->quad = ios->bus_width == SDHC_BUS_WIDTH4BIT;

	/* The controller runs the SD clock only while it sends or receives */
	if (ios->clock != 0) {
		divider = DIV_ROUND_UP(data->rate, 2U * (uint32_t)ios->clock);
		if ((divider == 0U) || (divider > SDHC_CLK_DIV_MAX)) {
			ret = -EINVAL;
		} else if (divider != data->divider) {
			data->divider = divider;
			ret = sdhc_bao1x_write_divider(dev);
		}
	}

	(void)k_mutex_unlock(&data->lock);

	return ret;
}

static int sdhc_bao1x_reset(const struct device *dev)
{
	struct sdhc_bao1x_data *data = dev->data;
	int ret;

	(void)k_mutex_lock(&data->lock, K_FOREVER);
	ret = sdhc_bao1x_recover(dev);
	(void)k_mutex_unlock(&data->lock);

	return ret;
}

static int sdhc_bao1x_get_card_present(const struct device *dev)
{
	const struct sdhc_bao1x_config *cfg = dev->config;

	/* Without a detect switch, a card that is absent does not answer */
	if (cfg->cd_gpio.port == NULL) {
		return 1;
	}

	return gpio_pin_get_dt(&cfg->cd_gpio);
}

static int sdhc_bao1x_card_busy(const struct device *dev)
{
	/*
	 * The controller does not tell the level of DAT0. It waits for the card after
	 * each block that it writes, and the card tells with its status whether it is
	 * ready.
	 */
	return sdhc_bao1x_data_idle(dev) ? 0 : 1;
}

static int sdhc_bao1x_get_host_props(const struct device *dev, struct sdhc_host_props *props)
{
	const struct sdhc_bao1x_config *cfg = dev->config;
	struct sdhc_bao1x_data *data = dev->data;

	memset(props, 0, sizeof(*props));

	props->f_max = min(cfg->max_bus_freq, data->rate / 2U);
	props->f_min = max(cfg->min_bus_freq, DIV_ROUND_UP(data->rate, 2U * SDHC_CLK_DIV_MAX));
	props->power_delay = cfg->power_delay_ms;
	props->host_caps.vol_330_support = true;
	props->host_caps.high_spd_support = props->f_max > SD_CLOCK_25MHZ;
	props->bus_4_bit_support = cfg->bus_width == SDHC_BUS_WIDTH4BIT;
	props->is_spi = false;

	return 0;
}

static DEVICE_API(sdhc, sdhc_bao1x_api) = {
	.reset = sdhc_bao1x_reset,
	.request = sdhc_bao1x_request,
	.set_io = sdhc_bao1x_set_io,
	.get_card_present = sdhc_bao1x_get_card_present,
	.card_busy = sdhc_bao1x_card_busy,
	.get_host_props = sdhc_bao1x_get_host_props,
};

static void sdhc_bao1x_isr_rx(const struct device *dev)
{
	struct sdhc_bao1x_data *data = dev->data;

	k_event_post(&data->events, SDHC_EVENT_RX);
}

static void sdhc_bao1x_isr_tx(const struct device *dev)
{
	struct sdhc_bao1x_data *data = dev->data;

	k_event_post(&data->events, SDHC_EVENT_TX);
}

static void sdhc_bao1x_isr_eot(const struct device *dev)
{
	struct sdhc_bao1x_data *data = dev->data;

	k_event_post(&data->events, SDHC_EVENT_EOT);
}

static void sdhc_bao1x_isr_err(const struct device *dev)
{
	struct sdhc_bao1x_data *data = dev->data;

	k_event_post(&data->events, SDHC_EVENT_ERR);
}

static int sdhc_bao1x_init(const struct device *dev)
{
	const struct sdhc_bao1x_config *cfg = dev->config;
	struct sdhc_bao1x_data *data = dev->data;
	int ret;

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);
	device_map(&data->buf, (uintptr_t)cfg->buf, CONFIG_SDHC_BAO1X_BUFFER_SIZE,
		   K_MEM_CACHE_NONE);

	k_mutex_init(&data->lock);
	k_event_init(&data->events);

	if (!device_is_ready(cfg->clock_dev)) {
		LOG_ERR_DEVICE_NOT_READY(cfg->clock_dev);
		return -ENODEV;
	}

	if (!device_is_ready(cfg->reset.dev)) {
		LOG_ERR_DEVICE_NOT_READY(cfg->reset.dev);
		return -ENODEV;
	}

	ret = clock_control_on(cfg->clock_dev, cfg->clock_subsys);
	if (ret == 0) {
		ret = clock_control_get_rate(cfg->clock_dev, cfg->clock_subsys, &data->rate);
	}
	if (ret == 0) {
		ret = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT);
	}
	if (ret != 0) {
		return ret;
	}

	if (cfg->cd_gpio.port != NULL) {
		if (!gpio_is_ready_dt(&cfg->cd_gpio)) {
			LOG_ERR_DEVICE_NOT_READY(cfg->cd_gpio.port);
			return -ENODEV;
		}

		ret = gpio_pin_configure_dt(&cfg->cd_gpio, GPIO_INPUT);
		if (ret != 0) {
			return ret;
		}
	}

	/* The slowest clock until the card is known */
	data->divider = SDHC_CLK_DIV_MAX;

	cfg->irq_config();

	return sdhc_bao1x_recover(dev);
}

#define SDHC_BAO1X_IRQ(n, name)                                                                    \
	IRQ_CONNECT(DT_INST_IRQN_BY_NAME(n, name), 0, sdhc_bao1x_isr_##name,                       \
		    DEVICE_DT_INST_GET(n), 0);                                                     \
	irq_enable(DT_INST_IRQN_BY_NAME(n, name))

#define SDHC_BAO1X_INIT(n)                                                                         \
	PINCTRL_DT_INST_DEFINE(n);                                                                 \
	static uint8_t sdhc_bao1x_buf_##n[CONFIG_SDHC_BAO1X_BUFFER_SIZE] __aligned(4)              \
		Z_GENERIC_SECTION(LINKER_DT_NODE_REGION_NAME(DT_INST_PHANDLE(n, memory_regions))); \
	static void sdhc_bao1x_irq_config_##n(void)                                                \
	{                                                                                          \
		SDHC_BAO1X_IRQ(n, rx);                                                             \
		SDHC_BAO1X_IRQ(n, tx);                                                             \
		SDHC_BAO1X_IRQ(n, eot);                                                            \
		SDHC_BAO1X_IRQ(n, err);                                                            \
	}                                                                                          \
	static const struct sdhc_bao1x_config sdhc_bao1x_config_##n = {                            \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),                                              \
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),                                \
		.clock_subsys = (clock_control_subsys_t)DT_INST_CLOCKS_CELL(n, bit),               \
		.reset = RESET_DT_SPEC_INST_GET(n),                                                \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),                                         \
		.cd_gpio = GPIO_DT_SPEC_INST_GET_OR(n, cd_gpios, {0}),                             \
		.buf = sdhc_bao1x_buf_##n,                                                         \
		.irq_config = sdhc_bao1x_irq_config_##n,                                           \
		.max_bus_freq = DT_INST_PROP(n, max_bus_freq),                                     \
		.min_bus_freq = DT_INST_PROP(n, min_bus_freq),                                     \
		.power_delay_ms = DT_INST_PROP(n, power_delay_ms),                                 \
		.bus_width = DT_INST_PROP(n, bus_width),                                           \
	};                                                                                         \
	static struct sdhc_bao1x_data sdhc_bao1x_data_##n;                                         \
	DEVICE_DT_INST_DEFINE(n, sdhc_bao1x_init, NULL, &sdhc_bao1x_data_##n,                      \
			      &sdhc_bao1x_config_##n, POST_KERNEL, CONFIG_SDHC_INIT_PRIORITY,      \
			      &sdhc_bao1x_api);

DT_INST_FOREACH_STATUS_OKAY(SDHC_BAO1X_INIT)
