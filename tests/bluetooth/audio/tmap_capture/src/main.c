/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <lc3.h>

#include <zephyr/bluetooth/audio/lc3.h>
#include <zephyr/drivers/i2s.h>
#include <zephyr/ztest.h>

#include <audio_capture.h>
#include <pcm_sink.h>

static struct sample_bt_audio_pcm_sink_cfg configured_sink;
static int sink_configure_result;
static uint32_t sink_configure_calls;

#define PCM_SAMPLES 480U

static struct i2s_config input_cfg;
K_MSGQ_DEFINE_STATIC(input_blocks, sizeof(void *), 1, sizeof(void *));
static K_SEM_DEFINE(frame_sent, 0, 1);
static K_SEM_DEFINE(restarted, 0, 1);
static enum { RX_RUNNING, RX_PREPARED, RX_START_FAILED } rx_state;
static uint8_t sent_frame[AUDIO_CAPTURE_MAX_OCTETS];
static size_t sent_size;
static uint16_t sent_seq;
static struct bt_bap_stream *sent_stream;

/* Feed the real capture thread from a queue instead of a host audio device. */
static int test_i2s_configure(const struct device *dev, enum i2s_dir dir,
			      const struct i2s_config *cfg)
{
	ARG_UNUSED(dev);
	zassert_equal(dir, I2S_DIR_RX);
	input_cfg = *cfg;
	return 0;
}

static int test_i2s_trigger(const struct device *dev, enum i2s_dir dir,
			    enum i2s_trigger_cmd cmd)
{
	ARG_UNUSED(dev);
	zassert_equal(dir, I2S_DIR_RX);
	if (cmd == I2S_TRIGGER_PREPARE) {
		zassert_equal(rx_state, RX_RUNNING);
		rx_state = RX_PREPARED;
		return 0;
	}

	zassert_equal(cmd, I2S_TRIGGER_START);
	if (rx_state == RX_PREPARED) {
		rx_state = RX_START_FAILED;
		return -ENOMEM;
	}
	if (rx_state == RX_START_FAILED) {
		rx_state = RX_RUNNING;
		k_sem_give(&restarted);
	}
	return 0;
}

static int test_i2s_read(const struct device *dev, void **block, size_t *size)
{
	ARG_UNUSED(dev);
	int err = k_msgq_get(&input_blocks, block, K_FOREVER);

	*size = input_cfg.block_size;
	return (err == 0 && *block == NULL) ? -EIO : err;
}

static DEVICE_API(i2s, test_i2s_api) = {
	.configure = test_i2s_configure,
	.trigger = test_i2s_trigger,
	.read = test_i2s_read,
};

DEVICE_DT_DEFINE(DT_ALIAS(i2s_rx0), NULL, NULL, NULL, NULL, POST_KERNEL,
		 CONFIG_I2S_INIT_PRIORITY, &test_i2s_api);

int __wrap_bt_bap_stream_send(struct bt_bap_stream *stream, struct net_buf *buf,
			     uint16_t seq_num)
{
	zassert_true(buf->len <= sizeof(sent_frame));
	sent_stream = stream;
	sent_size = buf->len;
	sent_seq = seq_num;
	memcpy(sent_frame, buf->data, buf->len);
	net_buf_unref(buf);
	k_sem_give(&frame_sent);
	return 0;
}

/* Initialization error tests stop here, before reconfiguring the test I2S device. */
int sample_bt_audio_pcm_sink_configure(const struct sample_bt_audio_pcm_sink_cfg *cfg)
{
	configured_sink = *cfg;
	sink_configure_calls++;
	return sink_configure_result;
}

ZTEST(tmap_capture, test_init_shared_format)
{
	sink_configure_result = -ECANCELED;
	zassert_equal(sample_bt_audio_capture_init(), -ECANCELED);
	zassert_equal(sink_configure_calls, 1U);
	zassert_equal(configured_sink.sample_rate_hz, 48000U);
	zassert_equal(configured_sink.frame_duration_us, 10000U);
	zassert_equal(configured_sink.channels, 2U);
	zassert_equal(configured_sink.bits, 16U);
	zassert_equal(configured_sink.block_bytes, 1920U);
}

ZTEST(tmap_capture, test_init_reject_changed_shared_format)
{
	sink_configure_result = -EBUSY;
	zassert_equal(sample_bt_audio_capture_init(), -EBUSY);
	zassert_equal(sink_configure_calls, 1U);
}

