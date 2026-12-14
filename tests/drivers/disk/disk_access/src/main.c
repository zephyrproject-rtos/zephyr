/*
 * Copyright (c) 2021 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * WARNING: This test will overwrite data on any disk utilized. Do not run
 * this test with an disk that has useful data
 */

#include <zephyr/kernel.h>
#include <zephyr/kernel/mm.h>
#include <zephyr/ztest.h>
#include <zephyr/storage/disk_access.h>
#include <zephyr/device.h>

#ifdef CONFIG_DISK_DRIVER_LOOPBACK
#include <ff.h>
#include <zephyr/fs/fs.h>
#include <zephyr/drivers/loopback_disk.h>
#endif

#if defined(CONFIG_DISK_DRIVER_SDMMC)
#define DISK_NAME_PHYS "SD"
#elif defined(CONFIG_DISK_DRIVER_MMC)
#define DISK_NAME_PHYS "SD2"
#elif defined(CONFIG_DISK_DRIVER_FLASH) || defined(CONFIG_DISK_DRIVER_FTL)
#define DISK_NAME_PHYS "NAND"
#elif defined(CONFIG_NVME)
#define DISK_NAME_PHYS "nvme0n0"
#elif defined(CONFIG_DISK_DRIVER_VIRTIO_BLK)
#define DISK_NAME_PHYS "VIRTIOBLK0"
#elif defined(CONFIG_DISK_DRIVER_SEMIHOST)
#define DISK_NAME_PHYS "SEMIHOST"
#elif defined(CONFIG_DISK_DRIVER_MEMC_RAM)
#define DISK_NAME_PHYS "RAM"
#elif defined(CONFIG_DISK_DRIVER_RAM)
/* Since ramdisk is enabled by default on e.g. qemu boards, it needs to be checked last to not
 * override other backends.
 */
#define DISK_NAME_PHYS "RAM"
#else
#error "No disk device defined, is your board supported?"
#endif

#define RAM_SIZE (DT_CHOSEN_SRAM_SIZE / 1024)

/* QEMU can be told to advertise a larger logical block size (the
 * virtio_blk.blk4096 scenario); use it to size the scratch buffers so
 * sector_size * SECTOR_COUNT_MAX still fits in BUF_SIZE.
 */
#if defined(CONFIG_QEMU_VIRTIO_BLK_LOGICAL_BLOCK_SIZE)
#define TEST_QEMU_LOGICAL_BLOCK_SIZE CONFIG_QEMU_VIRTIO_BLK_LOGICAL_BLOCK_SIZE
#else
#define TEST_QEMU_LOGICAL_BLOCK_SIZE 0
#endif

#if RAM_SIZE >= 512
#if TEST_QEMU_LOGICAL_BLOCK_SIZE > 512
/* A larger logical block needs a proportionally larger buffer. */
#define MAX_TOTAL_BUF_SIZE 256
#else
/* Cap buffer size at 128 KiB */
#define MAX_TOTAL_BUF_SIZE 128
#endif
#elif CONFIG_SOC_POSIX
/* Posix does not define SRAM size */
#define MAX_TOTAL_BUF_SIZE 128
#else
/* Use half of all SRAM */
#define MAX_TOTAL_BUF_SIZE (RAM_SIZE / 2)
#endif

#define BUF_SIZE ((MAX_TOTAL_BUF_SIZE * 1024) / 2)

#ifdef CONFIG_DISK_DRIVER_LOOPBACK
#define DISK_NAME "loopback0"
#else
#define DISK_NAME DISK_NAME_PHYS
#endif

/* Sector counts to read */
#define SECTOR_COUNT1    8
#define SECTOR_COUNT2    1
#define SECTOR_COUNT3    29
#define SECTOR_COUNT4    31
#define SECTOR_COUNT_MAX 32

#define OVERFLOW_CANARY 0xDE

static const char *disk_pdrv = DISK_NAME;
static uint32_t disk_sector_count;
static uint32_t disk_sector_size;

/* + 4 to make sure the second buffer is dword-aligned for NVME */
static uint8_t scratch_buf[2][BUF_SIZE + 4];

#ifdef CONFIG_DISK_DRIVER_LOOPBACK
#define BACKING_PATH "/" DISK_NAME_PHYS ":"

