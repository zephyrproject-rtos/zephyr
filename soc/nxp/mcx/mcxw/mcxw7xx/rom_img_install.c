/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief MCX W71 and MCX W72 backend of nxp_rom_img_install.h.
 *
 * The update is an SB3.1 container wrapped in an MCUboot image header marked non-bootable
 * (imgtool --non-bootable, hash TLV only). It is staged in slot 1. nxp_rom_img_install_arm()
 * writes the OTA_CFG sector of IFR0 so that the boot ROM runs the container at the next reset.
 * The ROM authenticates the container, installs it and writes its verdict in the same sector. At
 * the next boot this file reports the verdict and clears slot 1, so that each container is
 * offered to the ROM once.
 *
 * When MCUboot is the boot loader, slot 1 also receives application images. They do not carry
 * the non-bootable flag and are left to MCUboot. MCUboot does not swap an image marked
 * non-bootable, so it keeps booting slot 0 while the ROM handles the container. A container is
 * only accepted once slot 0 is confirmed, so that it never replaces the image MCUboot would
 * revert to.
 *
 * OTA_CFG layout (MCX W71 RM Table 58 / MCX W72 RM Table 68):
 *
 *  0x00 update available   0x746f4278 asks the ROM to run the container
 *  0x10 dump location      left erased: container in internal flash
 *  0x18 dump address       address of the container in internal flash
 *  0x1c file bytes         container size
 *  0x20 update status      written by the ROM
 *  0x30 feature unlock key 16 byte key required by the ROM
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/devicetree/partitions.h>
#include <zephyr/dfu/mcuboot.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/init.h>
#include <zephyr/logging/log.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/reboot.h>

#include <bootutil/bootutil_public.h>
#include <bootutil/image.h>

#include <zephyr/dfu/nxp_rom_img_install.h>

#include <errno.h>
#include <stddef.h>
#include <string.h>

LOG_MODULE_REGISTER(mcxw7x_rom_img, CONFIG_LOG_DEFAULT_LEVEL);

#define SLOT_NODE   DT_NODELABEL(slot1_partition)
#define SLOT_ID     PARTITION_ID(slot1_partition)
#define FLASH_NODE  DT_MTD_FROM_PARTITION(SLOT_NODE)
#define ERASE_SIZE  DT_PROP(DT_MEM_FROM_PARTITION(SLOT_NODE), erase_block_size)
#define IFR0_NODE   DT_NODELABEL(ifr0)
#define IFR0_SECTOR DT_PROP(IFR0_NODE, erase_block_size)
#define IFR0_PHRASE DT_PROP(IFR0_NODE, write_block_size)

BUILD_ASSERT(DT_NODE_HAS_COMPAT(FLASH_NODE, nxp_msf1),
	     "slot1 must sit on the flash controller the MCUX flash driver drives");

/* OTA_CFG is the fourth sector of IFR0. Sector 0 is write-once and sector 2 holds the ROM
 * tables, so no other index is ever used.
 */
#define OTACFG_SECTOR_INDEX 3
#define OTACFG_ADDR         (DT_REG_ADDR(IFR0_NODE) + (OTACFG_SECTOR_INDEX * IFR0_SECTOR))

#define OTACFG_REQUEST_MAGIC 0x746F4278u
#define OTACFG_UPD_KEY       "activateSecretxM"
#define OTACFG_UPD_KEY_LEN   16

#define OTACFG_STATUS_NONE       0xFFFFFFFFu
#define OTACFG_STATUS_SUCCESS    0x5AC3C35Au
#define OTACFG_STATUS_FAIL_SB3   0x4412D283u
#define OTACFG_STATUS_FAIL_ERASE 0x2D61E1ACu

struct otacfg {
	uint32_t update_available;              /* 0x00 */
	uint32_t reserved1[3];                  /* 0x04 */
	uint32_t dump_location;                 /* 0x10 */
	uint32_t baud_rate;                     /* 0x14 */
	uint32_t dump_address;                  /* 0x18 */
	uint32_t file_size;                     /* 0x1C */
	uint32_t update_status;                 /* 0x20 */
	uint32_t reserved2[3];                  /* 0x24 */
	uint8_t unlock_key[OTACFG_UPD_KEY_LEN]; /* 0x30 */
} __packed;

BUILD_ASSERT(sizeof(struct otacfg) == 64, "OTA_CFG field block size mismatch");
BUILD_ASSERT((sizeof(struct otacfg) % IFR0_PHRASE) == 0, "OTA_CFG must span whole phrases");
BUILD_ASSERT(OTACFG_SECTOR_INDEX < (DT_REG_SIZE(IFR0_NODE) / IFR0_SECTOR),
	     "IFR0 has no OTA_CFG sector");

/* SB3.1 header, see the SPSDK sb31 module. Only the unencrypted fixed part is looked at. */
#define SB31_HDR_LEN        60U
#define SB31_BLOCK_SIZE_256 292U
#define SB31_BLOCK_SIZE_384 308U
#define SB31_PEEK_LEN       64U

