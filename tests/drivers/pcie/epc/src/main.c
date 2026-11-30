/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/pcie/cap.h>
#include <zephyr/drivers/pcie/endpoint/pcie_epc.h>
#include <zephyr/ztest.h>

struct test_function {
	struct pcie_epf_device epf;
	struct k_work_delayable work;
	struct k_sem running;
	struct k_sem release;
	int lock_result;
	uint32_t doorbells;
	uint32_t accesses;
	uint32_t link_ups;
	uint32_t unbinds;
};

struct test_controller_data {
	struct pcie_epc_ctrl epc;
	struct k_heap dma_heap;
	uint8_t dma_buffer[512];
};

static struct test_controller_data controller;
static const struct pcie_epc_config config = {.max_functions = 1U};

static int controller_start(const struct device *dev)
{
	ARG_UNUSED(dev);
	return 0;
}

static int stop_result;

static int controller_stop(const struct device *dev)
{
	ARG_UNUSED(dev);
	return stop_result;
}

static int controller_init(const struct device *dev)
{
	struct test_controller_data *data = dev->data;

	k_heap_init(&data->dma_heap, data->dma_buffer, sizeof(data->dma_buffer));
	return pcie_epc_init(dev, &data->dma_heap);
}

static int aux_count = 1;

static int controller_get_aux_resources_count(const struct device *dev, uint8_t funcno)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(funcno);
	return aux_count;
}

static int controller_get_aux_resources(const struct device *dev, uint8_t funcno,
					struct pcie_epc_aux_resource *resources, int num_resources)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(funcno);

	if (num_resources < aux_count) {
		return -EINVAL;
	}

	if (aux_count > 0) {
		resources[0] = (struct pcie_epc_aux_resource){
			.type = PCIE_EPC_AUX_DOORBELL_MMIO,
			.phys_addr = 0x1000U,
			.size = sizeof(uint32_t),
			.bar = PCIE_EPF_NO_BAR,
			.u.db_mmio.data = 0x5aU,
		};
	}

	return 0;
}

static DEVICE_API(pcie_epc, controller_api) = {
	.start = controller_start,
	.stop = controller_stop,
	.get_aux_resources_count = controller_get_aux_resources_count,
	.get_aux_resources = controller_get_aux_resources,
};

DEVICE_DEFINE(test_epc, "test_epc", controller_init, NULL, &controller, &config, POST_KERNEL,
	      CONFIG_PCIE_EPC_INIT_PRIORITY, &controller_api);

static void function_work(struct k_work *work)
{
	struct test_function *function =
		CONTAINER_OF(k_work_delayable_from_work(work), struct test_function, work);
	struct pcie_epc_ctrl *epc = function->epf.epc->data;

	k_sem_give(&function->running);
	zassert_ok(k_sem_take(&function->release, K_SECONDS(2)));
	/* Bound the wait so a lock inversion fails instead of hanging the suite. */
	function->lock_result = k_mutex_lock(&epc->lock, K_MSEC(100));
	if (function->lock_result == 0) {
		k_mutex_unlock(&epc->lock);
	}

	/* Match EPF workers that periodically schedule themselves. */
	k_work_schedule(&function->work, K_SECONDS(1));
}

static int function_bind(struct pcie_epf_device *epf)
{
	struct test_function *function = CONTAINER_OF(epf, struct test_function, epf);

	/* Functions being bound must not receive notifications yet. */
	pcie_epc_linkup(epf->epc);
	pcie_epc_doorbell_notify(epf->epc, epf->funcno, 0U);
	k_work_init_delayable(&function->work, function_work);
	k_sem_init(&function->running, 0, 1);
	k_sem_init(&function->release, 0, 1);
	k_work_schedule(&function->work, K_NO_WAIT);
	return 0;
}

static void function_unbind(struct pcie_epf_device *epf)
{
	struct test_function *function = CONTAINER_OF(epf, struct test_function, epf);
	struct k_work_sync sync;

	function->unbinds++;
	pcie_epf_free_doorbell(epf);
	/* Detached functions must no longer receive notifications. */
	pcie_epc_linkup(epf->epc);
	pcie_epc_doorbell_notify(epf->epc, epf->funcno, 0U);
	k_sem_give(&function->release);
	k_work_cancel_delayable_sync(&function->work, &sync);
}

static void function_doorbell(struct pcie_epf_device *epf, uint8_t index)
{
	struct test_function *function = CONTAINER_OF(epf, struct test_function, epf);

	ARG_UNUSED(index);
	function->doorbells++;
}

static void function_bar_access(struct pcie_epf_device *epf)
{
	struct test_function *function = CONTAINER_OF(epf, struct test_function, epf);

	function->accesses++;
}