static struct loopback_disk_access lo_access;
static FATFS fat_fs;
static struct fs_mount_t backing_mount = {
	.type = FS_FATFS,
	.mnt_point = BACKING_PATH,
	.fs_data = &fat_fs,
};
static const uint8_t zero_kb[1024] = {};
static void setup_loopback_backing(void)
{
	int rc;

	rc = fs_mkfs(FS_FATFS, (uintptr_t)&BACKING_PATH[1], NULL, 0);
	zassert_equal(rc, 0, "Failed to format backing file system");

	rc = fs_mount(&backing_mount);
	zassert_equal(rc, 0, "Failed to mount backing file system");

	struct fs_file_t f;

	fs_file_t_init(&f);
	rc = fs_open(&f, BACKING_PATH "/loopback.img", FS_O_WRITE | FS_O_CREATE);
	zassert_equal(rc, 0, "Failed to create backing file");
	for (int i = 0; i < 64; i++) {
		rc = fs_write(&f, zero_kb, sizeof(zero_kb));
		zassert_equal(rc, sizeof(zero_kb), "Failed to enlarge backing file");
	}
	rc = fs_close(&f);
	zassert_equal(rc, 0, "Failed to close backing file");

	rc = loopback_disk_access_register(&lo_access, BACKING_PATH "/loopback.img", DISK_NAME);
	zassert_equal(rc, 0, "Loopback disk access initialization failed");
}
#endif

/* Sets up test by initializing disk */
static void test_setup(void)
{
	int rc;
	uint32_t cmd_buf;

	rc = disk_access_init(disk_pdrv);
	zassert_equal(rc, 0, "Disk access initialization failed");

	rc = disk_access_status(disk_pdrv);
	zassert_equal(rc, DISK_STATUS_OK, "Disk status is not OK");

	rc = disk_access_ioctl(disk_pdrv, DISK_IOCTL_GET_SECTOR_COUNT, &cmd_buf);
	zassert_equal(rc, 0, "Disk ioctl get sector count failed");

	TC_PRINT("Disk reports %u sectors\n", cmd_buf);
	disk_sector_count = cmd_buf;

	rc = disk_access_ioctl(disk_pdrv, DISK_IOCTL_GET_SECTOR_SIZE, &cmd_buf);
	zassert_equal(rc, 0, "Disk ioctl get sector size failed");
	TC_PRINT("Disk reports sector size %u\n", cmd_buf);
	disk_sector_size = cmd_buf;

	/* We could allocate memory once we know the sector size, but instead
	 * just verify our assumed maximum size
	 */
	zassert_true(
		(disk_sector_size * SECTOR_COUNT_MAX) <= BUF_SIZE,
		"Test will fail, sector does not fit in buffer, buffer size must be increased");
}

/* Reads sectors, verifying overflow does not occur */
static int read_sector(uint8_t *buf, uint32_t start, uint32_t num_sectors)
{
	int rc;

	/* Set up overflow canary */
	buf[num_sectors * disk_sector_size] = OVERFLOW_CANARY;
	rc = disk_access_read(disk_pdrv, buf, start, num_sectors);
	/* Check canary */
	zassert_equal(buf[num_sectors * disk_sector_size], OVERFLOW_CANARY,
		      "Read overflowed requested length");
	return rc; /* Let calling function check return code */
}

/* Tests reading from a variety of sectors */
static void test_sector_read(uint8_t *buf, uint32_t num_sectors)
{
	int rc, sector;

	TC_PRINT("Testing reads of %u sectors\n", num_sectors);
	/* Read from disk sector 0*/
	rc = read_sector(buf, 0, num_sectors);
	zassert_equal(rc, 0, "Failed to read from sector zero");
	/* Read from a sector in the "middle" of the disk */
	if (disk_sector_count / 2 > num_sectors) {
		sector = disk_sector_count / 2 - num_sectors;
	} else {
		sector = 0;
	}

	rc = read_sector(buf, sector, num_sectors);
	zassert_equal(rc, 0, "Failed to read from mid disk sector");
	/* Read from the last sector */
	rc = read_sector(buf, disk_sector_count - 1, num_sectors);
	if (num_sectors == 1) {
		zassert_equal(rc, 0, "Failed to read from last sector");
	} else {
		zassert_not_equal(rc, 0, "Disk should fail to read out of sector bounds");
	}
}

/* Write sector of disk, and check the data to ensure it is valid
 * WARNING: this test is destructive- it will overwrite data on the disk!
 */
static int write_sector_checked(uint8_t *wbuf, uint8_t *rbuf, uint32_t start, uint32_t num_sectors)
{
	int rc, i;

	/* First, fill the write buffer with data */
	for (i = 0; i < num_sectors * disk_sector_size; i++) {
		wbuf[i] = (i & (~num_sectors));
	}
	/* Now write data to the sector */
	rc = disk_access_write(disk_pdrv, wbuf, start, num_sectors);
	if (rc) {
		return rc; /* Let calling function handle disk error */
	}
	/* Read back the written data into another buffer */
	memset(rbuf, 0, num_sectors * disk_sector_size);
	rc = read_sector(rbuf, start, num_sectors);
	if (rc) {
		return rc;
	}
	/* Check the read data versus the written data */
	zassert_mem_equal(wbuf, rbuf, num_sectors * disk_sector_size,
			  "Read data did not match data written to disk");
	return rc;
}

