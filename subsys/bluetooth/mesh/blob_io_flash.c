/*
 * Copyright (c) 2020 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/bluetooth/mesh.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/drivers/flash.h>
#include <assert.h>
#include "blob.h"
#include "net.h"
#include "transport.h"

#define LOG_LEVEL CONFIG_BT_MESH_MODEL_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(bt_mesh_blob_io_flash);

#define FLASH_IO(_io) CONTAINER_OF(_io, struct bt_mesh_blob_io_flash, io)

static int test_flash_area(uint8_t area_id, off_t offset)
{
	const struct flash_parameters *fparam;
	const struct flash_area *area;
	const struct device *fdev;
	uint8_t align;
	int err;

	err = flash_area_open(area_id, &area);
	if (err) {
		return err;
	}

	align = flash_area_align(area);
	fdev = flash_area_get_device(area);
	fparam = flash_get_parameters(fdev);

	flash_area_close(area);

	if (!fdev) {
		return -ENODEV;
	}

	/* The per-chunk write buffer is sized by the configured maximum, so it
	 * only fits the aligned writes of a device whose write block size
	 * divides it. Devices without explicit erase read-modify-write through
	 * the same buffer, so the check applies to them too unless the block
	 * cache is used instead.
	 */
	if ((!IS_ENABLED(CONFIG_BT_MESH_BLOB_IO_FLASH_BLOCK_CACHE) ||
	     (flash_params_get_erase_cap(fparam) & FLASH_ERASE_C_EXPLICIT)) &&
	    CONFIG_BT_MESH_BLOB_IO_FLASH_WRITE_BLOCK_SIZE_MAX % align) {
		LOG_ERR("CONFIG_BT_MESH_BLOB_IO_FLASH_WRITE_BLOCK_SIZE_MAX must be set to a\n"
			"multiple of the write block size (%u) for the flash device used.", align);
		return -EINVAL;
	}

#if defined(CONFIG_BT_MESH_BLOB_IO_FLASH_BLOCK_CACHE)
	/* The block cache programs each block at flash->offset + block->offset,
	 * where block->offset is block-size aligned. An unaligned flash offset
	 * would make every write block program start unaligned (rejected by the
	 * flash driver) and cannot be re-aligned here without making adjacent
	 * blocks share a write block and get programmed twice. Reject it.
	 */
	if (offset % align) {
		LOG_ERR("offset must be a multiple of the write block size when "
			"CONFIG_BT_MESH_BLOB_IO_FLASH_BLOCK_CACHE is enabled.");
		return -EINVAL;
	}
#else
	ARG_UNUSED(offset);
#endif

	return 0;
}

static int io_open(const struct bt_mesh_blob_io *io,
		   const struct bt_mesh_blob_xfer *xfer,
		   enum bt_mesh_blob_io_mode mode)
{
	struct bt_mesh_blob_io_flash *flash = FLASH_IO(io);

	flash->mode = mode;

#if defined(CONFIG_BT_MESH_BLOB_IO_FLASH_BLOCK_CACHE)
	flash->received = 0;
	flash->block_err = false;
#endif

	return flash_area_open(flash->area_id, &flash->area);
}

static void io_close(const struct bt_mesh_blob_io *io,
		     const struct bt_mesh_blob_xfer *xfer)
{
	struct bt_mesh_blob_io_flash *flash = FLASH_IO(io);

	flash_area_close(flash->area);
}

static inline int erase_device_block(const struct flash_area *fa, off_t start, size_t size)
{
	const struct device *fdev = flash_area_get_device(fa);
	struct flash_pages_info page;
	int err;

	if (!fdev) {
		return -ENODEV;
	}

	const struct flash_parameters *fparam = flash_get_parameters(fdev);

	/* If device has no erase requirement then do nothing */
	if (!(flash_params_get_erase_cap(fparam) & FLASH_ERASE_C_EXPLICIT)) {
		return 0;
	}

	err = flash_get_page_info_by_offs(fdev, start, &page);
	if (err) {
		return err;
	}

	if (start != page.start_offset) {
		/* Only need to erase when starting the first block on the page. */
		return 0;
	}

	/* Align to page boundary. */
	size = page.size * DIV_ROUND_UP(size, page.size);

	return flash_area_erase(fa, start, size);
}

