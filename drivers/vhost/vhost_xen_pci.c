/*
 * SPDX-FileCopyrightText: Copyright (c) 2025 TOKITA Hiroshi
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stddef.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/logging/log.h>

#include "vhost_xen.h"

LOG_MODULE_DECLARE(xen_vhost, CONFIG_VHOST_LOG_LEVEL);

#define VIRTIO_PCI_COMMON_OFFSET(member) offsetof(struct virtio_pci_common_cfg, member)

#define VIRTIO_PCI_DEVICE_FEATURE_SELECT VIRTIO_PCI_COMMON_OFFSET(device_feature_select)
#define VIRTIO_PCI_DEVICE_FEATURE        VIRTIO_PCI_COMMON_OFFSET(device_feature)
#define VIRTIO_PCI_DRIVER_FEATURE_SELECT VIRTIO_PCI_COMMON_OFFSET(driver_feature_select)
#define VIRTIO_PCI_DRIVER_FEATURE        VIRTIO_PCI_COMMON_OFFSET(driver_feature)
#define VIRTIO_PCI_MSIX_CONFIG           VIRTIO_PCI_COMMON_OFFSET(msix_config)
#define VIRTIO_PCI_NUM_QUEUES            VIRTIO_PCI_COMMON_OFFSET(num_queues)
#define VIRTIO_PCI_DEVICE_STATUS         VIRTIO_PCI_COMMON_OFFSET(device_status)
#define VIRTIO_PCI_QUEUE_SELECT          VIRTIO_PCI_COMMON_OFFSET(queue_select)
#define VIRTIO_PCI_QUEUE_SIZE            VIRTIO_PCI_COMMON_OFFSET(queue_size)
#define VIRTIO_PCI_QUEUE_MSIX_VECTOR     VIRTIO_PCI_COMMON_OFFSET(queue_msix_vector)
#define VIRTIO_PCI_QUEUE_ENABLE          VIRTIO_PCI_COMMON_OFFSET(queue_enable)
#define VIRTIO_PCI_QUEUE_DESC            VIRTIO_PCI_COMMON_OFFSET(queue_desc)

/* The common configuration ends before the optional notification data field. */
#define VIRTIO_PCI_COMMON_SIZE VIRTIO_PCI_COMMON_OFFSET(queue_notify_data)

#define VIRTIO_PCI_QUEUE_NOTIFY 0x40U
#define VIRTIO_PCI_ISR_STATUS   0x80U
#define PCI_DEVICE_OFFSET 0x100U
#define PCI_BAR_SIZE 8192U
/* Keep MSI-X on a separate page from the virtio registers. */
#define MSIX_TABLE_OFFSET 0x1000U
#define MSIX_PBA_OFFSET 0x1fe0U
#define MSIX_CAP 0x84U
#define MSIX_ENABLE BIT(7)
#define MSIX_FUNCTION_MASK BIT(6)
#define MSIX_VECTOR_MASK BIT(0)
#define MSIX_NO_VECTOR UINT16_MAX
#define PCI_COMMAND_MEMORY BIT(1)
#define PCI_COMMAND_INTX_DISABLE BIT(10)

struct msix_entry {
	uint64_t address;
	uint32_t data;
	uint32_t control;
};

struct vhost_xen_pci {
	uint8_t slot;
	struct msix_entry *table;
	/* The configuration vector follows the per-queue vectors. */
	uint16_t *vectors;
	uint64_t pba[(PCI_BAR_SIZE - MSIX_PBA_OFFSET) / sizeof(uint64_t)];
	uint8_t header[256];
	struct k_spinlock lock;
	bool asserted;
};

static bool msix_enabled(const struct vhost_xen_pci *pci)
{
	return (pci->header[MSIX_CAP + 3U] & MSIX_ENABLE) != 0U;
}

/* The caller holds the PCI lock for table, mask and pending bit updates. */
static int msix_deliver(const struct device *dev, uint16_t vector)
{
	const struct vhost_xen_config *config = dev->config;
	struct vhost_xen_data *data = dev->data;
	struct vhost_xen_pci *pci = config->pci;
	const struct msix_entry *entry = &pci->table[vector];
	uint64_t *pending = &pci->pba[vector / 64U];
	uint64_t bit = BIT64(vector % 64U);
	int ret;

	*pending |= bit;
	if (!msix_enabled(pci) || (pci->header[MSIX_CAP + 3U] & MSIX_FUNCTION_MASK) != 0U ||
	    (entry->control & MSIX_VECTOR_MASK) != 0U) {
		return 0;
	}

	ret = dmop_inject_msi(data->fe.domid, entry->address, entry->data);
	if (ret == 0) {
		*pending &= ~bit;
	}
	return ret;
}

