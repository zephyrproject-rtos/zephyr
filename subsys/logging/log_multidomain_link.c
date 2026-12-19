/*
 * Copyright (c) 2021 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/ipc/ipc_service.h>
#include <zephyr/logging/log_link.h>
#include <zephyr/logging/log_multidomain_helper.h>
#include <zephyr/logging/log_core.h>
#include <zephyr/logging/log.h>

LOG_MODULE_DECLARE(link_ipc);

static void link_remote_lock(struct log_multidomain_link *link_remote)
{
#ifdef CONFIG_MULTITHREADING
	(void)k_mutex_lock(&link_remote->lock, K_FOREVER);
#else
	ARG_UNUSED(link_remote);
#endif
}

static void link_remote_unlock(struct log_multidomain_link *link_remote)
{
#ifdef CONFIG_MULTITHREADING
	(void)k_mutex_unlock(&link_remote->lock);
#else
	ARG_UNUSED(link_remote);
#endif
}

void log_multidomain_link_on_error(struct log_multidomain_link *link_remote, int err)
{
	k_spinlock_key_t key = k_spin_lock(&link_remote->rx_lock);

	link_remote->status = err;
	if (link_remote->pending_id != Z_LOG_MULTIDOMAIN_ID_MSG) {
		link_remote->rpc_status = (err < 0) ? err : -EIO;
		link_remote->pending_id = Z_LOG_MULTIDOMAIN_ID_MSG;
		k_sem_give(&link_remote->rdy_sem);
	}
	k_spin_unlock(&link_remote->rx_lock, key);
}

void log_multidomain_link_on_started(struct log_multidomain_link *link_remote, int err)
{
	k_spinlock_key_t key = k_spin_lock(&link_remote->rx_lock);

	link_remote->status = err;

	if (err == 0) {
		link_remote->ready = true;
	}
	k_spin_unlock(&link_remote->rx_lock, key);
}

/* Length of a name received from the remote, which may lack a terminator. */
static size_t bounded_name_len(const char *name, size_t max_len)
{
	const char *end = memchr(name, '\0', max_len);

	return (end != NULL) ? (size_t)(end - name) : max_len;
}

static bool recv_reply_id_matches(const struct log_multidomain_link *link_remote,
				  const struct log_multidomain_msg *msg, size_t len)
{
	switch (msg->id) {
	case Z_LOG_MULTIDOMAIN_ID_GET_SOURCE_CNT:
		if (len >= offsetof(struct log_multidomain_msg, data) +
				   sizeof(struct log_multidomain_source_cnt)) {
			return msg->data.source_cnt.domain_id == link_remote->pending_domain_id;
		}
		return true;
	case Z_LOG_MULTIDOMAIN_ID_GET_DOMAIN_NAME:
		if (len >= offsetof(struct log_multidomain_msg, data.domain_name.name)) {
			return msg->data.domain_name.domain_id == link_remote->pending_domain_id;
		}
		return true;
	case Z_LOG_MULTIDOMAIN_ID_GET_SOURCE_NAME:
		if (len >= offsetof(struct log_multidomain_msg, data.source_name.name)) {
			return (msg->data.source_name.domain_id ==
				link_remote->pending_domain_id) &&
			       (msg->data.source_name.source_id == link_remote->pending_source_id);
		}
		return true;
	case Z_LOG_MULTIDOMAIN_ID_GET_LEVELS:
		if (len >= offsetof(struct log_multidomain_msg, data) +
				   sizeof(struct log_multidomain_levels)) {
			return (msg->data.levels.domain_id == link_remote->pending_domain_id) &&
			       (msg->data.levels.source_id == link_remote->pending_source_id);
		}
		return true;
	case Z_LOG_MULTIDOMAIN_ID_SET_RUNTIME_LEVEL:
		if (len >= offsetof(struct log_multidomain_msg, data) +
				   sizeof(struct log_multidomain_set_runtime_level)) {
			return (msg->data.set_rt_level.domain_id ==
				link_remote->pending_domain_id) &&
			       (msg->data.set_rt_level.source_id == link_remote->pending_source_id);
		}
		return true;
	default:
		return true;
	}
}

