/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/devicetree.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/ztest.h>

#include <fsl_resetcon.h>
#include <fsl_vbatcon.h>

#define WARM_REBOOT_PENDING 0x5741524DU
#define COLD_REBOOT_PENDING 0x2660C01DU
#define COLD_PHASE_GPR 0U
#define SOFTWARE_COLD_RESET (kRESETCON_SrcResetSw | kRESETCON_SrcWarmEsca)

struct rt2660_reset_cause_fixture {
	uint32_t supported;
	uint32_t cause;
};

static void set_cold_reboot_phase(uint32_t phase)
{
	VBATCON_WriteGPR(VBAT__VBATCON, COLD_PHASE_GPR, phase);
	barrier_dsync_fence_full();
	zassert_equal(VBATCON_ReadGPR(VBAT__VBATCON, COLD_PHASE_GPR), phase,
		      "Cannot write cold reboot phase: 0x%08x", phase);
}

static void *reset_cause_setup(void)
{
	static struct rt2660_reset_cause_fixture fixture;
	RESETCON_Type *const resetcon = (RESETCON_Type *)DT_REG_ADDR(DT_NODELABEL(resetcon));
	const bool cold_reboot = IS_ENABLED(CONFIG_TEST_RESET_CAUSE_COLD);
	const uint32_t pending_marker =
		cold_reboot ? COLD_REBOOT_PENDING : WARM_REBOOT_PENDING;
	const uint32_t sources = RESETCON_GetStickyResetStatus(resetcon);
	uint32_t cleared;
	int32_t ret;

	ret = hwinfo_get_supported_reset_cause(&fixture.supported);
	zassert_ok(ret, "Cannot read supported reset causes: %d", ret);
	zassert_not_equal(fixture.supported & RESET_SOFTWARE, 0U);

	ret = hwinfo_get_reset_cause(&fixture.cause);
	zassert_ok(ret, "Cannot read reset cause: %d", ret);
	TC_PRINT("Initial reset cause: 0x%08x\n", fixture.cause);

	if (cold_reboot) {
		/* Only the VBAT marker survives a cold reset. */
		const uint32_t phase = VBATCON_ReadGPR(VBAT__VBATCON, COLD_PHASE_GPR);

		zassert_true(phase == 0U || phase == pending_marker,
			     "VBATCON phase in use: 0x%08x", phase);
		TC_PRINT("Cold reboot phase: %s, sources=0x%08x\n",
			 phase == 0U ? "prepare" : "verify", sources);
		if (phase != 0U) {
			const uint32_t missing = SOFTWARE_COLD_RESET & ~sources;

			set_cold_reboot_phase(0U);
			zassert_equal(missing, 0U,
				      "Missing software reset escalation: sources=0x%08x missing=0x%08x",
				      sources, missing);
			return &fixture;
		}
	} else {
		zassert_equal(RESETCON_GetResetEscalation(resetcon) & kRESETCON_WarmResetSw, 0U,
			      "Warm reboot requires software reset escalation to be disabled");
		if (SYSCON__POWERCON_SOC_CTRL->GPR_COLD[3] == WARM_REBOOT_PENDING) {
			zassert_not_equal(sources & kRESETCON_SrcResetSw, 0U,
					  "Software reset source is missing: 0x%08x", sources);
			zassert_equal(sources & kRESETCON_SrcWarmEsca, 0U,
				      "Warm reboot escalated to cold reset");
			return &fixture;
		}
	}

	ret = hwinfo_clear_reset_cause();
	zassert_ok(ret, "Cannot clear reset cause before reboot: %d", ret);
	barrier_dsync_fence_full();
	cleared = RESETCON_GetStickyResetStatus(resetcon);
	zassert_equal(cleared & kRESETCON_SrcAll, 0U,
		      "Reset sources remain set before reboot: 0x%08x", cleared);
	if (cold_reboot) {
		TC_PRINT("Cold reboot sticky sources after clear: 0x%08x\n", cleared);
	}
	SYSCON__POWERCON_SOC_CTRL->GPR_COLD[3] = pending_marker;
	barrier_dsync_fence_full();
	zassert_equal(SYSCON__POWERCON_SOC_CTRL->GPR_COLD[3], pending_marker,
		      "Cannot write reboot marker");
	TC_PRINT("Requesting %s reboot\n", cold_reboot ? "cold" : "warm");
	k_msleep(100);
	if (cold_reboot) {
		set_cold_reboot_phase(pending_marker);
	}
	sys_reboot(cold_reboot ? SYS_REBOOT_COLD : SYS_REBOOT_WARM);
}

ZTEST_F(rt2660_reset_cause, test_software_reboot)
{
	if (IS_ENABLED(CONFIG_TEST_RESET_CAUSE_COLD)) {
		RESETCON_Type *const resetcon =
			(RESETCON_Type *)DT_REG_ADDR(DT_NODELABEL(resetcon));

		zassert_equal(SYSCON__POWERCON_SOC_CTRL->GPR_COLD[3], 0U,
			      "Cold reboot did not clear GPR_COLD[3]");
		zassert_equal(fixture->cause & ~RESET_PIN, RESET_SOFTWARE | RESET_HARDWARE,
			      "Unexpected cold reboot cause: 0x%08x", fixture->cause);
		zassert_equal(RESETCON_GetResetEscalation(resetcon) & kRESETCON_WarmResetSw, 0U,
			      "Cold reboot did not clear software reset escalation");
	} else {
		zassert_equal(SYSCON__POWERCON_SOC_CTRL->GPR_COLD[3], WARM_REBOOT_PENDING,
			      "GPR_COLD[3] did not survive warm reboot");
		/* The EVK can also report a pin reset during the software reset sequence. */
		zassert_equal(fixture->cause & ~RESET_PIN, RESET_SOFTWARE,
			      "Unexpected warm reboot cause: 0x%08x", fixture->cause);
	}
}

ZTEST_F(rt2660_reset_cause, test_supported_reset_causes)
{
	uint32_t supported;
	int32_t ret;

	ret = hwinfo_get_supported_reset_cause(&supported);
	zassert_ok(ret);
	zassert_equal(supported, fixture->supported);
	zassert_not_equal(supported & RESET_SOFTWARE, 0U);
	zassert_not_equal(supported & RESET_HARDWARE, 0U);
	zassert_equal(fixture->cause & ~supported, 0U);
}

ZTEST(rt2660_reset_cause, test_get_reset_cause)
{
	uint32_t first;
	uint32_t repeated;
	int32_t ret;

	ret = hwinfo_get_reset_cause(&first);
	zassert_ok(ret);
	ret = hwinfo_get_reset_cause(&repeated);
	zassert_ok(ret);
	zassert_equal(first, repeated, "Reading reset causes changed them");
}

ZTEST(rt2660_reset_cause, test_clear_reset_cause)
{
	uint32_t cause;
	int32_t ret;

	/* Clearing an already empty set must also succeed. */
	for (uint32_t i = 0U; i < 2U; i++) {
		ret = hwinfo_clear_reset_cause();
		zassert_ok(ret);
		ret = hwinfo_get_reset_cause(&cause);
		zassert_ok(ret);
		zassert_equal(cause, 0U, "Reset causes were not cleared");
	}
}

static void reset_cause_teardown(void *data)
{
	ARG_UNUSED(data);
	SYSCON__POWERCON_SOC_CTRL->GPR_COLD[3] = 0U;
}

ZTEST_SUITE(rt2660_reset_cause, NULL, reset_cause_setup, NULL, NULL, reset_cause_teardown);
