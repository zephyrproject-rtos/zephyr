/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_SENSOR_INFINEON_TLE493D_W2B6_TLE493D_W2B6_H_
#define ZEPHYR_DRIVERS_SENSOR_INFINEON_TLE493D_W2B6_TLE493D_W2B6_H_

#include "tle493d_w2b6_regs.h"

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/kernel.h>
#include <zephyr/rtio/rtio.h>
#include <zephyr/sys/util.h>

#define TLE493D_W2B6_FRAME_SIZE (TLE493D_W2B6_REG_DIAG + 1U)

#define TLE493D_W2B6_MAGN_MILLI_GAUSS_PER_LSB 1300 /* 1.3 G/LSB */
#define TLE493D_W2B6_TEMP_RAW_AT_25C          1180 /* 1180 LSB */
#define TLE493D_W2B6_TEMP_MILLI_C_PER_LSB     240  /* 0.24 degC/LSB */
#define TLE493D_W2B6_TEMP_25C                 25   /* 25 degC */

struct tle493d_w2b6_config {
	struct i2c_dt_spec i2c;
	uint8_t sensitivity_mult;
#ifdef CONFIG_SENSOR_ASYNC_API
	struct rtio *rtio_ctx;
	struct rtio_iodev *rtio_iodev;
#endif
};

struct tle493d_w2b6_data {
	struct k_sem lock;
	uint8_t channels; /* fetched channels, see tle493d_w2b6_channel_mask() */
	uint8_t regs[TLE493D_W2B6_FRAME_SIZE];
};

struct tle493d_w2b6_encoded_data {
	uint64_t timestamp_ns;
	uint8_t sensitivity_mult;
	uint8_t channels; /* requested channels, see tle493d_w2b6_channel_mask() */
	uint8_t frame[TLE493D_W2B6_FRAME_SIZE];
} __packed;

int tle493d_w2b6_check_frame(const uint8_t frame[static TLE493D_W2B6_FRAME_SIZE]);

static inline int32_t
tle493d_w2b6_raw_from_frame(const uint8_t frame[static TLE493D_W2B6_FRAME_SIZE],
			    enum sensor_channel chan)
{
	uint32_t high_byte;  /* bits [11:4] */
	uint32_t low_nibble; /* bits [3:0] */

	switch (chan) {
	case SENSOR_CHAN_MAGN_X:
		high_byte = FIELD_GET(TLE493D_W2B6_BX_BXH_MASK, frame[TLE493D_W2B6_REG_BX]);
		low_nibble = FIELD_GET(TLE493D_W2B6_BX2_BXL_MASK, frame[TLE493D_W2B6_REG_BX2]);
		break;
	case SENSOR_CHAN_MAGN_Y:
		high_byte = FIELD_GET(TLE493D_W2B6_BY_BYH_MASK, frame[TLE493D_W2B6_REG_BY]);
		low_nibble = FIELD_GET(TLE493D_W2B6_BX2_BYL_MASK, frame[TLE493D_W2B6_REG_BX2]);
		break;
	case SENSOR_CHAN_MAGN_Z:
		high_byte = FIELD_GET(TLE493D_W2B6_BZ_BZH_MASK, frame[TLE493D_W2B6_REG_BZ]);
		low_nibble = FIELD_GET(TLE493D_W2B6_TEMP2_BZL_MASK, frame[TLE493D_W2B6_REG_TEMP2]);
		break;
	case SENSOR_CHAN_DIE_TEMP:
		high_byte = FIELD_GET(TLE493D_W2B6_TEMP_TEMPH_MASK, frame[TLE493D_W2B6_REG_TEMP]);
		/* Only temperature bits [3:2] are transmitted, bits [1:0] are zero */
		low_nibble = FIELD_GET(TLE493D_W2B6_TEMP2_TEMPL_MASK, frame[TLE493D_W2B6_REG_TEMP2])
			     << 2;
		break;
	default:
		__ASSERT_NO_MSG(false);
		return 0;
	}

	return sign_extend((high_byte << 4) | low_nibble, 11);
}

/* Channels covered by a request for chan, 0 if the driver does not support chan */
static inline uint8_t tle493d_w2b6_channel_mask(enum sensor_channel chan)
{
	switch (chan) {
	case SENSOR_CHAN_MAGN_X:
		return BIT(0);
	case SENSOR_CHAN_MAGN_Y:
		return BIT(1);
	case SENSOR_CHAN_MAGN_Z:
		return BIT(2);
	case SENSOR_CHAN_MAGN_XYZ:
		return BIT(0) | BIT(1) | BIT(2);
	case SENSOR_CHAN_DIE_TEMP:
		return BIT(3);
	case SENSOR_CHAN_ALL:
		return BIT_MASK(4);
	default:
		return 0U;
	}
}

/*
 * Returns 0 if chan can be read from a sample of the given channels, -ENOTSUP if the
 * driver cannot return chan and -ENODATA if chan was not requested.
 */
static inline int tle493d_w2b6_has_channel(uint8_t channels, enum sensor_channel chan)
{
	uint8_t mask = tle493d_w2b6_channel_mask(chan);

	if (chan == SENSOR_CHAN_ALL || mask == 0U) {
		return -ENOTSUP;
	}

	if ((channels & mask) != mask) {
		return -ENODATA;
	}

	return 0;
}

void tle493d_w2b6_submit(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe);
int tle493d_w2b6_get_decoder(const struct device *dev, const struct sensor_decoder_api **decoder);

#endif /* ZEPHYR_DRIVERS_SENSOR_INFINEON_TLE493D_W2B6_TLE493D_W2B6_H_ */
