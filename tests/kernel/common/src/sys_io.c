/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/ztest.h>

/* A port that reads back what was written to TEST_MASK, without side effects */
#if defined(CONFIG_X86)
/* PCI configuration address: only the fields that do not enable an access */
#define TEST_PORT 0xCF8U
#define TEST_MASK GENMASK(23, 2)
#elif defined(CONFIG_ISA_ARCV2)
/* Exception fault address: only written by the CPU when it takes an exception */
#define TEST_PORT _ARC_V2_EFA
#define TEST_MASK GENMASK(31, 0)
#else
#error "No port to test with"
#endif

/**
 * @brief Verify that the I/O port bit functions operate on the correct bit.
 *
 * @ingroup kernel_bitfield_tests
 *
 * @details
 * Test each bit both as the only one set and as the only one clear. The bit
 * number is volatile so that it is not a compile-time constant, which would
 * hide wrong register constraints in inline assembly.
 *
 * @see sys_io_test_bit(), sys_io_test_and_set_bit(), sys_io_test_and_clear_bit()
 */
ZTEST(sys_io, test_port_bits)
{
	for (volatile unsigned int bit = 0U; bit < 32U; bit++) {
		const uint32_t only = BIT(bit);
		const uint32_t others = TEST_MASK & ~only;

		if ((TEST_MASK & only) == 0U) {
			continue;
		}

		sys_out32(others, TEST_PORT);
		zassert_equal(sys_io_test_bit(TEST_PORT, bit), 0, "bit %u", bit);
		zassert_equal(sys_io_test_and_set_bit(TEST_PORT, bit), 0, "bit %u", bit);
		zassert_equal(sys_in32(TEST_PORT), TEST_MASK, "bit %u", bit);

		sys_out32(only, TEST_PORT);
		zassert_equal(sys_io_test_bit(TEST_PORT, bit), 1, "bit %u", bit);
		zassert_equal(sys_io_test_and_clear_bit(TEST_PORT, bit), 1, "bit %u", bit);
		zassert_equal(sys_in32(TEST_PORT), 0U, "bit %u", bit);
	}
}

/* ARC auxiliary registers are per CPU: stay on one */
ZTEST_SUITE(sys_io, NULL, NULL, ztest_simple_1cpu_before, ztest_simple_1cpu_after, NULL);