static struct bt_audio_codec_cfg capture_cfg(void)
{
	const struct bt_audio_codec_cfg cfg = BT_AUDIO_CODEC_LC3_CONFIG(
		BT_AUDIO_CODEC_CFG_FREQ_32KHZ, BT_AUDIO_CODEC_CFG_DURATION_10,
		BT_AUDIO_LOCATION_FRONT_RIGHT, 80U, 1U, BT_AUDIO_CONTEXT_TYPE_CONVERSATIONAL);

	return cfg;
}

ZTEST(tmap_capture, test_mono_configuration)
{
	struct bt_audio_codec_cfg cfg = capture_cfg();

	zassert_ok(sample_bt_audio_capture_configure(&cfg));
	zassert_true(bt_audio_codec_cfg_set_chan_allocation(
		&cfg, BT_AUDIO_LOCATION_MONO_AUDIO) > 0);
	zassert_ok(sample_bt_audio_capture_configure(&cfg));
}

ZTEST(tmap_capture, test_reject_stereo)
{
	struct bt_audio_codec_cfg cfg = capture_cfg();

	zassert_true(bt_audio_codec_cfg_set_chan_allocation(
		&cfg, BT_AUDIO_LOCATION_FRONT_LEFT | BT_AUDIO_LOCATION_FRONT_RIGHT) > 0);
	zassert_equal(sample_bt_audio_capture_configure(&cfg), -ENOTSUP);
}

ZTEST(tmap_capture, test_default_mono_allocation)
{
	struct bt_audio_codec_cfg cfg = capture_cfg();

	zassert_true(bt_audio_codec_cfg_unset_val(&cfg, BT_AUDIO_CODEC_CFG_CHAN_ALLOC) >= 0);
	zassert_ok(sample_bt_audio_capture_configure(&cfg));
}

ZTEST(tmap_capture, test_reject_codec)
{
	struct bt_audio_codec_cfg cfg = capture_cfg();

	cfg.id = BT_HCI_CODING_FORMAT_CVSD;
	zassert_equal(sample_bt_audio_capture_configure(&cfg), -ENOTSUP);
}

ZTEST(tmap_capture, test_16khz_configuration)
{
	struct bt_audio_codec_cfg cfg = capture_cfg();

	zassert_true(bt_audio_codec_cfg_set_freq(&cfg, BT_AUDIO_CODEC_CFG_FREQ_16KHZ) > 0);
	zassert_true(bt_audio_codec_cfg_set_octets_per_frame(&cfg, 40U) > 0);
	zassert_ok(sample_bt_audio_capture_configure(&cfg));
}

ZTEST(tmap_capture, test_advertised_frequencies)
{
	static const struct bt_audio_codec_cap cap =
		SAMPLE_BT_AUDIO_CAPTURE_CAP(BT_AUDIO_CONTEXT_TYPE_CONVERSATIONAL);
	struct bt_audio_codec_cfg cfg = capture_cfg();
	int frequencies = bt_audio_codec_cap_get_freq(&cap);

	zassert_true(frequencies > 0);
	for (uint8_t freq = BT_AUDIO_CODEC_CFG_FREQ_8KHZ; freq <= BT_AUDIO_CODEC_CFG_FREQ_48KHZ;
	     freq++) {
		bool advertised = ((uint32_t)frequencies & BIT(freq - 1U)) != 0U;

		zassert_true(bt_audio_codec_cfg_set_freq(&cfg, freq) > 0);
		zassert_equal(sample_bt_audio_capture_configure(&cfg), advertised ? 0 : -ENOTSUP,
			      "Frequency ID %u disagrees with source PAC", freq);
	}
}

ZTEST(tmap_capture, test_reject_duration)
{
	struct bt_audio_codec_cfg cfg = capture_cfg();

	zassert_true(bt_audio_codec_cfg_set_frame_dur(&cfg, BT_AUDIO_CODEC_CFG_DURATION_7_5) > 0);
	zassert_equal(sample_bt_audio_capture_configure(&cfg), -ENOTSUP);
}

ZTEST(tmap_capture, test_reject_frame_blocks)
{
	struct bt_audio_codec_cfg cfg = capture_cfg();

	zassert_true(bt_audio_codec_cfg_set_frame_blocks_per_sdu(&cfg, 2U) > 0);
	zassert_equal(sample_bt_audio_capture_configure(&cfg), -ENOTSUP);
}