static void msix_replay(const struct device *dev, uint16_t vector)
{
	const struct vhost_xen_config *config = dev->config;
	struct vhost_xen_pci *pci = config->pci;

	if ((pci->pba[vector / 64U] & BIT64(vector % 64U)) != 0U &&
	    msix_deliver(dev, vector) != 0) {
		LOG_ERR("Failed to inject pending MSI-X vector %u", vector);
	}
}

static void msix_access(const struct device *dev, struct ioreq *r, uint32_t offset)
{
	const struct vhost_xen_config *config = dev->config;
	struct vhost_xen_pci *pci = config->pci;
	uint32_t index = (offset - MSIX_TABLE_OFFSET) / sizeof(struct msix_entry);

	if (r->size != 4U && r->size != 8U) {
		return;
	}

	K_SPINLOCK(&pci->lock) {
		if (offset >= MSIX_PBA_OFFSET) {
			if (r->dir == IOREQ_READ) {
				uint32_t pos = offset - MSIX_PBA_OFFSET;

				memcpy(&r->data, (uint8_t *)pci->pba + pos, r->size);
			}
		} else if (index <= config->num_queues) {
			struct msix_entry *entry = &pci->table[index];
			uint8_t *field = (uint8_t *)entry + (offset % sizeof(*entry));

			if (r->dir == IOREQ_READ) {
				memcpy(&r->data, field, r->size);
			} else {
				uint32_t old = entry->control;

				memcpy(field, &r->data, r->size);
				entry->control &= MSIX_VECTOR_MASK;
				if (old != 0U && entry->control == 0U) {
					msix_replay(dev, index);
				}
			}
		}
	}
}

/* The PCI command register and the ISR jointly control the level of INTA. */
static int pci_update_intx(const struct device *dev)
{
	const struct vhost_xen_config *config = dev->config;
	struct vhost_xen_data *data = dev->data;
	struct vhost_xen_pci *pci = config->pci;
	bool pending = !msix_enabled(pci) && atomic_get(&data->be.irq_status) != 0;
	bool level = pending && (sys_get_le16(&pci->header[4]) & PCI_COMMAND_INTX_DISABLE) == 0U;
	int ret = 0;

	pci->header[6] = BIT(4) | (pending ? BIT(3) : 0U);
	if (level != pci->asserted) {
		ret = dmop_set_pci_intx_level(data->fe.domid, config->pci->slot, 0, level);
		if (ret == 0) {
			pci->asserted = level;
		}
	}
	return ret;
}

static int signal_interrupt(const struct device *dev, uint8_t bits, uint16_t queue_id)
{
	const struct vhost_xen_config *config = dev->config;
	struct vhost_xen_data *data = dev->data;
	int ret;
	k_spinlock_key_t key = k_spin_lock(&config->pci->lock);

	if (msix_enabled(config->pci)) {
		uint16_t src = bits == VIRTIO_QUEUE_INTERRUPT ? queue_id
							     : config->num_queues;
		uint16_t vector = config->pci->vectors[src];

		ret = vector == MSIX_NO_VECTOR ? 0 : msix_deliver(dev, vector);
	} else {
		atomic_or(&data->be.irq_status, bits);
		ret = pci_update_intx(dev);
	}
	k_spin_unlock(&config->pci->lock, key);
	return ret;
}

static void pci_cap(uint8_t *cap, uint8_t next, uint8_t type, uint32_t offset, uint32_t size)
{
	cap[0] = 0x09U; /* Vendor-specific capability */
	cap[1] = next;
	cap[2] = type == 2U ? 20U : 16U;
	cap[3] = type;
	/* All capabilities use BAR0 and a shared notification address. */
	sys_put_le32(offset, &cap[8]);
	sys_put_le32(size, &cap[12]);
}