void log_multidomain_link_on_recv_cb(struct log_multidomain_link *link_remote,
				const void *data, size_t len)
{
	struct log_multidomain_msg *msg = (struct log_multidomain_msg *)data;
	k_spinlock_key_t key;

	if (len < offsetof(struct log_multidomain_msg, data)) {
		return;
	}

	if (msg->id == Z_LOG_MULTIDOMAIN_ID_MSG) {
		if (msg->status == Z_LOG_MULTIDOMAIN_STATUS_OK) {
			z_log_msg_enqueue(link_remote->link, msg->data.log_msg.data,
					  len - offsetof(struct log_multidomain_msg, data));
		}
		return;
	}

	if (msg->id == Z_LOG_MULTIDOMAIN_ID_DROPPED) {
		return;
	}

	key = k_spin_lock(&link_remote->rx_lock);
	if ((link_remote->pending_id == Z_LOG_MULTIDOMAIN_ID_MSG) ||
	    (link_remote->pending_id != msg->id) || !recv_reply_id_matches(link_remote, msg, len)) {
		k_spin_unlock(&link_remote->rx_lock, key);
		return;
	}

	if (msg->status != Z_LOG_MULTIDOMAIN_STATUS_OK) {
		link_remote->rpc_status = -EIO;
		link_remote->pending_id = Z_LOG_MULTIDOMAIN_ID_MSG;
		k_sem_give(&link_remote->rdy_sem);
		k_spin_unlock(&link_remote->rx_lock, key);
		return;
	}

	link_remote->rpc_status = 0;

	switch (msg->id) {
	case Z_LOG_MULTIDOMAIN_ID_GET_DOMAIN_CNT:
		if (len < offsetof(struct log_multidomain_msg, data) +
				  sizeof(struct log_multidomain_domain_cnt)) {
			link_remote->rpc_status = -EIO;
		} else {
			link_remote->dst.count = msg->data.domain_cnt.count;
		}
		break;
	case Z_LOG_MULTIDOMAIN_ID_GET_SOURCE_CNT:
		if (len < offsetof(struct log_multidomain_msg, data) +
				  sizeof(struct log_multidomain_source_cnt)) {
			link_remote->rpc_status = -EIO;
		} else {
			link_remote->dst.count = msg->data.source_cnt.count;
		}
		break;
	case Z_LOG_MULTIDOMAIN_ID_GET_DOMAIN_NAME:
	{
		size_t hdr_len = offsetof(struct log_multidomain_msg, data.domain_name.name);

		if ((link_remote->dst.name.len == NULL) || (len < hdr_len)) {
			link_remote->rpc_status = -EIO;
		} else {
			size_t name_len =
				bounded_name_len(msg->data.domain_name.name, len - hdr_len);

			if ((link_remote->dst.name.dst != NULL) &&
			    (*link_remote->dst.name.len > 0U)) {
				size_t slen = MIN(name_len, *link_remote->dst.name.len - 1U);

				memcpy(link_remote->dst.name.dst, msg->data.domain_name.name, slen);
				link_remote->dst.name.dst[slen] = '\0';
			}
			*link_remote->dst.name.len = name_len;
		}
		break;
	}
	case Z_LOG_MULTIDOMAIN_ID_GET_SOURCE_NAME:
	{
		size_t hdr_len = offsetof(struct log_multidomain_msg, data.source_name.name);

		if ((link_remote->dst.name.len == NULL) || (len < hdr_len)) {
			link_remote->rpc_status = -EIO;
		} else {
			size_t name_len =
				bounded_name_len(msg->data.source_name.name, len - hdr_len);

			if ((link_remote->dst.name.dst != NULL) &&
			    (*link_remote->dst.name.len > 0U)) {
				size_t slen = MIN(name_len, *link_remote->dst.name.len - 1U);

				memcpy(link_remote->dst.name.dst, msg->data.source_name.name, slen);
				link_remote->dst.name.dst[slen] = '\0';
			}
			*link_remote->dst.name.len = name_len;
		}
		break;
	}
	case Z_LOG_MULTIDOMAIN_ID_GET_LEVELS:
		if (len < offsetof(struct log_multidomain_msg, data) +
				  sizeof(struct log_multidomain_levels)) {
			link_remote->rpc_status = -EIO;
		} else {
			link_remote->dst.levels.level = msg->data.levels.level;
			link_remote->dst.levels.runtime_level = msg->data.levels.runtime_level;
		}
		break;
	case Z_LOG_MULTIDOMAIN_ID_SET_RUNTIME_LEVEL:
		if (len < offsetof(struct log_multidomain_msg, data) +
				  sizeof(struct log_multidomain_set_runtime_level)) {
			link_remote->rpc_status = -EIO;
		} else {
			link_remote->dst.set_runtime_level.level =
				msg->data.set_rt_level.runtime_level;
		}
		break;
	case Z_LOG_MULTIDOMAIN_ID_READY:
		break;
	default:
		k_spin_unlock(&link_remote->rx_lock, key);
		__ASSERT(0, "Unexpected message");
		return;
	}

	link_remote->pending_id = Z_LOG_MULTIDOMAIN_ID_MSG;
	k_sem_give(&link_remote->rdy_sem);
	k_spin_unlock(&link_remote->rx_lock, key);
}

