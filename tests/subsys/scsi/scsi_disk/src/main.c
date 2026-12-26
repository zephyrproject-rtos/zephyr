/*
 * Copyright (c) 2026 Advanced Micro Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/disk/scsi_disk.h>
#include <zephyr/scsi/scsi.h>
#include <zephyr/scsi/scsi_cmd.h>
#include <zephyr/storage/disk_access.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/ztest.h>

#define SECTOR_SIZE       512U
#define DISK_SECTORS      12288U
#define DISK_NAME         "SCSI0"
#define SLICE_START       4096U
#define SLICE_SECTORS     8192U
#define MOCK_READ_LOG_MAX 4U

#define LARGE_BLOCK_SIZE          65538U
#define LARGE_BLOCK_SECTORS       128U
#define SCSI_DISK_MAX_XFER_BLOCKS 65535U

struct mock_scsi_ctx {
	uint8_t image[DISK_SECTORS * SECTOR_SIZE];
	struct scsi_device sdev;
	struct device dev;
	struct scsi_disk disk;
	bool fail_read;
	unsigned int fail_read_on_call;
	struct k_sem *chunk1_reached;
	unsigned int read_calls;
	uint32_t last_read_lba;
	uint32_t last_read_blocks;
	unsigned int read_log_count;
	uint32_t read_log_lba[MOCK_READ_LOG_MAX];
	uint32_t read_log_blocks[MOCK_READ_LOG_MAX];
};

static struct mock_scsi_ctx g_mock;
static uint8_t large_block_image[LARGE_BLOCK_SECTORS * LARGE_BLOCK_SIZE];

static void mock_set_illegal_request(struct scsi_xfer *xfer)
{
	xfer->status = SCSI_STATUS_CHECK_CONDITION;
	xfer->sense.len = 18U;
	xfer->sense.key = SCSI_SENSE_KEY_ILLEGAL_REQUEST;
	xfer->sense.asc = 0x20U;
	xfer->sense.ascq = 0U;
}

static int mock_scsi_exec(const struct device *dev, struct scsi_xfer *xfer)
{
	struct mock_scsi_ctx *ctx = CONTAINER_OF(dev, struct mock_scsi_ctx, dev);
	const uint32_t sector_size = ctx->sdev.block_size;

	switch (xfer->cdb[0]) {
	case SCSI_OPCODE_READ_10: {
		const uint32_t lba = sys_get_be32(&xfer->cdb[2]);
		const uint32_t blocks = sys_get_be16(&xfer->cdb[7]);
		uint32_t len;
		uint32_t copied;

		if (xfer->cdb_len < 10U || xfer->dir != SCSI_DATA_READ || xfer->data == NULL ||
		    sector_size == 0U || blocks == 0U) {
			mock_set_illegal_request(xfer);
			return 0;
		}

		if (blocks > UINT32_MAX / sector_size) {
			return -EINVAL;
		}

		len = blocks * sector_size;
		ctx->read_calls++;
		ctx->last_read_lba = lba;
		ctx->last_read_blocks = blocks;

		if (ctx->read_log_count < MOCK_READ_LOG_MAX) {
			const unsigned int idx = ctx->read_log_count;

			ctx->read_log_lba[idx] = lba;
			ctx->read_log_blocks[idx] = blocks;
			ctx->read_log_count++;
		}

		if (ctx->fail_read ||
		    (ctx->fail_read_on_call != 0U && ctx->read_calls == ctx->fail_read_on_call)) {
			return -EIO;
		}

		if (lba >= ctx->sdev.block_count || blocks > ctx->sdev.block_count - lba ||
		    xfer->data_len < len) {
			mock_set_illegal_request(xfer);
			return 0;
		}

		if (sector_size == SECTOR_SIZE) {
			copied = 0U;
			if (lba < DISK_SECTORS) {
				const uint32_t in_image = MIN(blocks, DISK_SECTORS - lba);

				(void)memcpy(xfer->data, &ctx->image[lba * SECTOR_SIZE],
					     in_image * SECTOR_SIZE);
				copied = in_image * SECTOR_SIZE;
			}

			if (copied < len) {
				(void)memset((uint8_t *)xfer->data + copied, 0, len - copied);
			}
		} else {
			if (lba + blocks > LARGE_BLOCK_SECTORS) {
				mock_set_illegal_request(xfer);
				return 0;
			}

			(void)memcpy(xfer->data, &large_block_image[lba * sector_size], len);
		}

		if (ctx->chunk1_reached != NULL && ctx->read_calls == 1U) {
			k_sem_give(ctx->chunk1_reached);
		}

		xfer->status = SCSI_STATUS_GOOD;
		return 0;
	}
	case SCSI_OPCODE_WRITE_10: {
		const uint32_t lba = sys_get_be32(&xfer->cdb[2]);
		const uint32_t blocks = sys_get_be16(&xfer->cdb[7]);
		uint32_t len;
		uint8_t *dst;

		if (xfer->cdb_len < 10U || xfer->dir != SCSI_DATA_WRITE || xfer->data == NULL ||
		    sector_size == 0U || blocks == 0U) {
			mock_set_illegal_request(xfer);
			return 0;
		}

		if (blocks > UINT32_MAX / sector_size) {
			return -EINVAL;
		}

		len = blocks * sector_size;

		if (lba >= ctx->sdev.block_count || blocks > ctx->sdev.block_count - lba ||
		    xfer->data_len < len) {
			mock_set_illegal_request(xfer);
			return 0;
		}

		if (sector_size == SECTOR_SIZE) {
			if (lba + blocks <= DISK_SECTORS) {
				dst = &ctx->image[lba * SECTOR_SIZE];
				(void)memcpy(dst, xfer->data, len);
			}
		} else {
			if (lba + blocks > LARGE_BLOCK_SECTORS) {
				mock_set_illegal_request(xfer);
				return 0;
			}

			dst = &large_block_image[lba * sector_size];
			(void)memcpy(dst, xfer->data, len);
		}

		xfer->status = SCSI_STATUS_GOOD;
		return 0;
	}
	default:
		mock_set_illegal_request(xfer);
		return 0;
	}
}

static const struct scsi_driver_api mock_scsi_api = {
	.exec = mock_scsi_exec,
};

static void mock_seed_disk_image(struct mock_scsi_ctx *ctx)
{
	ctx->image[0] = 0xC1U;
	ctx->image[SLICE_START * SECTOR_SIZE] = 0xA5U;
}

static void mock_setup(struct mock_scsi_ctx *ctx)
{
	memset(ctx, 0, sizeof(*ctx));
	mock_seed_disk_image(ctx);
	zassert_ok(scsi_device_init(&ctx->sdev, &ctx->dev, &mock_scsi_api, 0U));
	ctx->sdev.block_size = SECTOR_SIZE;
	ctx->sdev.block_count = DISK_SECTORS;
	ctx->sdev.state = SCSI_DEV_READY;
}

ZTEST(scsi_disk, test_whole_lun_read_write)
{
	uint8_t buf[SECTOR_SIZE];
	int ret;

	mock_setup(&g_mock);
	g_mock.disk.lba_offset = 0U;
	g_mock.disk.sector_count = 0U;

	ret = scsi_disk_register(&g_mock.disk, &g_mock.sdev, DISK_NAME);
	zassert_ok(ret);

	ret = disk_access_read(DISK_NAME, buf, 0U, 1U);
	zassert_ok(ret);

	buf[0] = 0x5AU;
	ret = disk_access_write(DISK_NAME, buf, 0U, 1U);
	zassert_ok(ret);

	memset(buf, 0, sizeof(buf));
	ret = disk_access_read(DISK_NAME, buf, 0U, 1U);
	zassert_ok(ret);
	zassert_equal(0x5AU, buf[0]);

	ret = disk_access_read(DISK_NAME, buf, DISK_SECTORS - 1U, 1U);
	zassert_ok(ret);

	scsi_disk_unregister(&g_mock.disk);
}

ZTEST(scsi_disk, test_zero_sector_read)
{
	uint8_t buf[SECTOR_SIZE];
	int ret;

	mock_setup(&g_mock);
	g_mock.disk.lba_offset = 0U;
	g_mock.disk.sector_count = 0U;

	ret = scsi_disk_register(&g_mock.disk, &g_mock.sdev, DISK_NAME);
	zassert_ok(ret);

	ret = disk_access_read(DISK_NAME, buf, 0U, 0U);
	zassert_ok(ret);

	ret = disk_access_read(DISK_NAME, buf, DISK_SECTORS, 0U);
	zassert_ok(ret);

	ret = disk_access_read(DISK_NAME, buf, DISK_SECTORS + 1U, 0U);
	zassert_equal(-EINVAL, ret);

	scsi_disk_unregister(&g_mock.disk);
}

ZTEST(scsi_disk, test_slice_whole_lun)
{
	uint32_t sector_count;
	int ret;

	mock_setup(&g_mock);
	g_mock.disk.lba_offset = 0U;
	g_mock.disk.sector_count = 0U;

	ret = scsi_disk_register(&g_mock.disk, &g_mock.sdev, DISK_NAME);
	zassert_ok(ret);

	ret = disk_access_ioctl(DISK_NAME, DISK_IOCTL_GET_SECTOR_COUNT, &sector_count);
	zassert_ok(ret);
	zassert_equal(DISK_SECTORS, sector_count);

	scsi_disk_unregister(&g_mock.disk);
}

ZTEST(scsi_disk, test_slice_remaining_lun)
{
	uint32_t sector_count;
	uint8_t buf[SECTOR_SIZE];
	int ret;

	mock_setup(&g_mock);
	g_mock.disk.lba_offset = SLICE_START;
	g_mock.disk.sector_count = 0U;

	ret = scsi_disk_register(&g_mock.disk, &g_mock.sdev, DISK_NAME);
	zassert_ok(ret);

	ret = disk_access_ioctl(DISK_NAME, DISK_IOCTL_GET_SECTOR_COUNT, &sector_count);
	zassert_ok(ret);
	zassert_equal(DISK_SECTORS - SLICE_START, sector_count);

	ret = disk_access_read(DISK_NAME, buf, sector_count - 1U, 1U);
	zassert_ok(ret);

	ret = disk_access_read(DISK_NAME, buf, sector_count, 1U);
	zassert_equal(-EINVAL, ret);

	scsi_disk_unregister(&g_mock.disk);
}

ZTEST(scsi_disk, test_slice_explicit_bounds)
{
	uint32_t sector_count;
	uint8_t buf[SECTOR_SIZE];
	int ret;

	mock_setup(&g_mock);
	g_mock.disk.lba_offset = SLICE_START;
	g_mock.disk.sector_count = SLICE_SECTORS;

	ret = scsi_disk_register(&g_mock.disk, &g_mock.sdev, DISK_NAME);
	zassert_ok(ret);

	ret = disk_access_ioctl(DISK_NAME, DISK_IOCTL_GET_SECTOR_COUNT, &sector_count);
	zassert_ok(ret);
	zassert_equal(SLICE_SECTORS, sector_count);

	ret = disk_access_read(DISK_NAME, buf, 0U, 1U);
	zassert_ok(ret);
	zassert_equal(0xA5, buf[0]);

	ret = disk_access_read(DISK_NAME, buf, SLICE_SECTORS - 1U, 1U);
	zassert_ok(ret);

	ret = disk_access_read(DISK_NAME, buf, SLICE_SECTORS, 1U);
	zassert_equal(-EINVAL, ret);

	scsi_disk_unregister(&g_mock.disk);
}

ZTEST(scsi_disk, test_register_rejects_offset_beyond_lun)
{
	mock_setup(&g_mock);
	g_mock.disk.lba_offset = DISK_SECTORS + 1U;
	g_mock.disk.sector_count = 0U;

	zassert_equal(-EINVAL, scsi_disk_register(&g_mock.disk, &g_mock.sdev, DISK_NAME));
}

ZTEST(scsi_disk, test_register_rejects_explicit_size_overflow)
{
	mock_setup(&g_mock);
	g_mock.disk.lba_offset = SLICE_START;
	g_mock.disk.sector_count = DISK_SECTORS;

	zassert_equal(-EINVAL, scsi_disk_register(&g_mock.disk, &g_mock.sdev, DISK_NAME));
}

ZTEST(scsi_disk, test_register_rejects_empty_remaining_span)
{
	mock_setup(&g_mock);
	g_mock.disk.lba_offset = DISK_SECTORS;
	g_mock.disk.sector_count = 0U;

	zassert_equal(-EINVAL, scsi_disk_register(&g_mock.disk, &g_mock.sdev, DISK_NAME));
}

ZTEST(scsi_disk, test_register_rejects_overflow_metadata)
{
	mock_setup(&g_mock);
	g_mock.disk.lba_offset = UINT64_MAX;
	g_mock.disk.sector_count = 1U;

	zassert_equal(-EINVAL, scsi_disk_register(&g_mock.disk, &g_mock.sdev, DISK_NAME));
}

ZTEST(scsi_disk, test_disk_geometry_ioctl)
{
	uint32_t sector_count;
	uint32_t sector_size;
	int ret;

	mock_setup(&g_mock);
	ret = scsi_disk_register(&g_mock.disk, &g_mock.sdev, DISK_NAME);
	zassert_ok(ret);

	ret = disk_access_ioctl(DISK_NAME, DISK_IOCTL_GET_SECTOR_COUNT, &sector_count);
	zassert_ok(ret);
	zassert_equal(DISK_SECTORS, sector_count);

	ret = disk_access_ioctl(DISK_NAME, DISK_IOCTL_GET_SECTOR_SIZE, &sector_size);
	zassert_ok(ret);
	zassert_equal(SECTOR_SIZE, sector_size);

	scsi_disk_unregister(&g_mock.disk);
}

ZTEST(scsi_disk, test_write_protected)
{
	uint8_t buf[SECTOR_SIZE] = {0x01U};
	int ret;

	mock_setup(&g_mock);
	g_mock.sdev.write_protected = true;
	ret = scsi_disk_register(&g_mock.disk, &g_mock.sdev, DISK_NAME);
	zassert_ok(ret);

	ret = disk_access_write(DISK_NAME, buf, 0U, 1U);
	zassert_equal(-EROFS, ret);

	scsi_disk_unregister(&g_mock.disk);
}

ZTEST(scsi_disk, test_read_past_capacity)
{
	uint8_t buf[SECTOR_SIZE];
	int ret;

	mock_setup(&g_mock);
	ret = scsi_disk_register(&g_mock.disk, &g_mock.sdev, DISK_NAME);
	zassert_ok(ret);

	ret = disk_access_read(DISK_NAME, buf, DISK_SECTORS, 1U);
	zassert_equal(-EINVAL, ret);

	scsi_disk_unregister(&g_mock.disk);
}

ZTEST(scsi_disk, test_transport_error)
{
	uint8_t buf[SECTOR_SIZE];
	int ret;

	mock_setup(&g_mock);
	g_mock.fail_read = true;
	ret = scsi_disk_register(&g_mock.disk, &g_mock.sdev, DISK_NAME);
	zassert_ok(ret);

	ret = disk_access_read(DISK_NAME, buf, 0U, 1U);
	zassert_equal(-EIO, ret);

	scsi_disk_unregister(&g_mock.disk);
}

ZTEST(scsi_disk, test_register_rejects_removed)
{
	mock_setup(&g_mock);
	scsi_device_mark_removed(&g_mock.sdev);
	zassert_equal(-ENODEV, scsi_disk_register(&g_mock.disk, &g_mock.sdev, DISK_NAME));
}

ZTEST(scsi_disk, test_mock_unsupported_opcode_rejected)
{
	struct scsi_xfer xfer = {0};

	mock_setup(&g_mock);
	xfer.cdb[0] = 0xFFU;
	xfer.cdb_len = 6U;
	xfer.dir = SCSI_DATA_NONE;

	zassert_ok(mock_scsi_exec(&g_mock.dev, &xfer));
	zassert_equal(SCSI_STATUS_CHECK_CONDITION, xfer.status);
	zassert_equal(SCSI_SENSE_KEY_ILLEGAL_REQUEST, xfer.sense.key);
}

ZTEST(scsi_disk, test_mock_malformed_read_rejected)
{
	struct scsi_xfer xfer = {0};
	uint8_t buf[SECTOR_SIZE];

	mock_setup(&g_mock);
	xfer.cdb[0] = SCSI_OPCODE_READ_10;
	xfer.cdb_len = 4U;
	xfer.dir = SCSI_DATA_READ;
	xfer.data = buf;
	xfer.data_len = sizeof(buf);

	zassert_ok(mock_scsi_exec(&g_mock.dev, &xfer));
	zassert_equal(SCSI_STATUS_CHECK_CONDITION, xfer.status);
}

ZTEST(scsi_disk, test_mock_malformed_write_rejected)
{
	struct scsi_xfer xfer = {0};
	uint8_t buf[SECTOR_SIZE];

	mock_setup(&g_mock);
	xfer.cdb[0] = SCSI_OPCODE_WRITE_10;
	xfer.cdb_len = 4U;
	xfer.dir = SCSI_DATA_WRITE;
	xfer.data = buf;
	xfer.data_len = sizeof(buf);

	zassert_ok(mock_scsi_exec(&g_mock.dev, &xfer));
	zassert_equal(SCSI_STATUS_CHECK_CONDITION, xfer.status);
}

#define MULTI_CHUNK_SECTORS       65536U
#define REMOVER_THREAD_STACK_SIZE 1024U
#define READER_THREAD_STACK_SIZE  8192U

struct between_chunk_sync {
	struct k_sem chunk1_reached;
	struct k_sem read_done;
	struct k_sem unregister_done;
	int read_ret;
	int unregister_ret;
};

static K_THREAD_STACK_DEFINE(remover_thread_stack, REMOVER_THREAD_STACK_SIZE);
static K_THREAD_STACK_DEFINE(reader_thread_stack, READER_THREAD_STACK_SIZE);
static struct k_thread remover_thread;
static struct k_thread reader_thread;

static uint8_t multi_chunk_buf[MULTI_CHUNK_SECTORS * SECTOR_SIZE];

static void remover_thread_fn(void *p1, void *p2, void *p3)
{
	struct between_chunk_sync *sync = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	(void)k_sem_take(&sync->chunk1_reached, K_FOREVER);
	scsi_device_mark_removed(&g_mock.sdev);
}

static void unregister_thread_fn(void *p1, void *p2, void *p3)
{
	struct between_chunk_sync *sync = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	(void)k_sem_take(&sync->chunk1_reached, K_FOREVER);
	scsi_device_mark_removed(&g_mock.sdev);
	sync->unregister_ret = scsi_disk_unregister(&g_mock.disk);
	k_sem_give(&sync->unregister_done);
}

static void reader_thread_fn(void *p1, void *p2, void *p3)
{
	struct between_chunk_sync *sync = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	sync->read_ret = disk_access_read(DISK_NAME, multi_chunk_buf, 0U, MULTI_CHUNK_SECTORS);
	k_sem_give(&sync->read_done);
}

ZTEST(scsi_disk, test_read_splits_at_max_xfer_blocks)
{
	int ret;

	mock_setup(&g_mock);
	memset(multi_chunk_buf, 0xABU, sizeof(multi_chunk_buf));
	g_mock.image[0] = 0x11U;
	g_mock.sdev.block_count = MULTI_CHUNK_SECTORS + 64U;
	g_mock.read_calls = 0U;

	ret = scsi_disk_register(&g_mock.disk, &g_mock.sdev, DISK_NAME);
	zassert_ok(ret);

	ret = disk_access_read(DISK_NAME, multi_chunk_buf, 0U, MULTI_CHUNK_SECTORS);
	zassert_ok(ret);
	zassert_equal(0x11U, multi_chunk_buf[0]);
	zassert_equal(2U, g_mock.read_calls);
	zassert_equal(2U, g_mock.read_log_count);
	zassert_equal(0U, g_mock.read_log_lba[0]);
	zassert_equal(SCSI_DISK_MAX_XFER_BLOCKS, g_mock.read_log_blocks[0]);
	zassert_equal(SCSI_DISK_MAX_XFER_BLOCKS, g_mock.read_log_lba[1]);
	zassert_equal(1U, g_mock.read_log_blocks[1]);

	scsi_disk_unregister(&g_mock.disk);
}

static uint8_t large_block_buf[LARGE_BLOCK_SECTORS * LARGE_BLOCK_SIZE];

ZTEST(scsi_disk, test_large_block_size_read)
{
	int ret;

	mock_setup(&g_mock);
	memset(large_block_image, 0xCCU, sizeof(large_block_image));
	large_block_image[0] = 0x5AU;
	g_mock.sdev.block_size = LARGE_BLOCK_SIZE;
	g_mock.sdev.block_count = LARGE_BLOCK_SECTORS;
	g_mock.read_calls = 0U;

	ret = scsi_disk_register(&g_mock.disk, &g_mock.sdev, DISK_NAME);
	zassert_ok(ret);

	ret = disk_access_read(DISK_NAME, large_block_buf, 0U, 4U);
	zassert_ok(ret);
	zassert_equal(0x5AU, large_block_buf[0]);
	zassert_equal(1U, g_mock.read_calls);

	scsi_disk_unregister(&g_mock.disk);
}

ZTEST(scsi_disk, test_read_rejects_removed_device)
{
	uint8_t buf[SECTOR_SIZE];
	int ret;

	mock_setup(&g_mock);
	ret = scsi_disk_register(&g_mock.disk, &g_mock.sdev, DISK_NAME);
	zassert_ok(ret);
	scsi_device_mark_removed(&g_mock.sdev);

	ret = disk_access_read(DISK_NAME, buf, 0U, 1U);
	zassert_equal(-ENODEV, ret);

	scsi_disk_unregister(&g_mock.disk);
}

ZTEST(scsi_disk, test_read_fails_when_removed_between_chunks)
{
	struct between_chunk_sync sync;
	int ret;

	k_sem_init(&sync.chunk1_reached, 0, 1);
	k_sem_init(&sync.read_done, 0, 1);
	sync.read_ret = 0;

	mock_setup(&g_mock);
	memset(multi_chunk_buf, 0xFFU, sizeof(multi_chunk_buf));
	g_mock.image[0] = 0x11U;
	g_mock.sdev.block_count = MULTI_CHUNK_SECTORS + 64U;
	g_mock.read_calls = 0U;
	g_mock.chunk1_reached = &sync.chunk1_reached;

	ret = scsi_disk_register(&g_mock.disk, &g_mock.sdev, DISK_NAME);
	zassert_ok(ret);

	k_thread_create(&remover_thread, remover_thread_stack,
			K_THREAD_STACK_SIZEOF(remover_thread_stack), remover_thread_fn, &sync, NULL,
			NULL, K_PRIO_PREEMPT(2), 0, K_NO_WAIT);
	k_thread_create(&reader_thread, reader_thread_stack,
			K_THREAD_STACK_SIZEOF(reader_thread_stack), reader_thread_fn, &sync, NULL,
			NULL, K_PRIO_PREEMPT(5), 0, K_NO_WAIT);

	(void)k_sem_take(&sync.read_done, K_FOREVER);
	k_thread_join(&remover_thread, K_FOREVER);
	k_thread_join(&reader_thread, K_FOREVER);

	zassert_equal(-ENODEV, sync.read_ret);
	zassert_equal(1U, g_mock.read_calls, "transport must not run a second READ");
	zassert_equal(0x11U, multi_chunk_buf[0]);

	g_mock.chunk1_reached = NULL;
	zassert_ok(scsi_disk_unregister(&g_mock.disk));
}

ZTEST(scsi_disk, test_unregister_during_active_read)
{
	struct between_chunk_sync sync;
	int ret;

	k_sem_init(&sync.chunk1_reached, 0, 1);
	k_sem_init(&sync.read_done, 0, 1);
	k_sem_init(&sync.unregister_done, 0, 1);
	sync.read_ret = -EFAULT;
	sync.unregister_ret = -EFAULT;

	mock_setup(&g_mock);
	memset(multi_chunk_buf, 0xFFU, sizeof(multi_chunk_buf));
	g_mock.image[0] = 0x22U;
	g_mock.sdev.block_count = MULTI_CHUNK_SECTORS + 64U;
	g_mock.read_calls = 0U;
	g_mock.chunk1_reached = &sync.chunk1_reached;

	ret = scsi_disk_register(&g_mock.disk, &g_mock.sdev, DISK_NAME);
	zassert_ok(ret);

	k_thread_create(&reader_thread, reader_thread_stack,
			K_THREAD_STACK_SIZEOF(reader_thread_stack), reader_thread_fn, &sync, NULL,
			NULL, K_PRIO_PREEMPT(5), 0, K_NO_WAIT);
	k_thread_create(&remover_thread, remover_thread_stack,
			K_THREAD_STACK_SIZEOF(remover_thread_stack), unregister_thread_fn, &sync,
			NULL, NULL, K_PRIO_PREEMPT(2), 0, K_NO_WAIT);

	(void)k_sem_take(&sync.unregister_done, K_FOREVER);
	(void)k_sem_take(&sync.read_done, K_FOREVER);
	k_thread_join(&reader_thread, K_FOREVER);
	k_thread_join(&remover_thread, K_FOREVER);

	zassert_ok(sync.unregister_ret);
	zassert_false(g_mock.disk.registered);
	/* In-flight read may finish the first chunk, fail mid-transfer, or
	 * complete before removal.
	 */
	zassert_true(sync.read_ret <= 0, "read must not succeed after teardown started");
	ret = disk_access_read(DISK_NAME, multi_chunk_buf, 0U, 1U);
	zassert_true(ret < 0, "disk name must not resolve after unregister");
	g_mock.chunk1_reached = NULL;
}

