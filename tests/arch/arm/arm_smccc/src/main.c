/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/arch/arm/arm-smccc.h>
#include <zephyr/drivers/pm_cpu_ops/psci.h>
#include <zephyr/ztest.h>

/* SMC32 function identifiers from Arm DEN0022 (PSCI) */
#define PSCI_FN_VERSION       0x84000000UL
#define PSCI_FN_CPU_ON        0x84000003UL
#define PSCI_FN_FEATURES      0x8400000aUL
#define PSCI_FN_UNIMPLEMENTED 0x8400001fUL

#define SMCCC_NOT_SUPPORTED 0xffffffffUL

ZTEST(arm_smccc, test_hvc_result)
{
	struct arm_smccc_res res;

	arm_smccc_hvc(PSCI_FN_VERSION, 0, 0, 0, 0, 0, 0, 0, &res);
	zassert_not_equal(res.a0, SMCCC_NOT_SUPPORTED);
	zassert_equal(res.a0, psci_version());
	zassert_true(PSCI_VERSION_MAJOR(res.a0) >= 1U, "version %#lx", res.a0);
}

ZTEST(arm_smccc, test_hvc_argument)
{
	struct arm_smccc_res res;

	/* The result depends on the function identifier passed in a1. */
	arm_smccc_hvc(PSCI_FN_FEATURES, PSCI_FN_CPU_ON, 0, 0, 0, 0, 0, 0, &res);
	zassert_equal(res.a0, 0UL, "a0 %#lx", res.a0);

	arm_smccc_hvc(PSCI_FN_FEATURES, PSCI_FN_UNIMPLEMENTED, 0, 0, 0, 0, 0, 0, &res);
	zassert_equal(res.a0, SMCCC_NOT_SUPPORTED, "a0 %#lx", res.a0);
}

ZTEST_SUITE(arm_smccc, NULL, NULL, NULL, NULL, NULL);
