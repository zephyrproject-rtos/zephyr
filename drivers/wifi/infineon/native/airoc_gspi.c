/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
 * SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * gSPI bus. A transfer is a 32-bit command and then data in one chip select:
 * bit 31 write, bit 30 incrementing address, bits 29:28 function, bits 27:11
 * address, bits 10:0 length. On boards where the data line doubles as the
 * interrupt line the pin is a GPIO input while the driver thread waits.
 */

#include <string.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include "airoc.h"

LOG_MODULE_DECLARE(airoc, CONFIG_WIFI_LOG_LEVEL);

/* Function 0 registers */
#define GSPI_BUS_CTL    0x00U
#define GSPI_INT        0x04U
#define GSPI_INT_ENABLE 0x06U
#define GSPI_STATUS     0x08U
#define GSPI_TEST       0x14U
#define GSPI_TEST_VALUE 0xFEEDBEADU

/*
 * Bus setup: 32-bit words, big endian, wake up, 4 bytes of response delay on
 * function 1 reads (only for devices without per-function delay registers),
 * interrupt with status. Bit 5 makes the interrupt active high.
 */
#define GSPI_CTL_SETUP       0x00020483U
#define GSPI_CTL_INT_HIGH    BIT(5)
/* Function 1 response delay in bytes. CYW55500 resets it to 16. */
#define GSPI_F1_DELAY        COND_CODE_1(CONFIG_CYW55500, (16U), (4U))
/* Interrupts: FIFO underflow and overflow, command and data error, frame available */
#define GSPI_INT_CLEAR       0x99U
#define GSPI_INT_MASK        0xBEU
#define GSPI_ST_UNDERFLOW    BIT(1)
#define GSPI_ST_F2_READY     BIT(5)
#define GSPI_ST_FRAME        BIT(8)
#define GSPI_ST_FRAME_LEN(s) (((s) >> 9) & 0x7FFU)
#define GSPI_ST_NONE         0xFFFFFFFFU
#define GSPI_CSR_ALP_REQ     0x08U
#define GSPI_CSR_ALP_OK      0x40U
#define GSPI_WATERMARK       32U
/* Frame control register: drop the frame the device is sending */
#define GSPI_FCTL_RD_TERM    BIT(0)
/* Function 1 GPIO output register: from bus core revision 24, bit 7 enables the EOF latch */
#define GSPI_F1_GPIO_OUTPUT  0x10006U
#define GSPI_EOF_LATCH_EN    BIT(7)
#define GSPI_EOF_LATCH_REV   24U
/* Bus core workaround register and its revision 31 gSPI bit. */
#define GSPI_WAR_REG         0x1E4U
#define GSPI_WAR_BIT9        BIT(9)
#define GSPI_WAR_BIT9_REV    31U

#define GSPI_CMD(wr, fn, addr, len)                                                                \
	(((uint32_t)(wr) << 31) | BIT(30) | ((uint32_t)(fn) << 28) | (((addr) & 0x1FFFFU) << 11) | \
	 ((len) & 0x7FFU))

static inline const struct airoc_gspi_config *gspi_cfg(const struct device *dev)
{
	const struct airoc_config *cfg = dev->config;

	return &cfg->bus.gspi;
}

static inline struct airoc_gspi_data *gspi_bus(const struct device *dev)
{
	struct airoc_data *data = dev->data;

	return &data->bus.gspi;
}

static void gspi_pin_state(const struct airoc_gspi_config *bus, uint8_t state)
{
	if (bus->pins != NULL) {
		(void)pinctrl_apply_state(bus->pins, state);
	}
}

static void gspi_isr(const struct device *port, struct gpio_callback *cb, uint32_t pins)
{
	const struct device *dev = CONTAINER_OF(cb, struct airoc_gspi_data, cb)->dev;
	struct airoc_data *data = dev->data;

	ARG_UNUSED(port);
	ARG_UNUSED(pins);
	k_event_post(&data->events, AIROC_EV_IRQ);
}

static int gspi_int_enable(const struct device *dev)
{
	const struct airoc_gspi_config *bus = gspi_cfg(dev);
	struct airoc_gspi_data *gspi = gspi_bus(dev);
	struct airoc_data *data = dev->data;
	int ret;

	if (gspi->armed) {
		return 0;
	}
	gspi_pin_state(bus, PINCTRL_STATE_HOST_WAKE);
	ret = gpio_pin_interrupt_configure_dt(&bus->host_wake, GPIO_INT_EDGE_TO_ACTIVE);
	if (ret != 0) {
		return ret;
	}
	gspi->armed = true;
	/* The line may have become active before the interrupt was armed. */
	if (gpio_pin_get_dt(&bus->host_wake) > 0) {
		k_event_post(&data->events, AIROC_EV_IRQ);
	}

	return 0;
}

