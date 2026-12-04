/*
 * Copyright (c) 2026 Pedro Ramos
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/sensor/energy_meter.h>
#include <zephyr/rtio/rtio.h>
#include <zephyr/shell/shell.h>
#include <zephyr/shell/shell_dummy.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#define LINE_A BIT(SENSOR_CHAN_IDX_PHASE_A)
#define LINE_B BIT(SENSOR_CHAN_IDX_PHASE_B)
#define LINE_C BIT(SENSOR_CHAN_IDX_PHASE_C)
#define LINE_N BIT(SENSOR_CHAN_IDX_NEUTRAL)
#define LINE_T BIT(SENSOR_CHAN_IDX_TOTAL)

/* Above 32 bits, to check that the shell prints the whole counter */
#define NATIVE_ENERGY_MWH 5000000000123ULL

/*
 * Meter that implements fetch and get only, read through the default decoder.
 */

static int32_t legacy_energy_mwh;

static int legacy_sample_fetch(const struct device *dev, enum sensor_channel chan)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(chan);

	return 0;
}

static int legacy_channel_get(const struct device *dev, enum sensor_channel chan,
			      struct sensor_value *val)
{
	ARG_UNUSED(dev);

	switch (chan) {
	case SENSOR_CHAN_CURRENT:
		*val = (struct sensor_value){.val1 = 5, .val2 = 0};
		return 0;
	case SENSOR_CHAN_VOLTAGE:
		*val = (struct sensor_value){.val1 = 230, .val2 = 500000};
		return 0;
	case SENSOR_CHAN_ACTIVE_ENERGY_IMPORT:
		*val = (struct sensor_value){.val1 = legacy_energy_mwh, .val2 = 0};
		return 0;
	default:
		return -ENOTSUP;
	}
}

static DEVICE_API(sensor, legacy_meter_api) = {
	.sample_fetch = legacy_sample_fetch,
	.channel_get = legacy_channel_get,
};

DEVICE_DEFINE(legacy_meter, "legacy_meter", NULL, NULL, NULL, NULL, POST_KERNEL,
	      CONFIG_SENSOR_INIT_PRIORITY, &legacy_meter_api);

/*
 * Meter with its own decoder, installed as three-phase three-wire: line-to-line voltages
 * on lines A and C, none on line B, and the energy on the total.
 */

struct native_frame {
	uint64_t timestamp_ns;
	int8_t shift;
	q31_t voltage_ll[2];
	uint64_t energy_mwh;
};

static bool native_has(struct sensor_chan_spec ch)
{
	uint8_t lines = sensor_ac_topology_lines(SENSOR_AC_TOPOLOGY_3P3W, ch.chan_type);

	return (ch.chan_type == SENSOR_CHAN_VOLTAGE_LL ||
		ch.chan_type == SENSOR_CHAN_ACTIVE_ENERGY_IMPORT) &&
	       ch.chan_idx <= SENSOR_CHAN_IDX_TOTAL && (lines & BIT(ch.chan_idx)) != 0;
}

static int native_get_frame_count(const uint8_t *buffer, struct sensor_chan_spec ch,
				  uint16_t *frame_count)
{
	ARG_UNUSED(buffer);

	if (!native_has(ch)) {
		return -ENOTSUP;
	}

	*frame_count = 1;
	return 0;
}

static int native_get_size_info(struct sensor_chan_spec ch, size_t *base_size, size_t *frame_size)
{
	if (ch.chan_type != SENSOR_CHAN_VOLTAGE_LL &&
	    ch.chan_type != SENSOR_CHAN_ACTIVE_ENERGY_IMPORT) {
		return -ENOTSUP;
	}

	return sensor_natively_supported_channel_size_info(ch, base_size, frame_size);
}

static int native_decode(const uint8_t *buffer, struct sensor_chan_spec ch, uint32_t *fit,
			 uint16_t max_count, void *data_out)
{
	const struct native_frame *frame = (const struct native_frame *)buffer;

	if (*fit != 0 || max_count < 1 || !native_has(ch)) {
		return 0;
	}

	if (ch.chan_type == SENSOR_CHAN_ACTIVE_ENERGY_IMPORT) {
		struct sensor_uint64_data *out = data_out;

		out->header.base_timestamp_ns = frame->timestamp_ns;
		out->header.reading_count = 1;
		out->readings[0].timestamp_delta = 0;
		out->readings[0].value = frame->energy_mwh;
	} else {
		struct sensor_q31_data *out = data_out;

		out->header.base_timestamp_ns = frame->timestamp_ns;
		out->header.reading_count = 1;
		out->shift = frame->shift;
		out->readings[0].timestamp_delta = 0;
		out->readings[0].value =
			frame->voltage_ll[ch.chan_idx == SENSOR_CHAN_IDX_PHASE_A ? 0 : 1];
	}

	*fit = 1;
	return 1;
}