static int block_start(const struct bt_mesh_blob_io *io,
		       const struct bt_mesh_blob_xfer *xfer,
		       const struct bt_mesh_blob_block *block)
{
	struct bt_mesh_blob_io_flash *flash = FLASH_IO(io);

	if (flash->mode == BT_MESH_BLOB_READ) {
		return 0;
	}

#if defined(CONFIG_BT_MESH_BLOB_IO_FLASH_BLOCK_CACHE)
	/* Start caching a fresh block; discard anything left from a block that
	 * was aborted or suspended before it completed. Do NOT clear block_err
	 * here: block_start only erases when the block is the first on its page,
	 * so a not-erased block retried after a partial-write failure would be
	 * re-programmed. The sticky error is cleared only in io_open().
	 */
	flash->received = 0;
#endif

	return erase_device_block(flash->area, flash->offset + block->offset, block->size);
}

static int rd_chunk(const struct bt_mesh_blob_io *io,
		    const struct bt_mesh_blob_xfer *xfer,
		    const struct bt_mesh_blob_block *block,
		    const struct bt_mesh_blob_chunk *chunk)
{
	struct bt_mesh_blob_io_flash *flash = FLASH_IO(io);

	return flash_area_read(flash->area,
			       flash->offset + block->offset + chunk->offset,
			       chunk->data, chunk->size);
}

