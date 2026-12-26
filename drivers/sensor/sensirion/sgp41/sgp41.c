/*
 * Copyright (c) 2026 Mahendra Sondagar <mahendra@dotcom.co.in>
 * Copyright (c) 2026 Parin Baudhanwala <parin.baudhanwala@dnkmail.in>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT sensirion_sgp41

#include "sgp41.h"
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(SGP41, CONFIG_SENSOR_LOG_LEVEL);

/* CRC-8 of a 16-bit word */
static uint8_t sgp41_crc(uint16_t v)
{
	uint8_t b[2];

	sys_put_be16(v, b);
	return crc8(b, 2, SGP41_CRC_POLY, SGP41_CRC_INIT, false);
}

/* Check the CRC of n received words and extract them into w */
static int sgp41_parse_words(const uint8_t *rx, uint16_t *w, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		w[i] = sys_get_be16(&rx[i * 3]);
		if (sgp41_crc(w[i]) != rx[i * 3 + 2]) {
			return -EIO;
		}
	}
	return 0;
}

/*
 * Queue "write command, wait, read response" as one RTIO chain. The wait is an
 * RTIO delay, so no thread or work item is blocked while the sensor measures.
 * The read SQE is returned in @a last so that the caller can chain more SQEs.
 * Returns the number of queued SQEs or a negative errno.
 */
static int sgp41_prep_cmd(const struct device *dev, uint16_t cmd, bool with_params, uint16_t rh,
			  uint16_t t, uint32_t wait_ms, size_t words, struct rtio_sqe **last)
{
	const struct sgp41_config *cfg = dev->config;
	struct sgp41_data *data = dev->data;
	struct rtio_sqe *write_sqe = rtio_sqe_acquire(cfg->ctx);
	struct rtio_sqe *delay_sqe = rtio_sqe_acquire(cfg->ctx);
	struct rtio_sqe *read_sqe = rtio_sqe_acquire(cfg->ctx);
	size_t tx_len = 2;

	if (write_sqe == NULL || delay_sqe == NULL || read_sqe == NULL) {
		rtio_sqe_drop_all(cfg->ctx);
		return -ENOMEM;
	}

	sys_put_be16(cmd, data->tx);
	if (with_params) {
		sys_put_be16(rh, &data->tx[2]);
		data->tx[4] = sgp41_crc(rh);
		sys_put_be16(t, &data->tx[5]);
		data->tx[7] = sgp41_crc(t);
		tx_len = SGP41_TX_MAX_LEN;
	}

	rtio_sqe_prep_write(write_sqe, cfg->iodev, RTIO_PRIO_NORM, data->tx, tx_len, NULL);
	write_sqe->flags |= RTIO_SQE_CHAINED;
	write_sqe->iodev_flags |= RTIO_IODEV_I2C_STOP;

	rtio_sqe_prep_delay(delay_sqe, K_MSEC(wait_ms), NULL);
	delay_sqe->flags |= RTIO_SQE_CHAINED;

	rtio_sqe_prep_read(read_sqe, cfg->iodev, RTIO_PRIO_NORM, data->rx, words * 3, NULL);
	read_sqe->iodev_flags |= RTIO_IODEV_I2C_STOP;

	if (last != NULL) {
		*last = read_sqe;
	}
	return 3;
}

/* Blocking command, only used during init */
static int sgp41_xfer_sync(const struct device *dev, uint16_t cmd, uint32_t wait_ms, uint16_t *w,
			   size_t words)
{
	const struct sgp41_config *cfg = dev->config;
	struct sgp41_data *data = dev->data;
	struct rtio_cqe *cqe;
	int err = 0;
	int ret;

	ret = sgp41_prep_cmd(dev, cmd, false, 0, 0, wait_ms, words, NULL);
	if (ret < 0) {
		return ret;
	}

	ret = rtio_submit(cfg->ctx, ret);
	if (ret != 0) {
		return ret;
	}

	do {
		cqe = rtio_cqe_consume(cfg->ctx);
		if (cqe != NULL) {
			if (err == 0) {
				err = cqe->result;
			}
			rtio_cqe_release(cfg->ctx, cqe);
		}
	} while (cqe != NULL);

	if (err != 0) {
		return err;
	}

	return sgp41_parse_words(data->rx, w, words);
}