static void gspi_stop(const struct device *dev)
{
	const struct gpio_dt_spec *wake = &gspi_cfg(dev)->host_wake;
	struct airoc_gspi_data *gspi = gspi_bus(dev);

	if (gpio_is_ready_dt(wake)) {
		int ret = gpio_pin_interrupt_configure_dt(wake, GPIO_INT_DISABLE);

		if (ret != 0) {
			LOG_ERR("cannot disable the host wake interrupt: %d", ret);
		}
	}
	gspi->armed = false;
}

/* Before the chip is set up it swaps the bytes of each half of a word. */
static uint32_t gspi_word(const struct airoc_gspi_data *gspi, uint32_t val)
{
	return gspi->word32 ? val : (((val & 0x00FF00FFU) << 8) | ((val >> 8) & 0x00FF00FFU));
}

/* One chip select: the command, then tx_len bytes out or rx_len bytes in. */
static int gspi_xfer(const struct device *dev, uint32_t cmd, const void *tx, size_t tx_len,
		     void *rx, size_t rx_len)
{
	const struct airoc_gspi_config *bus = gspi_cfg(dev);
	struct airoc_gspi_data *gspi = gspi_bus(dev);
	const struct spi_buf txb[2] = {
		{.buf = gspi->cmd, .len = sizeof(gspi->cmd)},
		{.buf = (void *)tx, .len = tx_len},
	};
	const struct spi_buf_set txs = {.buffers = txb, .count = (tx_len > 0U) ? 2U : 1U};
	/* A full duplex controller also clocks in four bytes during the command. */
	const struct spi_buf rxb[2] = {
		{.buf = NULL, .len = sizeof(gspi->cmd)},
		{.buf = rx, .len = rx_len},
	};
	const struct spi_buf_set rxs = {
		.buffers = bus->half_duplex ? &rxb[1] : &rxb[0],
		.count = bus->half_duplex ? 1U : 2U,
	};

	/* A shared pin carries data now; a dedicated one stays armed to catch every edge. */
	if (gspi->armed && bus->pins != NULL) {
		gspi->armed = false;
		(void)gpio_pin_interrupt_configure_dt(&bus->host_wake, GPIO_INT_DISABLE);
		gspi_pin_state(bus, PINCTRL_STATE_DEFAULT);
	}
	sys_put_le32(gspi_word(gspi, cmd), gspi->cmd);

	return spi_transceive_dt(&bus->spi, &txs, (rx_len > 0U) ? &rxs : NULL);
}

/* Registers only: up to 4 bytes. */
static int gspi_read(const struct device *dev, uint8_t fn, uint32_t addr, void *buf, size_t len)
{
	size_t delay = (fn == AIROC_F1) ? GSPI_F1_DELAY : 0U;
	uint8_t tmp[GSPI_F1_DELAY + 4U] = {0};
	int ret;

	if (len > 4U) {
		return -EINVAL;
	}
	/* The response delay is clocked, but not counted in the command length. */
	ret = gspi_xfer(dev, GSPI_CMD(0, fn, addr, len), NULL, 0, tmp, delay + 4U);
	memcpy(buf, &tmp[delay], len);

	return ret;
}

static int gspi_write(const struct device *dev, uint8_t fn, uint32_t addr, const void *buf,
		      size_t len)
{
	uint8_t tmp[4] = {0};

	/* Whole words go out; longer buffers have room for the padding. */
	if (len < sizeof(tmp)) {
		memcpy(tmp, buf, len);
		buf = tmp;
	}

	return gspi_xfer(dev, GSPI_CMD(1, fn, addr, len), buf, ROUND_UP(len, 4U), NULL, 0);
}

static int gspi_status(const struct device *dev, uint32_t *status)
{
	uint8_t tmp[4];
	int ret;

	/* All ones means the chip did not answer. */
	for (int i = 0; i < 10; i++) {
		ret = gspi_read(dev, AIROC_F0, GSPI_STATUS, tmp, sizeof(tmp));
		*status = sys_get_le32(tmp);
		if (ret != 0 || *status != GSPI_ST_NONE) {
			return ret;
		}
	}

	return -EIO;
}

