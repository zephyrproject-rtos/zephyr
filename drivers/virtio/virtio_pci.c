/*
 * Copyright (c) 2024 Antmicro <www.antmicro.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stddef.h>
#include <zephyr/device.h>
#include <zephyr/drivers/pcie/cap.h>
#include <zephyr/drivers/pcie/pcie.h>
#include <zephyr/kernel/mm.h>
#include <zephyr/logging/log.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/drivers/virtio.h>
#include <zephyr/drivers/virtio/virtqueue.h>
#include "virtio_common.h"

#define DT_DRV_COMPAT virtio_pci

LOG_MODULE_REGISTER(virtio_pci, CONFIG_VIRTIO_LOG_LEVEL);

/*
 * Based on Virtual I/O Device (VIRTIO) Version 1.3 specification:
 * https://docs.oasis-open.org/virtio/virtio/v1.3/csd01/virtio-v1.3-csd01.pdf
 */

struct virtio_pci_cap {
	uint8_t cap_vndr;
	uint8_t cap_next;
	uint8_t cap_len;
	uint8_t cfg_type;
	uint8_t bar;
	uint8_t id;
	uint8_t pad[2];
	uint32_t offset;
	uint32_t length;
};

struct virtio_pci_notify_cap {
	struct virtio_pci_cap cap;
	uint32_t notify_off_multiplier;
};

struct virtio_pci_common_cfg {
	uint32_t device_feature_select; /* read-write */
	uint32_t device_feature;        /* read-only for driver */
	uint32_t driver_feature_select; /* read-write */
	uint32_t driver_feature;        /* read-write */
	uint16_t config_msix_vector;    /* read-write */
	uint16_t num_queues;            /* read-only for driver */
	uint8_t device_status;          /* read-write */
	uint8_t config_generation;      /* read-only for driver */

	uint16_t queue_select;      /* read-write */
	uint16_t queue_size;        /* read-write */
	uint16_t queue_msix_vector; /* read-write */
	uint16_t queue_enable;      /* read-write */
	uint16_t queue_notify_off;  /* read-only for driver */
	uint32_t queue_desc[2];     /* read-write */
	uint32_t queue_driver[2];   /* read-write */
	uint32_t queue_device[2];   /* read-write */
	uint16_t queue_notify_data; /* read-only for driver */
	uint16_t queue_reset;       /* read-write */

	uint16_t admin_queue_index; /* read-only for driver */
	uint16_t admin_queue_num;   /* read-only for driver */
};

#define VIRTIO_PCI_CAP_COMMON_CFG 1
#define VIRTIO_PCI_CAP_NOTIFY_CFG 2
#define VIRTIO_PCI_CAP_ISR_CFG 3
#define VIRTIO_PCI_CAP_DEVICE_CFG 4
#define VIRTIO_PCI_CAP_PCI_CFG 5
#define VIRTIO_PCI_CAP_SHARED_MEMORY_CFG 8
#define VIRTIO_PCI_CAP_VENDOR_CFG 9

#define VIRTIO_PCI_CAP_MIN_DWORD (0x40U / sizeof(uint32_t))
#define VIRTIO_PCI_CONF_DWORDS   (256U / sizeof(uint32_t))
#define VIRTIO_PCI_MAX_CAPS      48U
#define VIRTIO_PCI_MAX_BAR       5U
#define VIRTIO_PCI_COMMON_CFG_MIN_LEN                                                              \
	offsetof(struct virtio_pci_common_cfg, queue_notify_data)

#define VIRTIO_PCI_CMD_INTX_DISABLE 0x00000400U
#define VIRTIO_PCI_MSIX_NO_VECTOR   0xffff

struct virtio_pci_cap_spec {
	uint8_t cfg_type;
	size_t min_len;
	bool fixed_len;
	size_t align;
};

struct virtio_pci_cap_map {
	uint8_t *addr;
	size_t len;
};

struct virtio_pci_vq {
	struct virtq vq;
	uint32_t notify_offset;
};

struct virtio_pci_data {
	volatile struct virtio_pci_common_cfg *common_cfg;
	void *device_specific_cfg;
	size_t dev_cfg_len;
	volatile uint8_t *isr_status;
	volatile uint8_t *notify_cfg;
	size_t notify_cfg_len;
	uint32_t notify_off_multiplier;

