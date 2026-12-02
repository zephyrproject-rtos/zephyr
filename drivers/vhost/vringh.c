/*
 * SPDX-FileCopyrightText: Copyright (c) 2025 TOKITA Hiroshi
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/vhost/vringh.h>
#include <zephyr/drivers/virtio/virtio_config.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/logging/log.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/barrier.h>
#include <string.h>
#include <inttypes.h>

LOG_MODULE_REGISTER(vhost_vringh, CONFIG_VHOST_LOG_LEVEL);

static void vringh_kick_callback(const struct device *dev, uint16_t queue_id, void *ptr)
{
	struct vringh *vrh = ptr;

	ARG_UNUSED(dev);
	ARG_UNUSED(queue_id);

	if ((vrh != NULL) && (vrh->kick != NULL)) {
		vrh->kick(vrh);
	}
}

static inline void vringh_fail_device(struct vringh *vrh)
{
	k_spinlock_key_t key;
	int rc;

	if ((vrh == NULL) || (vrh->dev == NULL)) {
		return;
	}

	key = k_spin_lock(&vrh->lock);
	if (vrh->failed) {
		k_spin_unlock(&vrh->lock, key);
		return;
	}
	vrh->failed = true;
	k_spin_unlock(&vrh->lock, key);

	rc = vhost_set_device_status(vrh->dev, BIT(DEVICE_STATUS_NEEDS_RESET));

	if (rc < 0) {
		LOG_ERR("vhost_set_device_status failed: %d", rc);
	}
}

int vringh_init_device(struct vringh *vrh, const struct device *dev, uint16_t queue_id,
		       struct vhost_buf *desc_bufs, size_t desc_bufs_count,
		       void (*kick_callback)(struct vringh *vrh))
{
	struct vhost_vring vring;
	uint64_t drv_feats;
	int ret;

	if (!vrh || !dev || !desc_bufs || desc_bufs_count == 0) {
		return -EINVAL;
	}

	memset(vrh, 0, sizeof(*vrh));
	ret = vhost_get_virtq(dev, queue_id, &vring);
	if (ret < 0) {
		LOG_ERR("vhost_get_virtq failed: %d", ret);
		return ret;
	}

	if (vring.num > desc_bufs_count) {
		LOG_ERR("Descriptor scratch too small: %zu < %u", desc_bufs_count, vring.num);
		return -E2BIG;
	}

	ret = vhost_get_driver_features(dev, &drv_feats);
	if (ret < 0) {
		LOG_ERR("vhost_get_driver_features failed: %d", ret);
		return ret;
	}

	if ((drv_feats & (BIT64(VIRTIO_RING_F_EVENT_IDX) | BIT64(VIRTIO_RING_F_INDIRECT_DESC) |
			  BIT64(VIRTIO_F_RING_PACKED))) != 0U) {
		LOG_ERR("Unsupported ring features: 0x%" PRIx64, drv_feats);
		return -ENOTSUP;
	}

	if ((vring.num == 0U) || !IS_POWER_OF_TWO(vring.num) || !vring.desc || !vring.avail ||
	    !vring.used) {
		return -EINVAL;
	}

	vrh->vring = vring;
	vrh->dev = dev;
	vrh->queue_id = queue_id;
	vrh->desc_bufs = desc_bufs;
	vrh->desc_bufs_count = desc_bufs_count;
	vrh->kick = kick_callback;

	ret = vhost_register_virtq_notify_cb(dev, queue_id, vringh_kick_callback, (void *)vrh);
	if (ret < 0) {
		LOG_ERR("vhost_register_virtq_notify_cb failed: %d", ret);
		memset(vrh, 0, sizeof(*vrh));
		return ret;
	}

	return 0;
}

int vringh_getdesc(struct vringh *vrh, struct vringh_iov *riov, struct vringh_iov *wiov,
		   uint16_t *head_out)
{
	struct vhost_vring *vr;
	k_spinlock_key_t key;
	size_t filled_read = 0;
	size_t filled_write = 0;
	size_t chain_len = 0;
	size_t count = 0;
	bool seen_write = false;
	uint16_t avail_idx;
	uint16_t head;
	uint16_t idx;
	uint16_t flags;
	int ret;

	if (!vrh || !riov || !wiov || !head_out || (riov->iov == NULL) || (wiov->iov == NULL) ||
	    (riov->max_num == 0U) || (wiov->max_num == 0U)) {
		return -EINVAL;
	}

	if (vrh->dev == NULL) {
		return -ENODEV;
	}

	vr = &vrh->vring;

	key = k_spin_lock(&vrh->lock);
	if (vrh->failed) {
		k_spin_unlock(&vrh->lock, key);
		return -EIO;
	}

	avail_idx = sys_le16_to_cpu(vr->avail->idx);
	if (vrh->last_avail_idx == avail_idx) {
		k_spin_unlock(&vrh->lock, key);
		return 0;
	}

	barrier_dmem_fence_full();
	head = sys_le16_to_cpu(vr->avail->ring[vrh->last_avail_idx % vr->num]);
	k_spin_unlock(&vrh->lock, key);

	if (head >= vr->num) {
		LOG_ERR("Invalid descriptor head: %u", head);
		ret = -EINVAL;
		goto fail_device;
	}

	vringh_iov_reset(riov);
	vringh_iov_reset(wiov);
	idx = head;

	do {
		const struct virtq_desc *d = &vr->desc[idx];
		const uint32_t len = sys_le32_to_cpu(d->len);
		const uint16_t next = sys_le16_to_cpu(d->next);

		flags = sys_le16_to_cpu(d->flags);

		if ((flags & ~(VIRTQ_DESC_F_NEXT | VIRTQ_DESC_F_WRITE)) != 0U) {
			LOG_ERR("Unsupported descriptor flags 0x%x at index %u", flags, idx);
			ret = -ENOTSUP;
			goto fail_device;
		}

		if (chain_len++ >= vr->num) {
			LOG_ERR("Descriptor chain too long: %zu", chain_len);
			ret = -E2BIG;
			goto fail_device;
		}

		if ((flags & VIRTQ_DESC_F_NEXT) && next >= vr->num) {
			LOG_ERR("Invalid next descriptor: %u >= %u", next, vr->num);
			ret = -EINVAL;
			goto fail_device;
		}

		if ((flags & VIRTQ_DESC_F_WRITE) != 0U) {
			seen_write = true;
		} else if (seen_write) {
			LOG_ERR("Readable descriptor after writable at index %u", idx);
			ret = -EINVAL;
			goto fail_device;
		}

		if (len != 0U) {
			vrh->desc_bufs[count].gpa = sys_le64_to_cpu(d->addr);
			vrh->desc_bufs[count].len = len;
			vrh->desc_bufs[count].is_write = !!(flags & VIRTQ_DESC_F_WRITE);
			count++;
		}

		idx = next;
	} while (flags & VIRTQ_DESC_F_NEXT);

	if (count == 0U) {
		LOG_ERR("Descriptor chain contains no non-zero buffers (head %u)", head);
		ret = -EINVAL;
		goto fail_device;
	}

	ret = vhost_prepare_iovec(vrh->dev, vrh->queue_id, head, vrh->desc_bufs, count, riov->iov,
				  riov->max_num, wiov->iov, wiov->max_num, &filled_read,
				  &filled_write);
	if (ret < 0) {
		int rc;

		/* Not consumed: the same descriptor is retried on the next call */
		LOG_ERR("vhost_prepare_iovec failed: %d", ret);
		rc = vhost_release_iovec(vrh->dev, vrh->queue_id, head, 0U);
		if (rc < 0) {
			LOG_ERR("vhost_release_iovec failed: %d", rc);
			vringh_fail_device(vrh);
		}
		vringh_iov_reset(riov);
		vringh_iov_reset(wiov);
		return ret;
	}

	riov->used = filled_read;
	wiov->used = filled_write;
	*head_out = head;

	key = k_spin_lock(&vrh->lock);
	vrh->last_avail_idx++;
	k_spin_unlock(&vrh->lock, key);

	return 1;