static void pci_init_header(const struct vhost_xen_config *config)
{
	uint8_t *h = config->pci->header;

	sys_put_le16(0x1af4U, h);
	sys_put_le16(0x1040U + config->device_id, &h[2]);
	h[6] = BIT(4); /* Capabilities list */
	h[8] = 1U;
	h[11] = 0xffU; /* Other device */
	sys_put_le32(config->base, &h[0x10]);
	sys_put_le16(0x1af4U, &h[0x2c]);
	sys_put_le16(config->device_id, &h[0x2e]);
	h[0x34] = 0x40U;
	h[0x3d] = 1U; /* INTA */
	pci_cap(&h[0x40], 0x50, 1, 0, VIRTIO_PCI_COMMON_SIZE);
	pci_cap(&h[0x50], 0x64, 2, VIRTIO_PCI_QUEUE_NOTIFY, 4);
	pci_cap(&h[0x64], config->config_data_len > 0U ? 0x74 : MSIX_CAP, 3,
		VIRTIO_PCI_ISR_STATUS, 1);
	if (config->config_data_len > 0U) {
		pci_cap(&h[0x74], MSIX_CAP, 4, PCI_DEVICE_OFFSET, config->config_data_len);
	}

	h[MSIX_CAP] = 0x11U;
	/* Table size is encoded as the number of entries minus one. */
	sys_put_le16(config->num_queues, &h[MSIX_CAP + 2U]);
	sys_put_le32(MSIX_TABLE_OFFSET, &h[MSIX_CAP + 4U]);
	sys_put_le32(MSIX_PBA_OFFSET, &h[MSIX_CAP + 8U]);
	for (uint16_t i = 0U; i <= config->num_queues; i++) {
		config->pci->table[i].control = MSIX_VECTOR_MASK;
		config->pci->vectors[i] = MSIX_NO_VECTOR;
	}
}

static void pci_config_access(const struct device *dev, struct ioreq *r)
{
	const struct vhost_xen_config *config = dev->config;
	struct vhost_xen_pci *pci = config->pci;
	uint32_t off = (uint32_t)r->addr;
	uint8_t *h = pci->header;

	if (r->size > 4U || off > sizeof(pci->header) - r->size) {
		r->data = UINT32_MAX;
		return;
	}

	K_SPINLOCK(&pci->lock) {
		if (r->dir == IOREQ_READ) {
			r->data = 0;
			memcpy(&r->data, &h[off], r->size);
		} else if (off + r->size == MSIX_CAP + 4U) {
			uint8_t flags = r->data >> ((r->size - 1U) * 8U);

			pci->header[MSIX_CAP + 3U] = flags & (MSIX_ENABLE | MSIX_FUNCTION_MASK);
			if (pci_update_intx(dev) != 0) {
				LOG_ERR("Failed to switch INTA mode");
			}
			if (msix_enabled(pci) && (flags & MSIX_FUNCTION_MASK) == 0U) {
				for (uint16_t i = 0U; i <= config->num_queues; i++) {
					msix_replay(dev, i);
				}
			}
		} else if (off == 4U || off == 5U) {
			uint16_t command = sys_get_le16(&h[4]);

			memcpy((uint8_t *)&command + (off - 4U), &r->data, MIN(r->size, 6U - off));
			sys_put_le16(
				command & (PCI_COMMAND_INTX_DISABLE | BIT(2) | PCI_COMMAND_MEMORY),
				&h[4]);
			if (pci_update_intx(dev) != 0) {
				LOG_ERR("Failed to update INTA");
			}
		} else if (off == 0x10U && r->size == 4U) {
			/* Respond to BAR sizing probes. Xen traps a fixed guest window. */
			sys_put_le32((uint32_t)r->data == UINT32_MAX ? ~(PCI_BAR_SIZE - 1U)
								     : config->base,
				     &h[off]);
		} else if (off == 0x3cU) {
			h[off] = r->data;
		}
	}
}

static int pci_map_config(const struct device *dev)
{
	const struct vhost_xen_config *config = dev->config;
	struct vhost_xen_data *data = dev->data;
	uint32_t sbdf = XEN_DMOP_PCI_SBDF(0, 0, config->pci->slot, 0);

	pci_init_header(config);
	return dmop_map_io_range_to_ioreq_server(data->fe.domid, data->fe.servid,
					       XEN_DMOP_IO_RANGE_PCI, sbdf, sbdf);
}

