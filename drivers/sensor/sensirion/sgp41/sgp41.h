/*
 * Copyright (c) 2026 Mahendra Sondagar <mahendra@dotcom.co.in>
 * Copyright (c) 2026 Parin Baudhanwala <parin.baudhanwala@dnkmail.in>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_SENSOR_SGP41_SGP41_H_
#define ZEPHYR_DRIVERS_SENSOR_SGP41_SGP41_H_

#include <zephyr/device.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/sensor/sgp41.h>
#include <zephyr/kernel.h>
#include <zephyr/rtio/rtio.h>
#include <zephyr/sys/atomic.h>

#define SGP41_CMD_CONDITIONING 0x2612
#define SGP41_CMD_MEASURE_RAW  0x2619
#define SGP41_CMD_SELF_TEST    0x280E
#define SGP41_CMD_GET_SERIAL   0x3682

/* idle mode after max. 0.6 ms from power-up */
#define SGP41_POWER_UP_WAIT_MS 1
/* maximum command execution times */
#define SGP41_SERIAL_WAIT_MS   1
#define SGP41_MEASURE_WAIT_MS  50
#define SGP41_SELFTEST_WAIT_MS 320

/* Conditioning must never exceed 10 s */
#define SGP41_CONDITIONING_MS   10000
/* Recommended sampling interval, assumed for the first command */
#define SGP41_NOMINAL_PERIOD_MS 1000

#define SGP41_CRC_POLY 0x31 /* CRC-8 polynomial (x^8 + x^5 + x^4 + 1) */
#define SGP41_CRC_INIT 0xFF /* CRC-8 initial value */

#define SGP41_DEFAULT_RH_TICKS 0x8000 /* 50 %RH: compensation disabled */
#define SGP41_DEFAULT_T_TICKS  0x6666 /* 25 degC: compensation disabled */

#define SGP41_RAW_SHIFT 16 /* Shift for 0..65535 raw ticks into Q31 */

/* command (2) + humidity word and CRC (3) + temperature word and CRC (3) */
#define SGP41_TX_MAX_LEN 8
/* three words with their CRC bytes (serial number) */
#define SGP41_RX_MAX_LEN 9

struct sgp41_encoded_data;

struct sgp41_config {
	struct i2c_dt_spec bus;   /* Used for the bus readiness check only */
	struct rtio *ctx;         /* RTIO context used for all bus transfers */
	struct rtio_iodev *iodev; /* I2C RTIO iodev of this instance */
	bool selftest;            /* Run on-chip self-test during init if true */
};

struct sgp41_data {
	struct sgp41_encoded_data *edata; /* Output frame of the request in flight */
	atomic_t busy;                    /* 1 while a request is in flight */
	atomic_t rh_ticks;                /* Humidity compensation input (ticks) */
	atomic_t t_ticks;                 /* Temperature compensation input (ticks) */
	int64_t cond_start_ms;            /* Uptime (ms) of the first command */
	int64_t last_submit_ms;           /* Uptime (ms) of the previous command */
	bool cond_started;                /* First command has been sent */
	bool cond_done;                   /* Conditioning finished, never repeat it */
	bool cmd_is_cond;                 /* Command in flight is a conditioning command */
	uint8_t tx[SGP41_TX_MAX_LEN];     /* Command buffer, valid until the transfer ends */
	uint8_t rx[SGP41_RX_MAX_LEN];     /* Response buffer, CRC bytes included */
	uint16_t legacy_voc;              /* Last raw VOC ticks */
	uint16_t legacy_nox;              /* Last raw NOx ticks */
	bool legacy_voc_valid;            /* legacy_voc holds a valid reading */
	bool legacy_nox_valid;            /* legacy_nox holds a valid reading */
};

/* Data written into the RTIO buffer by submit() and parsed by the decoder */
struct sgp41_encoded_data {
	uint64_t timestamp; /* Capture time in nanoseconds */
	uint16_t sraw_voc;  /* Raw VOC ticks, valid when has_voc == 1 */
	uint16_t sraw_nox;  /* Raw NOx ticks, valid when has_nox == 1 */
	uint8_t has_voc: 1; /* 1 = sraw_voc contains a valid reading */
	uint8_t has_nox: 1; /* 1 = sraw_nox contains a valid reading */
};

int sgp41_get_decoder(const struct device *dev, const struct sensor_decoder_api **api);

#endif /* ZEPHYR_DRIVERS_SENSOR_SGP41_SGP41_H_ */