static int getter_msg_process(struct log_multidomain_link *link_remote,
			      struct log_multidomain_msg *msg, size_t msg_size, uint8_t domain_id,
			      uint16_t source_id, char *name_dst, size_t *name_len)
{
	k_spinlock_key_t key;
	int rpc_status;
	int err;

	key = k_spin_lock(&link_remote->rx_lock);
	k_sem_reset(&link_remote->rdy_sem);
	link_remote->pending_id = msg->id;
	link_remote->pending_domain_id = domain_id;
	link_remote->pending_source_id = source_id;
	link_remote->rpc_status = -EIO;
	if (name_len != NULL) {
		link_remote->dst.name.dst = name_dst;
		link_remote->dst.name.len = name_len;
	}
	k_spin_unlock(&link_remote->rx_lock, key);

	err = link_remote->transport_api->send(link_remote, msg, msg_size);
	if (err >= 0) {
		err = k_sem_take(&link_remote->rdy_sem, K_MSEC(1000));
	}

	key = k_spin_lock(&link_remote->rx_lock);
	link_remote->pending_id = Z_LOG_MULTIDOMAIN_ID_MSG;
	if (name_len != NULL) {
		link_remote->dst.name.dst = NULL;
		link_remote->dst.name.len = NULL;
	}
	rpc_status = link_remote->rpc_status;
	k_spin_unlock(&link_remote->rx_lock, key);

	if (err < 0) {
		return err;
	}

	return (rpc_status == 0) ? 0 : ((rpc_status < 0) ? rpc_status : -EIO);
}

static int link_remote_get_domain_count(struct log_multidomain_link *link_remote,
					uint16_t *cnt)
{
	int err;
	struct log_multidomain_msg msg = {
		.id = Z_LOG_MULTIDOMAIN_ID_GET_DOMAIN_CNT,
	};

	link_remote_lock(link_remote);
	err = getter_msg_process(link_remote, &msg, sizeof(msg), 0U, 0U, NULL, NULL);
	if (err == 0) {
		*cnt = link_remote->dst.count;
	}
	link_remote_unlock(link_remote);

	return err;
}

static int link_remote_get_source_count(struct log_multidomain_link *link_remote,
					      uint32_t domain_id,
					      uint16_t *cnt)
{
	int err;
	struct log_multidomain_msg msg = {
		.id = Z_LOG_MULTIDOMAIN_ID_GET_SOURCE_CNT,
		.data = { .source_cnt = { .domain_id = domain_id } }
	};

	link_remote_lock(link_remote);
	err = getter_msg_process(link_remote, &msg, sizeof(msg), (uint8_t)domain_id, 0U, NULL,
				 NULL);
	if (err == 0) {
		*cnt = link_remote->dst.count;
	}
	link_remote_unlock(link_remote);

	return err;
}

static int link_remote_ready(struct log_multidomain_link *link_remote)
{
	int err;
	struct log_multidomain_msg msg = {
		.id = Z_LOG_MULTIDOMAIN_ID_READY
	};

	link_remote_lock(link_remote);
	err = getter_msg_process(link_remote, &msg, sizeof(msg), 0U, 0U, NULL, NULL);
	link_remote_unlock(link_remote);

	return err;
}

static int link_remote_initiate(const struct log_link *link,
				struct log_link_config *config)
{
	struct log_multidomain_link *link_remote = link->ctx;

	link_remote->link = link;
	link_remote->pending_id = Z_LOG_MULTIDOMAIN_ID_MSG;
	link_remote->rpc_status = 0;
	k_sem_init(&link_remote->rdy_sem, 0, 1);
#ifdef CONFIG_MULTITHREADING
	k_mutex_init(&link_remote->lock);
#endif

	return link_remote->transport_api->init(link_remote);
}