static void function_link_up(struct pcie_epf_device *epf)
{
	struct test_function *function = CONTAINER_OF(epf, struct test_function, epf);

	function->link_ups++;
}

/* Raise the link up event from an ISR, as an EPC driver would. */
static void link_up_isr(struct k_timer *timer)
{
	pcie_epc_linkup(k_timer_user_data_get(timer));
}

ZTEST(pcie_epc, test_remove_lifecycle)
{
	static const struct pcie_epf_ops ops = {
		.bind = function_bind,
		.unbind = function_unbind,
	};
	static const struct pcie_epc_event_ops events = {
		.link_up = function_link_up,
		.doorbell = function_doorbell,
		.bar_access = function_bar_access,
	};
	struct test_function function = {.epf = {.ops = &ops, .event_ops = &events}};
	const struct device *dev = DEVICE_GET(test_epc);
	struct k_timer timer;

	zassert_true(device_is_ready(dev));
	for (uint32_t i = 0U; i < 2U; i++) {
		zassert_ok(pcie_epc_add_epf(dev, &function.epf));
		zassert_equal(function.link_ups, i);
		zassert_equal(function.doorbells, i);
		zassert_equal(function.epf.funcno, 0U);
		zassert_ok(k_sem_take(&function.running, K_SECONDS(1)));
		/* A doorbell the function did not allocate goes nowhere. */
		pcie_epc_doorbell_notify(dev, 0U, 0U);
		zassert_equal(function.doorbells, i);
		zassert_ok(pcie_epf_alloc_doorbell(&function.epf, 2U));
		zassert_equal(pcie_epf_alloc_doorbell(&function.epf, 1U), -EBUSY);
		zassert_equal(function.epf.num_db, 2U);
		for (uint16_t j = 0U; j < function.epf.num_db; j++) {
			const struct pcie_epf_doorbell_msg *msg = &function.epf.db_msg[j];

			zassert_equal(msg->type, PCIE_EPF_DOORBELL_EMBEDDED);
			zassert_equal(msg->address, 0x1000U);
			zassert_equal(msg->data, 0x5aU);
			zassert_equal(msg->bar, PCIE_EPF_NO_BAR);
			zassert_equal(msg->offset, 0U);
		}
		pcie_epc_doorbell_notify(dev, 0U, 0U);
		zassert_equal(function.doorbells, i + 1U);
		/* Beyond the allocated doorbells. */
		pcie_epc_doorbell_notify(dev, 0U, 2U);
		zassert_equal(function.doorbells, i + 1U);
		/* Other functions have no target. */
		pcie_epc_doorbell_notify(dev, 1U, 0U);
		zassert_equal(function.doorbells, i + 1U);
		pcie_epc_bar_access_notify(dev, 0U);
		zassert_equal(function.accesses, i + 1U);
		pcie_epc_bar_access_notify(dev, 1U);
		zassert_equal(function.accesses, i + 1U);
		zassert_ok(pcie_epc_start(dev));
		k_timer_init(&timer, link_up_isr, NULL);
		k_timer_user_data_set(&timer, (void *)dev);
		k_timer_start(&timer, K_NO_WAIT, K_NO_WAIT);
		zassert_equal(k_timer_status_sync(&timer), 1U);
		zassert_equal(function.link_ups, i + 1U);
		zassert_equal(pcie_epc_remove_epf(dev, &function.epf), -EBUSY);
		zassert_equal(function.unbinds, i);
		zassert_equal(function.epf.epc, dev);
		zassert_true(function.epf.is_bound);

		stop_result = -ENOTSUP;
		zassert_equal(pcie_epc_stop(dev), -ENOTSUP);
		zassert_equal(pcie_epc_remove_epf(dev, &function.epf), -EBUSY);
		stop_result = 0;
		zassert_ok(pcie_epc_stop(dev));
		zassert_ok(pcie_epc_remove_epf(dev, &function.epf));
		zassert_equal(function.unbinds, i + 1U);
		zassert_is_null(function.epf.db_msg);
		zassert_equal(function.epf.num_db, 0U);
		pcie_epc_doorbell_notify(dev, 0U, 0U);
		zassert_equal(function.doorbells, i + 1U);
		pcie_epc_bar_access_notify(dev, 0U);
		zassert_equal(function.accesses, i + 1U);
		pcie_epc_linkup(dev);
		zassert_equal(function.link_ups, i + 1U);
		zassert_ok(function.lock_result);
		zassert_equal(k_work_delayable_busy_get(&function.work), 0);
		zassert_is_null(function.epf.epc);
		zassert_false(function.epf.is_bound);
	}
}

