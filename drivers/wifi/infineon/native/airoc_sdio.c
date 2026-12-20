/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
 * SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/* SDIO bus: registers on functions 0 and 1, frames on function 2. */

#include <string.h>
#include <zephyr/drivers/sdhc.h>
#include <zephyr/logging/log.h>
#include <zephyr/sd/sd.h>
#include <zephyr/sd/sdio.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include "airoc.h"

LOG_MODULE_DECLARE(airoc, CONFIG_WIFI_LOG_LEVEL);

BUILD_ASSERT(CONFIG_SDHC_BUFFER_ALIGNMENT <= AIROC_BUF_ALIGN);

#define AIROC_SDIO_BLOCK  64U
#define AIROC_CCCR_IO_EN  0x02U
#define AIROC_CCCR_IO_RDY 0x03U
#define AIROC_CCCR_INT_EN 0x04U
#define AIROC_CCCR_ABORT  0x06U
/* Keep the chip awake, and the request for the clock the backplane needs */
#define AIROC_SLEEP_KSO   0x01U
#define AIROC_CSR_ALP_REQ 0x29U
#define AIROC_CSR_ALP_OK  0x40U
#define AIROC_WATERMARK   8U

static inline const struct device *airoc_sdio_host(const struct device *dev)
{
	const struct airoc_config *cfg = dev->config;

	return cfg->bus.sdio.sdhc;
}

static inline struct airoc_sdio_data *airoc_sdio_bus(const struct device *dev)
{
	struct airoc_data *data = dev->data;

	return &data->bus.sdio;
}

/* Transfers longer than a block go as whole blocks in one command. */
static size_t airoc_sdio_round(size_t len)
{
	return ROUND_UP(len, len > AIROC_SDIO_BLOCK ? AIROC_SDIO_BLOCK : 4U);
}

static int airoc_sdio_read(const struct device *dev, uint8_t fn, uint32_t addr, void *buf,
			   size_t len)
{
	struct airoc_sdio_data *sdio = airoc_sdio_bus(dev);
	struct sdio_func *func = (fn == AIROC_F0) ? &sdio->card.func0 : &sdio->f1;

	return (len == 1U) ? sdio_read_byte(func, addr, buf) : sdio_read_addr(func, addr, buf, len);
}

static int airoc_sdio_write(const struct device *dev, uint8_t fn, uint32_t addr, const void *buf,
			    size_t len)
{
	struct airoc_sdio_data *sdio = airoc_sdio_bus(dev);
	struct sdio_func *func = (fn == AIROC_F0) ? &sdio->card.func0 : &sdio->f1;

	return (len == 1U) ? sdio_write_byte(func, addr, *(const uint8_t *)buf)
			   : sdio_write_addr(func, addr, (uint8_t *)buf, len);
}

static int airoc_sdio_init(const struct device *dev)
{
	const struct airoc_config *cfg = dev->config;
	struct airoc_sdio_data *sdio = airoc_sdio_bus(dev);
	uint8_t val = AIROC_SLEEP_KSO;
	int ret;

	if (!device_is_ready(airoc_sdio_host(dev)) || !gpio_is_ready_dt(&cfg->reg_on)) {
		return -ENODEV;
	}
	/* Power cycle the chip. */
	ret = gpio_pin_configure_dt(&cfg->reg_on, GPIO_OUTPUT_INACTIVE);
	if (ret != 0) {
		return ret;
	}
	k_msleep(10);
	ret = gpio_pin_set_dt(&cfg->reg_on, 1);
	if (ret != 0) {
		return ret;
	}
	k_msleep(250);

	ret = sd_init(airoc_sdio_host(dev), &sdio->card);
	if (ret == 0) {
		ret = sdio_init_func(&sdio->card, &sdio->f1, SDIO_FUNC_NUM_1);
	}
	if (ret == 0) {
		ret = sdio_init_func(&sdio->card, &sdio->f2, SDIO_FUNC_NUM_2);
	}
	if (ret == 0) {
		ret = sdio_set_block_size(&sdio->f1, AIROC_SDIO_BLOCK);
	}
	if (ret == 0) {
		ret = sdio_set_block_size(&sdio->f2, AIROC_SDIO_BLOCK);
	}
	if (ret == 0) {
		ret = sdio_enable_func(&sdio->f1);
	}
	if (ret != 0) {
		LOG_ERR("no SDIO card: %d", ret);
		return ret;
	}
	/* A sleeping chip may miss the first write. */
	(void)airoc_reg_write(dev, AIROC_F1_SLEEP_CSR, val);
	(void)airoc_reg_write(dev, AIROC_F1_SLEEP_CSR, val);
	ret = airoc_reg_write(dev, AIROC_F1_CLOCK_CSR, AIROC_CSR_ALP_REQ);
	if (ret == 0) {
		ret = airoc_reg_wait(dev, AIROC_F1_CLOCK_CSR, AIROC_CSR_ALP_OK, 100);
	}
	/* Function 2 reports ready only when the firmware runs. */
	val = BIT(AIROC_F1) | BIT(AIROC_F2);
	if (ret == 0) {
		ret = airoc_sdio_write(dev, AIROC_F0, AIROC_CCCR_IO_EN, &val, 1);
	}

	return ret;
}