	struct virtio_pci_vq *virtqueues;
	uint16_t virtqueue_count;

	struct k_spinlock isr_lock;
};

struct virtio_pci_config {
	struct pcie_dev *pcie;
};

/*
 * Even though a virtio device is exposed as a PCI device, it's not a physical
 * one, so we don't have to care about cache flushing/invalidating like we would
 * with a real device that may write to the memory from the outside. Whatever
 * will be written/read to shared memory by the virtio device will be
 * written/read by a hypervisor running on the same cpu as zephyr guest, so the
 * caches will stay coherent
 */

void virtio_pci_isr(const struct device *dev)
{
	struct virtio_pci_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->isr_lock);

	if (data->isr_status != NULL) {
		virtio_isr(dev, *data->isr_status, data->virtqueue_count);
	}

	k_spin_unlock(&data->isr_lock, key);
}

static uint32_t virtio_pci_read_status(const struct device *dev)
{
	struct virtio_pci_data *data = dev->data;

	return data->common_cfg->device_status;
}

static int virtio_pci_reset(const struct device *dev)
{
	struct virtio_pci_data *data = dev->data;

	/*
	 * According to spec 4.1.4.3.1 and spec 2.4.2 to reset the device we
	 * must write 0 to the device_status register and wait until we read 0
	 * from it, which means that reset is complete
	 */
	data->common_cfg->device_status = 0U;

	return virtio_wait_reset(dev, virtio_pci_read_status);
}

static void virtio_pci_notify_queue(const struct device *dev, uint16_t queue_idx)
{
	struct virtio_pci_data *data = dev->data;

	if (queue_idx >= data->virtqueue_count) {
		return;
	}

	struct virtio_pci_vq *pvq = &data->virtqueues[queue_idx];

	if (!virtq_notification_needed(&pvq->vq)) {
		return;
	}

	/*
	 * Because currently we are not negotiating VIRTIO_F_NOTIFICATION_DATA
	 * and VIRTIO_F_NOTIF_CONFIG_DATA, in order to notify the queue we have
	 * to write its index to notify_cfg at the offset
	 * cap.offset + queue_notify_off * notify_off_multiplier,
	 * which here is reduced to queue_notify_off * notify_off_multiplier,
	 * because data->notify_cfg was mapped in virtio_pci_map_cap() to start
	 * at cap.offset. See spec 4.1.4.4 for the offset formula, and spec
	 * 4.1.5.2 and spec 4.1.5.2.1 for the value written
	 */
	volatile uint16_t *notify_addr =
		(volatile uint16_t *)(data->notify_cfg + pvq->notify_offset);

	*notify_addr = sys_cpu_to_le16(queue_idx);
}

/*
 * According to the spec 4.1.3.1, PCI virtio driver must use n byte accesses for n byte fields,
 * except for 64 bit fields where 32 bit accesses have to be used, so we are using this
 * function to write 64 bit values to 64 bit fields
 */
static void virtio_pci_write64(uint64_t val, volatile uint32_t *dst)
{
	dst[0] = sys_cpu_to_le32((uint32_t)val);
	dst[1] = sys_cpu_to_le32((uint32_t)(val >> 32U));
}

static void virtio_pci_set_virtqueue(
	const struct device *dev, uint16_t virtqueue_n, struct virtq *virtqueue)
{
	struct virtio_pci_data *data = dev->data;

	data->common_cfg->queue_select = sys_cpu_to_le16(virtqueue_n);
	barrier_dmem_fence_full();

	data->common_cfg->queue_size = sys_cpu_to_le16(virtqueue->num);
	virtio_pci_write64(k_mem_phys_addr(virtqueue->desc), data->common_cfg->queue_desc);
	virtio_pci_write64(k_mem_phys_addr(virtqueue->avail), data->common_cfg->queue_driver);
	virtio_pci_write64(k_mem_phys_addr(virtqueue->used), data->common_cfg->queue_device);
	data->common_cfg->queue_msix_vector = sys_cpu_to_le16(VIRTIO_PCI_MSIX_NO_VECTOR);
	barrier_dmem_fence_full();
	data->common_cfg->queue_enable = sys_cpu_to_le16(1);
}