static int sgp41_selftest(const struct device *dev)
{
	uint16_t res;
	int rc = sgp41_xfer_sync(dev, SGP41_CMD_SELF_TEST, SGP41_SELFTEST_WAIT_MS, &res, 1);

	if (rc < 0) {
		return rc;
	}
	/* Bit 0 = VOC pixel fail, bit 1 = NOx pixel fail; bits 2..3 are ignored */
	return (res & 0x03) ? -EIO : 0;
}

/* Runs when the whole chain (write, delay, read) has finished */
static void sgp41_complete(struct rtio *ctx, const struct rtio_sqe *sqe, int result, void *arg)
{
	const struct device *dev = arg;
	struct sgp41_data *data = dev->data;
	struct rtio_iodev_sqe *iodev_sqe = sqe->userdata;
	struct sgp41_encoded_data *edata = data->edata;
	const bool conditioning = data->cmd_is_cond;
	struct rtio_cqe *cqe;
	uint16_t w[2] = {0};
	int err = 0;

	ARG_UNUSED(result);

	/* Keep the first error, later ones are only -ECANCELED fallout */
	do {
		cqe = rtio_cqe_consume(ctx);
		if (cqe != NULL) {
			if (err == 0) {
				err = cqe->result;
			}
			rtio_cqe_release(ctx, cqe);
		}
	} while (cqe != NULL);

	if (err == 0) {
		/* Conditioning returns only SRAW_VOC, a measurement returns VOC and NOx */
		err = sgp41_parse_words(data->rx, w, conditioning ? 1 : 2);
	}
	if (err != 0) {
		LOG_ERR("Result read failed: %d", err);
	} else {
		edata->timestamp = k_ticks_to_ns_floor64(k_uptime_ticks());
		edata->sraw_voc = w[0];
		edata->has_voc = 1;
		if (!conditioning) {
			edata->sraw_nox = w[1];
			edata->has_nox = 1;
		}
	}

	/*
	 * Release the driver BEFORE completing the request: completion may let
	 * the application submit the next read immediately.
	 */
	atomic_clear(&data->busy);

	if (err != 0) {
		rtio_iodev_sqe_err(iodev_sqe, err);
	} else {
		rtio_iodev_sqe_ok(iodev_sqe, 0);
	}
}

/*
 * Decide whether the next command is conditioning or a measurement.
 * Conditioning must never last longer than 10 s, and the heater stays in
 * conditioning until the next command arrives. Only condition while the next
 * command (expected after the same interval as the previous one) still falls
 * inside the 10 s window, and never condition again after.
 * Shared by the RTIO path and the legacy sample_fetch() path.
 */
static uint16_t sgp41_pick_cmd(struct sgp41_data *data)
{
	int64_t now = k_uptime_get();
	int64_t interval;

	if (!data->cond_started) {
		data->cond_started = true;
		data->cond_start_ms = now;
		interval = SGP41_NOMINAL_PERIOD_MS;
	} else {
		interval = now - data->last_submit_ms;
	}
	data->last_submit_ms = now;

	if (!data->cond_done && ((now - data->cond_start_ms) + interval) > SGP41_CONDITIONING_MS) {
		data->cond_done = true;
	}
	data->cmd_is_cond = !data->cond_done;

	return data->cmd_is_cond ? SGP41_CMD_CONDITIONING : SGP41_CMD_MEASURE_RAW;
}