ZTEST(scsi_disk, test_read_stops_on_transport_error_mid_xfer)
{
	const uint32_t first_chunk = MIN(MULTI_CHUNK_SECTORS, SCSI_DISK_MAX_XFER_BLOCKS);
	const uint32_t boundary_byte = first_chunk * SECTOR_SIZE;
	int ret;

	mock_setup(&g_mock);
	memset(multi_chunk_buf, 0xFFU, sizeof(multi_chunk_buf));
	g_mock.image[0] = 0x11U;
	g_mock.sdev.block_count = MULTI_CHUNK_SECTORS + 64U;
	g_mock.fail_read_on_call = 2U;
	g_mock.read_calls = 0U;

	ret = scsi_disk_register(&g_mock.disk, &g_mock.sdev, DISK_NAME);
	zassert_ok(ret);

	ret = disk_access_read(DISK_NAME, multi_chunk_buf, 0U, MULTI_CHUNK_SECTORS);
	zassert_equal(-EIO, ret);
	zassert_equal(2U, g_mock.read_calls, "first chunk succeeds, second fails");
	zassert_equal(first_chunk, g_mock.last_read_lba, "second READ starts after first chunk");
	zassert_equal(MULTI_CHUNK_SECTORS - first_chunk, g_mock.last_read_blocks);
	zassert_equal(0x11U, multi_chunk_buf[0], "first chunk data present");
	zassert_equal(0xFFU, multi_chunk_buf[boundary_byte],
		      "failed chunk must not overwrite beyond first chunk");

	scsi_disk_unregister(&g_mock.disk);
}