static int virtio_pci_init_virtqueues(
	const struct device *dev, uint16_t num_queues, virtio_enumerate_queues cb, void *opaque)
{
	struct virtio_pci_data *data = dev->data;
	uint16_t queue_count = sys_le16_to_cpu(data->common_cfg->num_queues);
	struct virtio_pci_vq *vqs;
	uint16_t i;
	int ret = 0;

	if (num_queues > queue_count) {
		LOG_ERR("requested more virtqueues than available");
		return -EINVAL;
	}

	vqs = k_calloc(num_queues, sizeof(*vqs));
	if (vqs == NULL) {
		LOG_ERR("failed to allocate virtqueue array");
		return -ENOMEM;
	}

	for (i = 0U; i < num_queues; i++) {
		uint16_t max_queue_size;
		uint16_t queue_size;
		uint64_t notify_off;

		data->common_cfg->queue_select = sys_cpu_to_le16(i);
		barrier_dmem_fence_full();

		max_queue_size = sys_le16_to_cpu(data->common_cfg->queue_size);
		queue_size = cb(i, max_queue_size, opaque);
		if (queue_size > max_queue_size) {
			LOG_ERR("queue %u size %u exceeds max %u", i, queue_size, max_queue_size);
			ret = -EINVAL;
			goto fail;
		}

		if (queue_size == 0U) {
			continue;
		}

		notify_off = (uint64_t)sys_le16_to_cpu(data->common_cfg->queue_notify_off) *
			     data->notify_off_multiplier;
		if (((notify_off & 1ULL) != 0ULL) ||
		    ((notify_off + sizeof(uint16_t)) > (uint64_t)data->notify_cfg_len)) {
			LOG_ERR("invalid notify offset for queue %u", i);
			ret = -EINVAL;
			goto fail;
		}

		vqs[i].notify_offset = (uint32_t)notify_off;

		ret = virtq_create(&vqs[i].vq, queue_size);
		if (ret != 0) {
			goto fail;
		}
	}

	for (i = 0U; i < num_queues; i++) {
		if (vqs[i].vq.num != 0U) {
			virtio_pci_set_virtqueue(dev, i, &vqs[i].vq);
		}
	}

	{
		k_spinlock_key_t key = k_spin_lock(&data->isr_lock);

		data->virtqueues = vqs;
		data->virtqueue_count = num_queues;

		k_spin_unlock(&data->isr_lock, key);
	}

	return 0;

fail:
	for (uint16_t j = 0U; j < i; j++) {
		virtq_free(&vqs[j].vq);
	}
	k_free(vqs);

	return ret;
}

static bool virtio_pci_map_cap(pcie_bdf_t bdf, const struct virtio_pci_cap *cap,
			       const struct virtio_pci_cap_spec *spec,
			       struct virtio_pci_cap_map *map)
{
	struct pcie_bar mbar;

	if (!pcie_get_mbar(bdf, cap->bar, &mbar)) {
		LOG_ERR("no mbar for capability type %u found", cap->cfg_type);
		return false;
	}
	if ((cap->length < spec->min_len) || (cap->offset > mbar.size) ||
	    (cap->length > (mbar.size - cap->offset)) ||
	    (mbar.phys_addr > (UINTPTR_MAX - cap->offset))) {
		goto invalid;
	}

	uintptr_t phys_addr = mbar.phys_addr + cap->offset;

	if (((cap->length - 1U) > (UINTPTR_MAX - phys_addr)) ||
	    ((phys_addr & (spec->align - 1U)) != 0U)) {
		goto invalid;
	}

	size_t map_len = spec->fixed_len ? spec->min_len : cap->length;

#ifdef CONFIG_MMU
	size_t page_offset = phys_addr & (CONFIG_MMU_PAGE_SIZE - 1U);
	uintptr_t aligned_phys;
	size_t aligned_size;
	uint8_t *base;

	if (map_len > (SIZE_MAX - (CONFIG_MMU_PAGE_SIZE - 1U) - page_offset)) {
		goto invalid;
	}
	(void)k_mem_region_align(&aligned_phys, &aligned_size, phys_addr, map_len,
				 CONFIG_MMU_PAGE_SIZE);
	if ((aligned_size - 1U) > (UINTPTR_MAX - aligned_phys)) {
		goto invalid;
	}
	k_mem_map_phys_bare(&base, aligned_phys, aligned_size, K_MEM_PERM_RW | K_MEM_CACHE_NONE);
	map->addr = base + page_offset;
#else
	map->addr = (uint8_t *)phys_addr;
#endif
	map->len = map_len;

