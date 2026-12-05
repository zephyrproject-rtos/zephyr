/*
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Staging of NXP SB containers plus the interface to their boot loader
 *        (see include/zephyr/dfu/nxp_sb.h).
 *
 * The staging area is a flash partition named by the
 * @c zephyr,nxp-sb-staging chosen node. Container bytes are appended
 * sequentially and are never interpreted here: validation is delegated to the
 * format code (nxp_sb_fmt_validate()) and telling the boot loader to run the
 * container is delegated to the boot loader backend (nxp_sb_boot_commit()).
 *
 * Erase is performed on demand, one erase block (flash sector) at a time, just
 * before data is written into it, so a long erase of the whole staging area
 * never blocks a transfer, and so that no ECC-protected phrase is ever
 * programmed twice (the write cursor only ever moves forward over freshly
 * erased blocks).
 *
 * The leading bytes of the container are accumulated in RAM and given to the
 * format code for validation before a single byte is staged, so a container
 * that is not an SB container at all is refused after a few dozen bytes and
 * leaves the staging area untouched.
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree/partitions.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/storage/stream_flash.h>
#include <zephyr/dfu/nxp_sb.h>

#include "nxp_sb_fmt.h"
#include "nxp_sb_boot.h"

#include <errno.h>
#include <string.h>

#define LOG_LEVEL CONFIG_NXP_SB_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(nxp_sb);

#if !DT_HAS_CHOSEN(zephyr_nxp_sb_staging)
#error "CONFIG_NXP_SB requires a /chosen zephyr,nxp-sb-staging node pointing at a flash partition"
#endif

#define NXP_SB_NODE    DT_CHOSEN(zephyr_nxp_sb_staging)
#define NXP_SB_AREA_ID DT_PARTITION_ID(NXP_SB_NODE)

/* The staging area is erased: it must never be the partition the application runs from. */
#if DT_HAS_CHOSEN(zephyr_code_partition)
BUILD_ASSERT(!DT_SAME_NODE(NXP_SB_NODE, DT_CHOSEN(zephyr_code_partition)),
	     "zephyr,nxp-sb-staging must not be the zephyr,code-partition");
#endif

/* The header is buffered in its own array and read back into the stream buffer,
 * both of which have to hold what the format code wants to look at.
 */
BUILD_ASSERT(NXP_SB_FMT_HDR_SIZE <= CONFIG_NXP_SB_BUF_SIZE,
	     "CONFIG_NXP_SB_BUF_SIZE must be able to hold the container header");
/* stream_flash_init() refuses a buffer that is not a whole number of write
 * blocks, and the session would then fail on its first write at run time.
 */
#define NXP_SB_FLASH_NODE DT_MTD_FROM_PARTITION(NXP_SB_NODE)
#if DT_NODE_HAS_PROP(NXP_SB_FLASH_NODE, write_block_size)
#define NXP_SB_WRITE_BLOCK DT_PROP(NXP_SB_FLASH_NODE, write_block_size)
BUILD_ASSERT((CONFIG_NXP_SB_BUF_SIZE % NXP_SB_WRITE_BLOCK) == 0,
	     "CONFIG_NXP_SB_BUF_SIZE must be a multiple of the staging flash write block size");
BUILD_ASSERT((NXP_SB_FMT_HDR_SIZE % NXP_SB_WRITE_BLOCK) == 0,
	     "the container header must be a whole number of flash write blocks");
#endif

struct nxp_sb_session {
	const struct flash_area *area;
	struct stream_flash_ctx stream;
	uint8_t buf[CONFIG_NXP_SB_BUF_SIZE];

	enum nxp_sb_state state;
	bool opened;
	bool flushed;

	uint32_t accepted;
	uint32_t expected;
	/** Bytes handed to stream_flash, i.e. actually staged in flash. */
	uint32_t staged;
	/** Leading container bytes kept in RAM until the format code accepts them. */
	uint8_t hdr[NXP_SB_FMT_HDR_SIZE];
	uint32_t hdr_len;
	bool header_ok;
	/** Absolute offset in the flash device of the first byte not yet erased. */
	size_t erased_to;
};

static struct nxp_sb_session sb;
static K_MUTEX_DEFINE(sb_lock);

static const char *const state_names[] = {"idle", "uploading", "committed", "error"};

const char *nxp_sb_state_name(enum nxp_sb_state state)
{
	if ((unsigned int)state >= ARRAY_SIZE(state_names)) {
		return "unknown";
	}

	return state_names[(unsigned int)state];
}