ZTEST(scsi_disk, test_sector_count_exceeds_uint32)
{
	uint32_t sector_count;
	int ret;

	mock_setup(&g_mock);
	g_mock.sdev.block_count = (uint64_t)UINT32_MAX + 1U;
	ret = scsi_disk_register(&g_mock.disk, &g_mock.sdev, DISK_NAME);
	zassert_ok(ret);

	ret = disk_access_ioctl(DISK_NAME, DISK_IOCTL_GET_SECTOR_COUNT, &sector_count);
	zassert_equal(-ENOTSUP, ret);

	zassert_ok(scsi_disk_unregister(&g_mock.disk));
}

ZTEST(scsi_disk, test_unregister_idempotent)
{
	int ret;

	mock_setup(&g_mock);
	ret = scsi_disk_register(&g_mock.disk, &g_mock.sdev, DISK_NAME);
	zassert_ok(ret);

	zassert_ok(scsi_disk_unregister(&g_mock.disk));
	zassert_ok(scsi_disk_unregister(&g_mock.disk));
	zassert_false(g_mock.disk.registered);
}

ZTEST(scsi_disk, test_unregister_propagates_disk_access_error)
{
	int ret;

	mock_setup(&g_mock);
	ret = scsi_disk_register(&g_mock.disk, &g_mock.sdev, DISK_NAME);
	zassert_ok(ret);

	ret = disk_access_unregister(&g_mock.disk.info);
	zassert_ok(ret);

	ret = scsi_disk_unregister(&g_mock.disk);
	zassert_equal(-EINVAL, ret);
	zassert_true(g_mock.disk.registered, "scsi_disk stays registered on failure");

	zassert_ok(disk_access_register(&g_mock.disk.info));
	zassert_ok(scsi_disk_unregister(&g_mock.disk));
}

static void scsi_disk_after(void *fixture)
{
	ARG_UNUSED(fixture);

	g_mock.chunk1_reached = NULL;

	if (g_mock.disk.registered) {
		(void)scsi_disk_unregister(&g_mock.disk);
	}
}

ZTEST_SUITE(scsi_disk, NULL, NULL, NULL, scsi_disk_after, NULL);
