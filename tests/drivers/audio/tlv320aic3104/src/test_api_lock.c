/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <zephyr/audio/codec.h>
#include <zephyr/device.h>
#include <zephyr/drivers/audio/tlv320aic3104.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/i2c_emul.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#include "tlv320aic3104_emul.h"

#define CODEC DEVICE_DT_GET(DT_NODELABEL(tlv320aic3104_api_lock))
#define EMUL  EMUL_DT_GET(DT_NODELABEL(tlv320aic3104_api_lock))

#define R19_LINE1L_TO_LADC 0x13U
#define LINE1_FIELD        0x78U
#define ADC_POWER          0x04U

#define OTHER_THREAD_STACK_SIZE 2048U
#define OTHER_THREAD_WAIT_MS    200U

static K_SEM_DEFINE(other_go, 0, 1);
static K_SEM_DEFINE(other_done, 0, 1);
static K_THREAD_STACK_DEFINE(other_stack, OTHER_THREAD_STACK_SIZE);
static struct k_thread other_thread;
static int other_ret;

static k_tid_t first_tid;
static bool armed;
static const struct i2c_emul_api *real_api;
static struct i2c_emul_api interleave_api;

static bool is_r19_read(const struct i2c_msg *msgs, int num_msgs)
{
	return (num_msgs == 2) && ((msgs[0].flags & I2C_MSG_READ) == 0U) && (msgs[0].len == 1U) &&
	       (msgs[0].buf[0] == R19_LINE1L_TO_LADC) && ((msgs[1].flags & I2C_MSG_READ) != 0U);
}

static int wait_ret;
static int go_ret;

static int interleave_transfer(const struct emul *target, struct i2c_msg *msgs, int num_msgs,
			       int addr)
{
	int ret = real_api->transfer(target, msgs, num_msgs, addr);

	if (armed && (k_current_get() == first_tid) && is_r19_read(msgs, num_msgs)) {
		armed = false;
		k_sem_give(&other_go);
		wait_ret = k_sem_take(&other_done, K_MSEC(OTHER_THREAD_WAIT_MS));
	}

	return ret;
}

static void other_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	go_ret = k_sem_take(&other_go, K_FOREVER);
	other_ret =
		audio_codec_route_input(CODEC, AUDIO_CHANNEL_FRONT_LEFT, TLV320AIC3104_INPUT_LINE1);
	k_sem_give(&other_done);
}

static void after_each(void *fixture)
{
	ARG_UNUSED(fixture);

	EMUL->bus.i2c->mock_api = NULL;
	armed = false;
}

ZTEST_SUITE(tlv320_api_lock, NULL, NULL, NULL, after_each, NULL);

ZTEST(tlv320_api_lock, test_concurrent_calls_keep_both_r19_fields)
{
	struct audio_codec_cfg cfg = {
		.mclk_freq = 12288000,
		.dai_type = AUDIO_DAI_TYPE_I2S,
		.dai_cfg.i2s.frame_clk_freq = 48000,
		.dai_cfg.i2s.word_size = 16,
		.dai_route = AUDIO_ROUTE_PLAYBACK_CAPTURE,
	};
	uint8_t r19;

	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_configure(CODEC, &cfg));

	k_sem_reset(&other_go);
	k_sem_reset(&other_done);
	other_ret = -1;
	wait_ret = 0;
	go_ret = -1;
	(void)k_thread_create(&other_thread, other_stack, K_THREAD_STACK_SIZEOF(other_stack),
			      other_entry, NULL, NULL, NULL, K_PRIO_PREEMPT(1), 0, K_NO_WAIT);

	real_api = EMUL->bus.i2c->api;
	interleave_api.transfer = interleave_transfer;
	first_tid = k_current_get();
	armed = true;
	EMUL->bus.i2c->mock_api = &interleave_api;

	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_RX));
	zassert_ok(k_thread_join(&other_thread, K_SECONDS(1)));
	zassert_false(armed, "R19 read by start() never reached");
	zassert_ok(go_ret);
	zassert_equal(wait_ret, -EAGAIN, "route_input() finished while start() was running");
	zassert_ok(other_ret);

	r19 = tlv320aic3104_emul_last_val(EMUL, 0, R19_LINE1L_TO_LADC);
	zassert_equal(r19 & LINE1_FIELD, 0U, "LINE1L connected (R19 = 0x%02x)", r19);
	zassert_equal(r19 & ADC_POWER, ADC_POWER, "left ADC powered (R19 = 0x%02x)", r19);
}