const char *nxp_sb_result_name(enum nxp_sb_result result)
{
	switch (result) {
	case NXP_SB_RESULT_NONE:
		return "none";
	case NXP_SB_RESULT_SUCCESS:
		return "success";
	case NXP_SB_RESULT_FAILURE:
		return "failure";
	case NXP_SB_RESULT_UNKNOWN:
		return "unknown";
	default:
		return "invalid";
	}
}

/* Flash area geometry: flash_map exposes these as struct members. */
#define NXP_SB_AREA_OFF(fa)  ((size_t)(fa)->fa_off)
#define NXP_SB_AREA_SIZE(fa) ((fa)->fa_size)

static void nxp_sb_stream_reset(struct nxp_sb_session *s)
{
	int rc = stream_flash_init(&s->stream, flash_area_get_device(s->area), s->buf,
				   sizeof(s->buf), NXP_SB_AREA_OFF(s->area),
				   NXP_SB_AREA_SIZE(s->area), NULL);

	if (rc != 0) {
		LOG_ERR("stream_flash_init failed: %d", rc);
	}
}

static int nxp_sb_area_get(struct nxp_sb_session *s)
{
	if (s->opened) {
		return 0;
	}

	int rc = flash_area_open(NXP_SB_AREA_ID, &s->area);

	if (rc != 0) {
		LOG_ERR("Cannot open staging flash area %u: %d", NXP_SB_AREA_ID, rc);
		return rc;
	}

	s->opened = true;
	s->erased_to = NXP_SB_AREA_OFF(s->area);
	nxp_sb_stream_reset(s);

	return 0;
}

/** Session bookkeeping without touching flash. */
static void nxp_sb_session_reset(struct nxp_sb_session *s)
{
	s->state = NXP_SB_STATE_IDLE;
	s->accepted = 0U;
	s->expected = 0U;
	s->staged = 0U;
	s->hdr_len = 0U;
	s->header_ok = false;
	s->flushed = false;
	nxp_sb_stream_reset(s);
}

/**
 * Erase flash erase blocks (sectors) until (at least) @p target, clamped to the
 * staging area. @p target is an absolute offset in the flash device.
 */
static int nxp_sb_erase_ahead(struct nxp_sb_session *s, size_t target)
{
	const struct device *fdev = flash_area_get_device(s->area);
	const size_t area_off = NXP_SB_AREA_OFF(s->area);
	const size_t area_end = area_off + NXP_SB_AREA_SIZE(s->area);

	if (target > area_end) {
		target = area_end;
	}

	while (s->erased_to < target) {
		struct flash_pages_info page;
		int rc = flash_get_page_info_by_offs(fdev, s->erased_to, &page);

		if (rc != 0) {
			LOG_ERR("page info failed at 0x%zx: %d", s->erased_to, rc);
			return rc;
		}

		size_t start = MAX(page.start_offset, area_off);
		size_t len = MIN(page.start_offset + page.size, area_end) - start;

		rc = flash_erase(fdev, start, len);
		if (rc != 0) {
			LOG_ERR("erase at 0x%zx len 0x%zx failed: %d", start, len, rc);
			return rc;
		}

		s->erased_to = start + len;
	}

	return 0;
}

/**
 * Append @p len bytes at the staging cursor, erasing the blocks it lands in
 * first. The cursor only moves forward, so an ECC-protected phrase is never
 * programmed twice.
 */
static int nxp_sb_stage(struct nxp_sb_session *s, const uint8_t *data, size_t len)
{
	int rc = nxp_sb_erase_ahead(s, NXP_SB_AREA_OFF(s->area) + s->staged + len);

	if (rc == 0) {
		rc = stream_flash_buffered_write(&s->stream, data, len, false);
	}

	if (rc != 0) {
		LOG_ERR("Staging write at %u failed: %d", s->staged, rc);
		s->state = NXP_SB_STATE_ERROR;
		return rc;
	}

	s->staged += (uint32_t)len;

	return 0;
}

int nxp_sb_get_status(struct nxp_sb_status *out)
{
	if (out == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&sb_lock, K_FOREVER);

	int rc = nxp_sb_area_get(&sb);

	if (rc == 0) {
		struct flash_pages_info page;
		uint32_t erase_block = 0U;

		if (flash_get_page_info_by_offs(flash_area_get_device(sb.area),
						NXP_SB_AREA_OFF(sb.area), &page) == 0) {
			erase_block = page.size;
		}

		out->capacity = NXP_SB_AREA_SIZE(sb.area);
		out->accepted = sb.accepted;
		out->expected = sb.expected;
		out->write_block = (uint16_t)flash_area_align(sb.area);
		out->erase_block = erase_block;
		out->state = sb.state;
		out->header_ok = sb.header_ok;
		out->fmt = NXP_SB_FMT_NAME;
		out->boot = nxp_sb_boot_get_name();
	}

	k_mutex_unlock(&sb_lock);

	return rc;
}

