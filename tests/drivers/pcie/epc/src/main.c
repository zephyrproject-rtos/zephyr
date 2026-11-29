/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/pcie/endpoint/pcie_epc.h>
#include <zephyr/ztest.h>

struct test_function {
	struct pcie_epf_device epf;
	struct k_work_delayable work;
	struct k_sem running;
	struct k_sem release;
	int lock_result;
	uint32_t link_ups;
	uint32_t unbinds;
};

struct test_controller_data {
	struct pcie_epc_ctrl epc;
	struct k_heap dma_heap;
	uint8_t dma_buffer[1024];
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

static DEVICE_API(pcie_epc, controller_api) = {
	.start = controller_start,
	.stop = controller_stop,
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
	/* Detached functions must no longer receive notifications. */
	pcie_epc_linkup(epf->epc);
	k_sem_give(&function->release);
	k_work_cancel_delayable_sync(&function->work, &sync);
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
	};
	struct test_function function = {.epf = {.ops = &ops, .event_ops = &events}};
	const struct device *dev = DEVICE_GET(test_epc);
	struct k_timer timer;

	zassert_true(device_is_ready(dev));
	for (uint32_t i = 0U; i < 2U; i++) {
		zassert_ok(pcie_epc_add_epfdev(dev, &function.epf));
		zassert_equal(function.link_ups, i);
		zassert_equal(function.epf.funcno, 0U);
		zassert_ok(k_sem_take(&function.running, K_SECONDS(1)));
		zassert_ok(pcie_epc_start(dev));
		zassert_equal(pcie_epc_start(dev), -EALREADY);
		k_timer_init(&timer, link_up_isr, NULL);
		k_timer_user_data_set(&timer, (void *)dev);
		k_timer_start(&timer, K_NO_WAIT, K_NO_WAIT);
		zassert_equal(k_timer_status_sync(&timer), 1U);
		zassert_equal(function.link_ups, i + 1U);
		zassert_equal(pcie_epc_remove_epfdev(dev, &function.epf), -EBUSY);
		zassert_equal(function.unbinds, i);
		zassert_equal(function.epf.epc, dev);
		zassert_true(function.epf.is_bound);

		stop_result = -ENOTSUP;
		zassert_equal(pcie_epc_stop(dev), -ENOTSUP);
		zassert_equal(pcie_epc_start(dev), -EALREADY);
		zassert_equal(pcie_epc_remove_epfdev(dev, &function.epf), -EBUSY);
		stop_result = 0;
		zassert_ok(pcie_epc_stop(dev));
		zassert_ok(pcie_epc_remove_epfdev(dev, &function.epf));
		zassert_equal(function.unbinds, i + 1U);
		pcie_epc_linkup(dev);
		zassert_equal(function.link_ups, i + 1U);
		zassert_ok(function.lock_result);
		zassert_equal(k_work_delayable_busy_get(&function.work), 0);
		zassert_is_null(function.epf.epc);
		zassert_false(function.epf.is_bound);
	}
}

struct bind_function {
	struct pcie_epf_device epf;
	int bind_result;
	uint32_t binds;
	uint32_t link_ups;
};

static int count_bind(struct pcie_epf_device *epf)
{
	struct bind_function *function = CONTAINER_OF(epf, struct bind_function, epf);

	function->binds++;
	return function->bind_result;
}

static void count_link_up(struct pcie_epf_device *epf)
{
	struct bind_function *function = CONTAINER_OF(epf, struct bind_function, epf);

	function->link_ups++;
}

static const struct pcie_epf_ops bind_ops = {.bind = count_bind};
static const struct pcie_epc_event_ops link_events = {.link_up = count_link_up};

ZTEST(pcie_epc, test_bind_failure_rollback)
{
	struct pcie_epc_ctrl epc = {0};
	const struct device dev = {.data = &epc, .config = &config, .api = &controller_api};
	struct bind_function function = {
		.epf = {.ops = &bind_ops, .event_ops = &link_events},
		.bind_result = -EIO,
	};

	zassert_ok(pcie_epc_init(&dev, NULL));
	zassert_equal(pcie_epc_add_epfdev(&dev, &function.epf), -EIO);
	zassert_is_null(function.epf.epc);
	zassert_false(function.epf.is_bound);
	pcie_epc_linkup(&dev);
	zassert_equal(function.link_ups, 0U);

	/* A failed bind must leave the only function number available for retry. */
	function.bind_result = 0;
	zassert_ok(pcie_epc_add_epfdev(&dev, &function.epf));
	zassert_equal(function.binds, 2U);
	zassert_equal(function.epf.funcno, 0U);
	zassert_ok(pcie_epc_remove_epfdev(&dev, &function.epf));
}

