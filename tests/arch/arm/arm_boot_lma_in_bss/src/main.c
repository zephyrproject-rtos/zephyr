/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <zephyr/linker/linker-defs.h>
#include <zephyr/ztest.h>

extern char __boot_lma_start[];
extern char __boot_lma_end[];

#define TEST_DATA_WORDS 64U
#define TEST_BSS_BYTES  8192U

static uint32_t initialized_words[TEST_DATA_WORDS] = {
	0x13579BDFU, 0x2468ACE0U, 0xA5A55A5AU, 0xDEADBEEFU, 0x01020304U, 0x05060708U, 0x090A0B0CU,
	0x0D0E0F10U, 0x11121314U, 0x15161718U, 0x191A1B1CU, 0x1D1E1F20U, 0x21222324U, 0x25262728U,
	0x292A2B2CU, 0x2D2E2F30U, 0x31323334U, 0x35363738U, 0x393A3B3CU, 0x3D3E3F40U, 0x41424344U,
	0x45464748U, 0x494A4B4CU, 0x4D4E4F50U, 0x51525354U, 0x55565758U, 0x595A5B5CU, 0x5D5E5F60U,
	0x61626364U, 0x65666768U, 0x696A6B6CU, 0x6D6E6F70U, 0x71727374U, 0x75767778U, 0x797A7B7CU,
	0x7D7E7F80U, 0x81828384U, 0x85868788U, 0x898A8B8CU, 0x8D8E8F90U, 0x91929394U, 0x95969798U,
	0x999A9B9CU, 0x9D9E9FA0U, 0xA1A2A3A4U, 0xA5A6A7A8U, 0xA9AAABACU, 0xADAEAFB0U, 0xB1B2B3B4U,
	0xB5B6B7B8U, 0xB9BABBBCU, 0xBDBEBFC0U, 0xC1C2C3C4U, 0xC5C6C7C8U, 0xC9CACBCCU, 0xCDCECFD0U,
	0xD1D2D3D4U, 0xD5D6D7D8U, 0xD9DADBDCU, 0xDDDEDFE0U, 0xE1E2E3E4U, 0xE5E6E7E8U, 0xE9EAEBECU,
	0xEDEEEFF0U,
};

static uint8_t bss_buffer[TEST_BSS_BYTES];

ZTEST(arm_boot_lma_in_bss, test_linker_layout_invariants)
{
	uintptr_t boot_lma_start = (uintptr_t)__boot_lma_start;
	uintptr_t boot_lma_end = (uintptr_t)__boot_lma_end;
	uintptr_t bss_start = (uintptr_t)__bss_start;
	uintptr_t bss_end = (uintptr_t)__bss_end;
	uintptr_t data_start = (uintptr_t)__data_region_start;
	uintptr_t data_load = (uintptr_t)__data_region_load_start;

	zassert_true(boot_lma_start <= data_load,
		     "DATA_REGION LMA must start at or after BOOT_LMA origin");
	zassert_true(boot_lma_end > boot_lma_start, "BOOT_LMA must cover at least DATA_REGION");
	zassert_true(boot_lma_end <= bss_end, "BOOT_LMA tail must stay within .bss");
	zassert_true(bss_end <= data_start, ".bss must precede DATA_REGION VMA");
	zassert_true(boot_lma_end <= data_start, "BOOT_LMA tail must not overlap DATA_REGION VMA");
	zassert_true(data_load >= bss_start || boot_lma_start <= bss_start,
		     "BOOT_LMA must be anchored at RAM_ADDR");
}

ZTEST(arm_boot_lma_in_bss, test_data_copied_and_bss_zeroed)
{
	static const uint32_t expected_head[4] = {
		0x13579BDFU,
		0x2468ACE0U,
		0xA5A55A5AU,
		0xDEADBEEFU,
	};

	for (size_t i = 0U; i < ARRAY_SIZE(expected_head); i++) {
		zassert_equal(initialized_words[i], expected_head[i],
			      "initialized_words[%zu] mismatch", i);
	}

	for (size_t i = 4U; i < TEST_DATA_WORDS; i++) {
		uint32_t base = (uint32_t)((i - 4U) * 4U) + 1U;
		uint32_t expected =
			(base << 24) | ((base + 1U) << 16) | ((base + 2U) << 8) | (base + 3U);

		zassert_equal(initialized_words[i], expected, "initialized_words[%zu] mismatch", i);
	}

	for (size_t i = 0U; i < TEST_BSS_BYTES; i++) {
		zassert_equal(bss_buffer[i], 0U, "bss_buffer[%zu] was not zeroed", i);
	}

	/* Verify reclaimed .bss and .data are writable at runtime */
	bss_buffer[0] = 0x5AU;
	bss_buffer[TEST_BSS_BYTES - 1U] = 0xA5U;
	initialized_words[0] ^= 0xFFFFFFFFU;
	zassert_equal(bss_buffer[0], 0x5AU);
	zassert_equal(bss_buffer[TEST_BSS_BYTES - 1U], 0xA5U);
	zassert_equal(initialized_words[0], ~0x13579BDFU);
}

ZTEST_SUITE(arm_boot_lma_in_bss, NULL, NULL, NULL, NULL, NULL);