static void read_register(const struct device *dev, struct ioreq *r, size_t addr_offset)
{
	const struct vhost_xen_config *config = dev->config;
	struct vhost_xen_data *data = dev->data;
	const uint16_t queue_id = atomic_get(&data->be.queue_sel);

	switch (addr_offset) {
	case VIRTIO_PCI_DEVICE_FEATURE_SELECT:
		r->data = data->be.device_features_sel;
		break;
	case VIRTIO_PCI_DRIVER_FEATURE_SELECT:
		r->data = data->be.driver_features_sel;
		break;
	case VIRTIO_PCI_QUEUE_SELECT:
		r->data = queue_id;
		break;
	case VIRTIO_PCI_DEVICE_FEATURE:
		r->data = vhost_xen_read_device_features(dev);
		break;
	case VIRTIO_PCI_DRIVER_FEATURE:
		r->data = vhost_xen_read_driver_features(dev);
		break;
	case VIRTIO_PCI_QUEUE_SIZE:
		if (queue_id < config->num_queues) {
			r->data = atomic_get(&data->vq_ctx[queue_id].queue_size);
			if (r->data == 0U) {
				r->data = config->queue_size_max;
			}
		}
		break;
	case VIRTIO_PCI_DEVICE_STATUS:
		r->data = atomic_get(&data->be.status);
		break;
	case VIRTIO_PCI_ISR_STATUS:
		K_SPINLOCK(&config->pci->lock) {
			r->data = atomic_clear(&data->be.irq_status);
			if (pci_update_intx(dev) != 0) {
				LOG_ERR("Failed to clear INTA");
			}
		}
		break;
	case VIRTIO_PCI_QUEUE_ENABLE:
		if (queue_id < config->num_queues) {
			r->data = vhost_queue_ready(dev, queue_id);
		}
		break;
	default:
		break;
	}
}

static void write_register(const struct device *dev, struct ioreq *r, size_t addr_offset)
{
	const struct vhost_xen_config *config = dev->config;
	struct vhost_xen_data *data = dev->data;
	const uint16_t queue_id = atomic_get(&data->be.queue_sel);

	switch (addr_offset) {
	case VIRTIO_PCI_DEVICE_FEATURE_SELECT:
		data->be.device_features_sel = r->data;
		break;
	case VIRTIO_PCI_DRIVER_FEATURE_SELECT:
		data->be.driver_features_sel = r->data;
		break;
	case VIRTIO_PCI_DRIVER_FEATURE:
		vhost_xen_write_driver_features(dev, r->data);
		break;
	case VIRTIO_PCI_DEVICE_STATUS:
		vhost_xen_set_status(dev, r->data);
		if (r->data == 0U) {
			K_SPINLOCK(&config->pci->lock) {
				memset(config->pci->pba, 0, sizeof(config->pci->pba));
				for (uint16_t i = 0U; i <= config->num_queues; i++) {
					config->pci->vectors[i] = MSIX_NO_VECTOR;
				}
				if (pci_update_intx(dev) != 0) {
					LOG_ERR("Failed to reset INTA");
				}
			}
		}
		break;
	case VIRTIO_PCI_QUEUE_NOTIFY:
		vhost_xen_queue_notify(dev, r->data);
		break;
	case VIRTIO_PCI_QUEUE_SIZE:
		vhost_xen_set_queue_size(dev, r->data);
		break;
	case VIRTIO_PCI_QUEUE_ENABLE:
		if (queue_id >= config->num_queues || r->data != 1U ||
		    vhost_queue_ready(dev, queue_id)) {
			break;
		}
		if (atomic_get(&data->vq_ctx[queue_id].queue_size) == 0) {
			atomic_set(&data->vq_ctx[queue_id].queue_size, config->queue_size_max);
		}
		vhost_xen_queue_enable(dev, true);
		break;
	case VIRTIO_PCI_QUEUE_SELECT:
		atomic_set(&data->be.queue_sel, r->data);
		break;
	default:
		break;
	}
}

