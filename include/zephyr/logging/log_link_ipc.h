/*
 * Copyright (c) 2022 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Header file for the IPC service log link.
 * @ingroup log_link_ipc
 */

#ifndef ZEPHYR_INCLUDE_LOGGING_LOG_LINK_IPC_H_
#define ZEPHYR_INCLUDE_LOGGING_LOG_LINK_IPC_H_

#include <zephyr/ipc/ipc_service.h>
#include <zephyr/logging/log_internal.h>
#include <zephyr/logging/log_link.h>
#include <zephyr/logging/log_msg.h>
#include <zephyr/sys/mpsc_pbuf.h>
#include <zephyr/sys/spsc_lockfree.h>
#include <zephyr/sys/util.h>
#include <zephyr/types.h>

/**
 * @defgroup log_link_ipc IPC service log link
 * @ingroup log_link
 * @brief Log link implementation that receives messages over IPC service.
 * @{
 */

/** @cond INTERNAL_HIDDEN */

/** @brief IPC service log link response data. */
union log_link_ipc_rsp {
	/** Count. */
	uint16_t count;

	/** Name details. */
	struct {
		char *rsp;
		size_t len;
	} name;

	/** Levels details. */
	struct {
		uint8_t level;
		uint8_t runtime_level;
	} levels;

	/** Set runtime level details. */
	struct {
		uint8_t level;
	} set_runtime_level;
};

/** @brief IPC service log link message buffer. */
struct log_link_ipc_msg_buffer {
	/** Buffer. */
	void *buffer;
	/** Size. */
	size_t size;
};

/** @brief IPC service log link data. */
struct log_link_ipc_data {
	/** IPC endpoint. */
	struct ipc_ept ept;
	/** Ready semaphore. */
	struct k_sem rdy_sem;
	/** Response. */
	union log_link_ipc_rsp rsp;
	/** Dropped timer. */
	struct k_timer dropped_timer;
	/** Source address. */
	struct log_source_const_data *source_addr;
	/** Pointer to the memory section holding the log strings. */
	const char **log_str_ptr;
	/** Current message. */
	union log_msg_generic *msg;
	/** Current offset within a current message. */
	size_t current_offset;
	/** Dropped count. */
	atomic_t dropped_cnt;
	/** Status. */
	int status;
	/** Ready flag. */
	bool ready;
};

SPSC_DECLARE(log_link_ipc_msg_buffer, struct log_link_ipc_msg_buffer);

/** @brief IPC service log link configuration. */
struct log_link_ipc {
	/** IPC endpoint configuration. */
	struct ipc_ept_cfg ept_cfg;
	/** IPC instance. */
	const struct device *ipc_instance;
	/** Data. */
	struct log_link_ipc_data *data;
	/** MPSC buffer. */
	struct mpsc_pbuf_buffer *buffer;
	/** Link. */
	const struct log_link *link;
	/** Message buffer. */
	struct spsc_log_link_ipc_msg_buffer *msg_buffer;
#if !defined(CONFIG_LOG_LINK_IPC_RX_HOLD)
	/** MPSC buffer configuration. */
	const struct mpsc_pbuf_buffer_config buffer_config;
#endif
};

extern struct log_link_api log_link_ipc_api;

void log_link_ipc_bound_cb(void *priv);
void log_link_ipc_received_cb(const void *data, size_t len, void *priv);
void log_link_ipc_msg_dropped_cb(const struct mpsc_pbuf_buffer *buffer,
				 const union mpsc_pbuf_generic *packet);

/** @brief Define the MPSC buffer for the IPC service log link.
 *
 * @param _name Name of the buffer.
 * @param _buffer_size Size of the buffer.
 */
#define LOG_LINK_IPC_MPSC_BUFFER_DEFINE(_name, _buffer_size)                                       \
	static uint32_t __aligned(Z_LOG_MSG_ALIGNMENT) buf32##_name[(_buffer_size) / sizeof(int)]; \
	static struct mpsc_pbuf_buffer mpsc_pbuf_##_name

/** @brief Configure the MPSC buffer for the IPC service log link.
 *
 * @param _name Name of the buffer.
 * @param _buffer_size Size of the buffer.
 *
 * @return Configuration structure.
 */
#define LOG_LINK_IPC_MPSC_BUFFER_CONFIG(_name, _buffer_size)                                       \
	.buffer_config = {                                                                         \
		.buf = (uint32_t *)buf32##_name,                                                   \
		.size = ARRAY_SIZE(buf32##_name),                                                  \
		.notify_drop = log_link_ipc_msg_dropped_cb,                                        \
		.get_wlen = log_msg_generic_get_wlen,                                              \
		.flags =                                                                           \
			(IS_ENABLED(CONFIG_LOG_MODE_OVERFLOW) ? MPSC_PBUF_MODE_OVERWRITE : 0) |    \
			(IS_ENABLED(CONFIG_LOG_MEM_UTILIZATION) ? MPSC_PBUF_MAX_UTILIZATION : 0)   \
	}

/** @endcond */

/**
 * @brief Create an instance of the IPC service log link.
 *
 * @param _name        Instance name. It is used as the domain name.
 * @param _ipc_node    Devicetree node of the IPC instance used by the link.
 * @param _buffer_size Size (in bytes) of the buffer for remote messages. It is not
 *                     used when @kconfig{CONFIG_LOG_LINK_IPC_RX_HOLD} is
 *                     enabled as in that case messages are kept in the IPC RX buffers.
 */
#define LOG_LINK_IPC_DEFINE(_name, _ipc_node, _buffer_size)                                        \
	static struct log_link_ipc_data log_link_ipc_data_##_name;                                 \
	static const struct log_link_ipc log_link_ipc_##_name;                                     \
	LOG_LINK_DEFINE(_name, log_link_ipc_api, (void *)&log_link_ipc_##_name);                   \
	COND_CODE_1(CONFIG_LOG_LINK_IPC_RX_HOLD,                                                   \
		(SPSC_DEFINE(msg_buffer_##_name, struct log_link_ipc_msg_buffer,                   \
			CONFIG_LOG_LINK_IPC_RX_HOLD_QUEUE_SIZE)),                                  \
		(BUILD_ASSERT((_buffer_size) > 0, "Buffer size must be greater than 0");           \
		 LOG_LINK_IPC_MPSC_BUFFER_DEFINE(_name, _buffer_size);));                          \
	static const struct log_link_ipc log_link_ipc_##_name = {                                  \
		.ept_cfg =                                                                         \
			{                                                                          \
				.name = "logging",                                                 \
				.prio = 0,                                                         \
				.cb =                                                              \
					{                                                          \
						.bound = log_link_ipc_bound_cb,                    \
						.received = log_link_ipc_received_cb,              \
					},                                                         \
				.priv = (void *)&log_link_ipc_##_name,                             \
			},                                                                         \
		.ipc_instance = DEVICE_DT_GET(_ipc_node),                                          \
		.link = &(_name),                                                                  \
		.data = &log_link_ipc_data_##_name,                                                \
		COND_CODE_1(CONFIG_LOG_LINK_IPC_RX_HOLD,                                           \
			(.msg_buffer =                                                             \
				(struct spsc_log_link_ipc_msg_buffer *)&msg_buffer_##_name),       \
			(.buffer = &mpsc_pbuf_##_name,                                             \
			 LOG_LINK_IPC_MPSC_BUFFER_CONFIG(_name, _buffer_size))),                   \
	}

/** @} */

#endif /* ZEPHYR_INCLUDE_LOGGING_LOG_LINK_IPC_H_ */