static int link_remote_activate(const struct log_link *link)
{
	struct log_multidomain_link *link_remote = link->ctx;
	k_spinlock_key_t key;
	bool ready;
	int status;
	int err;

	key = k_spin_lock(&link_remote->rx_lock);
	ready = link_remote->ready;
	status = link_remote->status;
	k_spin_unlock(&link_remote->rx_lock, key);

	if (!ready) {
		return -EINPROGRESS;
	}

	if (status != 0) {
		return status;
	}

	uint16_t cnt = 0U;

	err = link_remote_get_domain_count(link_remote, &cnt);
	if (err < 0) {
		return err;
	}

	if (cnt > ARRAY_SIZE(link->ctrl_blk->source_cnt)) {
		__ASSERT(0, "Number of domains not supported.");
		return -ENOMEM;
	}

	link->ctrl_blk->domain_cnt = cnt;
	for (int i = 0; i < link->ctrl_blk->domain_cnt; i++) {
		err = link_remote_get_source_count(link_remote, i, &cnt);
		if (err < 0) {
			return err;
		}

		link->ctrl_blk->source_cnt[i] = cnt;
	}

	err = link_remote_ready(link_remote);

	return err;
}

static int link_remote_get_domain_name(const struct log_link *link, uint32_t domain_id, char *name,
				       size_t *length)
{
	struct log_multidomain_link *link_remote = link->ctx;
	struct log_multidomain_msg msg = {
		.id = Z_LOG_MULTIDOMAIN_ID_GET_DOMAIN_NAME,
		.data = { .domain_name = { .domain_id = domain_id } }
	};
	int err;

	link_remote_lock(link_remote);
	err = getter_msg_process(link_remote, &msg, sizeof(msg), (uint8_t)domain_id, 0U, name,
				 length);
	link_remote_unlock(link_remote);

	return err;
}

static int link_remote_get_source_name(const struct log_link *link,
					uint32_t domain_id, uint16_t source_id,
					char *name, size_t *length)
{
	struct log_multidomain_link *link_remote = link->ctx;
	struct log_multidomain_msg msg = {
		.id = Z_LOG_MULTIDOMAIN_ID_GET_SOURCE_NAME,
		.data = {
			.source_name = {
				.domain_id = domain_id,
				.source_id = source_id
			}
		}
	};
	int err;

	link_remote_lock(link_remote);
	err = getter_msg_process(link_remote, &msg, sizeof(msg), (uint8_t)domain_id, source_id,
				 name, length);
	link_remote_unlock(link_remote);

	return err;
}

static int link_remote_get_levels(const struct log_link *link,
				   uint32_t domain_id, uint16_t source_id,
				   uint8_t *level, uint8_t *runtime_level)
{
	struct log_multidomain_link *link_remote = link->ctx;
	struct log_multidomain_msg msg = {
		.id = Z_LOG_MULTIDOMAIN_ID_GET_LEVELS,
		.data = {
			.levels = {
				.domain_id = domain_id,
				.source_id = source_id
			}
		}
	};
	int err;

	link_remote_lock(link_remote);
	err = getter_msg_process(link_remote, &msg, sizeof(msg), (uint8_t)domain_id, source_id,
				 NULL, NULL);
	if (err == 0) {
		if (level != NULL) {
			*level = link_remote->dst.levels.level;
		}
		if (runtime_level != NULL) {
			*runtime_level = link_remote->dst.levels.runtime_level;
		}
	}
	link_remote_unlock(link_remote);

	return err;
}

static int link_remote_set_runtime_level(const struct log_link *link,
					 uint32_t domain_id, uint16_t source_id,
					 uint8_t level)
{
	struct log_multidomain_link *link_remote = link->ctx;
	struct log_multidomain_msg msg = {
		.id = Z_LOG_MULTIDOMAIN_ID_SET_RUNTIME_LEVEL,
		.data = {
			.set_rt_level = {
				.domain_id = domain_id,
				.source_id = source_id,
				.runtime_level = level
			}
		}
	};
	int err;

	link_remote_lock(link_remote);
	err = getter_msg_process(link_remote, &msg, sizeof(msg), (uint8_t)domain_id, source_id,
				 NULL, NULL);
	link_remote_unlock(link_remote);

	return err;
}

struct log_link_api log_multidomain_link_api = {
	.initiate = link_remote_initiate,
	.activate = link_remote_activate,
	.get_domain_name = link_remote_get_domain_name,
	.get_source_name = link_remote_get_source_name,
	.get_levels = link_remote_get_levels,
	.set_runtime_level = link_remote_set_runtime_level
};
