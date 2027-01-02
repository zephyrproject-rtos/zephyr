/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Advanced Micro Devices, Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>

#include "xhci_dma.h"

ZTEST(xhci_dma_align, test_null_zero_ok)
{
	zassert_true(xhci_dma_buf_cache_safe(NULL, 0U));
	zassert_true(xhci_dma_buf_cache_safe((void *)0x1000, 0U));
}

ZTEST(xhci_dma_align, test_aligned_line_multiple_ok)
{
	uint8_t buf[128] __aligned(64);

	zassert_true(xhci_dma_buf_cache_safe(buf, 64U));
	zassert_true(xhci_dma_buf_cache_safe(buf, 128U));
	zassert_true(xhci_dma_buf_cache_safe(buf, 512U));
	zassert_true(xhci_dma_buf_cache_safe(buf, 1024U));
	zassert_true(xhci_dma_buf_cache_safe(buf, 4096U));
}

ZTEST(xhci_dma_align, test_unaligned_start_rejected_when_dcache)
{
	uint8_t buf[128] __aligned(64);

#if defined(CONFIG_CACHE_MANAGEMENT) && defined(CONFIG_DCACHE)
	zassert_false(xhci_dma_buf_cache_safe(buf + 1U, 64U));
	zassert_false(xhci_dma_buf_cache_safe(buf + 2U, 64U));
	zassert_false(xhci_dma_buf_cache_safe(buf + 4U, 64U));
	zassert_false(xhci_dma_buf_cache_safe(buf + 8U, 64U));
#else
	zassert_true(xhci_dma_buf_cache_safe(buf + 1U, 64U));
#endif
}

ZTEST(xhci_dma_align, test_partial_trailing_line_rejected_when_dcache)
{
	uint8_t buf[128] __aligned(64);

#if defined(CONFIG_CACHE_MANAGEMENT) && defined(CONFIG_DCACHE)
	/* Start aligned but length leaves a partial last cache line. */
	zassert_false(xhci_dma_buf_cache_safe(buf, 1U));
	zassert_false(xhci_dma_buf_cache_safe(buf, 63U));
	zassert_false(xhci_dma_buf_cache_safe(buf, 65U));
	zassert_false(xhci_dma_buf_cache_safe(buf, 511U));
	zassert_false(xhci_dma_buf_cache_safe(buf, 513U));
#else
	zassert_true(xhci_dma_buf_cache_safe(buf, 63U));
	zassert_true(xhci_dma_buf_cache_safe(buf, 513U));
#endif
}

ZTEST_SUITE(xhci_dma_align, NULL, NULL, NULL, NULL, NULL);
