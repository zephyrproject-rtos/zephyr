/*
 * Copyright (c) 2026 Leica Geosystems AG
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/mfd/tla2528.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <stdint.h>

LOG_MODULE_REGISTER(TLA2528, CONFIG_MFD_LOG_LEVEL);

/* Maximum time from setting the RST bit until the device accepts commands */
#define TLA2528_RESET_TIME_MS 5

/*
 * Maximum time to convert, or with oversampling to average 2^osr samples:
 * samples x cycle time, plus a 6% margin as the datasheet gives no oscillator
 * tolerance, at the default sample rate of 1 MSPS (1 us cycle, OPMODE_CFG
 * OSC_SEL and CLK_DIV at their reset values).
 */
#define TLA2528_CONVERSION_TIME_US(osr) ((BIT(osr) * 106U + 99U) / 100U)

/* The I2C (TLA2528) and SPI (ADS7038) parts use the same command opcodes */
enum tla2528_opcodes {
	NOP = 0x00,
	SINGLE_REG_READ = 0x10,
	SINGLE_REG_WRITE = 0x08,
	SET_BIT = 0x18,
	CLEAR_BIT = 0x20,
	BLOCK_READ = 0x30,
	BLOCK_WRITE = 0x28,
};

struct tla2528_bus_api {
	bool (*is_ready)(const struct device *dev);
	int (*write)(const struct device *dev, enum tla2528_opcodes opcode, enum tla2528_reg reg,
		     uint8_t data);
	int (*read_reg)(const struct device *dev, enum tla2528_reg reg, uint8_t *data);
	int (*start_conversion)(const struct device *dev);
	int (*read_adc_data)(const struct device *dev, uint16_t *data);
};

struct mfd_tla2528_config {
	union {
#if DT_HAS_COMPAT_STATUS_OKAY(ti_tla2528)
		struct i2c_dt_spec i2c;
#endif
#if DT_HAS_COMPAT_STATUS_OKAY(ti_ads7038)
		struct spi_dt_spec spi;
#endif
	};
	const struct tla2528_bus_api *api;
};

struct mfd_tla2528_data {
	struct k_mutex lock;
#if DT_HAS_COMPAT_STATUS_OKAY(ti_ads7038)
	/* OSR_CFG oversampling ratio, followed from the writes to it */
	uint8_t osr;
	/* start and length of the last conversion that may still be running */
	uint32_t conversion_start;
	uint32_t conversion_us;
#endif
};

#if DT_HAS_COMPAT_STATUS_OKAY(ti_tla2528)
static int tla2528_i2c_write(const struct device *dev, enum tla2528_opcodes opcode,
			     enum tla2528_reg reg, uint8_t data)
{
	const struct mfd_tla2528_config *conf = dev->config;
	const uint8_t buf[] = {opcode, reg, data};

	return i2c_write_dt(&conf->i2c, buf, sizeof(buf));
}

static int tla2528_i2c_read_reg(const struct device *dev, enum tla2528_reg reg, uint8_t *data)
{
	const struct mfd_tla2528_config *conf = dev->config;
	const uint8_t write_buf[] = {SINGLE_REG_READ, reg};

	return i2c_write_read_dt(&conf->i2c, write_buf, sizeof(write_buf), data, 1);
}

static int tla2528_i2c_start_conversion(const struct device *dev)
{
	return tla2528_i2c_write(dev, SET_BIT, TLA2528_GENERAL_CFG, TLA2528_CNVST);
}

static int tla2528_i2c_read_adc_data(const struct device *dev, uint16_t *data)
{
	const struct mfd_tla2528_config *conf = dev->config;
	int ret;
	uint8_t raw[2];

	ret = i2c_read_dt(&conf->i2c, raw, sizeof(raw));
	if (ret >= 0) {
		*data = sys_get_be16(raw);
	}

	return ret;
}

static bool tla2528_i2c_is_ready(const struct device *dev)
{
	const struct mfd_tla2528_config *conf = dev->config;

	return i2c_is_ready_dt(&conf->i2c);
}