static void sgp41_submit(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe)
{
	const struct sgp41_config *dev_cfg = dev->config;
	struct sgp41_data *data = dev->data;
	const struct sensor_read_config *cfg = iodev_sqe->sqe.iodev->data;
	struct sgp41_encoded_data *edata;
	struct rtio_sqe *read_sqe;
	struct rtio_sqe *complete_sqe;
	uint8_t *buf;
	uint32_t buf_len;
	uint16_t cmd;
	int ret;

	if (cfg->is_streaming) {
		LOG_ERR("Streaming not supported");
		rtio_iodev_sqe_err(iodev_sqe, -ENOTSUP);
		return;
	}
	for (size_t i = 0; i < cfg->count; i++) {
		uint16_t t = cfg->channels[i].chan_type;

		if (t != SENSOR_CHAN_SGP41_VOC_RAW && t != SENSOR_CHAN_SGP41_NOX_RAW) {
			LOG_ERR("Unsupported channel %u", t);
			rtio_iodev_sqe_err(iodev_sqe, -ENOTSUP);
			return;
		}
	}
	if (!atomic_cas(&data->busy, 0, 1)) {
		rtio_iodev_sqe_err(iodev_sqe, -EBUSY);
		return;
	}

	ret = rtio_sqe_rx_buf(iodev_sqe, sizeof(*edata), sizeof(*edata), &buf, &buf_len);
	if (ret != 0) {
		LOG_ERR("Failed to get a read buffer of size %zu", sizeof(*edata));
		atomic_clear(&data->busy);
		rtio_iodev_sqe_err(iodev_sqe, ret);
		return;
	}
	edata = (struct sgp41_encoded_data *)buf;
	memset(edata, 0, sizeof(*edata));
	data->edata = edata;
	cmd = sgp41_pick_cmd(data);

	ret = sgp41_prep_cmd(dev, cmd, true, (uint16_t)atomic_get(&data->rh_ticks),
			     (uint16_t)atomic_get(&data->t_ticks), SGP41_MEASURE_WAIT_MS,
			     data->cmd_is_cond ? 1 : 2, &read_sqe);
	if (ret < 0) {
		LOG_ERR("Failed to prepare command 0x%04x: %d", cmd, ret);
		goto err;
	}
	read_sqe->flags |= RTIO_SQE_CHAINED;

	complete_sqe = rtio_sqe_acquire(dev_cfg->ctx);
	if (complete_sqe == NULL) {
		rtio_sqe_drop_all(dev_cfg->ctx);
		ret = -ENOMEM;
		goto err;
	}
	rtio_sqe_prep_callback_no_cqe(complete_sqe, sgp41_complete, (void *)dev, iodev_sqe);

	rtio_submit(dev_cfg->ctx, 0);
	return;

err:
	atomic_clear(&data->busy);
	rtio_iodev_sqe_err(iodev_sqe, ret);
}

/* The channel argument is ignored, both attributes act on the whole sensor */
static int sgp41_attr_set(const struct device *dev, enum sensor_channel chan,
			  enum sensor_attribute attr, const struct sensor_value *val)
{
	struct sgp41_data *data = dev->data;
	int64_t milli = sensor_value_to_milli(val);

	ARG_UNUSED(chan);

	switch ((int)attr) {
	case SENSOR_ATTR_SGP41_HUMIDITY:
		/* ticks = %RH * 65535 / 100 */
		milli = CLAMP(milli, 0, 100000);
		atomic_set(&data->rh_ticks, (atomic_val_t)((milli * 65535 + 50000) / 100000));
		return 0;
	case SENSOR_ATTR_SGP41_TEMPERATURE:
		/* ticks = (degC + 45) * 65535 / 175 */
		milli = CLAMP(milli, -45000, 130000);
		atomic_set(&data->t_ticks,
			   (atomic_val_t)(((milli + 45000) * 65535 + 87500) / 175000));
		return 0;
	default:
		return -ENOTSUP;
	}
}

static int sgp41_sample_fetch(const struct device *dev, enum sensor_channel chan)
{
	const struct sgp41_config *cfg = dev->config;
	struct sgp41_data *data = dev->data;
	uint16_t w[2] = {0};
	uint16_t cmd;
	size_t words;
	int rc;

	if (chan != SENSOR_CHAN_ALL && (int)chan != SENSOR_CHAN_SGP41_VOC_RAW &&
	    (int)chan != SENSOR_CHAN_SGP41_NOX_RAW) {
		return -ENOTSUP;
	}

	if (!atomic_cas(&data->busy, 0, 1)) {
		return -EBUSY;
	}

	cmd = sgp41_pick_cmd(data);
	words = data->cmd_is_cond ? 1 : 2;

	/* command + humidity and temperature compensation words (with CRC) */
	sys_put_be16(cmd, data->tx);
	sys_put_be16((uint16_t)atomic_get(&data->rh_ticks), &data->tx[2]);
	data->tx[4] = sgp41_crc((uint16_t)atomic_get(&data->rh_ticks));
	sys_put_be16((uint16_t)atomic_get(&data->t_ticks), &data->tx[5]);
	data->tx[7] = sgp41_crc((uint16_t)atomic_get(&data->t_ticks));

	rc = i2c_write_dt(&cfg->bus, data->tx, SGP41_TX_MAX_LEN);
	if (rc < 0) {
		LOG_ERR("Command write failed: %d", rc);
		goto out;
	}

	k_msleep(SGP41_MEASURE_WAIT_MS);

	rc = i2c_read_dt(&cfg->bus, data->rx, words * 3);
	if (rc < 0) {
		LOG_ERR("Result read failed: %d", rc);
		goto out;
	}

	rc = sgp41_parse_words(data->rx, w, words);
	if (rc < 0) {
		LOG_ERR("CRC error in result");
		goto out;
	}

	data->legacy_voc = w[0];
	data->legacy_voc_valid = true;
	/* Conditioning returns only SRAW_VOC, NOx is not valid yet */
	if (words == 2) {
		data->legacy_nox = w[1];
		data->legacy_nox_valid = true;
	} else {
		data->legacy_nox_valid = false;
	}

out:
	atomic_clear(&data->busy);
	return rc;
}