int nxp_sb_erase(size_t len)
{
	int rc;

	k_mutex_lock(&sb_lock, K_FOREVER);

	rc = nxp_sb_area_get(&sb);
	if (rc != 0) {
		goto end;
	}

	/* A pending request points at the area about to be erased: withdraw it first. */
	rc = nxp_sb_boot_cancel();
	if (rc != 0) {
		LOG_ERR("Withdrawing the update request failed: %d", rc);
		goto end;
	}

	const size_t area_off = NXP_SB_AREA_OFF(sb.area);
	const size_t capacity = NXP_SB_AREA_SIZE(sb.area);
	size_t target =
		(len == 0U) ? area_off + capacity : MIN(area_off + len, area_off + capacity);

	sb.erased_to = area_off;
	rc = nxp_sb_erase_ahead(&sb, target);
	if (rc != 0) {
		sb.state = NXP_SB_STATE_ERROR;
		goto end;
	}

	nxp_sb_session_reset(&sb);
	LOG_INF("Staging area erased (%zu bytes)", sb.erased_to - area_off);

end:
	k_mutex_unlock(&sb_lock);
	return rc;
}

int nxp_sb_write(uint32_t off, const void *data, size_t len, uint32_t expected)
{
	int rc;

	if (data == NULL || len == 0U) {
		return -EINVAL;
	}

	k_mutex_lock(&sb_lock, K_FOREVER);

	rc = nxp_sb_area_get(&sb);
	if (rc != 0) {
		goto end;
	}

	const uint32_t capacity = NXP_SB_AREA_SIZE(sb.area);

	if (off == 0U) {
		/* Start of a container: the total size must be announced up front. */
		if (expected == 0U || expected > capacity) {
			LOG_ERR("Rejected container size %u (capacity %u)", expected, capacity);
			rc = -EINVAL;
			goto end;
		}

		/* The request of a committed container points at the area that is
		 * about to be rewritten: withdraw it.
		 */
		if (sb.state == NXP_SB_STATE_COMMITTED) {
			rc = nxp_sb_boot_cancel();
			if (rc != 0) {
				LOG_ERR("Withdrawing the update request failed: %d", rc);
				goto end;
			}
		}

		/* A previous session may have programmed the area. Forget how far
		 * it was erased, so that the new session erases ahead again before
		 * it programs the same phrases a second time.
		 */
		const bool dirty = sb.staged > 0U;

		nxp_sb_session_reset(&sb);
		if (dirty) {
			sb.erased_to = NXP_SB_AREA_OFF(sb.area);
		}

		sb.expected = expected;
	} else if (sb.state != NXP_SB_STATE_UPLOADING) {
		LOG_ERR("Write at %u outside of an upload session (state %s)", off,
			nxp_sb_state_name(sb.state));
		rc = -EINVAL;
		goto end;
	} else if (expected != 0U && expected != sb.expected) {
		rc = -EINVAL;
		goto end;
	}

	if (off != sb.accepted) {
		/* Out of order; the caller resumes from the accepted count. */
		rc = -EINVAL;
		goto end;
	}

	if (off + len > capacity || (sb.expected != 0U && off + len > sb.expected)) {
		LOG_WRN("Write %u+%zu exceeds staging limits (capacity %u, expected %u)", off, len,
			capacity, sb.expected);
		rc = -EINVAL;
		goto end;
	}

	uint32_t consumed = 0U;

	if (!sb.header_ok) {
		/* Nothing is staged until the format code has accepted the header:
		 * accumulate it in RAM first, which for a partial chunk means this
		 * call only buffers and succeeds.
		 */
		size_t n = MIN((size_t)(NXP_SB_FMT_HDR_SIZE - sb.hdr_len), len);

		memcpy(&sb.hdr[sb.hdr_len], data, n);
		sb.hdr_len += (uint32_t)n;
		consumed += (uint32_t)n;

		if (sb.hdr_len < NXP_SB_FMT_HDR_SIZE) {
			sb.accepted = off + consumed;
			sb.state = NXP_SB_STATE_UPLOADING;
			rc = 0;
			goto end;
		}

		rc = nxp_sb_fmt_validate(sb.hdr, NXP_SB_FMT_HDR_SIZE, sb.expected);
		if (rc != 0) {
			LOG_ERR("Rejected container header before staging: %d", rc);
			sb.state = NXP_SB_STATE_ERROR;
			goto end;
		}

		sb.header_ok = true;

		rc = nxp_sb_stage(&sb, sb.hdr, NXP_SB_FMT_HDR_SIZE);
		if (rc != 0) {
			goto end;
		}

		/* Write the header to flash at once. It is a whole number of write
		 * phrases, so this costs one program operation, and the order of
		 * events stays visible: bytes are only ever in the staging area after
		 * the format code has accepted the header.
		 */
		rc = stream_flash_buffered_write(&sb.stream, NULL, 0U, true);
		if (rc != 0) {
			LOG_ERR("Flushing the staged header failed: %d", rc);
			sb.state = NXP_SB_STATE_ERROR;
			goto end;
		}
	}

	if (len > consumed) {
		rc = nxp_sb_stage(&sb, (const uint8_t *)data + consumed, len - consumed);
		if (rc != 0) {
			goto end;
		}

		consumed = (uint32_t)len;
	}

	sb.accepted = off + consumed;
	sb.state = NXP_SB_STATE_UPLOADING;

end:
	k_mutex_unlock(&sb_lock);
	return rc;
}