ZTEST(pcie_epc, test_add_while_started)
{
	struct pcie_epc_ctrl epc = {0};
	const struct device dev = {.data = &epc, .config = &config, .api = &controller_api};
	struct bind_function function = {.epf = {.ops = &bind_ops}};

	zassert_ok(pcie_epc_init(&dev, NULL));
	zassert_ok(pcie_epc_start(&dev));
	zassert_equal(pcie_epc_add_epfdev(&dev, &function.epf), -EBUSY);
	zassert_equal(function.binds, 0U);
	zassert_is_null(function.epf.epc);
	zassert_ok(pcie_epc_stop(&dev));
	zassert_ok(pcie_epc_add_epfdev(&dev, &function.epf));
	zassert_equal(function.binds, 1U);
	zassert_ok(pcie_epc_remove_epfdev(&dev, &function.epf));
}

ZTEST(pcie_epc, test_multiple_functions)
{
	static struct bind_function functions[3];
	const struct pcie_epc_config multi_config = {.max_functions = 2U};
	struct pcie_epc_ctrl epc = {0};
	const struct device dev = {.data = &epc, .config = &multi_config, .api = &controller_api};

	zassert_ok(pcie_epc_init(&dev, NULL));
	for (size_t i = 0U; i < ARRAY_SIZE(functions); i++) {
		functions[i] = (struct bind_function){
			.epf = {.ops = &bind_ops, .event_ops = &link_events},
		};
	}

	zassert_ok(pcie_epc_add_epfdev(&dev, &functions[0].epf));
	zassert_ok(pcie_epc_add_epfdev(&dev, &functions[1].epf));
	zassert_equal(functions[0].epf.funcno, 0U);
	zassert_equal(functions[1].epf.funcno, 1U);
	zassert_equal(pcie_epc_add_epfdev(&dev, &functions[2].epf), -ENOENT);
	zassert_equal(functions[2].binds, 0U);
	pcie_epc_linkup(&dev);
	zassert_equal(functions[0].link_ups, 1U);
	zassert_equal(functions[1].link_ups, 1U);
	zassert_equal(functions[2].link_ups, 0U);

	zassert_ok(pcie_epc_remove_epfdev(&dev, &functions[0].epf));
	zassert_ok(pcie_epc_add_epfdev(&dev, &functions[2].epf));
	zassert_equal(functions[2].epf.funcno, 0U);
	zassert_equal(functions[1].epf.funcno, 1U);
	pcie_epc_linkup(&dev);
	zassert_equal(functions[0].link_ups, 1U);
	zassert_equal(functions[1].link_ups, 2U);
	zassert_equal(functions[2].link_ups, 1U);
	zassert_ok(pcie_epc_remove_epfdev(&dev, &functions[1].epf));
	zassert_ok(pcie_epc_remove_epfdev(&dev, &functions[2].epf));
}

struct core_init_function {
	struct pcie_epf_device epf;
	bool notify_during_bind;
	uint32_t notifications;
};

static int core_init_bind(struct pcie_epf_device *epf)
{
	struct core_init_function *function = CONTAINER_OF(epf, struct core_init_function, epf);

	if (function->notify_during_bind) {
		pcie_epc_init_notify(epf->epc);
	}
	return 0;
}

static void function_core_init(struct pcie_epf_device *epf)
{
	struct core_init_function *function = CONTAINER_OF(epf, struct core_init_function, epf);

	zassert_true(epf->is_bound);
	function->notifications++;
}