static const struct device *otacfg_dev(void)
{
	const struct device *dev = DEVICE_DT_GET(FLASH_NODE);

	return device_is_ready(dev) ? dev : NULL;
}

static int otacfg_read32(size_t offset, uint32_t *word)
{
	const struct device *dev = otacfg_dev();
	uint8_t buf[4];
	int rc;

	if (dev == NULL) {
		return -ENODEV;
	}

	rc = flash_read(dev, OTACFG_ADDR + offset, buf, sizeof(buf));
	if (rc == 0) {
		*word = sys_get_le32(buf);
	}

	return rc;
}

static int otacfg_erase(void)
{
	const struct device *dev = otacfg_dev();

	return (dev == NULL) ? -ENODEV : flash_erase(dev, OTACFG_ADDR, IFR0_SECTOR);
}

static bool otacfg_request_pending(void)
{
	uint32_t word;

	return otacfg_read32(offsetof(struct otacfg, update_available), &word) == 0 &&
	       word == OTACFG_REQUEST_MAGIC;
}

/* Drop a request that has not been run yet. Erasing costs one of the limited erase cycles of
 * the sector, so nothing is done when there is nothing to drop.
 */
void nxp_rom_img_install_cancel(void)
{
	if (otacfg_request_pending() && otacfg_erase() == 0) {
		LOG_INF("Dropped a pending boot ROM request");
	}
}

static int otacfg_arm(uint32_t addr, uint32_t size)
{
	__aligned(4) struct otacfg cfg;
	const struct device *dev = otacfg_dev();
	int rc;

	if (dev == NULL) {
		return -ENODEV;
	}

	rc = otacfg_erase();
	if (rc != 0) {
		return rc;
	}

	memset(&cfg, 0xFF, sizeof(cfg));
	cfg.update_available = sys_cpu_to_le32(OTACFG_REQUEST_MAGIC);
	cfg.dump_address = sys_cpu_to_le32(addr);
	cfg.file_size = sys_cpu_to_le32(size);
	memcpy(cfg.unlock_key, OTACFG_UPD_KEY, OTACFG_UPD_KEY_LEN);

	return flash_write(dev, OTACFG_ADDR, &cfg, sizeof(cfg));
}

static bool sb31_header_valid(const uint8_t *hdr, uint32_t total)
{
	const uint32_t block_count = sys_get_le32(hdr + 0x0C);
	const uint32_t block_size = sys_get_le32(hdr + 0x10);
	const uint32_t block0_len = sys_get_le32(hdr + 0x20);
	uint32_t hash_len;

	if (memcmp(hdr, "sbv3", 4) != 0 || sys_get_le16(hdr + 0x04) != 1U ||
	    sys_get_le16(hdr + 0x06) != 3U) {
		return false;
	}

	if (block_size == SB31_BLOCK_SIZE_256) {
		hash_len = 32U;
	} else if (block_size == SB31_BLOCK_SIZE_384) {
		hash_len = 48U;
	} else {
		return false;
	}

	return block_count != 0U && block0_len >= (SB31_HDR_LEN + hash_len) && block0_len <= total;
}

/* Read the MCUboot header of slot 1. In the swap using offset mode the image starts one sector
 * into the slot. Returns -EBADMSG when slot 1 holds no image and -ENOTSUP when the image is not
 * marked non-bootable, which is an application image.
 */
static int slot_header(const struct flash_area *fa, size_t *start, struct image_header *hdr)
{
	int rc;

	*start = boot_get_image_start_offset(SLOT_ID);

	rc = flash_area_read(fa, *start, hdr, sizeof(*hdr));
	if (rc != 0) {
		return rc;
	}

	if (hdr->ih_magic != IMAGE_MAGIC) {
		return -EBADMSG;
	}

	return ((hdr->ih_flags & IMAGE_F_NON_BOOTABLE) != 0U) ? 0 : -ENOTSUP;
}

/* Erase the sectors holding the MCUboot header and the trailer of slot 1, when slot 1 holds a
 * container. That removes the image from the image group and clears the test or confirm flag.
 * An application image is left to MCUboot.
 */
static void slot_clear(void)
{
	const struct flash_area *fa;
	struct image_header hdr;
	size_t start;

	if (flash_area_open(SLOT_ID, &fa) != 0) {
		return;
	}

	if (slot_header(fa, &start, &hdr) == 0 &&
	    (flash_area_flatten(fa, start, ERASE_SIZE) != 0 ||
	     flash_area_flatten(fa, fa->fa_size - ERASE_SIZE, ERASE_SIZE) != 0)) {
		LOG_ERR("Clearing slot 1 failed");
	}

	flash_area_close(fa);
}

/* Find the container in slot 1. Returns -EBADMSG or -EFBIG when slot 1 does not hold a valid
 * one and -ENOTSUP when slot 1 holds an application image.
 */
