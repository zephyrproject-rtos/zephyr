/*
 * Copyright (c) 2020 Nordic Semiconductor ASA.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/linker/linker-defs.h>
#include <zephyr/internal/syscall_handler.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

#include <cmsis_core.h>

extern uint32_t _vector_table;
extern uint32_t __vector_relay_handler;
extern uint32_t _vector_table_pointer;

static bool is_reserved_core_vector(int32_t vector)
{
	switch (vector) {
	case 8:
	case 9:
	case 10:
	case 13:
		return true;
	case 4: /* MemManage */
	case 5: /* BusFault */
	case 6: /* UsageFault */
	case 12: /* DebugMonitor */
		return IS_ENABLED(CONFIG_ARMV6_M_ARMV8_M_BASELINE);
	case 7: /* SecureFault is present only on Mainline with the Security Extension. */
		return IS_ENABLED(CONFIG_ARMV6_M_ARMV8_M_BASELINE) ||
		       !IS_ENABLED(CONFIG_ARMV8_M_SE);
	default:
		return false;
	}
}

/**
 * @brief Test the ARM Software Vector Relay functionality.
 *
 * This test verifies the correctness of the ARM software vector relay mechanism.
 * @ingroup kernel_arch_interrupt_tests
 */
ZTEST(arm_sw_vector_relay, test_arm_sw_vector_relay)
{
	uint32_t vector_relay_table_addr = (uint32_t)&__vector_relay_table;
	uint32_t vector_relay_handler_func = (uint32_t)&__vector_relay_handler;

	/*
	 * Verify that entries other than initial MSP, ResetHandler and
	 * architecturally reserved core slots point to the relay handler.
	 */
	const uint32_t *vector_relay_table_addr_val = (uint32_t *)(vector_relay_table_addr);

	for (int i = 2; i < 16 + CONFIG_NUM_IRQS; i++) {
		if (is_reserved_core_vector(i)) {
			continue;
		}

		zassert_true(vector_relay_table_addr_val[i] == vector_relay_handler_func,
			     "vector relay table not pointing to the relay handler: 0x%x, 0x%x\n",
			     vector_relay_table_addr_val[i], vector_relay_handler_func);
	}

#if defined(CONFIG_CPU_CORTEX_M_HAS_VTOR)

	uint32_t vector_table_addr = (uint32_t)&_vector_table;

	/* Verify that the forwarding vector table and the real
	 * interrupt vector table respect the VTOR.TBLOFF alignment
	 * requirements.
	 */
	uint32_t mask = MAX(128, Z_POW2_CEIL(4 * (16 + CONFIG_NUM_IRQS))) - 1;

	zassert_true(((vector_table_addr)&mask) == 0, "vector table not properly aligned: 0x%x\n",
		     vector_table_addr);
	zassert_true(((vector_relay_table_addr)&mask) == 0,
		     "vector relay table not properly aligned: 0x%x\n", vector_relay_table_addr);

	/* Verify that the VTOR points to the real vector table,
	 * NOT the table that contains the forwarding function.
	 */
#ifdef CONFIG_SRAM_VECTOR_TABLE
	zassert_true(SCB->VTOR == (uint32_t)&_sram_vector_start,
#else
	zassert_true(SCB->VTOR == (uint32_t)_vector_start,
#endif
		     "VTOR not pointing to the real vector table\n");
#else
	/* If VTOR is not present then we already need to forward interrupts
	 * before loading any child chain-loadable image.
	 */
	zassert_true(_vector_table_pointer == (uint32_t)_vector_start,
		     "vector table pointer not pointing to vector start, 0x%x, 0x%x\n",
		     _vector_table_pointer, (uint32_t)_vector_start);
#endif
}