static const struct sensor_decoder_api native_decoder = {
	.get_frame_count = native_get_frame_count,
	.get_size_info = native_get_size_info,
	.decode = native_decode,
};

static int native_get_decoder(const struct device *dev, const struct sensor_decoder_api **decoder)
{
	ARG_UNUSED(dev);

	*decoder = &native_decoder;
	return 0;
}

static void native_submit(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe)
{
	struct native_frame *frame;
	uint8_t *buf;
	uint32_t buf_len;
	int rc;

	ARG_UNUSED(dev);

	rc = rtio_sqe_rx_buf(iodev_sqe, sizeof(*frame), sizeof(*frame), &buf, &buf_len);
	if (rc != 0) {
		rtio_iodev_sqe_err(iodev_sqe, rc);
		return;
	}

	frame = (struct native_frame *)buf;
	frame->timestamp_ns = 0;
	/* 400 V between phases, with a shift of 9 */
	frame->shift = 9;
	frame->voltage_ll[0] = (q31_t)(400LL * (1LL << (31 - 9)));
	frame->voltage_ll[1] = (q31_t)(400LL * (1LL << (31 - 9)));
	frame->energy_mwh = NATIVE_ENERGY_MWH;

	rtio_iodev_sqe_ok(iodev_sqe, 0);
}

static DEVICE_API(sensor, native_meter_api) = {
	.get_decoder = native_get_decoder,
	.submit = native_submit,
};

DEVICE_DEFINE(native_meter, "native_meter", NULL, NULL, NULL, NULL, POST_KERNEL,
	      CONFIG_SENSOR_INIT_PRIORITY, &native_meter_api);

/*
 * Tests
 */

ZTEST(sensor_energy_meter, test_topology_lines)
{
	zassert_equal(sensor_ac_topology_lines(SENSOR_AC_TOPOLOGY_3P4W, SENSOR_CHAN_VOLTAGE),
		      LINE_A | LINE_B | LINE_C);
	zassert_equal(sensor_ac_topology_lines(SENSOR_AC_TOPOLOGY_3P4W, SENSOR_CHAN_CURRENT),
		      LINE_A | LINE_B | LINE_C | LINE_N);
	zassert_equal(sensor_ac_topology_lines(SENSOR_AC_TOPOLOGY_3P3W, SENSOR_CHAN_VOLTAGE), 0);
	zassert_equal(sensor_ac_topology_lines(SENSOR_AC_TOPOLOGY_3P3W, SENSOR_CHAN_VOLTAGE_LL),
		      LINE_A | LINE_C);
	zassert_equal(sensor_ac_topology_lines(SENSOR_AC_TOPOLOGY_3P3W, SENSOR_CHAN_CURRENT),
		      LINE_A | LINE_B | LINE_C);
	zassert_equal(
		sensor_ac_topology_lines(SENSOR_AC_TOPOLOGY_3P3W, SENSOR_CHAN_ACTIVE_ENERGY_IMPORT),
		LINE_A | LINE_C | LINE_T);
	zassert_equal(sensor_ac_topology_lines(SENSOR_AC_TOPOLOGY_1P2W, SENSOR_CHAN_CURRENT),
		      LINE_A | LINE_N);
	zassert_equal(sensor_ac_topology_lines(SENSOR_AC_TOPOLOGY_1P2W, SENSOR_CHAN_VOLTAGE_LL), 0);
	zassert_equal(sensor_ac_topology_lines(SENSOR_AC_TOPOLOGY_2P3W, SENSOR_CHAN_VOLTAGE_LL),
		      LINE_A);
	zassert_equal(sensor_ac_topology_lines(SENSOR_AC_TOPOLOGY_1P3W, SENSOR_CHAN_VOLTAGE_ANGLE),
		      LINE_B);
	zassert_equal(sensor_ac_topology_lines(SENSOR_AC_TOPOLOGY_2P3W, SENSOR_CHAN_POWER),
		      LINE_A | LINE_B | LINE_T);
	zassert_equal(sensor_ac_topology_lines(SENSOR_AC_TOPOLOGY_1P2W, SENSOR_CHAN_FREQUENCY),
		      LINE_T);
	zassert_equal(sensor_ac_topology_lines(SENSOR_AC_TOPOLOGY_3P4W, SENSOR_CHAN_AMBIENT_TEMP),
		      0);
	zassert_equal(sensor_ac_topology_lines((enum sensor_ac_topology)99, SENSOR_CHAN_VOLTAGE),
		      0);
}

static struct sensor_chan_spec legacy_channels[] = {
	{SENSOR_CHAN_CURRENT, 0},
	{SENSOR_CHAN_ACTIVE_ENERGY_IMPORT, 0},
	{SENSOR_CHAN_VOLTAGE, 0},
};

