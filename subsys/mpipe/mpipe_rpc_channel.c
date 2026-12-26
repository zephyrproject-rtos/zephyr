/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/cache.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/__assert.h>

#include <zephyr/mpipe/mpipe_rpc_channel.h>

LOG_MODULE_REGISTER(mpipe_rpc_channel, CONFIG_MPIPE_LOG_LEVEL);

void mpipe_rpc_channel_init(struct mpipe_rpc_channel *channel,
			    const struct mpipe_rpc_channel_api *api)
{
	__ASSERT_NO_MSG(channel != NULL);
	__ASSERT_NO_MSG(api != NULL && api->open != NULL && api->process != NULL);

	channel->api = api;
	channel->opened = false;
	k_mutex_init(&channel->lock);
}

int mpipe_rpc_channel_open(struct mpipe_rpc_channel *channel)
{
	int ret = 0;

	(void)k_mutex_lock(&channel->lock, K_FOREVER);

	if (!channel->opened) {
		ret = channel->api->open(channel);
		channel->opened = (ret == 0);
	}

	(void)k_mutex_unlock(&channel->lock);

	return ret;
}

int mpipe_rpc_channel_process(struct mpipe_rpc_channel *channel, uintptr_t in_buf, uint32_t in_sz,
			      uintptr_t out_buf, uint32_t out_cap, uint32_t *out_sz)
{
	int ret;

	/*
	 * The server reads the input from the memory and writes the output to
	 * it: this core's cache must hold nothing newer than the memory of the
	 * first, and nothing at all of the second.
	 */
	if (in_buf != 0U) {
		(void)sys_cache_data_flush_range((void *)in_buf, in_sz);
	}

	if (out_buf != 0U) {
		(void)sys_cache_data_invd_range((void *)out_buf, out_cap);
	}

	(void)k_mutex_lock(&channel->lock, K_FOREVER);
	ret = channel->opened
		      ? channel->api->process(channel, in_buf, in_sz, out_buf, out_cap, out_sz)
		      : -ENOTCONN;
	(void)k_mutex_unlock(&channel->lock);

	return ret;
}

int mpipe_rpc_channel_set_state(struct mpipe_rpc_channel *channel,
				enum mpipe_state_change transition)
{
	int ret;

	if (channel->api->set_state == NULL) {
		return 0;
	}

	/* A server that was never reached has no state to change */
	(void)k_mutex_lock(&channel->lock, K_FOREVER);
	ret = channel->opened ? channel->api->set_state(channel, transition) : 0;
	(void)k_mutex_unlock(&channel->lock);

	/* A server that fails, or no longer answers, does not hold a stop */
	if (ret != 0 && (transition == MPIPE_STATE_CHANGE_PLAYING_TO_PAUSED ||
			 transition == MPIPE_STATE_CHANGE_PAUSED_TO_READY)) {
		LOG_WRN("The server failed a transition towards READY (%d)", ret);
		ret = 0;
	}

	return ret;
}

int mpipe_rpc_channel_eos(struct mpipe_rpc_channel *channel)
{
	int ret;

	if (channel->api->eos == NULL) {
		return 0;
	}

	(void)k_mutex_lock(&channel->lock, K_FOREVER);
	ret = channel->opened ? channel->api->eos(channel) : 0;
	(void)k_mutex_unlock(&channel->lock);

	return ret;
}