static const struct tla2528_bus_api tla2528_i2c_api = {
	.is_ready = tla2528_i2c_is_ready,
	.write = tla2528_i2c_write,
	.read_reg = tla2528_i2c_read_reg,
	.start_conversion = tla2528_i2c_start_conversion,
	.read_adc_data = tla2528_i2c_read_adc_data,
};
#endif /* DT_HAS_COMPAT_STATUS_OKAY(ti_tla2528) */

#if DT_HAS_COMPAT_STATUS_OKAY(ti_ads7038)
/*
 * Every SPI frame is a command: the device decodes it on the CS rising edge,
 * which also starts a conversion, with the oversampling ratio in effect before
 * the frame. Register read data and conversion results come out at the start
 * of the following frame.
 *
 * Register accesses work at any time. A CS rising edge while a conversion or an
 * averaging runs, though, does not start a conversion, and the data frame then
 * returns the previous result: the datasheet does not say so, but this was
 * observed on the ADS7038. So a conversion is only started, and its result only
 * read, once the last conversion that a frame may have started is over.
 */
static uint32_t tla2528_spi_conversion_left_us(const struct mfd_tla2528_data *data)
{
	const uint32_t cycles = k_cycle_get_32() - data->conversion_start;
	/*
	 * Both cycle counts are rounded down, so their difference can be one cycle more
	 * than the time passed. Subtract that cycle, so that a wait is never cut short.
	 */
	const uint32_t elapsed = k_cyc_to_us_floor32(cycles > 0U ? cycles - 1U : 0U);

	return elapsed < data->conversion_us ? data->conversion_us - elapsed : 0U;
}

static void tla2528_spi_wait_conversion(const struct device *dev)
{
	const uint32_t left = tla2528_spi_conversion_left_us(dev->data);

	if (left > 0U) {
		k_busy_wait(left);
	}
}

static int tla2528_spi_transceive(const struct device *dev, const uint8_t *tx, uint8_t *rx,
				  size_t len)
{
	const struct mfd_tla2528_config *conf = dev->config;
	struct mfd_tla2528_data *data = dev->data;
	const struct spi_buf tx_buf = {.buf = (void *)tx, .len = len};
	const struct spi_buf_set tx_set = {.buffers = &tx_buf, .count = 1};
	const struct spi_buf rx_buf = {.buf = rx, .len = len};
	const struct spi_buf_set rx_set = {.buffers = &rx_buf, .count = 1};
	const uint32_t conversion_us = TLA2528_CONVERSION_TIME_US(data->osr);
	int ret;

	ret = spi_transceive_dt(&conf->spi, &tx_set, rx != NULL ? &rx_set : NULL);

	/* this frame may have started a conversion, unless one was still running */
	if (conversion_us >= tla2528_spi_conversion_left_us(data)) {
		data->conversion_start = k_cycle_get_32();
		data->conversion_us = conversion_us;
	}

	return ret;
}

static int tla2528_spi_write(const struct device *dev, enum tla2528_opcodes opcode,
			     enum tla2528_reg reg, uint8_t value)
{
	struct mfd_tla2528_data *data = dev->data;
	const uint8_t tx[] = {opcode, reg, value};
	int ret;

	if (reg == TLA2528_OSR_CFG) {
		/*
		 * If an OSR_CFG write lands just when an averaging ends, the device can
		 * ignore the next conversion start, so change the ratio only while idle.
		 * The write itself then starts a conversion with the previous ratio.
		 */
		tla2528_spi_wait_conversion(dev);
	}

	ret = tla2528_spi_transceive(dev, tx, NULL, sizeof(tx));
	if (ret < 0 || reg != TLA2528_OSR_CFG) {
		return ret;
	}

	/* follow the oversampling ratio, which sets the conversion time */
	switch (opcode) {
	case SINGLE_REG_WRITE:
		data->osr = value & TLA2528_OSR_CFG_OSR_MASK;
		break;
	case SET_BIT:
		data->osr |= value & TLA2528_OSR_CFG_OSR_MASK;
		break;
	case CLEAR_BIT:
		data->osr &= ~value & TLA2528_OSR_CFG_OSR_MASK;
		break;
	default:
		break;
	}