ZTEST(pcie_epc, test_core_init_notification)
{
	static const struct pcie_epf_ops ops = {.bind = core_init_bind};
	static const struct pcie_epc_event_ops events = {.core_init = function_core_init};
	struct core_init_function function = {.epf = {.ops = &ops, .event_ops = &events}};
	const struct device *dev = DEVICE_GET(test_epc);

	pcie_epc_init_notify(dev);
	zassert_ok(pcie_epc_add_epfdev(dev, &function.epf));
	zassert_equal(function.notifications, 1U);
	zassert_ok(pcie_epc_remove_epfdev(dev, &function.epf));

	pcie_epc_deinit_notify(dev);
	function.notify_during_bind = true;
	zassert_ok(pcie_epc_add_epfdev(dev, &function.epf));
	zassert_equal(function.notifications, 2U);
	zassert_ok(pcie_epc_remove_epfdev(dev, &function.epf));

	pcie_epc_deinit_notify(dev);
	function.notify_during_bind = false;
	zassert_ok(pcie_epc_add_epfdev(dev, &function.epf));
	zassert_equal(function.notifications, 2U);
	pcie_epc_init_notify(dev);
	zassert_equal(function.notifications, 3U);
	zassert_ok(pcie_epc_remove_epfdev(dev, &function.epf));
	pcie_epc_deinit_notify(dev);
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

	/* An operation the controller lacks is unsupported, a bad argument is invalid. */
	zassert_is_null(pcie_epc_dma_alloc(NULL, 16U));
	zassert_is_null(pcie_epc_dma_memalign(NULL, 8U, 16U));
	zassert_is_null(pcie_epc_dma_memalign(dev, 24U, 16U));
	pcie_epc_dma_free(NULL, NULL);
	pcie_epc_mem_free_addr(NULL, 0x1000U, 16U);
	pcie_epc_mem_exit(NULL);
	zassert_equal(pcie_epc_set_bar(dev, 0U, &bar), -ENOTSUP);
	zassert_equal(pcie_epc_set_bar(dev, 1U, &bar), -EINVAL);
	zassert_equal(pcie_epc_set_bar(dev, 0U, NULL), -EINVAL);
	bar.barno = PCIE_CONF_BAR_COUNT - 1U;
	zassert_equal(pcie_epc_set_bar(dev, 0U, &bar), -ENOTSUP);
	bar.flags = PCIE_CONF_BAR_MEM_TYPE_64;
	zassert_equal(pcie_epc_set_bar(dev, 0U, &bar), -EINVAL);
	bar.barno = PCIE_CONF_BAR_COUNT - 2U;
	zassert_equal(pcie_epc_set_bar(dev, 0U, &bar), -ENOTSUP);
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
	zassert_equal(pcie_epc_set_msix(dev, 0U, 1U, -1, 0U), -EINVAL);
	zassert_equal(pcie_epc_set_msix(dev, 0U, 1U, PCIE_CONF_BAR_COUNT, 0U), -EINVAL);
	zassert_equal(pcie_epc_set_msix(dev, 0U, 1U, 0, 4U), -EINVAL);
	zassert_equal(pcie_epc_set_msix(dev, 0U, 1U, PCIE_CONF_BAR_COUNT - 1, 8U), -ENOTSUP);
	zassert_equal(pcie_epc_get_msix(dev, 0U), -ENOTSUP);
}

static int controller_dma_xfer(const struct device *dev, uintptr_t mapped_addr,
			       uintptr_t local_addr, uint32_t size, bool fromdev)
{
	ARG_UNUSED(dev);
	zassert_equal(mapped_addr, 0x1000U);
	zassert_equal(local_addr, 0x2000U);
	zassert_equal(size, 64U);
	return fromdev ? 0 : -EIO;
}

static DEVICE_API(pcie_epc, dma_api) = {
	.dma_xfer = controller_dma_xfer,
};

ZTEST(pcie_epc, test_dma_xfer)
{
	const struct device dev = {.api = &dma_api};

	zassert_equal(pcie_epc_dma_xfer(DEVICE_GET(test_epc), 0x1000U, 0x2000U, 64U, true),
		      -ENOTSUP);
	zassert_equal(pcie_epc_dma_xfer(&dev, 0x1000U, 0x2000U, 0U, true), -EINVAL);
	zassert_ok(pcie_epc_dma_xfer(&dev, 0x1000U, 0x2000U, 64U, true));
	zassert_equal(pcie_epc_dma_xfer(&dev, 0x1000U, 0x2000U, 64U, false), -EIO);
}

ZTEST(pcie_epc, test_bar_index_bounds)
{
	struct pcie_epc_features features = {0};
	struct pcie_epf_bar bar = {.barno = -1, .size = 256U};
	const struct device *dev = DEVICE_GET(test_epc);

	zassert_equal(pcie_epc_set_bar(dev, 0U, &bar), -EINVAL);
	zassert_equal(pcie_epc_get_next_free_bar(&features, bar.barno), -EINVAL);
	bar.barno = PCIE_CONF_BAR_COUNT;
	zassert_equal(pcie_epc_set_bar(dev, 0U, &bar), -EINVAL);
	zassert_equal(pcie_epc_get_next_free_bar(&features, bar.barno), -ENOENT);
}