	return true;

invalid:
	LOG_ERR("invalid BAR range for cap type %u (off 0x%x len 0x%x bar 0x%zx)",
		cap->cfg_type, cap->offset, cap->length, mbar.size);
	return false;
}

static void virtio_pci_unmap_cap(const struct virtio_pci_cap_map *map)
{
#ifdef CONFIG_MMU
	if (map->addr != NULL) {
		k_mem_unmap_phys_bare(map->addr, map->len);
	}
#else
	ARG_UNUSED(map);
#endif
}

static int virtio_pci_find_map_cap(pcie_bdf_t bdf, uint32_t first_cap,
				   const struct virtio_pci_cap_spec *spec,
				   struct virtio_pci_cap_map *map, uint32_t *notify_off_multiplier)
{
	size_t min_cap_len = (spec->cfg_type == VIRTIO_PCI_CAP_NOTIFY_CFG)
				     ? sizeof(struct virtio_pci_notify_cap)
				     : sizeof(struct virtio_pci_cap);
	uint32_t cap_off = first_cap;
	bool saw_candidate = false;

	for (uint32_t steps = 0U; (cap_off != 0U) && (steps < VIRTIO_PCI_MAX_CAPS); steps++) {
		if (cap_off < VIRTIO_PCI_CAP_MIN_DWORD) {
			LOG_ERR("invalid virtio pci cap offset 0x%x for bdf 0x%x",
				(uint32_t)(cap_off * sizeof(uint32_t)), bdf);
			break;
		}

		uint32_t d0 = pcie_conf_read(bdf, cap_off);
		uint8_t cap_len = (uint8_t)((d0 >> 16U) & 0xffU);
		uint8_t type = (uint8_t)((d0 >> 24U) & 0xffU);
		uint32_t next_off = PCIE_CONF_CAP_NEXT(d0);

		if ((PCIE_CONF_CAP_ID(d0) == PCI_CAP_ID_VNDR) && (type == spec->cfg_type)) {
			size_t cap_avail = (VIRTIO_PCI_CONF_DWORDS - cap_off) * sizeof(uint32_t);

			if (((size_t)cap_len < min_cap_len) || ((size_t)cap_len > cap_avail)) {
				LOG_ERR("invalid virtio pci cap_len %u for bdf 0x%x", cap_len, bdf);
				cap_off = next_off;
				continue;
			}

			struct virtio_pci_cap cap = {0};

			cap.cfg_type = type;
			cap.bar = (uint8_t)(pcie_conf_read(bdf, cap_off + 1U) & 0xffU);
			cap.offset = pcie_conf_read(bdf, cap_off + 2U);
			cap.length = pcie_conf_read(bdf, cap_off + 3U);

			if ((cap.bar <= VIRTIO_PCI_MAX_BAR) &&
			    !((spec->cfg_type == VIRTIO_PCI_CAP_DEVICE_CFG) &&
			      (cap.length == 0U))) {
				saw_candidate = true;
				if (virtio_pci_map_cap(bdf, &cap, spec, map)) {
					if (notify_off_multiplier != NULL) {
						*notify_off_multiplier =
							pcie_conf_read(bdf, cap_off + 4U);
					}
					return 0;
				}
			}
		}

		cap_off = next_off;
	}

	if (spec->cfg_type != VIRTIO_PCI_CAP_DEVICE_CFG) {
		LOG_ERR("failed to map virtio pci cap type %u for bdf 0x%x", spec->cfg_type, bdf);
	}

	return saw_candidate ? -ENODEV : -ENOENT;
}

static uint32_t virtio_pci_read_device_feature_word(const struct device *dev, uint32_t word_n)
{
	struct virtio_pci_data *data = dev->data;

	data->common_cfg->device_feature_select = sys_cpu_to_le32(word_n);
	barrier_dmem_fence_full();
	return sys_le32_to_cpu(data->common_cfg->device_feature);
}

static uint32_t virtio_pci_read_driver_feature_word(const struct device *dev, uint32_t word_n)
{
	struct virtio_pci_data *data = dev->data;

	data->common_cfg->driver_feature_select = sys_cpu_to_le32(word_n);
	barrier_dmem_fence_full();
	return sys_le32_to_cpu(data->common_cfg->driver_feature);
}

