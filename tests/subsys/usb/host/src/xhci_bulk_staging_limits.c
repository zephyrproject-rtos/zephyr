/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Advanced Micro Devices, Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>

#include "xhci_staging_limits.h"

ZTEST(xhci_bulk_staging_limits, test_in_staging_boundaries)
{
	zassert_true(xhci_bulk_in_staging_fits(1U));
	zassert_true(xhci_bulk_in_staging_fits(UHC_DWC3_BULK_IN_SMALLBUF_SZ));
	zassert_true(xhci_bulk_in_staging_fits(511U));
	zassert_true(xhci_bulk_in_staging_fits(UHC_DWC3_BULK_IN_DATABUF_SZ));
	zassert_false(xhci_bulk_in_staging_fits(513U));
	zassert_false(xhci_bulk_in_staging_fits(1024U));
}

ZTEST_SUITE(xhci_bulk_staging_limits, NULL, NULL, NULL, NULL, NULL);