/** Conclude the upload: the whole container is in flash and its header is intact. */
static int nxp_sb_conclude(struct nxp_sb_session *s)
{
	int rc;

	if (s->expected != 0U && s->accepted != s->expected) {
		LOG_ERR("Container announced as %u bytes but only %u were staged", s->expected,
			s->accepted);
		return -EINVAL;
	}

	if (!s->header_ok) {
		LOG_ERR("Container of %u bytes never delivered the %u header bytes to validate",
			s->accepted, NXP_SB_FMT_HDR_SIZE);
		s->state = NXP_SB_STATE_ERROR;
		return -EBADMSG;
	}

	if (!s->flushed) {
		rc = stream_flash_buffered_write(&s->stream, NULL, 0U, true);
		if (rc != 0) {
			LOG_ERR("Staging flush failed: %d", rc);
			s->state = NXP_SB_STATE_ERROR;
			return rc;
		}

		s->flushed = true;
	}

	if (stream_flash_bytes_written(&s->stream) != s->accepted) {
		LOG_ERR("Staging accounting mismatch: stream %zu, accepted %u",
			stream_flash_bytes_written(&s->stream), s->accepted);
		s->state = NXP_SB_STATE_ERROR;
		return -EIO;
	}

	/* Read the staged header back: it has to be bit for bit what the format
	 * code accepted from the client before anything was written.
	 */
	rc = flash_area_read(s->area, 0, s->buf, NXP_SB_FMT_HDR_SIZE);
	if (rc != 0) {
		LOG_ERR("Reading staged header failed: %d", rc);
		s->state = NXP_SB_STATE_ERROR;
		return rc;
	}

	if (memcmp(s->buf, s->hdr, NXP_SB_FMT_HDR_SIZE) != 0) {
		LOG_ERR("Staged header does not match the header that was validated");
		s->state = NXP_SB_STATE_ERROR;
		return -EIO;
	}

	return 0;
}

int nxp_sb_commit(void)
{
	int rc;

	k_mutex_lock(&sb_lock, K_FOREVER);

	if (sb.state == NXP_SB_STATE_COMMITTED) {
		rc = -EALREADY;
		goto end;
	}

	if (sb.state != NXP_SB_STATE_UPLOADING) {
		LOG_ERR("Cannot commit container from state %s", nxp_sb_state_name(sb.state));
		rc = -EPERM;
		goto end;
	}

	rc = nxp_sb_conclude(&sb);
	if (rc != 0) {
		goto end;
	}

	const struct nxp_sb_boot_req req = {
		.addr = (uint32_t)NXP_SB_AREA_OFF(sb.area),
		.size = sb.accepted,
	};

	rc = nxp_sb_boot_commit(&req);
	if (rc != 0) {
		LOG_ERR("Asking the boot loader to run the container failed: %d", rc);
		goto end;
	}

	sb.state = NXP_SB_STATE_COMMITTED;
	LOG_INF("Container committed: %s runs it at reset (0x%08x, %u bytes)",
		nxp_sb_boot_get_name(), req.addr, req.size);

end:
	k_mutex_unlock(&sb_lock);
	return rc;
}

int nxp_sb_cancel(void)
{
	int rc;

	k_mutex_lock(&sb_lock, K_FOREVER);

	rc = nxp_sb_boot_cancel();
	if (rc == 0 && sb.state == NXP_SB_STATE_COMMITTED) {
		sb.state = NXP_SB_STATE_UPLOADING;
	}

	k_mutex_unlock(&sb_lock);

	return rc;
}

int nxp_sb_get_result(enum nxp_sb_result *result)
{
	if (result == NULL) {
		return -EINVAL;
	}

	int rc;

	k_mutex_lock(&sb_lock, K_FOREVER);

	rc = nxp_sb_boot_get_result(result);
	if (rc != 0) {
		*result = NXP_SB_RESULT_UNKNOWN;
	}

	k_mutex_unlock(&sb_lock);

	return rc;
}
