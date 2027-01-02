/*
 * Copyright (c) 2020 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#include <zephyr/drivers/virtualization/ivshmem.h>

/* Trace header layout written by the ivshmem tracing backend */
#define IVSHMEM_TRACE_MAGIC   0x4352545aU
#define IVSHMEM_TRACE_VERSION 1U

struct ivshmem_trace_header {
	uint32_t magic;
	uint32_t version;
	uint32_t used;
	uint32_t overflow;
};

ZTEST(ivshmem, test_ivshmem_plain)
{
	const struct device *ivshmem;
	uintptr_t mem;
	size_t size;
	uint32_t id;
	uint32_t *area_to_rw;
	uint16_t vectors;
	int ret;

	ivshmem = DEVICE_DT_GET_ONE(qemu_ivshmem);
	zassert_true(device_is_ready(ivshmem), "ivshmem device is not ready");

	size = ivshmem_get_mem(ivshmem, &mem);
	zassert_not_equal(size, 0, "Size cannot not be 0");
	zassert_not_null((void *)mem, "Shared memory cannot be null");

	id = ivshmem_get_id(ivshmem);
	zassert_equal(id, 0, "ID should be 0 on ivshmem-plain");

	/* The tracing backend owns the region when it is enabled */
	if (!IS_ENABLED(CONFIG_TRACING_BACKEND_IVSHMEM)) {
		area_to_rw = (uint32_t *)mem;

		*area_to_rw = 8108; /* some data */
		zassert_equal(*area_to_rw, 8108,
			      "Could not r/w to the shared memory");
	}

	/* Quickly verifying that non-plain features return proper code */
	vectors = ivshmem_get_vectors(ivshmem);
	zassert_equal(vectors, 0, "ivshmem-plain cannot have vectors");

	ret = z_impl_ivshmem_int_peer(ivshmem, 0, 0);
	zassert_equal(ret, -ENOSYS,
		      "interrupting peers should not be supported");

	ret = ivshmem_register_handler(ivshmem, NULL, 0);
	zassert_equal(ret, -ENOSYS,
		      "registering handlers should not be supported");
}

ZTEST(ivshmem, test_ivshmem_tracing)
{
	const struct device *ivshmem = DEVICE_DT_GET_ONE(qemu_ivshmem);
	volatile struct ivshmem_trace_header *hdr;
	uintptr_t mem;
	size_t size;
	uint32_t used;

	if (!IS_ENABLED(CONFIG_TRACING_BACKEND_IVSHMEM)) {
		ztest_test_skip();
	}

	size = ivshmem_get_mem(ivshmem, &mem);
	zassert_true(size > sizeof(*hdr), "Shared memory too small for the trace header");

	hdr = (volatile struct ivshmem_trace_header *)mem;
	zassert_equal(hdr->magic, IVSHMEM_TRACE_MAGIC, "Trace header magic not written");
	zassert_equal(hdr->version, IVSHMEM_TRACE_VERSION, "Unexpected trace header version");
	zassert_equal(hdr->overflow, 0U, "Trace region overflowed");

	used = hdr->used;
	zassert_true(used > sizeof(*hdr), "No trace data recorded");
	zassert_true(used <= size, "Used length exceeds the shared memory");

	/* Traced kernel activity must append to the region */
	k_sleep(K_MSEC(1));
	zassert_true(hdr->used > used, "Trace data not appended");
}

static void test_is_usermode(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	zassert_true(k_is_user_context(), "thread left in kernel mode");
}

ZTEST(ivshmem, test_quit_kernel)
{
#ifdef CONFIG_USERSPACE
	k_thread_user_mode_enter(test_is_usermode,
				 NULL, NULL, NULL);
#else
	ztest_test_skip();
#endif
}

ZTEST_SUITE(ivshmem, NULL, NULL, NULL, NULL, NULL);
