/*
 * Copyright (c) 2025 Antmicro <www.antmicro.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/drivers/virtio.h>
#include <zephyr/drivers/virtio/virtqueue.h>
#include "virtio_common.h"

LOG_MODULE_REGISTER(virtio_common, CONFIG_VIRTIO_LOG_LEVEL);

#define VIRTIO_RESET_POLL_DELAY_US 100U
#define VIRTIO_RESET_MAX_POLLS     10000U

int virtio_wait_reset(const struct device *dev, uint32_t (*read_status)(const struct device *dev))
{
	uint32_t polls = VIRTIO_RESET_MAX_POLLS;

	while (read_status(dev) != 0U) {
		if (polls == 0U) {
			LOG_ERR("%s reset timed out", dev->name);
			return -ETIMEDOUT;
		}
		polls--;
		k_busy_wait(VIRTIO_RESET_POLL_DELAY_US);
	}

	return 0;
}

void virtio_isr(const struct device *dev, uint8_t isr_status, struct virtq *virtqueues,
		uint16_t virtqueue_count)
{
	ARG_UNUSED(dev);

	if (((isr_status & VIRTIO_QUEUE_INTERRUPT) != 0U) && (virtqueues != NULL)) {
		for (uint16_t i = 0U; i < virtqueue_count; i++) {
			struct virtq *vq = &virtqueues[i];
			uint16_t used_idx;

			if ((vq->num == 0U) || (vq->used == NULL)) {
				continue;
			}

			used_idx = sys_le16_to_cpu(vq->used->idx);

			while (vq->last_used_idx != used_idx) {
				uint16_t idx = vq->last_used_idx % vq->num;
				uint32_t chain_head = sys_le32_to_cpu(vq->used->ring[idx].id);
				uint32_t used_len = sys_le32_to_cpu(vq->used->ring[idx].len);

				/*
				 * The used ring is written by the (untrusted) device.
				 * A descriptor id beyond the queue size would index
				 * recv_cbs[]/desc[] out of bounds and lead to an
				 * arbitrary callback pointer being invoked below.
				 */
				if (chain_head >= vq->num) {
					LOG_ERR("invalid used ring id %u (num %u)",
						chain_head, vq->num);
					vq->last_used_idx++;
					continue;
				}

				/*
				 * We are making a copy here, because chain will be
				 * returned before invoking the callback and may be
				 * overwritten by the time callback is called. This
				 * is to allow callback to immediately place the
				 * descriptors back in the avail_ring
				 */
				struct virtq_receive_callback_entry cbe =
					vq->recv_cbs[chain_head];

				uint16_t next = chain_head;
				bool last = false;

				/*
				 * We are done processing the descriptor chain, and
				 * we can add used descriptors back to the free stack.
				 * The only thing left to do is calling the callback
				 * associated with the chain, but it was saved above on
				 * the stack, so other code is free to use the descriptors
				 */
				while (!last) {
					uint16_t curr = next;

					next = sys_le16_to_cpu(vq->desc[curr].next);
					last = (sys_le16_to_cpu(vq->desc[curr].flags) &
						VIRTQ_DESC_F_NEXT) == 0U;
					virtq_add_free_desc(vq, curr);
				}

				vq->last_used_idx++;

				if (cbe.cb) {
					cbe.cb(cbe.opaque, used_len);
				}
			}
		}
	}
	if (isr_status & VIRTIO_DEVICE_CONFIGURATION_INTERRUPT) {
		LOG_ERR("device configuration change interrupt is currently unsupported");
	}
}