static void virtio_pci_write_driver_feature_word(
	const struct device *dev, uint32_t word_n, uint32_t val)
{
	struct virtio_pci_data *data = dev->data;

	data->common_cfg->driver_feature_select = sys_cpu_to_le32(word_n);
	barrier_dmem_fence_full();
	data->common_cfg->driver_feature = sys_cpu_to_le32(val);
}

static bool virtio_pci_read_device_feature_bit(const struct device *dev, int bit)
{
	uint32_t word_n = bit / 32;
	uint32_t mask = BIT(bit % 32);

	return virtio_pci_read_device_feature_word(dev, word_n) & mask;
}

static void virtio_pci_write_driver_feature_bit(const struct device *dev, int bit, bool value)
{
	uint32_t word_n = bit / 32;
	uint32_t mask = BIT(bit % 32);
	uint32_t word = virtio_pci_read_driver_feature_word(dev, word_n);

	virtio_pci_write_driver_feature_word(dev, word_n, value ? word | mask : word & ~mask);
}

static int virtio_pci_write_driver_feature_bit_range_check(
	const struct device *dev, int bit, bool value)
{
	if (!IN_RANGE(bit, DEV_TYPE_FEAT_RANGE_0_BEGIN, DEV_TYPE_FEAT_RANGE_0_END) &&
	    !IN_RANGE(bit, DEV_TYPE_FEAT_RANGE_1_BEGIN, DEV_TYPE_FEAT_RANGE_1_END)) {
		return -EINVAL;
	}

	virtio_pci_write_driver_feature_bit(dev, bit, value);

	return 0;
}

static bool virtio_pci_read_status_bit(const struct device *dev, int bit)
{
	struct virtio_pci_data *data = dev->data;
	uint8_t mask = (uint8_t)BIT(bit);

	barrier_dmem_fence_full();
	return (data->common_cfg->device_status & mask) != 0U;
}

static void virtio_pci_write_status_bit(const struct device *dev, int bit)
{
	struct virtio_pci_data *data = dev->data;
	uint8_t mask = (uint8_t)BIT(bit);

	barrier_dmem_fence_full();
	data->common_cfg->device_status |= mask;
}

