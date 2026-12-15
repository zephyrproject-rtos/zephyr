/*
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 * SPDX-License-Identifier: Apache-2.0
 */

#include <inttypes.h>

#include <zephyr/kernel.h>
#include <zephyr/linker/linker-defs.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/ztest.h>

/* The arm64 Image header, all fields little-endian */
struct arm64_image_header {
	uint32_t code0;
	uint32_t code1;
	uint64_t text_offset;
	uint64_t image_size;
	uint64_t flags;
	uint64_t res2;
	uint64_t res3;
	uint64_t res4;
	uint32_t magic;
	uint32_t res5;
};

extern const struct arm64_image_header _aarch64_image_start;

ZTEST(arm64_image_header, test_fields)
{
	const struct arm64_image_header *hdr = &_aarch64_image_start;
	uintptr_t image_end = (uintptr_t)__rom_region_start + (uintptr_t)_flash_used;

	zassert_equal(sys_le32_to_cpu(hdr->magic), 0x644d5241U, "no ARM\\x64 magic");

	zassert_equal((uintptr_t)hdr - (uintptr_t)__text_region_start, CONFIG_ROM_START_OFFSET,
		      "the header is not at the ROM start offset");
	zassert_equal(sys_le64_to_cpu(hdr->text_offset), CONFIG_ROM_START_OFFSET,
		      "text_offset 0x%" PRIx64, sys_le64_to_cpu(hdr->text_offset));
	zassert_equal(sys_le64_to_cpu(hdr->image_size), image_end - (uintptr_t)hdr,
		      "image_size 0x%" PRIx64 ", expected 0x%" PRIxPTR,
		      sys_le64_to_cpu(hdr->image_size), image_end - (uintptr_t)hdr);
}

ZTEST_SUITE(arm64_image_header, NULL, NULL, NULL, NULL, NULL);