static int doorbell_bind(struct pcie_epf_device *epf)
{
	ARG_UNUSED(epf);
	return 0;
}

ZTEST(pcie_epc, test_doorbell_alloc_errors)
{
	static const struct pcie_epf_ops ops = {.bind = doorbell_bind};
	struct pcie_epf_device epf = {.ops = &ops};
	const struct device *dev = DEVICE_GET(test_epc);

	/* Not bound to an EPC device */
	zassert_equal(pcie_epf_alloc_doorbell(&epf, 1U), -EINVAL);

	zassert_ok(pcie_epc_add_epf(dev, &epf));
	zassert_equal(pcie_epf_alloc_doorbell(&epf, 0U), -EINVAL);

	aux_count = 0;
	zassert_equal(pcie_epf_alloc_doorbell(&epf, 1U), -ENODEV);
	aux_count = 1;
	zassert_is_null(epf.db_msg);

	zassert_ok(pcie_epf_alloc_doorbell(&epf, 1U));
	pcie_epf_free_doorbell(&epf);
	zassert_is_null(epf.db_msg);
	/* Freeing twice is harmless */
	pcie_epf_free_doorbell(&epf);
	zassert_ok(pcie_epc_remove_epf(dev, &epf));
}

ZTEST(pcie_epc, test_fixed_header)
{
	struct pcie_epf_header header = {.vendorid = 0x1234U};
	const struct device *dev = DEVICE_GET(test_epc);

	/* A controller without the operation has a header fixed in hardware. */
	zassert_equal(pcie_epc_write_header(dev, 0U, NULL), -EINVAL);
	zassert_ok(pcie_epc_write_header(dev, 0U, &header));
	zassert_equal(pcie_epc_write_header(dev, 1U, &header), -EINVAL);
}

ZTEST(pcie_epc, test_unsupported_operations)
{
	struct pcie_epf_bar bar = {.size = 0x1000U, .flags = PCIE_CONF_BAR_MEM_TYPE_32};
	const struct device *dev = DEVICE_GET(test_epc);
	uint32_t msi_data;
	uint32_t msi_offset;
	struct pcie_epc_bar_access access = {0};

	/* An operation the controller lacks is unsupported, a bad argument is invalid. */
	zassert_equal(pcie_epc_set_bar(dev, 0U, &bar), -ENOTSUP);
	zassert_equal(pcie_epc_set_bar(dev, 1U, &bar), -EINVAL);
	zassert_equal(pcie_epc_set_bar(dev, 0U, NULL), -EINVAL);
	pcie_epc_clear_bar(dev, 0U, NULL);
	zassert_equal(pcie_epc_map_addr(dev, 0U, 0x1000U, 0x2000U, 0x1000U), -ENOTSUP);
	zassert_equal(pcie_epc_map_addr(dev, 1U, 0x1000U, 0x2000U, 0x1000U), -EINVAL);
	zassert_equal(pcie_epc_raise_irq(dev, 0U, PCIE_EPC_IRQ_MSI, 1U), -ENOTSUP);
	zassert_equal(pcie_epc_raise_irq(dev, 1U, PCIE_EPC_IRQ_MSI, 1U), -EINVAL);
	zassert_equal(pcie_epc_map_msi_irq(dev, 0U, 0x1000U, 1U, 4U, &msi_data, &msi_offset),
		      -ENOTSUP);
	zassert_equal(pcie_epc_set_msi(dev, 0U, 1U), -ENOTSUP);
	zassert_equal(pcie_epc_set_msi(dev, 0U, 0U), -EINVAL);
	zassert_equal(pcie_epc_get_msi(dev, 0U), -ENOTSUP);
	zassert_equal(pcie_epc_set_msix(dev, 0U, 1U, 0, 0U), -ENOTSUP);
	zassert_equal(pcie_epc_set_msix(dev, 0U, 0U, 0, 0U), -EINVAL);
	zassert_equal(pcie_epc_get_msix(dev, 0U), -ENOTSUP);
	zassert_equal(pcie_epc_add_capability(dev, 0U, PCI_CAP_ID_VNDR, &msi_data, 2U), -ENOTSUP);
	zassert_equal(pcie_epc_add_capability(dev, 0U, PCI_CAP_ID_VNDR, NULL, 2U), -EINVAL);
	zassert_equal(pcie_epc_add_capability(dev, 1U, PCI_CAP_ID_VNDR, &msi_data, 2U), -EINVAL);
	zassert_equal(pcie_epc_bar_access_enable(dev, 0U, 0U, true), -ENOTSUP);
	zassert_equal(pcie_epc_bar_access_enable(dev, 0U, PCIE_CONF_BAR_COUNT, true), -EINVAL);
	zassert_equal(pcie_epc_bar_access_get(dev, 0U, &access), -ENOTSUP);
	zassert_equal(pcie_epc_bar_access_get(dev, 0U, NULL), -EINVAL);
	zassert_equal(pcie_epc_bar_access_complete(dev, 0U, &access, 0), -ENOTSUP);
	zassert_equal(pcie_epc_bar_access_complete(dev, 1U, &access, 0), -EINVAL);
	zassert_equal(pcie_epc_set_legacy_irq(dev, 0U, true), -ENOTSUP);
	zassert_equal(pcie_epc_set_legacy_irq(dev, 1U, true), -EINVAL);
	zassert_equal(pcie_epc_dma_xfer(dev, 0x1000U, 0x2000U, 16U, true), -ENOTSUP);
	zassert_equal(pcie_epc_dma_xfer(dev, 0x1000U, 0x2000U, 0U, true), -EINVAL);
}