static int erase_sector_checked(uint8_t *rbuf, uint32_t start, uint32_t num_sectors)
{
	int rc, i;

	/* Erase the specified sectors */
	rc = disk_access_erase(disk_pdrv, start, num_sectors, DISK_ACCESS_ERASE_PHYSICAL);
	if (rc) {
		return rc; /* Let calling function handle disk error */
	}

	/* Read the erased sectors */
	rc = read_sector(rbuf, start, num_sectors);
	if (rc) {
		return rc;
	}

	/* All data should be equal 0x00 or 0xFF */
	for (i = 0; i < num_sectors * disk_sector_size; i++) {
		zassert_true((rbuf[i] == 0x00) || (rbuf[i] == 0xFF),
			     "Data not erased from disk sector %u", start + i);
	}
	return 0;
}

/* Tests writing to a variety of sectors
 * WARNING: this test is destructive- it will overwrite data on the disk!
 */
static void test_sector_write(uint8_t *wbuf, uint8_t *rbuf, uint32_t num_sectors)
{
	int rc, sector;

	TC_PRINT("Testing writes of %u sectors\n", num_sectors);
	/* Write to disk sector zero */
	rc = write_sector_checked(wbuf, rbuf, 0, num_sectors);
	zassert_equal(rc, 0, "Failed to write to sector zero");
	/* Write to a sector in the "middle" of the disk */
	if (disk_sector_count / 2 > num_sectors) {
		sector = disk_sector_count / 2 - num_sectors;
	} else {
		sector = 0;
	}

	rc = write_sector_checked(wbuf, rbuf, sector, num_sectors);
	zassert_equal(rc, 0, "Failed to write to mid disk sector");
	/* Write to the last sector */
	rc = write_sector_checked(wbuf, rbuf, disk_sector_count - 1, num_sectors);
	if (num_sectors == 1) {
		zassert_equal(rc, 0, "Failed to write to last sector");
	} else {
		zassert_not_equal(rc, 0, "Disk should fail to write out of sector bounds");
	}
}

/* Tests erasing a variety of sectors
 * WARNING: this test is destructive- it will overwrite data on the disk!
 */
static void test_sector_erase(uint8_t *wbuf, uint8_t *rbuf, uint32_t num_sectors)
{
	int rc, sector;

	TC_PRINT("Testing erase of %u sectors\n", num_sectors);
	/* Write and erase disk sector zero */
	rc = write_sector_checked(wbuf, rbuf, 0, num_sectors);
	zassert_equal(rc, 0, "Failed to write to sector zero");
	rc = erase_sector_checked(rbuf, 0, num_sectors);
	zassert_equal(rc, 0, "Failed to erase sector zero");

	/* Write and erase sectors in the "middle" of the disk */
	if (disk_sector_count / 2 > num_sectors) {
		sector = disk_sector_count / 2 - num_sectors;
	} else {
		sector = 0;
	}
	rc = write_sector_checked(wbuf, rbuf, sector, num_sectors);
	zassert_equal(rc, 0, "Failed to write to mid disk sector");
	rc = erase_sector_checked(rbuf, sector, num_sectors);
	zassert_equal(rc, 0, "Failed to erase mid disk sector");

	/* Write and erase the last sector */
	rc = write_sector_checked(wbuf, rbuf, disk_sector_count - num_sectors, num_sectors);
	zassert_equal(rc, 0, "Failed to write to last sector");
	rc = erase_sector_checked(rbuf, disk_sector_count - num_sectors, num_sectors);
	zassert_equal(rc, 0, "Failed to erase last sector");

	/* Try and erase past the last sector */
	rc = erase_sector_checked(rbuf, disk_sector_count - num_sectors + 1, num_sectors);
	zassert_not_equal(rc, 0, "Should fail when attempting to erase past end of disk");
	rc = erase_sector_checked(rbuf, disk_sector_count + 1, num_sectors);
	zassert_not_equal(rc, 0, "Should fail when attempting to erase past end of disk");
	rc = erase_sector_checked(rbuf, UINT32_MAX, num_sectors);
	zassert_not_equal(rc, 0, "Should fail when attempting to erase past end of disk");
}