ZTEST(tmap_capture, test_frame_size_bounds)
{
	struct bt_audio_codec_cfg cfg = capture_cfg();

	zassert_true(bt_audio_codec_cfg_set_octets_per_frame(&cfg, 29U) > 0);
	zassert_equal(sample_bt_audio_capture_configure(&cfg), -ENOTSUP);
	zassert_true(bt_audio_codec_cfg_set_octets_per_frame(&cfg, 156U) > 0);
	zassert_equal(sample_bt_audio_capture_configure(&cfg), -ENOTSUP);
	zassert_true(bt_audio_codec_cfg_set_octets_per_frame(&cfg, 30U) > 0);
	zassert_ok(sample_bt_audio_capture_configure(&cfg));
	zassert_true(bt_audio_codec_cfg_set_octets_per_frame(&cfg, 155U) > 0);
	zassert_ok(sample_bt_audio_capture_configure(&cfg));
}

struct tmap_capture_fixture {
	struct bt_bap_qos_cfg qos;
	struct bt_bap_stream stream;
	struct bt_bap_stream other;
	void *pending_block;
};

static void *tmap_capture_setup(void)
{
	static struct tmap_capture_fixture fixture;

	zassert_ok(sample_bt_audio_capture_init());
	return &fixture;
}

static void tmap_capture_before(void *f)
{
	struct tmap_capture_fixture *fixture = f;

	configured_sink = (struct sample_bt_audio_pcm_sink_cfg){0};
	sink_configure_result = 0;
	sink_configure_calls = 0U;
	k_sem_reset(&frame_sent);

	*fixture = (struct tmap_capture_fixture){
		.qos = {.interval = 10000U, .sdu = 80U},
	};
	fixture->stream.qos = &fixture->qos;
	fixture->other.qos = &fixture->qos;
}

static void tmap_capture_after(void *f)
{
	struct tmap_capture_fixture *fixture = f;
	void *block;

	/* Release the source left active by a failed test. */
	sample_bt_audio_capture_stop(&fixture->stream);
	sample_bt_audio_capture_stop(&fixture->other);
	if (fixture->pending_block != NULL) {
		k_mem_slab_free(input_cfg.mem_slab, fixture->pending_block);
	}
	/* A failed test may leave an input block queued but not yet consumed. */
	while (k_msgq_get(&input_blocks, &block, K_NO_WAIT) == 0) {
		if (block != NULL) {
			k_mem_slab_free(input_cfg.mem_slab, block);
		}
	}
}

static void check_right_channel(struct tmap_capture_fixture *fixture, uint8_t rate,
				int32_t frequency, uint16_t octets)
{
	static lc3_encoder_mem_48k_t reference_memory;
	static int16_t right[PCM_SAMPLES];
	uint8_t expected[AUDIO_CAPTURE_MAX_OCTETS];
	struct bt_audio_codec_cfg cfg = capture_cfg();
	lc3_encoder_t reference;
	int16_t *pcm;

	/* Independently encode packed right-channel PCM with a fresh encoder. */
	for (size_t i = 0U; i < PCM_SAMPLES; i++) {
		right[i] = (int16_t)((int32_t)(i % 17U) * 350 - 2800);
	}
	reference = lc3_setup_encoder(10000, frequency, 48000, &reference_memory);
	zassert_not_null(reference);
	zassert_ok(lc3_encode(reference, LC3_PCM_FORMAT_S16, right, 1, octets, expected));
	zassert_true(bt_audio_codec_cfg_set_freq(&cfg, rate) > 0);
	zassert_true(bt_audio_codec_cfg_set_octets_per_frame(&cfg, octets) > 0);
	zassert_ok(sample_bt_audio_capture_configure(&cfg));
	fixture->qos.sdu = octets;
	sample_bt_audio_capture_start(&fixture->stream);
	zassert_equal(input_cfg.block_size, PCM_SAMPLES * 2U * sizeof(int16_t));
	zassert_ok(k_mem_slab_alloc(input_cfg.mem_slab, &fixture->pending_block, K_NO_WAIT));
	pcm = fixture->pending_block;
	for (size_t i = 0U; i < PCM_SAMPLES; i++) {
		/* Different waveforms expose both wrong-slot and wrong-stride input. */
		pcm[2U * i] = (int16_t)((int32_t)(i % 23U) * 100 - 1000);
		pcm[2U * i + 1U] = right[i];
	}
	zassert_ok(k_msgq_put(&input_blocks, &fixture->pending_block, K_NO_WAIT));
	fixture->pending_block = NULL;
	zassert_ok(k_sem_take(&frame_sent, K_SECONDS(1)));
	sample_bt_audio_capture_stop(&fixture->stream);
	zassert_equal_ptr(sent_stream, &fixture->stream);
	zassert_equal(sent_seq, 0U);
	zassert_equal(sent_size, octets);
	zassert_mem_equal(sent_frame, expected, octets);
}