ZTEST(pcie_epc, test_invalid_bar_size)
{
	const struct device *dev = DEVICE_GET(test_epc);
	struct pcie_epf_bar bar = {0};

	zassert_equal(pcie_epc_set_bar(dev, 0U, &bar), -EINVAL);
	bar.size = 192U;
	zassert_equal(pcie_epc_set_bar(dev, 0U, &bar), -EINVAL);
}

ZTEST(pcie_epc, test_aligned_bar_size)
{
	struct pcie_epf_device epf = {.epc = DEVICE_GET(test_epc)};
	void *addr;

	/* native_sim has no physical RAM mapping for a BAR backing allocation. */
	zassume_false(IS_ENABLED(CONFIG_ARCH_POSIX));
	addr = pcie_epfdev_alloc_space(&epf, 0, 192U, 32U);
	zassert_not_null(addr);
	zassert_equal(epf.bar[0].size, 256U);
	zassert_true(IS_ALIGNED(addr, 256U));
	zassert_true(IS_ALIGNED(epf.bar[0].phys_addr, 256U));
	pcie_epfdev_free_space(&epf, 0, addr);
	zassert_is_null(pcie_epfdev_alloc_space(&epf, 0, SIZE_MAX, 32U));
}

ZTEST(pcie_epc, test_unbound_bar_space)
{
	struct pcie_epf_device epf = {0};
	uint8_t backing;

	zassert_is_null(pcie_epfdev_alloc_space(&epf, 0, 128U, 0U));
	zassert_is_null(pcie_epfdev_alloc_space(NULL, 0, 128U, 0U));
	pcie_epfdev_free_space(&epf, 0, &backing);
	pcie_epfdev_free_space(NULL, 0, &backing);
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
	zassert_is_null(pcie_epc_mem_alloc_addr(NULL, &phys, 16U));
	zassert_is_null(pcie_epc_mem_alloc_addr(dev, NULL, 16U));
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

ZTEST(pcie_epc, test_alloc_skips_unmapped_window)
{
	SYS_BITARRAY_DEFINE_STATIC(first, 1);
	SYS_BITARRAY_DEFINE_STATIC(second, 1);
	const struct device *dev = DEVICE_GET(test_epc);
	uint8_t backing[16];
	uintptr_t phys;
	struct pcie_epc_mem mem[] = {
		{.phys_base = 0x1000U, .size = 16U, .page_size = 16U, .bitmap = &first},
		{.virt_base = backing,
		 .phys_base = 0x1010U,
		 .size = 16U,
		 .page_size = 16U,
		 .bitmap = &second},
	};

	zassert_ok(pcie_epc_mem_multi_init(dev, mem, ARRAY_SIZE(mem)));
	zassert_equal(pcie_epc_mem_alloc_addr(dev, &phys, 16U), backing);
	zassert_equal(phys, 0x1010U);
	zassert_is_null(pcie_epc_mem_alloc_addr(dev, &phys, 16U));
	pcie_epc_mem_exit(dev);
}

ZTEST(pcie_epc, test_window_at_address_limit)
{
	SYS_BITARRAY_DEFINE_STATIC(bitmap, 1);
	uint8_t backing[16];
	struct pcie_epc_mem mem = {
		.virt_base = backing,
		.phys_base = UINTPTR_MAX - (sizeof(backing) - 1U),
		.size = sizeof(backing),
		.page_size = sizeof(backing),
		.bitmap = &bitmap,
	};
	const struct device *dev = DEVICE_GET(test_epc);
	uintptr_t phys;

	zassert_ok(pcie_epc_mem_multi_init(dev, &mem, 1U));
	zassert_equal(pcie_epc_mem_alloc_addr(dev, &phys, sizeof(backing)), backing);
	pcie_epc_mem_free_addr(dev, phys, sizeof(backing));
	zassert_equal(pcie_epc_mem_alloc_addr(dev, &phys, sizeof(backing)), backing);
	pcie_epc_mem_exit(dev);
}

ZTEST(pcie_epc, test_window_overlap)
{
	SYS_BITARRAY_DEFINE_STATIC(first, 2);
	SYS_BITARRAY_DEFINE_STATIC(second, 1);
	uint8_t backing[48];
	struct pcie_epc_mem mem[] = {
		{.virt_base = backing,
		 .phys_base = 0x1000U,
		 .size = 32U,
		 .page_size = 16U,
		 .bitmap = &first},
		{.virt_base = backing + 32U,
		 .phys_base = 0x1010U,
		 .size = 16U,
		 .page_size = 16U,
		 .bitmap = &second},
	};
	const struct device *dev = DEVICE_GET(test_epc);

	zassert_equal(pcie_epc_mem_multi_init(dev, mem, ARRAY_SIZE(mem)), -EINVAL);
	mem[1].phys_base = UINTPTR_MAX - 7U;
	zassert_equal(pcie_epc_mem_multi_init(dev, mem, ARRAY_SIZE(mem)), -EINVAL);
	mem[1].phys_base = 0x1020U;
	zassert_ok(pcie_epc_mem_multi_init(dev, mem, ARRAY_SIZE(mem)));
	pcie_epc_mem_exit(dev);
}

struct vector_controller {
	struct pcie_epc_ctrl epc;
	int msi;
	int msix;
};

static int controller_set_msi(const struct device *dev, uint8_t funcno, uint8_t interrupts)
{
	struct vector_controller *data = dev->data;

	ARG_UNUSED(funcno);
	data->msi = interrupts;
	return 0;
}

static int controller_get_msi(const struct device *dev, uint8_t funcno)
{
	struct vector_controller *data = dev->data;

	ARG_UNUSED(funcno);
	return data->msi;
}

static int controller_set_msix(const struct device *dev, uint8_t funcno, uint16_t interrupts,
			       int barno, uint32_t offset)
{
	struct vector_controller *data = dev->data;

	ARG_UNUSED(funcno);
	zassert_equal(barno, 2);
	zassert_equal(offset, 8U);
	data->msix = interrupts;
	return 0;
}

static int controller_get_msix(const struct device *dev, uint8_t funcno)
{
	struct vector_controller *data = dev->data;

	ARG_UNUSED(funcno);
	return data->msix;
}

static DEVICE_API(pcie_epc, vector_api) = {
	.set_msi = controller_set_msi,
	.get_msi = controller_get_msi,
	.set_msix = controller_set_msix,
	.get_msix = controller_get_msix,
};

ZTEST(pcie_epc, test_msi_vector_encoding)
{
	struct vector_controller data = {.msi = -EIO, .msix = -EIO};
	const struct device dev = {.data = &data, .config = &config, .api = &vector_api};

	zassert_ok(pcie_epc_init(&dev, NULL));
	zassert_equal(pcie_epc_get_msi(&dev, 0U), -EIO);
	data.msi = 6;
	zassert_equal(pcie_epc_get_msi(&dev, 0U), -EIO);
	zassert_equal(pcie_epc_get_msix(&dev, 0U), -EIO);
	data.msix = 2048;
	zassert_equal(pcie_epc_get_msix(&dev, 0U), -EIO);

	zassert_ok(pcie_epc_set_msi(&dev, 0U, 1U));
	zassert_equal(data.msi, 0);
	zassert_equal(pcie_epc_get_msi(&dev, 0U), 1);
	zassert_ok(pcie_epc_set_msi(&dev, 0U, 3U));
	zassert_equal(data.msi, 2);
	zassert_equal(pcie_epc_get_msi(&dev, 0U), 4);
	zassert_ok(pcie_epc_set_msi(&dev, 0U, 32U));
	zassert_equal(data.msi, 5);
	zassert_equal(pcie_epc_get_msi(&dev, 0U), 32);
	zassert_equal(pcie_epc_set_msi(&dev, 0U, 33U), -EINVAL);

	zassert_ok(pcie_epc_set_msix(&dev, 0U, 1U, 2, 8U));
	zassert_equal(data.msix, 0);
	zassert_equal(pcie_epc_get_msix(&dev, 0U), 1);
	zassert_ok(pcie_epc_set_msix(&dev, 0U, 2048U, 2, 8U));
	zassert_equal(data.msix, 2047);
	zassert_equal(pcie_epc_get_msix(&dev, 0U), 2048);
	zassert_equal(pcie_epc_set_msix(&dev, 0U, 2049U, 2, 8U), -EINVAL);
}

struct mapping_controller {
	struct pcie_epc_ctrl epc;
	uint32_t calls;
};

static int controller_map_addr(const struct device *dev, uint8_t funcno, uintptr_t addr,
			       uint64_t pci_addr, size_t size)
{
	struct mapping_controller *data = dev->data;

	data->calls++;
	zassert_equal(funcno, 1U);
	zassert_equal(addr, 0x1010U);
	zassert_equal(pci_addr, UINT64_MAX - 15U);
	zassert_equal(size, 16U);
	return 0;
}

static int controller_map_msi_irq(const struct device *dev, uint8_t funcno, uintptr_t phys_addr,
				  uint16_t interrupt_num, uint32_t entry_size, uint32_t *msi_data,
				  uint32_t *msi_addr_offset)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(funcno);
	ARG_UNUSED(phys_addr);
	ARG_UNUSED(entry_size);

	*msi_data = interrupt_num;
	*msi_addr_offset = 0U;
	return 0;
}

