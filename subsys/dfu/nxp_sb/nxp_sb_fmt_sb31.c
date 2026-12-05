/*
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief SB3.1 (Secure Binary v3.1) container format.
 *
 * Validates the fixed, unencrypted part of an SB3.1 header so that an obviously
 * wrong or truncated file is never handed to the boot loader. Everything after
 * the header (the command payload) is AES-CTR encrypted and CMAC authenticated:
 * it is never parsed here, and never executed by the application. Only the SoC
 * boot ROM runs the container.
 *
 * Field layout as produced by NXP SPSDK (spsdk.sbfile.sb31, little endian):
 *
 *  offset  size  field
 *  0x00    4     magic "sbv3"
 *  0x04    2     version minor
 *  0x06    2     version major
 *  0x08    4     flags
 *  0x0C    4     block count
 *  0x10    4     block size (292 for SHA256, 308 for SHA384)
 *  0x14    8     timestamp
 *  0x1C    4     firmware version
 *  0x20    4     image total length (length of block 0, the header block)
 *  0x24    4     image type (6 = normal, 7 = NXP container)
 *  0x28    4     certificate block offset
 *  0x2C    16    description
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>

#include "nxp_sb_fmt.h"

#include <errno.h>
#include <string.h>

#define LOG_LEVEL CONFIG_NXP_SB_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(nxp_sb, LOG_LEVEL);

#define SB31_MAGIC0 's'
#define SB31_MAGIC1 'b'
#define SB31_MAGIC2 'v'
#define SB31_MAGIC3 '3'

#define SB31_VERSION_MINOR 1U
#define SB31_VERSION_MAJOR 3U

/* Bytes of the fixed (always readable) header. */
#define SB31_HDR_FIXED_LEN 60U

#define SB31_BLOCK_SIZE_256 292U
#define SB31_BLOCK_SIZE_384 308U

#define SB31_HASH_LEN_256 32U
#define SB31_HASH_LEN_384 48U

#define SB31_IMAGE_TYPE_NORMAL    6U
#define SB31_IMAGE_TYPE_CONTAINER 7U

BUILD_ASSERT(NXP_SB_FMT_HDR_SIZE >= SB31_HDR_FIXED_LEN, "SB3.1 header prefix too small to parse");

/*
 * The header is parsed field by field at the offsets documented above; no struct
 * overlay is used because the on-disk layout is packed and endian-defined.
 */

static uint32_t hash_len_for_block_size(uint32_t block_size)
{
	switch (block_size) {
	case SB31_BLOCK_SIZE_256:
		return SB31_HASH_LEN_256;
	case SB31_BLOCK_SIZE_384:
		return SB31_HASH_LEN_384;
	default:
		return 0;
	}
}

int nxp_sb_fmt_validate(const uint8_t *hdr, uint32_t hdr_len, uint32_t total)
{
	if (hdr == NULL || hdr_len < SB31_HDR_FIXED_LEN) {
		return -EINVAL;
	}

	/* Little endian on-disk layout; fields are read unaligned. */
	const uint16_t minor = sys_get_le16(hdr + 0x04);
	const uint16_t major = sys_get_le16(hdr + 0x06);
	const uint32_t flags = sys_get_le32(hdr + 0x08);
	const uint32_t block_count = sys_get_le32(hdr + 0x0C);
	const uint32_t block_size = sys_get_le32(hdr + 0x10);
	const uint32_t firmware_version = sys_get_le32(hdr + 0x1C);
	const uint32_t block0_len = sys_get_le32(hdr + 0x20);
	const uint32_t image_type = sys_get_le32(hdr + 0x24);

	if (hdr[0] != SB31_MAGIC0 || hdr[1] != SB31_MAGIC1 || hdr[2] != SB31_MAGIC2 ||
	    hdr[3] != SB31_MAGIC3) {
		LOG_ERR("Not an SB3.1 container (magic %02x %02x %02x %02x)", hdr[0], hdr[1],
			hdr[2], hdr[3]);
		return -EBADMSG;
	}

	if (minor != SB31_VERSION_MINOR || major != SB31_VERSION_MAJOR) {
		LOG_ERR("Unsupported SB version %u.%u (want %u.%u)", major, minor,
			SB31_VERSION_MAJOR, SB31_VERSION_MINOR);
		return -EBADMSG;
	}

	const uint32_t hash_len = hash_len_for_block_size(block_size);

	if (hash_len == 0U) {
		LOG_ERR("Unexpected SB3.1 block size %u", block_size);
		return -EBADMSG;
	}

	if (block_count == 0U) {
		LOG_ERR("SB3.1 container has no command blocks");
		return -EBADMSG;
	}

	if (block0_len < SB31_HDR_FIXED_LEN + hash_len) {
		LOG_ERR("SB3.1 header block length %u too small for hash (%u + %u)", block0_len,
			SB31_HDR_FIXED_LEN, hash_len);
		return -EBADMSG;
	}

	if (block0_len > total) {
		LOG_ERR("SB3.1 header block length %u exceeds staged size %u", block0_len, total);
		return -EBADMSG;
	}

	if (image_type != SB31_IMAGE_TYPE_NORMAL && image_type != SB31_IMAGE_TYPE_CONTAINER) {
		LOG_WRN("Unexpected SB3.1 image type %u", image_type);
	}

	/*
	 * A complete container is the header block plus block_count command blocks.
	 * Mismatch is only a warning: the boot ROM authenticates the payload, and a
	 * container may legitimately carry trailing data the header does not count.
	 */
	if (block_count > (UINT32_MAX - block0_len) / block_size) {
		LOG_ERR("SB3.1 geometry overflows 32 bits (blocks %u x %u)", block_count,
			block_size);
		return -EBADMSG;
	}

	const uint32_t expected_total = block0_len + block_count * block_size;

	if (total != expected_total) {
		LOG_WRN("SB3.1 staged size %u differs from header block + blocks %u", total,
			expected_total);
	}

	LOG_INF("SB3.1 container: %u command block(s) of %u bytes, header block %u bytes, "
		"type %u, flags 0x%08x, firmware version %u",
		block_count, block_size, block0_len, image_type, flags, firmware_version);

	return 0;
}