static struct sensor_read_config legacy_read_config = {
	.sensor = DEVICE_GET(legacy_meter),
	.is_streaming = false,
	.channels = legacy_channels,
	.count = ARRAY_SIZE(legacy_channels),
	.max = ARRAY_SIZE(legacy_channels),
};

RTIO_IODEV_DEFINE(legacy_iodev, &__sensor_iodev_api, &legacy_read_config);
RTIO_DEFINE(legacy_ctx, 1, 1);

static void legacy_read(uint8_t *buf, size_t len)
{
	zassert_ok(sensor_read(&legacy_iodev, &legacy_ctx, buf, len));
}

ZTEST(sensor_energy_meter, test_default_decoder_energy)
{
	static const struct sensor_chan_spec energy = {SENSOR_CHAN_ACTIVE_ENERGY_IMPORT, 0};
	static const struct sensor_chan_spec current = {SENSOR_CHAN_CURRENT, 0};
	static const struct sensor_chan_spec voltage = {SENSOR_CHAN_VOLTAGE, 0};
	const struct sensor_decoder_api *decoder;
	struct sensor_uint64_data energy_data;
	struct sensor_q31_data q31_data;
	uint8_t buf[128];
	size_t base_size;
	size_t frame_size;
	uint16_t frame_count;
	uint32_t fit;

	/* Needs 22 bits: in the shift of the frame, it would cost the other values theirs */
	legacy_energy_mwh = 3000000;
	legacy_read(buf, sizeof(buf));
	zassert_ok(sensor_get_decoder(DEVICE_GET(legacy_meter), &decoder));

	zassert_ok(decoder->get_size_info(energy, &base_size, &frame_size));
	zassert_equal(base_size, sizeof(struct sensor_uint64_data));
	zassert_equal(frame_size, sizeof(struct sensor_uint64_sample_data));

	zassert_ok(decoder->get_frame_count(buf, energy, &frame_count));
	zassert_equal(frame_count, 1);
	fit = 0;
	zassert_equal(decoder->decode(buf, energy, &fit, 1, &energy_data), 1);
	zassert_equal(energy_data.readings[0].value, 3000000);

	/*
	 * The shift fits the voltage, read after the energy and the current: 230.5 V needs
	 * 8 bits. Raising the shift from 3 for the current did not touch the energy.
	 */
	fit = 0;
	zassert_equal(decoder->decode(buf, voltage, &fit, 1, &q31_data), 1);
	zassert_equal(q31_data.shift, 8);
	fit = 0;
	zassert_equal(decoder->decode(buf, current, &fit, 1, &q31_data), 1);
	zassert_equal(q31_data.shift, 8);
	zassert_equal(q31_data.readings[0].value, 5 << (31 - 8));
}

ZTEST(sensor_energy_meter, test_default_decoder_negative_energy)
{
	static const struct sensor_chan_spec energy = {SENSOR_CHAN_ACTIVE_ENERGY_IMPORT, 0};
	static const struct sensor_chan_spec voltage = {SENSOR_CHAN_VOLTAGE, 0};
	const struct sensor_decoder_api *decoder;
	uint8_t buf[128];
	uint16_t frame_count;

	legacy_energy_mwh = -1;
	legacy_read(buf, sizeof(buf));
	zassert_ok(sensor_get_decoder(DEVICE_GET(legacy_meter), &decoder));

	zassert_equal(decoder->get_frame_count(buf, energy, &frame_count), -ENOTSUP);
	zassert_ok(decoder->get_frame_count(buf, voltage, &frame_count));
}

ZTEST(sensor_energy_meter, test_shell_lines_and_counter)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();
	const char *out;
	size_t len;

	shell_backend_dummy_clear_output(sh);
	zassert_ok(
		shell_execute_cmd(sh, "sensor get native_meter voltage_ll active_energy_import"));
	out = shell_backend_dummy_get_output(sh, &len);

	/* Line C is printed although line B, before it, has no value */
	zassert_not_null(strstr(out, "(voltage_ll) index=0 "), "%s", out);
	zassert_is_null(strstr(out, "(voltage_ll) index=1 "), "%s", out);
	zassert_not_null(strstr(out, "(voltage_ll) index=2 "), "%s", out);
	zassert_not_null(strstr(out, "(active_energy_import) index=4 num_samples=1 "
				     "value=0ns (5000000000123)"),
			 "%s", out);
}

static void *sensor_energy_meter_setup(void)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();

	/* Wait for the initialization of the shell dummy backend */
	WAIT_FOR(shell_ready(sh), 20000, k_msleep(1));
	zassert_true(shell_ready(sh), "timed out waiting for dummy shell backend");

	return NULL;
}

ZTEST_SUITE(sensor_energy_meter, NULL, sensor_energy_meter_setup, NULL, NULL, NULL);