static DEVICE_API(pcie_epc, mapping_api) = {
	.map_addr = controller_map_addr,
	.map_msi_irq = controller_map_msi_irq,
};

ZTEST(pcie_epc, test_map_msi_irq)
{
	struct pcie_epc_ctrl epc = {0};
	const struct device dev = {.data = &epc, .config = &config, .api = &mapping_api};
	uint32_t msi_data;
	uint32_t msi_offset;

	zassert_ok(pcie_epc_init(&dev, NULL));
	zassert_equal(pcie_epc_map_msi_irq(&dev, 0U, 0x1000U, 1U, 4U, NULL, &msi_offset), -EINVAL);
	zassert_equal(pcie_epc_map_msi_irq(&dev, 0U, 0x1000U, 1U, 4U, &msi_data, NULL), -EINVAL);
	zassert_equal(pcie_epc_map_msi_irq(&dev, 0U, 0x1000U, 0U, 4U, &msi_data, &msi_offset),
		      -EINVAL);
	zassert_equal(pcie_epc_map_msi_irq(&dev, 0U, 0x1000U, 1U, 0U, &msi_data, &msi_offset),
		      -EINVAL);
	zassert_ok(pcie_epc_map_msi_irq(&dev, 0U, 0x1000U, 1U, 4U, &msi_data, &msi_offset));
	zassert_equal(msi_data, 1U);
	zassert_ok(pcie_epc_map_msi_irq(&dev, 0U, 0x1000U, 2048U, 4U, &msi_data, &msi_offset));
	zassert_equal(msi_data, 2048U);
}