/* True once the firmware has turned function 2 on, or on a bus error, which is left in *ret. */
static bool airoc_sdio_f2_ready(const struct device *dev, int *ret)
{
	uint8_t val = 0;

	*ret = airoc_sdio_read(dev, AIROC_F0, AIROC_CCCR_IO_RDY, &val, 1);

	return *ret != 0 || (val & BIT(AIROC_F2)) != 0U;
}

static void airoc_sdio_isr(const struct device *sdhc, int reason, const void *user)
{
	const struct device *dev = user;
	struct airoc_data *data = dev->data;

	ARG_UNUSED(sdhc);
	ARG_UNUSED(reason);
	k_event_post(&data->events, AIROC_EV_IRQ);
}

static int airoc_sdio_start(const struct device *dev)
{
	uint8_t val;
	int ret = 0;

	if (!WAIT_FOR(airoc_sdio_f2_ready(dev, &ret), 3 * USEC_PER_SEC, k_msleep(1))) {
		return -ETIMEDOUT;
	}
	if (ret != 0) {
		return ret;
	}
	ret = airoc_bp_write32(dev, AIROC_BUS_CORE + AIROC_CORE_FUNC_INT_MASK,
			       BIT(AIROC_F1) | BIT(AIROC_F2));
	/* Card interrupts of both functions, and the master enable in bit 0 */
	val = BIT(0) | BIT(AIROC_F1) | BIT(AIROC_F2);
	if (ret == 0) {
		ret = airoc_sdio_write(dev, AIROC_F0, AIROC_CCCR_INT_EN, &val, 1);
	}
	if (ret == 0) {
		ret = sdhc_enable_interrupt(airoc_sdio_host(dev), airoc_sdio_isr, SDHC_INT_SDIO,
					    (void *)dev);
	}

	return ret;
}

/*
 * The header tells how long the frame is. The rest is read to an aligned
 * address, so the frame starts a header length before it.
 */
static int airoc_sdio_rx_frame(const struct device *dev, uint8_t **frame, size_t *len)
{
	struct airoc_data *data = dev->data;
	struct airoc_sdio_data *sdio = airoc_sdio_bus(dev);
	uint8_t *rest = &data->rx_buf[AIROC_BUF_ALIGN];
	uint16_t size, inv;
	int ret;

	*len = 0;
	ret = sdio_read_addr(&sdio->f2, 0, data->rx_buf, sizeof(struct airoc_sdpcm));
	if (ret != 0) {
		return ret;
	}
	size = sys_get_le16(&data->rx_buf[0]);
	inv = sys_get_le16(&data->rx_buf[2]);
	if (size == 0U && inv == 0U) {
		return 0;
	}
	if ((size ^ inv) != 0xFFFFU || size < sizeof(struct airoc_sdpcm) ||
	    size > AIROC_FRAME_MAX) {
		uint8_t fn = AIROC_F2;

		/* Out of step with the device: make it drop the frame. */
		(void)airoc_sdio_write(dev, AIROC_F0, AIROC_CCCR_ABORT, &fn, 1);
		(void)airoc_reg_write(dev, AIROC_F1_FRAME_CTL, 1);
		return -EBADMSG;
	}
	*frame = rest - sizeof(struct airoc_sdpcm);
	memmove(*frame, data->rx_buf, sizeof(struct airoc_sdpcm));
	if (size > sizeof(struct airoc_sdpcm)) {
		ret = sdio_read_addr(&sdio->f2, 0, rest,
				     airoc_sdio_round(size - sizeof(struct airoc_sdpcm)));
	}
	*len = size;

	return ret;
}

static int airoc_sdio_tx_frame(const struct device *dev, uint8_t *buf, size_t len)
{
	size_t n = airoc_sdio_round(len);

	memset(&buf[len], 0, n - len);

	return sdio_write_addr(&airoc_sdio_bus(dev)->f2, 0, buf, n);
}

/* Some hosts mask the card interrupt when it fires, so it is enabled before every wait. */
static int airoc_sdio_int_enable(const struct device *dev)
{
	return sdhc_enable_interrupt(airoc_sdio_host(dev), airoc_sdio_isr, SDHC_INT_SDIO,
				     (void *)dev);
}

/* The card interrupt stays asserted until its causes are cleared in the bus core. */
static void airoc_sdio_int_ack(const struct device *dev)
{
	uint32_t addr = AIROC_BUS_CORE + AIROC_CORE_INT_STATUS;
	uint32_t status;

	if (airoc_bp_read32(dev, addr, &status) == 0 && (status & AIROC_CORE_INT_HOST) != 0U) {
		(void)airoc_bp_write32(dev, addr, status & AIROC_CORE_INT_HOST);
	}
}

const struct airoc_bus_api airoc_sdio_api = {
	.init = airoc_sdio_init,
	.read = airoc_sdio_read,
	.write = airoc_sdio_write,
	.start = airoc_sdio_start,
	.rx_frame = airoc_sdio_rx_frame,
	.tx_frame = airoc_sdio_tx_frame,
	.int_enable = airoc_sdio_int_enable,
	.int_ack = airoc_sdio_int_ack,
	/* SDIO has no 64 byte limit here: eight blocks, staged in the transmit buffer. */
	.bp_chunk = 512,
	.watermark = AIROC_WATERMARK,
};