static int slot_container(uint32_t *addr, uint32_t *size)
{
	const struct flash_area *fa;
	struct image_header hdr;
	uint8_t peek[SB31_PEEK_LEN];
	size_t start;
	int rc;

	rc = flash_area_open(SLOT_ID, &fa);
	if (rc != 0) {
		return rc;
	}

	rc = slot_header(fa, &start, &hdr);
	if (rc != 0) {
		goto out;
	}

	if (hdr.ih_img_size == 0U ||
	    ((uint64_t)start + hdr.ih_hdr_size + hdr.ih_img_size) > (fa->fa_size - ERASE_SIZE)) {
		rc = -EFBIG;
		goto out;
	}

	rc = flash_area_read(fa, start + hdr.ih_hdr_size, peek, sizeof(peek));
	if (rc != 0) {
		goto out;
	}

	if (!sb31_header_valid(peek, hdr.ih_img_size)) {
		rc = -EBADMSG;
		goto out;
	}

	*addr = (uint32_t)(fa->fa_off + start + hdr.ih_hdr_size);
	*size = hdr.ih_img_size;
out:
	flash_area_close(fa);

	return rc;
}

/* Ask the ROM to run the container staged in slot 1 at the next reset. */
int nxp_rom_img_install_arm(void)
{
	uint32_t addr;
	uint32_t size;
	int rc = slot_container(&addr, &size);

	if (rc == -ENOTSUP && IS_ENABLED(CONFIG_BOOTLOADER_MCUBOOT)) {
		/* An application image, MCUboot installs it. */
		return rc;
	}

	if (rc == 0) {
		rc = otacfg_arm(addr, size);
		if (rc == 0) {
			LOG_INF("Boot ROM will install %u bytes from 0x%08x at the next reset",
				size, addr);
		} else {
			LOG_ERR("Writing OTA_CFG failed: %d", rc);
		}
	} else {
		LOG_ERR("Slot 1 does not hold an SB3.1 container: %d", rc);
		slot_clear();
	}

	return rc;
}

int nxp_rom_img_install_check(const void *chunk, size_t len, size_t total)
{
	struct image_header hdr;
	bool peekable;
	bool sb31;

	if (len < sizeof(hdr)) {
		return 0;
	}

	/* The chunk comes from a transport buffer, which may not be aligned. */
	memcpy(&hdr, chunk, sizeof(hdr));

	/* A longer MCUboot header or a short chunk postpones the container check to
	 * nxp_rom_img_install_arm().
	 */
	peekable = ((uint64_t)hdr.ih_hdr_size + SB31_PEEK_LEN) <= len;
	sb31 = peekable && total > hdr.ih_hdr_size &&
	       sb31_header_valid((const uint8_t *)chunk + hdr.ih_hdr_size, total - hdr.ih_hdr_size);

	if ((hdr.ih_flags & IMAGE_F_NON_BOOTABLE) == 0U) {
		if (IS_ENABLED(CONFIG_BOOTLOADER_MCUBOOT) && !sb31) {
			/* An application image, MCUboot installs it. */
			return -ENOTSUP;
		}

		LOG_ERR("Image is not marked non-bootable");
		return -EINVAL;
	}

	if (peekable && !sb31) {
		LOG_ERR("Image is not an SB3.1 container");
		return -EINVAL;
	}

	if (IS_ENABLED(CONFIG_BOOTLOADER_MCUBOOT) && !boot_is_img_confirmed()) {
		LOG_ERR("Slot 0 is not confirmed, slot 1 holds its revert image");
		return -EBUSY;
	}

	return 0;
}

/* Report the verdict the ROM left behind and make the update a one-shot. */
static int rom_img_install_init(void)
{
	uint32_t status;
	int swap_type;

	if (otacfg_read32(offsetof(struct otacfg, update_status), &status) != 0) {
		return 0;
	}

	if (status != OTACFG_STATUS_NONE) {
		if (status == OTACFG_STATUS_SUCCESS) {
			LOG_INF("Boot ROM update succeeded (status 0x%08x)", status);
		} else {
			LOG_WRN("Boot ROM update failed (status 0x%08x), not run again", status);
		}

		(void)otacfg_erase();
		slot_clear();

		return 0;
	}

	if (otacfg_request_pending()) {
		LOG_WRN("A boot ROM request is stored with no result, it runs at the next reset");

		return 0;
	}

	/* Without MCUboot, slot 1 was selected but the request was not written, or the device was
	 * reset before it could be. Write it now and reset so that the ROM runs it. MCUboot clears
	 * the trailer of a non-bootable slot 1 before the application runs, so this does not apply.
	 */
	if (IS_ENABLED(CONFIG_BOOTLOADER_MCUBOOT)) {
		return 0;
	}

	swap_type = mcuboot_swap_type_multi(0);
	if ((swap_type == BOOT_SWAP_TYPE_TEST || swap_type == BOOT_SWAP_TYPE_PERM) &&
	    nxp_rom_img_install_arm() == 0) {
		sys_reboot(SYS_REBOOT_WARM);
	}

	return 0;
}

SYS_INIT(rom_img_install_init, POST_KERNEL, 999);
