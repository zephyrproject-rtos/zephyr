/*
 * SPDX-FileCopyrightText: Copyright (c) 2025 TOKITA Hiroshi
 * SPDX-License-Identifier: Apache-2.0
 */

#include <inttypes.h>
#include <stdlib.h>
#include <xs.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/logging/log.h>

#include "vhost_xen.h"

LOG_MODULE_DECLARE(xen_vhost, CONFIG_VHOST_LOG_LEVEL);

#define VIRTIO_MMIO_MAGIC             0x74726976
#define VIRTIO_MMIO_SUPPORTED_VERSION 2

static int signal_interrupt(const struct device *dev, uint8_t bits, uint16_t queue_id)
{
	struct vhost_xen_data *data = dev->data;
	int ret;

	atomic_or(&data->be.irq_status, bits);
	ret = dmop_set_irq_level(data->fe.domid, data->fe.irq, 1);
	if (ret != 0) {
		return ret;
	}
	return dmop_set_irq_level(data->fe.domid, data->fe.irq, 0);
}

static int mmio_query_irq(const struct device *dev)
{
	struct vhost_xen_data *data = dev->data;
	char buf[65];
	ssize_t len;
	char *endptr;

	snprintf(buf, sizeof(buf), "backend/virtio/%d/%d/irq", data->fe.domid, data->fe.deviceid);

	len = xs_read(buf, buf, sizeof(buf), XS_TRANSACTION_NONE);
	if (len <= 0 || (size_t)len >= sizeof(buf)) {
		return -EINVAL;
	}

	uintptr_t irq_val = strtol(buf, &endptr, 10);

	if (endptr == buf || *endptr != '\0' || irq_val >= UINT32_MAX) {
		return -EINVAL;
	}

	data->fe.irq = irq_val;
	return 0;
}

static void read_register(const struct device *dev, struct ioreq *r, size_t addr_offset)
{
	const size_t config_offset = addr_offset - VIRTIO_MMIO_CONFIG;
	const struct vhost_xen_config *config = dev->config;
	struct vhost_xen_data *data = dev->data;

	LOG_DBG("count %u: size: %u vp_eport: %u state: %d df: %d type: %d", r->count, r->size,
		r->vp_eport, r->state, r->df, r->type);

	switch (addr_offset) {
	case VIRTIO_MMIO_MAGIC_VALUE:
		r->data = VIRTIO_MMIO_MAGIC;
		break;
	case VIRTIO_MMIO_VERSION:
		r->data = VIRTIO_MMIO_SUPPORTED_VERSION;
		break;
	case VIRTIO_MMIO_DEVICE_ID:
		r->data = config->device_id;
		break;
	case VIRTIO_MMIO_VENDOR_ID:
		r->data = config->vendor_id;
		break;
	case VIRTIO_MMIO_DEVICE_FEATURES_SEL:
		r->data = data->be.device_features_sel;
		break;
	case VIRTIO_MMIO_DRIVER_FEATURES_SEL:
		r->data = data->be.driver_features_sel;
		break;
	case VIRTIO_MMIO_QUEUE_SEL:
		r->data = atomic_get(&data->be.queue_sel);
		break;
	case VIRTIO_MMIO_DEVICE_FEATURES:
		r->data = vhost_xen_read_device_features(dev);
		break;
	case VIRTIO_MMIO_DRIVER_FEATURES:
		r->data = vhost_xen_read_driver_features(dev);
		break;
	case VIRTIO_MMIO_QUEUE_SIZE_MAX:
		r->data = config->queue_size_max;
		break;
	case VIRTIO_MMIO_STATUS:
		r->data = atomic_get(&data->be.status);
		break;
	case VIRTIO_MMIO_INTERRUPT_STATUS:
		r->data = atomic_clear(&data->be.irq_status);
		break;
	case VIRTIO_MMIO_QUEUE_READY:
		r->data = vhost_queue_ready(dev, atomic_get(&data->be.queue_sel));
		break;
	default:
		if ((config_offset % 4) == 0 &&
		    (config_offset < ROUND_DOWN(config->config_data_len, 4))) {
			r->data = sys_read32((mem_addr_t)(config->config_data + config_offset));
		} else {
			r->data = -1;
		}
		break;
	}

	LOG_DBG("r/%zx %" PRIx64, addr_offset, r->data);
}

static void write_register(const struct device *dev, struct ioreq *r, size_t addr_offset)
{
	const struct vhost_xen_config *config = dev->config;
	struct vhost_xen_data *data = dev->data;
	const uint16_t queue_id = atomic_get(&data->be.queue_sel);

	LOG_DBG("w/%zx %" PRIx64, addr_offset, r->data);

	switch (addr_offset) {
	case VIRTIO_MMIO_DEVICE_FEATURES_SEL:
		data->be.device_features_sel = r->data;
		break;
	case VIRTIO_MMIO_DRIVER_FEATURES_SEL:
		data->be.driver_features_sel = r->data;
		break;
	case VIRTIO_MMIO_DRIVER_FEATURES:
		vhost_xen_write_driver_features(dev, r->data);
		break;
	case VIRTIO_MMIO_INTERRUPT_ACK:
		if (r->data != 0U) {
			atomic_and(&data->be.irq_status, ~r->data);
		}
		break;
	case VIRTIO_MMIO_STATUS:
		vhost_xen_set_status(dev, r->data);
		break;
	case VIRTIO_MMIO_QUEUE_DESC_LOW:
	case VIRTIO_MMIO_QUEUE_DESC_HIGH:
	case VIRTIO_MMIO_QUEUE_AVAIL_LOW:
	case VIRTIO_MMIO_QUEUE_AVAIL_HIGH:
	case VIRTIO_MMIO_QUEUE_USED_LOW:
	case VIRTIO_MMIO_QUEUE_USED_HIGH:
		if (queue_id < config->num_queues) {
			const size_t part = (addr_offset - VIRTIO_MMIO_QUEUE_DESC_LOW) / 0x10;
			const bool hi = !!((addr_offset - VIRTIO_MMIO_QUEUE_DESC_LOW) % 0x10);
			uint64_t *p_gpa = &data->vq_ctx[queue_id].virtq_parts_gpa[part];

			*p_gpa = hi ? ((r->data << 32) | (*p_gpa & UINT32_MAX))
				    : (r->data | (*p_gpa & 0xFFFFFFFF00000000));
		}
		break;
	case VIRTIO_MMIO_QUEUE_NOTIFY:
		vhost_xen_queue_notify(dev, r->data);
		break;
	case VIRTIO_MMIO_QUEUE_SIZE:
		vhost_xen_set_queue_size(dev, r->data);
		break;
	case VIRTIO_MMIO_QUEUE_READY:
		vhost_xen_queue_enable(dev, r->data != 0U);
		break;
	case VIRTIO_MMIO_QUEUE_SEL:
		atomic_set(&data->be.queue_sel, r->data);
		break;
	default:
		break;
	}
}

static void mmio_access(const struct device *dev, struct ioreq *r)
{
	const struct vhost_xen_config *config = dev->config;
	size_t offset = r->addr - config->base;

	if (r->dir == IOREQ_WRITE) {
		write_register(dev, r, offset);
	} else {
		read_register(dev, r, offset);
	}
}

static const struct vhost_xen_transport mmio_transport = {
	.query_irq = mmio_query_irq,
	.access = mmio_access,
	.signal = signal_interrupt,
};

#define VHOST_XEN_MMIO_INST(idx) VHOST_XEN_INST(idx, mmio_transport, NULL)

DT_FOREACH_STATUS_OKAY(xen_vhost_mmio, VHOST_XEN_MMIO_INST)