static void pci_bar_access(const struct device *dev, struct ioreq *r)
{
	const struct vhost_xen_config *config = dev->config;
	struct vhost_xen_data *data = dev->data;
	uint64_t off = r->addr - config->base;
	bool write = r->dir == IOREQ_WRITE;

	if (!write) {
		r->data = 0;
	}
	if (off >= PCI_BAR_SIZE || (config->pci->header[4] & PCI_COMMAND_MEMORY) == 0U) {
		return;
	}
	if (off >= MSIX_TABLE_OFFSET) {
		msix_access(dev, r, off);
		return;
	}
	if (off >= PCI_DEVICE_OFFSET) {
		off -= PCI_DEVICE_OFFSET;
		if (!write && off + r->size <= config->config_data_len) {
			memcpy(&r->data, &config->config_data[off], r->size);
		}
		return;
	}

	if (off == VIRTIO_PCI_NUM_QUEUES) {
		r->data = config->num_queues;
		return;
	}
	if (off == VIRTIO_PCI_MSIX_CONFIG || off == VIRTIO_PCI_QUEUE_MSIX_VECTOR) {
		uint16_t src = config->num_queues;

		if (off == VIRTIO_PCI_QUEUE_MSIX_VECTOR) {
			src = atomic_get(&data->be.queue_sel);
			if (src >= config->num_queues) {
				r->data = MSIX_NO_VECTOR;
				return;
			}
		}
		K_SPINLOCK(&config->pci->lock) {
			if (write) {
				config->pci->vectors[src] = r->data <= config->num_queues
								    ? r->data : MSIX_NO_VECTOR;
			} else {
				r->data = config->pci->vectors[src];
			}
		}
		return;
	}

	/* queue_desc, queue_driver and queue_device support 32- and 64-bit accesses. */
	if (off >= VIRTIO_PCI_QUEUE_DESC && off + r->size <= VIRTIO_PCI_COMMON_SIZE &&
	    (r->size == 4U || r->size == 8U)) {
		const uint16_t queue_id = atomic_get(&data->be.queue_sel);
		uint8_t *addr;

		if (queue_id >= config->num_queues) {
			return;
		}
		addr = (uint8_t *)data->vq_ctx[queue_id].virtq_parts_gpa;
		addr += off - VIRTIO_PCI_QUEUE_DESC;

		if (write) {
			memcpy(addr, &r->data, r->size);
		} else {
			memcpy(&r->data, addr, r->size);
		}
		return;
	}

	if (write) {
		write_register(dev, r, off);
	} else {
		read_register(dev, r, off);
	}
}

static void pci_access(const struct device *dev, struct ioreq *r)
{
	if (r->count != 1U || r->data_is_ptr != 0U || r->size > 8U ||
	    !is_power_of_two(r->size) || !IS_ALIGNED(r->addr, r->size)) {
		r->data = UINT64_MAX;
		return;
	}
	if (r->dir == IOREQ_WRITE && r->size < 8U) {
		r->data &= BIT64(r->size * 8U) - 1U;
	}
	if (r->type == IOREQ_TYPE_PCI_CONFIG) {
		pci_config_access(dev, r);
	} else if (r->type == IOREQ_TYPE_COPY) {
		pci_bar_access(dev, r);
	}
}

static const struct vhost_xen_transport pci_transport = {
	.map_config = pci_map_config,
	.access = pci_access,
	.signal = signal_interrupt,
};

#define MSIX_MAX_VECTORS ((MSIX_PBA_OFFSET - MSIX_TABLE_OFFSET) / sizeof(struct msix_entry))
#define VHOST_XEN_PCI_INST(idx)                                                                    \
	BUILD_ASSERT(DT_REG_SIZE(idx) == PCI_BAR_SIZE &&                                           \
		DT_REG_ADDR(idx) <= UINT32_MAX && IS_ALIGNED(DT_REG_ADDR(idx), PCI_BAR_SIZE) &&    \
		DT_PROP(idx, pci_device) < 32U &&                                                  \
		DT_PROP_LEN_OR(idx, config_data, 0) <= MSIX_TABLE_OFFSET - PCI_DEVICE_OFFSET &&    \
		Q_NUM(idx) < MSIX_MAX_VECTORS);                                                    \
	static struct msix_entry table_##idx[Q_NUM(idx) + 1U];                                     \
	static uint16_t vectors_##idx[Q_NUM(idx) + 1U];                                            \
	static struct vhost_xen_pci pci_##idx = {                                                  \
		.slot = DT_PROP(idx, pci_device),                                                  \
		.table = table_##idx,                                                              \
		.vectors = vectors_##idx,                                                          \
	};                                                                                         \
	VHOST_XEN_INST(idx, pci_transport, &pci_##idx)

DT_FOREACH_STATUS_OKAY(xen_vhost_pci, VHOST_XEN_PCI_INST)