fail_device:
	vringh_fail_device(vrh);
	vringh_iov_reset(riov);
	vringh_iov_reset(wiov);

	return ret;
}

int vringh_complete(struct vringh *vrh, uint16_t head, uint32_t total_len)
{
	struct vhost_vring *vr;
	struct virtq_used_elem *ue;
	k_spinlock_key_t key;
	int rc;

	if (!vrh) {
		return -EINVAL;
	}

	if (vrh->dev == NULL) {
		return -ENODEV;
	}

	vr = &vrh->vring;

	if (head >= vr->num) {
		return -EINVAL;
	}

	rc = vhost_release_iovec(vrh->dev, vrh->queue_id, head, total_len);
	if (rc < 0) {
		LOG_ERR("vhost_release_iovec failed: %d", rc);
		vringh_fail_device(vrh);
		return rc;
	}

	key = k_spin_lock(&vrh->lock);

	ue = &vr->used->ring[vrh->last_used_idx % vr->num];
	ue->id = sys_cpu_to_le32((uint32_t)head);
	ue->len = sys_cpu_to_le32(total_len);

	barrier_dmem_fence_full();
	vrh->last_used_idx++;
	vr->used->idx = sys_cpu_to_le16(vrh->last_used_idx);
	vrh->completed++;

	k_spin_unlock(&vrh->lock, key);

	return 0;
}

void vringh_iov_reset(struct vringh_iov *iov)
{
	if (!iov || !iov->iov) {
		return;
	}

	if (iov->consumed > 0 && iov->i < iov->used) {
		iov->iov[iov->i].iov_len += iov->consumed;
		iov->iov[iov->i].iov_base = (char *)iov->iov[iov->i].iov_base - iov->consumed;
	}

	iov->consumed = 0;
	iov->i = 0;
	iov->used = 0;
}

int vringh_need_notify(struct vringh *vrh)
{
	if (!vrh) {
		return -EINVAL;
	}

	if ((vrh->dev == NULL) || (vrh->vring.avail == NULL)) {
		return -ENODEV;
	}

	k_spinlock_key_t key = k_spin_lock(&vrh->lock);
	const uint16_t flags = sys_le16_to_cpu(vrh->vring.avail->flags);

	k_spin_unlock(&vrh->lock, key);

	return !(flags & VIRTQ_AVAIL_F_NO_INTERRUPT);
}

void vringh_notify(struct vringh *vrh)
{
	if ((vrh == NULL) || (vrh->dev == NULL) || (vrh->vring.avail == NULL)) {
		return;
	}

	barrier_dmem_fence_full();

	k_spinlock_key_t key = k_spin_lock(&vrh->lock);
	const uint16_t flags = sys_le16_to_cpu(vrh->vring.avail->flags);

	if (vrh->failed || (vrh->completed == 0U) || (flags & VIRTQ_AVAIL_F_NO_INTERRUPT)) {
		k_spin_unlock(&vrh->lock, key);
		return;
	}

	/* Claim this batch before calling the backend so concurrent completions survive. */
	vrh->completed = 0U;
	k_spin_unlock(&vrh->lock, key);

	int rc = vhost_notify_virtq(vrh->dev, vrh->queue_id);

	if (rc < 0) {
		LOG_ERR("vhost_notify_virtq failed: %d", rc);
		vringh_fail_device(vrh);
		return;
	}
}
