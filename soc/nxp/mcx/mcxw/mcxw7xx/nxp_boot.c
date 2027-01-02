/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief MCX W71 and MCX W72 backend of the NXP boot image manager.
 *
 * The update is an SB3.1 container. nxp_boot_soc_arm() writes the OTA_CFG sector of IFR0 so that
 * the boot ROM runs the container at the next reset. The ROM authenticates the container,
 * installs it and writes its verdict in the same sector. At the next boot
 * nxp_boot_soc_get_status() reports the verdict and erases the sector, so that each container
 * is offered to the ROM once.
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
#include <zephyr/drivers/flash.h>
#include <zephyr/logging/log.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/byteorder.h>

#include <zephyr/dfu/nxp_boot.h>

#include <errno.h>
#include <stddef.h>
#include <string.h>

LOG_MODULE_REGISTER(mcxw7x_nxp_boot, CONFIG_IMG_MANAGER_LOG_LEVEL);

#define SLOT_NODE   DT_NODELABEL(slot1_partition)
#define FLASH_NODE  DT_MTD_FROM_PARTITION(SLOT_NODE)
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

#define OTACFG_STATUS_NONE    0xFFFFFFFFu
#define OTACFG_STATUS_SUCCESS 0x5AC3C35Au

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

BUILD_ASSERT(NXP_BOOT_PEEK_MAX >= SB31_PEEK_LEN, "The image manager peeks too few bytes");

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
void nxp_boot_soc_cancel(void)
{
	if (otacfg_request_pending() && otacfg_erase() == 0) {
		LOG_INF("Dropped a pending boot ROM request");
	}
}

int nxp_boot_soc_arm(uint32_t addr, uint32_t size)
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

	rc = flash_write(dev, OTACFG_ADDR, &cfg, sizeof(cfg));
	if (rc == 0) {
		LOG_INF("Boot ROM will install %u bytes from 0x%08x at the next reset", size, addr);
	}

	return rc;
}

int nxp_boot_soc_check_container(const void *data, size_t len, size_t size)
{
	const uint8_t *hdr = data;
	uint32_t block_count;
	uint32_t block_size;
	uint32_t block0_len;
	uint32_t hash_len;

	if (len < SB31_PEEK_LEN) {
		return -EAGAIN;
	}

	block_count = sys_get_le32(hdr + 0x0C);
	block_size = sys_get_le32(hdr + 0x10);
	block0_len = sys_get_le32(hdr + 0x20);

	if (memcmp(hdr, "sbv3", 4) != 0 || sys_get_le16(hdr + 0x04) != 1U ||
	    sys_get_le16(hdr + 0x06) != 3U) {
		return -EINVAL;
	}

	if (block_size == SB31_BLOCK_SIZE_256) {
		hash_len = 32U;
	} else if (block_size == SB31_BLOCK_SIZE_384) {
		hash_len = 48U;
	} else {
		return -EINVAL;
	}

	if (block_count == 0U || block0_len < (SB31_HDR_LEN + hash_len) || block0_len > size) {
		return -EINVAL;
	}

	return 0;
}

/* Report the verdict the ROM left behind and make the update a one-shot. */
enum nxp_boot_soc_status nxp_boot_soc_get_status(void)
{
	uint32_t status;

	if (otacfg_read32(offsetof(struct otacfg, update_status), &status) != 0) {
		return NXP_BOOT_SOC_IDLE;
	}

	if (status != OTACFG_STATUS_NONE) {
		if (status == OTACFG_STATUS_SUCCESS) {
			LOG_INF("Boot ROM update succeeded (status 0x%08x)", status);
		} else {
			LOG_WRN("Boot ROM update failed (status 0x%08x), not run again", status);
		}

		(void)otacfg_erase();

		return NXP_BOOT_SOC_DONE;
	}

	if (otacfg_request_pending()) {
		LOG_WRN("A boot ROM request is stored with no result, it runs at the next reset");

		return NXP_BOOT_SOC_PENDING;
	}

	return NXP_BOOT_SOC_IDLE;
}
