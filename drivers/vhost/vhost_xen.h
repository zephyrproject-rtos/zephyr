/*
 * SPDX-FileCopyrightText: Copyright (c) 2025 TOKITA Hiroshi
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_VHOST_XEN_H_
#define ZEPHYR_DRIVERS_VHOST_XEN_H_

#include <zephyr/device.h>
#include <zephyr/drivers/vhost.h>
#include <zephyr/drivers/virtio/virtio_config.h>
#include <zephyr/kernel.h>
#include <zephyr/xen/events.h>
#include <zephyr/xen/dmop.h>
#include <xen/public/hvm/ioreq.h>

struct vhost_xen_transport {
	/* Optional hooks before server creation and after mapping the register window. */
	int (*query_irq)(const struct device *dev);
	int (*map_config)(const struct device *dev);
	void (*access)(const struct device *dev, struct ioreq *r);
	int (*signal)(const struct device *dev, uint8_t bits, uint16_t queue_id);
};

enum virtq_parts {
	VIRTQ_DESC = 0,
	VIRTQ_AVAIL,
	VIRTQ_USED,
	NUM_OF_VIRTQ_PARTS,
};

struct vhost_xen_config {
	const struct vhost_xen_transport *transport;
	struct vhost_xen_pci *pci;
	k_thread_stack_t *workq_stack;
	size_t workq_stack_size;
	int workq_priority;

	uint16_t num_queues;
	uint16_t queue_size_max;
	uint8_t device_id;
	uint32_t vendor_id;
	uintptr_t base;
	size_t reg_size;
	uint8_t *config_data;
	size_t config_data_len;

	uint64_t device_features;
};

struct mapped_pages_chunk {
	size_t count;
	struct mapped_pages *map;
	bool releasing;
};

struct virtq_callback {
	void (*cb)(const struct device *dev, uint16_t queue_id, void *user_data);
	void *data;
};

struct virtq_context {
	/* One entry per descriptor plus a final entry for the ring mappings. */
	struct mapped_pages_chunk *pages_chunks;
	struct virtq_callback queue_notify_cb;
	atomic_t queue_size;
	atomic_t queue_ready_notified;
	uint64_t virtq_parts_gpa[NUM_OF_VIRTQ_PARTS];
	struct k_spinlock lock;
};

struct vhost_xen_data {
	struct k_work_delayable init_work;
	struct k_work_delayable isr_work;
	struct k_work_delayable ready_work;
	struct k_work_q workq;
	const struct device *dev;
	atomic_t initialized;
	atomic_t retry;

	evtchn_port_t ioserv_port;
	struct shared_iopage *shared_iopage;
	uint32_t vcpus;

	struct {
		ioservid_t servid;
		domid_t domid;
		uint32_t deviceid;
		uint32_t irq;
		uintptr_t base;
	} fe;

	struct {
		uint64_t driver_features;
		uint32_t device_features_sel;
		uint32_t driver_features_sel;
		atomic_t irq_status;
		atomic_t status;
		atomic_t queue_sel;
	} be;

	atomic_t notify_queue_id; /**< Temporary variable to pass to workq */
	struct virtq_callback queue_ready_cb;
	struct virtq_context *vq_ctx;
};

extern const struct vhost_driver_api vhost_driver_xen_api;

int vhost_xen_init(const struct device *dev);
uint32_t vhost_xen_read_device_features(const struct device *dev);
uint32_t vhost_xen_read_driver_features(const struct device *dev);
void vhost_xen_write_driver_features(const struct device *dev, uint32_t value);
void vhost_xen_set_status(const struct device *dev, uint64_t status);
void vhost_xen_queue_notify(const struct device *dev, uint64_t queue_id);
void vhost_xen_set_queue_size(const struct device *dev, uint64_t size);
void vhost_xen_queue_enable(const struct device *dev, bool enable);

#define VQCTX_INIT(n, idx)                                                                         \
	{                                                                                          \
		.pages_chunks = vhost_xen_pages_chunks_##idx[n],                                   \
	}

#define Q_NUM(idx)    DT_PROP(idx, num_queues)
#define Q_SZ_MAX(idx) DT_PROP(idx, queue_size_max)

#define VHOST_XEN_INST(idx, ops, pci_data)                                                         \
	static K_THREAD_STACK_DEFINE(workq_stack_##idx, DT_PROP_OR(idx, stack_size, 4096));        \
	static uint8_t config_data##idx[] = DT_PROP_OR(idx, config_data, {});                      \
	static const struct vhost_xen_config vhost_xen_config_##idx = {                            \
		.transport = &(ops),                                                               \
		.pci = (pci_data),                                                                 \
		.queue_size_max = Q_SZ_MAX(idx),                                                   \
		.num_queues = Q_NUM(idx),                                                          \
		.device_id = DT_PROP(idx, device_id),                                              \
		.vendor_id = DT_PROP_OR(idx, vendor_id, 0),                                        \
		.base = DT_REG_ADDR(idx),                                                          \
		.reg_size = DT_REG_SIZE(idx),                                                      \
		.config_data = config_data##idx,                                                   \
		.config_data_len = sizeof(config_data##idx),                                       \
		.workq_stack = (k_thread_stack_t *)&workq_stack_##idx,                             \
		.workq_stack_size = K_THREAD_STACK_SIZEOF(workq_stack_##idx),                      \
		.workq_priority = DT_PROP_OR(idx, priority, 0),                                    \
		.device_features = BIT64(VIRTIO_F_VERSION_1) | BIT64(VIRTIO_F_ACCESS_PLATFORM),    \
	};                                                                                         \
	static struct mapped_pages_chunk vhost_xen_pages_chunks_##idx[Q_NUM(idx)]                  \
								     [Q_SZ_MAX(idx) + 1];          \
	static struct virtq_context vhost_xen_vq_ctx_##idx[Q_NUM(idx)] = {                         \
		LISTIFY(Q_NUM(idx), VQCTX_INIT, (,), idx),                                            \
		};                                                                                 \
	static struct vhost_xen_data vhost_xen_data_##idx = {                                      \
		.vq_ctx = vhost_xen_vq_ctx_##idx,                                                  \
		.fe.base = -1,                                                                     \
		.ioserv_port = -1,                                                                 \
		.fe.servid = -1,                                                                   \
	};                                                                                         \
	DEVICE_DT_DEFINE(idx, vhost_xen_init, NULL, &vhost_xen_data_##idx,                         \
			 &vhost_xen_config_##idx, POST_KERNEL, 100, &vhost_driver_xen_api);

#endif /* ZEPHYR_DRIVERS_VHOST_XEN_H_ */