static int sgp41_channel_get(const struct device *dev, enum sensor_channel chan,
			     struct sensor_value *val)
{
	struct sgp41_data *data = dev->data;

	switch ((int)chan) {
	case SENSOR_CHAN_SGP41_VOC_RAW:
		if (!data->legacy_voc_valid) {
			return -ENODATA;
		}
		val->val1 = data->legacy_voc;
		val->val2 = 0;
		return 0;
	case SENSOR_CHAN_SGP41_NOX_RAW:
		if (!data->legacy_nox_valid) {
			return -ENODATA;
		}
		val->val1 = data->legacy_nox;
		val->val2 = 0;
		return 0;
	default:
		return -ENOTSUP;
	}
}

static int sgp41_init(const struct device *dev)
{
	const struct sgp41_config *cfg = dev->config;
	struct sgp41_data *data = dev->data;
	uint16_t serial[3];
	int rc;

	atomic_clear(&data->busy);
	atomic_set(&data->rh_ticks, SGP41_DEFAULT_RH_TICKS);
	atomic_set(&data->t_ticks, SGP41_DEFAULT_T_TICKS);
	data->cond_started = false;
	data->cond_done = false;
	data->cmd_is_cond = false;
	data->legacy_voc_valid = false;
	data->legacy_nox_valid = false;

	if (!i2c_is_ready_dt(&cfg->bus)) {
		LOG_ERR("I2C bus not ready");
		return -ENODEV;
	}

	k_sleep(K_MSEC(SGP41_POWER_UP_WAIT_MS));

	/* Reading the serial number also proves that the sensor responds */
	rc = sgp41_xfer_sync(dev, SGP41_CMD_GET_SERIAL, SGP41_SERIAL_WAIT_MS, serial, 3);
	if (rc < 0) {
		LOG_ERR("Sensor does not respond: %d", rc);
		return rc;
	}
	LOG_DBG("Serial number: %04x%04x%04x", serial[0], serial[1], serial[2]);

	if (cfg->selftest) {
		rc = sgp41_selftest(dev);
		if (rc < 0) {
			LOG_ERR("Selftest failed: %d", rc);
			return rc;
		}
		LOG_DBG("Selftest succeeded");
	}

	return 0;
}

static DEVICE_API(sensor, sgp41_api) = {
	.attr_set = sgp41_attr_set,
	.sample_fetch = sgp41_sample_fetch,
	.channel_get = sgp41_channel_get,
	.submit = sgp41_submit,
	.get_decoder = sgp41_get_decoder,
};

#define SGP41_INIT(n)                                                                              \
	RTIO_DEFINE(sgp41_rtio_ctx_##n, 8, 8);                                                     \
	I2C_DT_IODEV_DEFINE(sgp41_iodev_##n, DT_DRV_INST(n));                                      \
	static struct sgp41_data sgp41_data_##n;                                                   \
	static const struct sgp41_config sgp41_config_##n = {                                      \
		.bus = I2C_DT_SPEC_INST_GET(n),                                                    \
		.ctx = &sgp41_rtio_ctx_##n,                                                        \
		.iodev = &sgp41_iodev_##n,                                                         \
		.selftest = DT_INST_PROP(n, enable_selftest),                                      \
	};                                                                                         \
	SENSOR_DEVICE_DT_INST_DEFINE(n, sgp41_init, NULL, &sgp41_data_##n, &sgp41_config_##n,      \
				     POST_KERNEL, CONFIG_SENSOR_INIT_PRIORITY, &sgp41_api);

DT_INST_FOREACH_STATUS_OKAY(SGP41_INIT)