/* The first reads after power up may be off by a bit; the test register tells. */
static bool gspi_test_ok(const struct device *dev)
{
	uint8_t tmp[4];

	if (gspi_xfer(dev, GSPI_CMD(0, AIROC_F0, GSPI_TEST, 4), NULL, 0, tmp, sizeof(tmp)) != 0) {
		return false;
	}

	return sys_get_le32(tmp) == gspi_word(gspi_bus(dev), GSPI_TEST_VALUE);
}

static int gspi_init(const struct device *dev)
{
	const struct airoc_config *cfg = dev->config;
	const struct airoc_gspi_config *bus = gspi_cfg(dev);
	struct airoc_gspi_data *gspi = gspi_bus(dev);
	uint32_t ctl = GSPI_CTL_SETUP;
	uint8_t tmp[8];
	uint8_t val;
	int ret;

	if (!spi_is_ready_dt(&bus->spi) || !gpio_is_ready_dt(&bus->select) ||
	    !gpio_is_ready_dt(&cfg->reg_on) || !gpio_is_ready_dt(&bus->host_wake)) {
		return -ENODEV;
	}
	gspi->dev = dev;
	gspi->word32 = false;
	/* The chip picks gSPI when this pin is low as its power comes up. */
	ret = gpio_pin_configure_dt(&bus->select, GPIO_OUTPUT_INACTIVE);
	if (ret == 0) {
		ret = gpio_pin_configure_dt(&cfg->reg_on, GPIO_OUTPUT_INACTIVE);
	}
	if (ret == 0) {
		k_msleep(10);
		ret = gpio_pin_set_dt(&cfg->reg_on, 1);
	}
	if (ret == 0) {
		k_msleep(250);
		ret = gpio_pin_configure_dt(&bus->host_wake, GPIO_INPUT);
	}
	if (ret == 0) {
		gpio_init_callback(&gspi->cb, gspi_isr, BIT(bus->host_wake.pin));
		ret = gpio_add_callback_dt(&bus->host_wake, &gspi->cb);
	}
	if (ret != 0) {
		return ret;
	}
	gspi_pin_state(bus, PINCTRL_STATE_DEFAULT);

	if (!WAIT_FOR(gspi_test_ok(dev), 500 * USEC_PER_MSEC, k_msleep(1))) {
		LOG_ERR("no answer on gSPI");
		return -ETIMEDOUT;
	}
	if ((bus->host_wake.dt_flags & GPIO_ACTIVE_LOW) == 0U) {
		ctl |= GSPI_CTL_INT_HIGH;
	}
	sys_put_le32(gspi_word(gspi, ctl), tmp);
	ret = gspi_write(dev, AIROC_F0, GSPI_BUS_CTL, tmp, 4);
	gspi->word32 = true;
	if (ret == 0) {
		ret = gspi_read(dev, AIROC_F0, GSPI_TEST, tmp, 4);
	}
	if (ret == 0 && sys_get_le32(tmp) != GSPI_TEST_VALUE) {
		LOG_ERR("gSPI test value 0x%08x", sys_get_le32(tmp));
		ret = -EIO;
	}
	val = GSPI_INT_CLEAR;
	if (ret == 0) {
		ret = gspi_write(dev, AIROC_F0, GSPI_INT, &val, 1);
	}
	sys_put_le16(GSPI_INT_MASK, tmp);
	if (ret == 0) {
		ret = gspi_write(dev, AIROC_F0, GSPI_INT_ENABLE, tmp, 2);
	}
	/* The backplane needs its clock for the download. */
	if (ret == 0) {
		ret = airoc_reg_write(dev, AIROC_F1_CLOCK_CSR, GSPI_CSR_ALP_REQ);
	}
	if (ret == 0) {
		ret = airoc_reg_wait(dev, AIROC_F1_CLOCK_CSR, GSPI_CSR_ALP_OK, 100);
	}
	if (ret == 0) {
		ret = airoc_reg_write(dev, AIROC_F1_CLOCK_CSR, 0);
	}

	return ret;
}

/* True once function 2 takes frames, or on a bus error, which is left in *ret. */
static bool gspi_f2_ready(const struct device *dev, int *ret)
{
	uint32_t status = 0;

	*ret = gspi_status(dev, &status);

	return *ret != 0 || (status & GSPI_ST_F2_READY) != 0U;
}

/* Without the EOF latch the host can miss notifications for queued RX frames. */
static int gspi_enable_eof_latch(const struct device *dev)
{
	uint8_t val;
	int ret;

	if (AIROC_SDIOD_REV < GSPI_EOF_LATCH_REV) {
		return 0;
	}
	ret = airoc_reg_read(dev, GSPI_F1_GPIO_OUTPUT, &val);
	if (ret == 0) {
		ret = airoc_reg_write(dev, GSPI_F1_GPIO_OUTPUT, val | GSPI_EOF_LATCH_EN);
	}

	return ret;
}