ZTEST(pcie_epc, test_bar_index_bounds)
{
	struct pcie_epc_features features = {0};
	struct pcie_epf_bar bar = {.barno = -1};
	const struct device *dev = DEVICE_GET(test_epc);

	zassert_equal(pcie_epc_set_bar(dev, 0U, &bar), -EINVAL);
	zassert_equal(pcie_epc_get_next_free_bar(&features, bar.barno), -EINVAL);
	bar.barno = PCIE_CONF_BAR_COUNT;
	zassert_equal(pcie_epc_set_bar(dev, 0U, &bar), -EINVAL);
	zassert_equal(pcie_epc_get_next_free_bar(&features, bar.barno), -ENOENT);
}

ZTEST(pcie_epc, test_aligned_bar_size)
{
	struct pcie_epf_device epf = {.epc = DEVICE_GET(test_epc)};
	void *addr;

	/* native_sim has no physical RAM mapping for a BAR backing allocation. */
	zassume_false(IS_ENABLED(CONFIG_ARCH_POSIX));
	addr = pcie_epf_alloc_space(&epf, 0, 192U, 32U);
	zassert_not_null(addr);
	zassert_equal(epf.bar[0].size, 256U);
	zassert_true(IS_ALIGNED(addr, 32U));
	pcie_epf_free_space(&epf, 0, addr);
	zassert_is_null(pcie_epf_alloc_space(&epf, 0, SIZE_MAX, 32U));
}

ZTEST(pcie_epc, test_window_bitmap_bounds)
{
	SYS_BITARRAY_DEFINE_STATIC(bitmap, 32);
	uint8_t backing[48];
	struct pcie_epc_mem mem = {
		.virt_base = backing,
		.phys_base = 0x1000U,
		.size = sizeof(backing),
		.page_size = 16U,
		.bitmap = &bitmap,
	};
	const struct device *dev = DEVICE_GET(test_epc);
	uintptr_t phys;

	zassert_ok(pcie_epc_mem_multi_init(dev, &mem, 1));
	zassert_is_null(pcie_epc_mem_alloc_addr(dev, &phys, SIZE_MAX));
	zassert_equal(pcie_epc_mem_alloc_addr(dev, &phys, 17U), backing);
	pcie_epc_mem_free_addr(dev, phys, 17U);
	for (size_t i = 0U; i < 3U; i++) {
		zassert_equal(pcie_epc_mem_alloc_addr(dev, &phys, 16U), backing + 16U * i);
		zassert_equal(phys, 0x1000U + 16U * i);
	}
	pcie_epc_mem_free_addr(dev, 0x1020U, 17U);
	/* Padding bits in the bitmap must not extend the outbound window. */
	zassert_is_null(pcie_epc_mem_alloc_addr(dev, &phys, 16U));
	pcie_epc_mem_free_addr(dev, 0x1010U, 16U);
	zassert_equal(pcie_epc_mem_alloc_addr(dev, &phys, 16U), backing + 16U);
	zassert_equal(phys, 0x1010U);
	zassert_is_null(pcie_epc_mem_alloc_addr(dev, &phys, 16U));
	pcie_epc_mem_exit(dev);
	zassert_equal(mem.pages, 0U);
	zassert_ok(pcie_epc_mem_multi_init(dev, &mem, 1U));
	zassert_equal(pcie_epc_mem_alloc_addr(dev, &phys, sizeof(backing)), backing);
	pcie_epc_mem_exit(dev);
}

ZTEST_SUITE(pcie_epc, NULL, NULL, NULL, NULL, NULL);