ZTEST(pcie_epc, test_map_addr_bounds)
{
	SYS_BITARRAY_DEFINE_STATIC(first, 1);
	SYS_BITARRAY_DEFINE_STATIC(second, 1);
	const struct pcie_epc_config map_config = {.max_functions = 2U};
	struct mapping_controller data = {0};
	const struct device dev = {.data = &data, .config = &map_config, .api = &mapping_api};
	struct pcie_epc_mem mem[] = {
		{.phys_base = 0x1000U, .size = 16U, .page_size = 16U, .bitmap = &first},
		{.phys_base = 0x1010U, .size = 16U, .page_size = 16U, .bitmap = &second},
	};

	zassert_ok(pcie_epc_init(&dev, NULL));
	zassert_ok(pcie_epc_mem_multi_init(&dev, mem, ARRAY_SIZE(mem)));
	zassert_equal(pcie_epc_map_addr(&dev, 0U, 0x1000U, 0U, 0U), -EINVAL);
	zassert_equal(pcie_epc_map_addr(&dev, 0U, 0x0fffU, 0U, 1U), -EINVAL);
	zassert_equal(pcie_epc_map_addr(&dev, 0U, 0x100fU, 0U, 2U), -EINVAL);
	zassert_equal(pcie_epc_map_addr(&dev, 0U, 0x1010U, UINT64_MAX, 2U), -EINVAL);
	zassert_equal(data.calls, 0U);
	zassert_ok(pcie_epc_map_addr(&dev, 1U, 0x1010U, UINT64_MAX - 15U, 16U));
	zassert_equal(data.calls, 1U);
	pcie_epc_mem_exit(&dev);
}

ZTEST_SUITE(pcie_epc, NULL, NULL, NULL, NULL, NULL);
