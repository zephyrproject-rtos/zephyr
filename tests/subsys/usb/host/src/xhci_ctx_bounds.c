/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Advanced Micro Devices, Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>

#include "xhci_hw.h"

ZTEST(xhci_ctx_bounds, test_input_context_64byte_fits_allocation)
{
	const uint32_t cb = 64U;
	const size_t need = xhci_input_context_bytes(cb);
	const uint32_t slot_off = xhci_input_ctx_slot_offset(cb);
	const uint32_t ep31_off = slot_off + 31U * cb;

	zassert_true(need <= XHCI_INPUT_CONTEXT_BYTES_MAX);
	zassert_equal(need, 2112U);
	zassert_equal(ep31_off + cb, need);
}

ZTEST(xhci_ctx_bounds, test_device_context_64byte_ep31_fits)
{
	const uint32_t cb = 64U;

	zassert_equal((size_t)31U * cb + cb, XHCI_DEVICE_CONTEXT_BYTES);
}

ZTEST_SUITE(xhci_ctx_bounds, NULL, NULL, NULL, NULL, NULL);