ZTEST_F(tmap_capture, test_right_channel_16khz)
{
	check_right_channel(fixture, BT_AUDIO_CODEC_CFG_FREQ_16KHZ, 16000, 40U);
}

ZTEST_F(tmap_capture, test_right_channel_32khz)
{
	check_right_channel(fixture, BT_AUDIO_CODEC_CFG_FREQ_32KHZ, 32000, 80U);
}

static void send_silence(struct tmap_capture_fixture *fixture)
{
	zassert_ok(k_mem_slab_alloc(input_cfg.mem_slab, &fixture->pending_block, K_NO_WAIT));
	memset(fixture->pending_block, 0, input_cfg.block_size);
	zassert_ok(k_msgq_put(&input_blocks, &fixture->pending_block, K_NO_WAIT));
	fixture->pending_block = NULL;
	zassert_ok(k_sem_take(&frame_sent, K_SECONDS(1)));
}

ZTEST_F(tmap_capture, test_retry_start_after_overrun)
{
	struct bt_audio_codec_cfg cfg = capture_cfg();
	void *overrun = NULL;

	zassert_ok(sample_bt_audio_capture_configure(&cfg));
	sample_bt_audio_capture_start(&fixture->stream);
	send_silence(fixture);
	zassert_equal(sent_seq, 0U);

	/* Ordinary scheduling delays do not lose queued blocks. */
	k_sleep(K_MSEC(30));
	send_silence(fixture);
	zassert_equal(sent_seq, 1U);

	k_sleep(K_MSEC(30));
	zassert_ok(k_msgq_put(&input_blocks, &overrun, K_NO_WAIT));
	zassert_ok(k_sem_take(&restarted, K_SECONDS(1)));
	send_silence(fixture);
	zassert_true(sent_seq >= 4U, "Missing sequence gap after RX recovery");
}

ZTEST_F(tmap_capture, test_reconfigure_after_stop)
{
	struct bt_audio_codec_cfg cfg = capture_cfg();

	zassert_ok(sample_bt_audio_capture_configure(&cfg));
	sample_bt_audio_capture_start(&fixture->stream);
	zassert_equal(sample_bt_audio_capture_configure(&cfg), -EBUSY);
	sample_bt_audio_capture_stop(&fixture->stream);
	zassert_ok(sample_bt_audio_capture_configure(&cfg));
}

ZTEST_F(tmap_capture, test_invalid_qos_does_not_start)
{
	struct bt_audio_codec_cfg cfg = capture_cfg();

	fixture->qos.interval = 7500U;
	zassert_equal(sample_bt_audio_capture_check_qos(&fixture->qos, 80),
		      BT_BAP_ASCS_REASON_INTERVAL);
	zassert_ok(sample_bt_audio_capture_configure(&cfg));
	sample_bt_audio_capture_start(&fixture->stream);
	zassert_ok(sample_bt_audio_capture_configure(&cfg));

	fixture->qos.interval = 10000U;
	fixture->qos.sdu = 79U;
	zassert_equal(sample_bt_audio_capture_check_qos(&fixture->qos, 80),
		      BT_BAP_ASCS_REASON_SDU);
	zassert_equal(sample_bt_audio_capture_check_qos(&fixture->qos, -EINVAL),
		      BT_BAP_ASCS_REASON_SDU);
	sample_bt_audio_capture_start(&fixture->stream);
	zassert_ok(sample_bt_audio_capture_configure(&cfg));

	fixture->stream.qos = NULL;
	sample_bt_audio_capture_start(&fixture->stream);
	zassert_ok(sample_bt_audio_capture_configure(&cfg));
}

ZTEST_F(tmap_capture, test_other_stream_cannot_replace_capture)
{
	struct bt_audio_codec_cfg cfg = capture_cfg();

	zassert_ok(sample_bt_audio_capture_configure(&cfg));
	sample_bt_audio_capture_start(&fixture->stream);
	sample_bt_audio_capture_start(&fixture->other);
	sample_bt_audio_capture_stop(&fixture->other);
	zassert_equal(sample_bt_audio_capture_configure(&cfg), -EBUSY);
	sample_bt_audio_capture_stop(&fixture->stream);
	zassert_ok(sample_bt_audio_capture_configure(&cfg));
}

ZTEST_SUITE(tmap_capture, NULL, tmap_capture_setup, tmap_capture_before, tmap_capture_after,
	    NULL);