static int virtio_pci_init_common(const struct device *dev)
{
	const struct virtio_pci_config *conf = dev->config;
	struct virtio_pci_data *data = dev->data;
	pcie_bdf_t bdf = conf->pcie->bdf;
	struct virtio_pci_cap_map common_map = {0};
	struct virtio_pci_cap_map isr_map = {0};
	struct virtio_pci_cap_map notify_map = {0};
	struct virtio_pci_cap_map dev_map = {0};
	uint32_t notify_off_multiplier = 0U;
	int ret = -ENODEV;
	int rc;

	if (bdf == PCIE_BDF_NONE) {
		LOG_ERR("no virtio pci device with id 0x%x on the bus", conf->pcie->id);
		return -ENODEV;
	}
	LOG_INF("found virtio pci device with id 0x%x and bdf 0x%x", conf->pcie->id, bdf);

	pcie_set_cmd(bdf, VIRTIO_PCI_CMD_INTX_DISABLE, true);

	if ((pcie_conf_read(bdf, PCIE_CONF_CMDSTAT) & PCIE_CONF_CMDSTAT_CAPS) == 0U) {
		LOG_ERR("no capability list for device with bdf 0x%x", bdf);
		return -ENODEV;
	}

	static const struct virtio_pci_cap_spec common_spec = {
		.cfg_type = VIRTIO_PCI_CAP_COMMON_CFG,
		.min_len = VIRTIO_PCI_COMMON_CFG_MIN_LEN,
		.fixed_len = true,
		.align = 4U,
	};
	static const struct virtio_pci_cap_spec isr_spec = {
		.cfg_type = VIRTIO_PCI_CAP_ISR_CFG,
		.min_len = sizeof(uint8_t),
		.fixed_len = true,
		.align = 1U,
	};
	static const struct virtio_pci_cap_spec notify_spec = {
		.cfg_type = VIRTIO_PCI_CAP_NOTIFY_CFG,
		.min_len = sizeof(uint16_t),
		.fixed_len = false,
		.align = 2U,
	};
	static const struct virtio_pci_cap_spec dev_spec = {
		.cfg_type = VIRTIO_PCI_CAP_DEVICE_CFG,
		.min_len = 1U,
		.fixed_len = false,
		.align = 4U,
	};
	uint32_t first_cap = PCIE_CONF_CAPPTR_FIRST(pcie_conf_read(bdf, PCIE_CONF_CAPPTR));

	if (virtio_pci_find_map_cap(bdf, first_cap, &common_spec, &common_map, NULL) != 0) {
		goto fail;
	}
	if (virtio_pci_find_map_cap(bdf, first_cap, &isr_spec, &isr_map, NULL) != 0) {
		goto fail;
	}
	if (virtio_pci_find_map_cap(bdf, first_cap, &notify_spec, &notify_map,
				    &notify_off_multiplier) != 0) {
		goto fail;
	}

	/*
	 * Some of the device types may present VIRTIO_PCI_CAP_DEVICE_CFG capabilities as per spec
	 * 4.1.4.6. It states that there may be more than one such capability per device, however
	 * none of the devices specified in the Device Types (chapter 5) state that they need more
	 * than one (its always one or zero virtio_devtype_config structs), so we are just trying to
	 * find the first usable one
	 */
	rc = virtio_pci_find_map_cap(bdf, first_cap, &dev_spec, &dev_map, NULL);
	if ((rc != 0) && (rc != -ENOENT)) {
		goto fail;
	}

	data->common_cfg = (volatile struct virtio_pci_common_cfg *)(void *)common_map.addr;

	/*
	 * The device initialization goes as follows (see 3.1.1):
	 * - first we have to reset the device
	 * - then we have to write ACKNOWLEDGE bit
	 * - then we have to write DRIVER bit
	 * - after that negotiation of feature flags take place, currently this driver only needs
	 *   VIRTIO_F_VERSION_1, the rest of flags is left to negotiate to the specific devices via
	 *   this driver's api that must be finalized with commit_feature_bits() that writes
	 *   FEATURES_OK bit
	 * - next the virtqueues have to be set, again via this driver's api (init_virtqueues())
	 * - initialization is finalized by writing DRIVER_OK bit, which is done by
	 *   finalize_init() from api
	 */

	pcie_set_cmd(bdf, PCIE_CONF_CMDSTAT_MEM, true);

	ret = virtio_pci_reset(dev);
	if (ret != 0) {
		goto fail;
	}

	virtio_pci_write_status_bit(dev, DEVICE_STATUS_ACKNOWLEDGE);
	virtio_pci_write_status_bit(dev, DEVICE_STATUS_DRIVER);

	LOG_INF(
		"virtio pci device with id 0x%x and bdf 0x%x advertised "
		"feature bits: 0x%.8x%.8x%.8x%.8x",
		conf->pcie->id,
		conf->pcie->bdf,
		virtio_pci_read_device_feature_word(dev, 3),
		virtio_pci_read_device_feature_word(dev, 2),
		virtio_pci_read_device_feature_word(dev, 1),
		virtio_pci_read_device_feature_word(dev, 0)
	);

	/*
	 * In case of PCI this should never happen because legacy device would've been caught
	 * earlier in VIRTIO_PCI_CAP_COMMON_CFG check as this capability shouldn't be present
	 * in legacy devices, but we are leaving it here as a sanity check
	 */
	if (!virtio_pci_read_device_feature_bit(dev, VIRTIO_F_VERSION_1)) {
		LOG_ERR(
			"virtio pci device with id 0x%x and bdf 0x%x doesn't advertise "
			"VIRTIO_F_VERSION_1 feature support",
			conf->pcie->id,
			conf->pcie->bdf
		);
		virtio_pci_write_status_bit(dev, DEVICE_STATUS_FAILED);
		ret = -ENOTSUP;
		goto fail;
	}

	virtio_pci_write_driver_feature_bit(dev, VIRTIO_F_VERSION_1, 1);

	data->notify_cfg = notify_map.addr;
	data->notify_cfg_len = notify_map.len;
	data->notify_off_multiplier = notify_off_multiplier;
	data->device_specific_cfg = dev_map.addr;
	data->dev_cfg_len = dev_map.len;

	k_spinlock_key_t key = k_spin_lock(&data->isr_lock);

	data->isr_status = isr_map.addr;
	k_spin_unlock(&data->isr_lock, key);
	pcie_set_cmd(bdf, PCIE_CONF_CMDSTAT_MASTER, true);
	pcie_set_cmd(bdf, VIRTIO_PCI_CMD_INTX_DISABLE, false);

	return 0;

fail:
	data->common_cfg = NULL;
	virtio_pci_unmap_cap(&dev_map);
	virtio_pci_unmap_cap(&notify_map);
	virtio_pci_unmap_cap(&isr_map);
	virtio_pci_unmap_cap(&common_map);

	return ret;
};