#if defined(CONFIG_BT_MESH_BLOB_IO_FLASH_BLOCK_CACHE)
static int wr_chunk(const struct bt_mesh_blob_io *io, const struct bt_mesh_blob_xfer *xfer,
		    const struct bt_mesh_blob_block *block, const struct bt_mesh_blob_chunk *chunk)
{
	struct bt_mesh_blob_io_flash *flash = FLASH_IO(io);
	size_t chunk_end = chunk->offset + chunk->size;
	const struct device *fdev;
	const struct flash_parameters *fparam;
	uint32_t write_block_size;
	size_t write_size;
	int err;

	/*
	 * A previous flush failed: fail every later chunk of this block without
	 * touching flash, so a write block that is shared by two chunks can
	 * never be programmed a second time. The error is cleared when a new
	 * block starts (block_start) or the stream reopens (io_open).
	 */
	if (flash->block_err) {
		return -EIO;
	}

	/*
	 * Accumulate the chunk into the in-RAM block buffer by its
	 * block-relative offset instead of programming flash now. The whole
	 * block is programmed write-block-aligned, each write block exactly
	 * once, by the chunk that completes the block (see below). This is
	 * required for flash whose write block is an ECC phrase that may only
	 * be programmed once per erase: it stops a chunk boundary that lands
	 * mid-write-block from re-programming the shared write block.
	 */
	if (chunk_end > block->size ||
	    (flash->offset + block->offset + (off_t)chunk_end) > (off_t)flash->area->fa_size) {
		return -EINVAL;
	}

	memcpy(&flash->block_buf[chunk->offset], chunk->data, chunk->size);
	flash->received += chunk->size;

	/* The server filters duplicate chunks, so each chunk is counted once;
	 * the block is complete only when every byte has arrived.
	 */
	if (flash->received < block->size) {
		return 0;
	}

	fdev = flash_area_get_device(flash->area);
	if (!fdev) {
		return -ENODEV;
	}

	fparam = flash_get_parameters(fdev);
	write_block_size = flash_area_align(flash->area);
	write_size = ROUND_UP(block->size, write_block_size);

	/*
	 * Pad the trailing partial write block with the erase value so the
	 * final write block is programmed once with the valid bytes plus
	 * padding. write_size never exceeds block_buf because the buffer is
	 * sized to CONFIG_BT_MESH_BLOB_BLOCK_SIZE_MAX, which is a power of two
	 * and a multiple of the write block size.
	 */
	if (write_size > block->size) {
		memset(&flash->block_buf[block->size], fparam->erase_value,
		       write_size - block->size);
	}

	/*
	 * Program the whole block once. Return any failure so the server leaves
	 * the chunk missing and the client retries, and latch a sticky error so
	 * no later chunk of this block re-programs a write block.
	 */
	err = flash_area_write(flash->area, flash->offset + block->offset, flash->block_buf,
			       write_size);
	if (err) {
		flash->block_err = true;
		LOG_ERR("BLOB block flush failed (err %d)", err);
		return err;
	}

	return 0;
}
#else  /* !CONFIG_BT_MESH_BLOB_IO_FLASH_BLOCK_CACHE */
static int wr_chunk(const struct bt_mesh_blob_io *io,
		    const struct bt_mesh_blob_xfer *xfer,
		    const struct bt_mesh_blob_block *block,
		    const struct bt_mesh_blob_chunk *chunk)
{
	struct bt_mesh_blob_io_flash *flash = FLASH_IO(io);
	const struct device *fdev = flash_area_get_device(flash->area);

	if (!fdev) {
		return -ENODEV;
	}

	const struct flash_parameters *fparam = flash_get_parameters(fdev);

	/*
	 * Allocate one additional write block for the case where a chunk will need
	 * an extra write block on both sides to fit.
	 */
	uint8_t buf[ROUND_UP(BLOB_RX_CHUNK_SIZE, CONFIG_BT_MESH_BLOB_IO_FLASH_WRITE_BLOCK_SIZE_MAX)
		    + CONFIG_BT_MESH_BLOB_IO_FLASH_WRITE_BLOCK_SIZE_MAX];
	uint32_t write_block_size = flash_area_align(flash->area);
	off_t area_offset = flash->offset + block->offset + chunk->offset;
	int start_pad = area_offset % write_block_size;
	off_t aligned_offset = ROUND_DOWN(area_offset, write_block_size);
	size_t write_size = ROUND_UP(start_pad + chunk->size, write_block_size);

	/* Guaranteed by test_flash_area() and the BLOB Server chunk size limit;
	 * checked here as well since the buffer is filled from flash below.
	 */
	if (write_size > sizeof(buf)) {
		return -EINVAL;
	}

	if (!(flash_params_get_erase_cap(fparam) & FLASH_ERASE_C_EXPLICIT)) {
		/*
		 * For devices without explicit erase (e.g. RRAM), read existing
		 * data at alignment boundaries to preserve bytes outside the
		 * chunk region, then overlay the chunk data and write back.
		 * The erase-value padding trick cannot be used here because
		 * writes are destructive regardless of the value written.
		 */
		int err;

		err = flash_area_read(flash->area, aligned_offset, buf, write_size);
		if (err) {
			return err;
		}

		memcpy(&buf[start_pad], chunk->data, chunk->size);

		return flash_area_write(flash->area, aligned_offset, buf, write_size);
	}

	/*
	 * Fill buffer with erase value, to make sure only the part of the
	 * buffer with chunk data will overwrite flash.
	 * (Because chunks can arrive in random order, this is required unless
	 *  the entire block is cached in RAM).
	 */
	memset(buf, fparam->erase_value, sizeof(buf));

	memcpy(&buf[start_pad], chunk->data, chunk->size);

	return flash_area_write(flash->area, aligned_offset, buf, write_size);
}
#endif /* CONFIG_BT_MESH_BLOB_IO_FLASH_BLOCK_CACHE */

int bt_mesh_blob_io_flash_init(struct bt_mesh_blob_io_flash *flash,
			       uint8_t area_id, off_t offset)
{
	int err;

	err = test_flash_area(area_id, offset);
	if (err) {
		return err;
	}

	flash->area_id = area_id;
	flash->offset = offset;
	flash->io.open = io_open;
	flash->io.close = io_close;
	flash->io.block_start = block_start;
	flash->io.block_end = NULL;
	flash->io.rd = rd_chunk;
	flash->io.wr = wr_chunk;

	return 0;
}