	return ret;
}

static int tla2528_spi_read_reg(const struct device *dev, enum tla2528_reg reg, uint8_t *data)
{
	const uint8_t tx[] = {SINGLE_REG_READ, reg, 0};
	const uint8_t nop[3] = {NOP};
	uint8_t rx[3];
	int ret;

	ret = tla2528_spi_transceive(dev, tx, NULL, sizeof(tx));
	if (ret < 0) {
		return ret;
	}

	ret = tla2528_spi_transceive(dev, nop, rx, sizeof(rx));
	if (ret >= 0) {
		*data = rx[0];
	}

	return ret;
}

/*
 * In manual mode, the frame that writes CHANNEL_SEL samples the previously
 * selected channel at its CS rising edge. A NOP frame afterwards samples the
 * new channel, and its result is read out in the frame after that.
 */
static int tla2528_spi_start_conversion(const struct device *dev)
{
	const uint8_t nop[3] = {NOP};

	tla2528_spi_wait_conversion(dev);

	return tla2528_spi_transceive(dev, nop, NULL, sizeof(nop));
}

static int tla2528_spi_read_adc_data(const struct device *dev, uint16_t *data)
{
	const uint8_t nop[2] = {NOP};
	uint8_t rx[2];
	int ret;

	/* the result is ready once the conversion, or the averaging, is over */
	tla2528_spi_wait_conversion(dev);

	ret = tla2528_spi_transceive(dev, nop, rx, sizeof(rx));
	if (ret >= 0) {
		*data = sys_get_be16(rx);
	}

	return ret;
}

static bool tla2528_spi_is_ready(const struct device *dev)
{
	const struct mfd_tla2528_config *conf = dev->config;

	return spi_is_ready_dt(&conf->spi);
}

static const struct tla2528_bus_api tla2528_spi_api = {
	.is_ready = tla2528_spi_is_ready,
	.write = tla2528_spi_write,
	.read_reg = tla2528_spi_read_reg,
	.start_conversion = tla2528_spi_start_conversion,
	.read_adc_data = tla2528_spi_read_adc_data,
};
#endif /* DT_HAS_COMPAT_STATUS_OKAY(ti_ads7038) */

/*
 * Every access holds the device lock: on SPI, a register read takes two frames
 * that must not be interleaved, and the conversion timing state is shared.
 */
static int tla2528_write(const struct device *dev, enum tla2528_opcodes opcode,
			 enum tla2528_reg reg, uint8_t value)
{
	const struct mfd_tla2528_config *conf = dev->config;
	struct mfd_tla2528_data *data = dev->data;
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = conf->api->write(dev, opcode, reg, value);
	k_mutex_unlock(&data->lock);

	return ret;
}

int tla2528_register_write(const struct device *dev, enum tla2528_reg reg, uint8_t data)
{
	return tla2528_write(dev, SINGLE_REG_WRITE, reg, data);
}

int tla2528_register_read(const struct device *dev, enum tla2528_reg reg, uint8_t *data)
{
	const struct mfd_tla2528_config *conf = dev->config;
	struct mfd_tla2528_data *mfd_data = dev->data;
	int ret;

	k_mutex_lock(&mfd_data->lock, K_FOREVER);
	ret = conf->api->read_reg(dev, reg, data);
	k_mutex_unlock(&mfd_data->lock);

	return ret;
}

int tla2528_register_set_bits(const struct device *dev, enum tla2528_reg reg, uint8_t bitmask)
{
	return tla2528_write(dev, SET_BIT, reg, bitmask);
}

int tla2528_register_clear_bits(const struct device *dev, enum tla2528_reg reg, uint8_t bitmask)
{
	return tla2528_write(dev, CLEAR_BIT, reg, bitmask);
}