struct virtq *virtio_pci_get_virtqueue(const struct device *dev, uint16_t queue_idx)
{
	struct virtio_pci_data *data = dev->data;

	if (queue_idx >= data->virtqueue_count) {
		return NULL;
	}

	return data->virtqueues[queue_idx].vq.num != 0U ? &data->virtqueues[queue_idx].vq : NULL;
}

void *virtio_pci_get_device_specific_config(const struct device *dev, size_t *len)
{
	struct virtio_pci_data *data = dev->data;

	if (len != NULL) {
		*len = data->dev_cfg_len;
	}

	return data->device_specific_cfg;
}

void virtio_pci_finalize_init(const struct device *dev)
{
	virtio_pci_write_status_bit(dev, DEVICE_STATUS_DRIVER_OK);
}

int virtio_pci_commit_feature_bits(const struct device *dev)
{
	const struct virtio_pci_config *conf = dev->config;

	virtio_pci_write_status_bit(dev, DEVICE_STATUS_FEATURES_OK);
	if (!virtio_pci_read_status_bit(dev, DEVICE_STATUS_FEATURES_OK)) {
		LOG_ERR(
			"virtio pci device with id 0x%x and bdf 0x%x doesn't support selected "
			"feature bits: 0x%.8x%.8x%.8x%.8x",
			conf->pcie->id,
			conf->pcie->bdf,
			virtio_pci_read_device_feature_word(dev, 3),
			virtio_pci_read_device_feature_word(dev, 2),
			virtio_pci_read_device_feature_word(dev, 1),
			virtio_pci_read_device_feature_word(dev, 0)
		);
		return -EINVAL;
	}

	return 0;
}

static DEVICE_API(virtio, virtio_pci_driver_api) = {
	.get_virtqueue = virtio_pci_get_virtqueue,
	.notify_virtqueue = virtio_pci_notify_queue,
	.get_device_specific_config = virtio_pci_get_device_specific_config,
	.read_device_feature_bit = virtio_pci_read_device_feature_bit,
	.write_driver_feature_bit = virtio_pci_write_driver_feature_bit_range_check,
	.commit_feature_bits = virtio_pci_commit_feature_bits,
	.init_virtqueues = virtio_pci_init_virtqueues,
	.finalize_init = virtio_pci_finalize_init
};

#define VIRTIO_PCI_DEFINE(inst)                                                     \
	BUILD_ASSERT(DT_NODE_HAS_COMPAT(DT_INST_PARENT(inst), pcie_controller));        \
	DEVICE_PCIE_INST_DECLARE(inst);                                                 \
	static struct virtio_pci_data virtio_pci_data##inst;                            \
	static struct virtio_pci_config virtio_pci_config##inst = {                     \
		DEVICE_PCIE_INST_INIT(inst, pcie)                                           \
	};                                                                              \
	static int virtio_pci_init##inst(const struct device *dev)                      \
	{                                                                               \
		IRQ_CONNECT(                                                                \
			DT_INST_IRQN(inst), DT_INST_IRQ(inst, priority), virtio_pci_isr,        \
			DEVICE_DT_INST_GET(inst), 0                                             \
		);                                                                          \
		int ret = virtio_pci_init_common(dev);                                      \
		if (ret != 0) {                                                             \
			return ret;                                                         \
		}                                                                           \
		irq_enable(DT_INST_IRQN(inst));                                             \
		return 0;                                                                   \
	}                                                                               \
	DEVICE_DT_INST_DEFINE(                                                          \
		inst,                                                                       \
		virtio_pci_init##inst,                                                      \
		NULL,                                                                       \
		&virtio_pci_data##inst,                                                     \
		&virtio_pci_config##inst,                                                   \
		POST_KERNEL,                                                                \
		0,                                                                          \
		&virtio_pci_driver_api                                                      \
	);

DT_INST_FOREACH_STATUS_OKAY(VIRTIO_PCI_DEFINE)