/* Set before the firmware sends frames: avoids an RX stall on bus core revision 31. */
static int gspi_enable_war(const struct device *dev)
{
	uint32_t addr = AIROC_BUS_CORE + GSPI_WAR_REG;
	uint32_t val;
	int ret;

	if (AIROC_SDIOD_REV != GSPI_WAR_BIT9_REV) {
		return 0;
	}
	ret = airoc_bp_read32(dev, addr, &val);
	if (ret == 0) {
		ret = airoc_bp_write32(dev, addr, val | GSPI_WAR_BIT9);
	}

	return ret;
}

static int gspi_start(const struct device *dev)
{
	int ret = gspi_enable_war(dev);

	if (ret != 0) {
		return ret;
	}

	/* The firmware turns function 2 on once it runs. */
	if (!WAIT_FOR(gspi_f2_ready(dev, &ret), 3 * USEC_PER_SEC, k_msleep(1))) {
		return -ETIMEDOUT;
	}
	if (ret != 0) {
		return ret;
	}
	ret = gspi_enable_eof_latch(dev);
	if (ret != 0) {
		return ret;
	}
	/* A host wake interrupt that cannot be armed fails the bring-up. */
	ret = gspi_int_enable(dev);
	if (ret != 0) {
		LOG_ERR("cannot arm the host wake interrupt: %d", ret);
	}

	return ret;
}

/* The status register tells whether a frame waits and how long it is. */
static int gspi_rx_frame(const struct device *dev, uint8_t **frame, size_t *len)
{
	struct airoc_data *data = dev->data;
	uint32_t status;
	uint8_t tmp[4];
	size_t n;
	int ret;

	*len = 0;
	for (int pass = 0; pass < 2; pass++) {
		ret = gspi_status(dev, &status);
		if (ret != 0) {
			return ret;
		}
		if ((status & GSPI_ST_FRAME) != 0U) {
			break;
		}
		if (pass == 1) {
			return 0;
		}
		/* Idle: clear what keeps the interrupt line active, then look once more. */
		ret = gspi_read(dev, AIROC_F0, GSPI_INT, tmp, 2);
		if (ret != 0 || sys_get_le16(tmp) == 0U) {
			return ret;
		}
		ret = gspi_write(dev, AIROC_F0, GSPI_INT, tmp, 2);
		if (ret != 0) {
			return ret;
		}
	}
	n = GSPI_ST_FRAME_LEN(status);
	if (n == 0U || (status & GSPI_ST_UNDERFLOW) != 0U) {
		/* Return an error so caller retries. */
		ret = airoc_reg_write(dev, AIROC_F1_FRAME_CTL, GSPI_FCTL_RD_TERM);
		return (ret != 0) ? ret : -EIO;
	}
	*frame = data->rx_buf;
	*len = n;
	ret = gspi_xfer(dev, GSPI_CMD(0, AIROC_F2, 0, n), NULL, 0, data->rx_buf, ROUND_UP(n, 4U));
	if (ret != 0) {
		int term;

		/* The read may have consumed part of the frame; try to drop it just in case. */
		*len = 0;
		term = airoc_reg_write(dev, AIROC_F1_FRAME_CTL, GSPI_FCTL_RD_TERM);
		if (term != 0) {
			LOG_ERR("frame terminate failed: %d", term);
		}
	}

	return ret;
}

static int gspi_tx_frame(const struct device *dev, uint8_t *buf, size_t len)
{
	size_t n = ROUND_UP(len, 4U);
	int ret = 0;

	if (!WAIT_FOR(gspi_f2_ready(dev, &ret), 10 * USEC_PER_MSEC, NULL)) {
		return -ETIMEDOUT;
	}
	if (ret != 0) {
		return ret;
	}
	memset(&buf[len], 0, n - len);

	return gspi_xfer(dev, GSPI_CMD(1, AIROC_F2, 0, len), buf, n, NULL, 0);
}

const struct airoc_bus_api airoc_gspi_api = {
	.init = gspi_init,
	.read = gspi_read,
	.write = gspi_write,
	.start = gspi_start,
	.rx_frame = gspi_rx_frame,
	.tx_frame = gspi_tx_frame,
	.int_enable = gspi_int_enable,
	.stop = gspi_stop,
	/* Function 1 takes at most 64 bytes per gSPI transfer. */
	.bp_chunk = 64,
	.watermark = GSPI_WATERMARK,
};