int tla2528_start_conversion(const struct device *dev)
{
	const struct mfd_tla2528_config *conf = dev->config;
	struct mfd_tla2528_data *mfd_data = dev->data;
	int ret;

	k_mutex_lock(&mfd_data->lock, K_FOREVER);
	ret = conf->api->start_conversion(dev);
	k_mutex_unlock(&mfd_data->lock);

	return ret;
}

int tla2528_read_adc_data(const struct device *dev, uint16_t *data)
{
	const struct mfd_tla2528_config *conf = dev->config;
	struct mfd_tla2528_data *mfd_data = dev->data;
	int ret;

	k_mutex_lock(&mfd_data->lock, K_FOREVER);
	ret = conf->api->read_adc_data(dev, data);
	k_mutex_unlock(&mfd_data->lock);

	return ret;
}

struct k_mutex *tla2528_get_lock(const struct device *dev)
{
	struct mfd_tla2528_data *data = dev->data;

	return &data->lock;
}

static int tla2528_init(const struct device *dev)
{
	const struct mfd_tla2528_config *conf = dev->config;
	struct mfd_tla2528_data *data = dev->data;
	uint8_t status;
	int ret;

	ret = k_mutex_init(&data->lock);
	if (ret != 0) {
		return ret;
	}

	if (!conf->api->is_ready(dev)) {
		LOG_ERR("bus not ready");
		return -ENODEV;
	}

	/*
	 * The device keeps its configuration across a host reset when its supply stays
	 * up, so reset it to bring all registers to their defaults.
	 */
	ret = tla2528_register_write(dev, TLA2528_GENERAL_CFG, TLA2528_RST);
	if (ret != 0) {
		LOG_ERR("failed to reset device, %d", ret);
		return ret;
	}

	k_msleep(TLA2528_RESET_TIME_MS);

	ret = tla2528_register_read(dev, TLA2528_SYSTEM_STATUS, &status);
	if (ret != 0) {
		LOG_ERR("failed to read system status, %d", ret);
		return ret;
	}

	if ((status & TLA2528_SYSTEM_STATUS_RSVD) == 0U || status == UINT8_MAX) {
		LOG_ERR("unexpected system status 0x%02x, device not responding", status);
		return -EIO;
	}

	LOG_DBG("system status after reset 0x%02x", status);

	return 0;
}

#define DT_DRV_COMPAT ti_tla2528

#define MFD_TLA2528_I2C_INST_DEFINE(n)                                                             \
	static const struct mfd_tla2528_config config_i2c_##n = {                                  \
		.i2c = I2C_DT_SPEC_INST_GET(n),                                                    \
		.api = &tla2528_i2c_api,                                                           \
	};                                                                                         \
	static struct mfd_tla2528_data data_i2c_##n;                                               \
	DEVICE_DT_INST_DEFINE(n, tla2528_init, NULL, &data_i2c_##n, &config_i2c_##n, POST_KERNEL,  \
			      CONFIG_MFD_TLA2528_INIT_PRIO, NULL);

DT_INST_FOREACH_STATUS_OKAY(MFD_TLA2528_I2C_INST_DEFINE)

#undef DT_DRV_COMPAT
#define DT_DRV_COMPAT ti_ads7038

#define MFD_TLA2528_SPI_INST_DEFINE(n)                                                             \
	static const struct mfd_tla2528_config config_spi_##n = {                                  \
		.spi = SPI_DT_SPEC_INST_GET(n, SPI_OP_MODE_CONTROLLER | SPI_WORD_SET(8) |          \
						       SPI_TRANSFER_MSB),                          \
		.api = &tla2528_spi_api,                                                           \
	};                                                                                         \
	static struct mfd_tla2528_data data_spi_##n;                                               \
	DEVICE_DT_INST_DEFINE(n, tla2528_init, NULL, &data_spi_##n, &config_spi_##n, POST_KERNEL,  \
			      CONFIG_MFD_TLA2528_INIT_PRIO, NULL);

DT_INST_FOREACH_STATUS_OKAY(MFD_TLA2528_SPI_INST_DEFINE)