/* Test multiple reads in series, and reading from a variety of blocks */
ZTEST(disk_driver, test_read)
{
	int rc, i;

	/* Verify all 4 read sizes work */
	test_sector_read(scratch_buf[0], SECTOR_COUNT1);
	test_sector_read(scratch_buf[0], SECTOR_COUNT2);
	test_sector_read(scratch_buf[0], SECTOR_COUNT3);
	test_sector_read(scratch_buf[0], SECTOR_COUNT4);

	/* Verify that reading from the same location returns to same data */
	memset(scratch_buf[0], 0, SECTOR_COUNT1 * disk_sector_size);
	rc = read_sector(scratch_buf[0], 0, SECTOR_COUNT1);
	zassert_equal(rc, 0, "Failed to read from disk");
	for (i = 0; i < 10; i++) {
		/* Read from sector, and compare it to the first read */
		memset(scratch_buf[1], 0xff, SECTOR_COUNT1 * disk_sector_size);
		rc = read_sector(scratch_buf[1], 0, SECTOR_COUNT1);
		zassert_equal(rc, 0, "Failed to read from disk at same sector location");
		zassert_mem_equal(scratch_buf[1], scratch_buf[0], SECTOR_COUNT1 * disk_sector_size,
				  "Multiple reads mismatch");
	}
}

/* test writing data, and then verifying it was written correctly.
 * WARNING: this test is destructive- it will overwrite data on the disk!
 */
ZTEST(disk_driver, test_write)
{
	int rc, i;

	/* Verify all 4 sector write sizes work */
	test_sector_write(scratch_buf[0], scratch_buf[1], SECTOR_COUNT1);
	test_sector_write(scratch_buf[0], scratch_buf[1], SECTOR_COUNT2);
	test_sector_write(scratch_buf[0], scratch_buf[1], SECTOR_COUNT3);
	test_sector_write(scratch_buf[0], scratch_buf[1], SECTOR_COUNT4);

	/* Verify that multiple writes to the same location work */
	for (i = 0; i < 10; i++) {
		/* Write to sector- helper function verifies written data is correct */
		rc = write_sector_checked(scratch_buf[0], scratch_buf[1], 0, SECTOR_COUNT1);
		zassert_equal(rc, 0, "Failed to write to disk at same sector location");
	}
}

ZTEST(disk_driver, test_runtime_mapped_buffer)
{
#if defined(CONFIG_MMU) && defined(CONFIG_DISK_DRIVER_VIRTIO_BLK)
	uint32_t sectors = MIN(SECTOR_COUNT_MAX, (BUF_SIZE - 1U) / disk_sector_size);
	size_t bytes = (size_t)sectors * disk_sector_size;
	size_t map_size = ROUND_UP(bytes + 1U, CONFIG_MMU_PAGE_SIZE);
	uint8_t *mapped = k_mem_map(map_size, K_MEM_PERM_RW);
	uint8_t *buf;

	zassert_not_null(mapped, "failed to map buffer");
	buf = mapped + 1U;
	zassert_ok(write_sector_checked(buf, scratch_buf[0], 0, sectors));
	memset(buf, 0, bytes);
	zassert_ok(read_sector(buf, 0, sectors));
	zassert_mem_equal(buf, scratch_buf[0], bytes, "runtime-mapped read mismatch");
	k_mem_unmap(mapped, map_size);
#else
	ztest_test_skip();
#endif
}

/* Test multiple erases in series, and erasing from a variety of blocks */
ZTEST(disk_driver, test_erase)
{
	int rc, i;

	/* Skip the test if erasing not supported by the driver */
	if (disk_access_erase(disk_pdrv, 0, 1, DISK_ACCESS_ERASE_PHYSICAL) == -EINVAL) {
		ztest_test_skip();
		return;
	}

	/* Test erasing with a bad erase type */
	rc = disk_access_erase(disk_pdrv, 0, 1, DISK_ACCESS_ERASE_PHYSICAL + 1);
	zassert_equal(-EINVAL, rc);

	/* Verify a range of erase sizes work */
	test_sector_erase(scratch_buf[0], scratch_buf[1], 8);
	test_sector_erase(scratch_buf[0], scratch_buf[1], 16);
	test_sector_erase(scratch_buf[0], scratch_buf[1], 24);
	test_sector_erase(scratch_buf[0], scratch_buf[1], 32);

	/* Verify that multiple erases to the same location work */
	for (i = 0; i < 10; i++) {
		rc = erase_sector_checked(scratch_buf[1], 0, 16);
		zassert_equal(0, rc, "Failed to erase sector zero");
	}
}

static void *disk_driver_setup(void)
{
#ifdef CONFIG_DISK_DRIVER_LOOPBACK
	setup_loopback_backing();
#endif
	test_setup();

	return NULL;
}

static void disk_driver_teardown(void *fixture)
{
#ifdef CONFIG_DISK_DRIVER_LOOPBACK
	(void)loopback_disk_access_unregister(&lo_access);
#endif
}

ZTEST_SUITE(disk_driver, NULL, disk_driver_setup, NULL, NULL, disk_driver_teardown);
