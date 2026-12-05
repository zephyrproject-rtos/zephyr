/*
 * Copyright (c) 2026 Embeint Pty Ltd
 * SPDX-License-Identifier: Apache-2.0
 */

#if defined(CONFIG_ZBUS_SKIP_UNUSED_SNAPSHOTS)
static inline bool zbus_observer_needs_snapshot(const struct zbus_observer *obs)
{
	return obs->type == ZBUS_OBSERVER_MSG_SUBSCRIBER_TYPE ||
	       obs->type == ZBUS_OBSERVER_ASYNC_LISTENER_TYPE;
}

#define ZBUS_SNAPSHOT_STATIC_BIT  0
#define ZBUS_SNAPSHOT_RUNTIME_BIT 1

/* Set after static snapshot flags have been populated. */
extern bool zbus_static_snapshot_cache_ready;

static inline bool zbus_static_snapshot_layout_valid(void)
{
	size_t channel_count;
	size_t flag_count;

	STRUCT_SECTION_COUNT(zbus_channel, &channel_count);
	TYPE_SECTION_COUNT(uint8_t, zbus_snapshot, &flag_count);
	return channel_count == flag_count;
}

static inline bool zbus_channel_is_runtime(const struct zbus_channel *chan)
{
	return IS_ENABLED(CONFIG_ZBUS_RUNTIME_CHANNEL_REGISTRATION) &&
	       chan->data->observers_start_idx == _ZBUS_RUNTIME_CHANNEL_EMPTY_IDX;
}

static inline uint8_t *zbus_static_snapshot_flags(const struct zbus_channel *chan)
{
	STRUCT_SECTION_START_EXTERN(zbus_channel);
	STRUCT_SECTION_END_EXTERN(zbus_channel);
	const uintptr_t start = (uintptr_t)STRUCT_SECTION_START(zbus_channel);
	const uintptr_t end = (uintptr_t)STRUCT_SECTION_END(zbus_channel);
	const uintptr_t addr = (uintptr_t)chan;
	uint8_t *flags;

	/* The caller must first check that the two tables have the same length. */
	if (addr < start || addr >= end || (addr - start) % sizeof(*chan) != 0U) {
		return NULL;
	}
	TYPE_SECTION_GET(uint8_t, zbus_snapshot, (addr - start) / sizeof(*chan), &flags);
	return flags;
}

static inline uint8_t *zbus_channel_snapshot_flags(const struct zbus_channel *chan,
						   bool static_cache_available)
{
#if defined(CONFIG_ZBUS_RUNTIME_CHANNEL_REGISTRATION) && defined(CONFIG_ZBUS_RUNTIME_OBSERVERS)
	if (zbus_channel_is_runtime(chan)) {
		return &CONTAINER_OF(chan, struct zbus_runtime_channel, channel)->_snapshot_flags;
	}
#endif
	return static_cache_available ? zbus_static_snapshot_flags(chan) : NULL;
}
#endif

#if defined(CONFIG_ZBUS_RUNTIME_CHANNEL_REGISTRATION)

/**
 * @brief Private iterator for runtime registered channels
 *
 * see @ref zbus_iterate_over_channels
 */
bool zbus_runtime_iterate_over_channels(bool (*iterator_func)(const struct zbus_channel *chan));

/**
 * @brief Private iterator for runtime registered channels with user data
 *
 * see @ref zbus_iterate_over_channels_with_user_data
 */
bool zbus_runtime_iterate_over_channels_with_user_data(
	bool (*iterator_func)(const struct zbus_channel *chan, void *user_data), void *user_data);

#endif /* CONFIG_ZBUS_RUNTIME_CHANNEL_REGISTRATION */
