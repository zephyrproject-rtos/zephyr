/*
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Boot loader backend for MCX W71 / MCX W72: the @c OTA_CFG sector
 *        of the first IFR bank (IFR0).
 *
 * MCX W71 Reference Manual chapter 15 and MCX W72 Reference Manual chapter 15
 * ("ROM Bootloader") describe this interface:
 *
 *  - IFR0 (User IFR) is 32 KB split in four 8 KB sectors. Sector 0 (ROMCFG) is
 *    write-once and cannot be erased, sector 1 is customer space, sector 2
 *    holds the CMAC/hash table the boot ROM maintains, and sector 3 is the
 *    @c OTA_CFG sector used for an over-the-air update. Only sector 3 is ever
 *    touched here.
 *  - The application stages the SB container somewhere in flash, writes the
 *    @c OTA_CFG field block below in one phrase-aligned write, and resets the
 *    device (resetting is the application's decision, not this backend's). The
 *    boot ROM then loads the container from the given address and executes its
 *    commands. It erases the request and writes the outcome into the status
 *    word. This backend does not rely on what else the ROM leaves in the sector
 *    after a refusal: it reads the status word once during boot, keeps it in
 *    RAM for nxp_sb_boot_get_result() to report, and erases the sector. A
 *    container is offered to the boot ROM exactly once, and a rejected one
 *    needs a new upload session.
 *
 * @c OTA_CFG fields (MCX W71 RM Table 58 / MCX W72 RM Table 68):
 *
 *  0x00 update available      0x746f4278 asks the ROM to run the container
 *  0x04 reserved              left erased
 *  0x10 dump location         0x74784578 = container in external flash, any
 *                             other value (including erased) = internal flash
 *  0x14 LPSPI baud rate       only used for external flash, left erased
 *  0x18 dump address          address of the container in internal flash
 *  0x1c file bytes            container size
 *  0x20 FW update status      written by the ROM, see below
 *  0x24 reserved              left erased
 *  0x30 feature unlock key    16 byte updKey, required for the ROM update path
 *
 * The IFR banks have no flash driver of their own in the devicetree: they belong
 * to the same flash controller (FMU) as program flash, and
 * drivers/flash/soc_flash_mcux.c attaches one Zephyr flash device to that
 * controller for its whole flash address space, IFR included. This backend
 * therefore uses the ordinary flash driver API. MCX W70 and other parts use a
 * different page and/or field layout: they need their own backend file, not a
 * change here.
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree/partitions.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/init.h>
#include <zephyr/sys/byteorder.h>

#include "nxp_sb_boot.h"

#include <errno.h>
#include <stddef.h>
#include <string.h>

#define LOG_LEVEL CONFIG_NXP_SB_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(nxp_sb, LOG_LEVEL);

#if !DT_HAS_CHOSEN(zephyr_nxp_sb_staging)
#error "The MCX W71/W72 backend needs a /chosen zephyr,nxp-sb-staging node"
#endif

#if !DT_NODE_EXISTS(DT_NODELABEL(ifr0))
#error "The MCX W71/W72 backend expects an ifr0 DT node describing the first IFR bank"
#endif

/* Flash controller that owns the staging partition. On MCX W71/W72 that is the
 * FMU ("nxp,msf1"), and drivers/flash/soc_flash_mcux.c attaches the board's one
 * flash device to it. That device covers the flash module's whole address space,
 * so the IFR banks are reached through it too: the driver hands
 * "offset + program-flash block base" straight to the FMU, and the FMU numbers
 * program flash from 0 and IFR0 from 0x02000000
 * (FSL_FEATURE_FLASH_PFLASH_START_ADDRESS and FSL_FEATURE_FLASH_IFR0_START_ADDRESS
 * are 0x00000000 and 0x02000000 on MCX W71/W72). The driver makes the controller
 * call, holds its write lock across it and clears the caches afterwards, so this
 * backend does none of that itself.
 */
#define NXP_SB_OTA_FLASH DT_MTD_FROM_PARTITION(DT_CHOSEN(zephyr_nxp_sb_staging))

BUILD_ASSERT(DT_NODE_HAS_COMPAT(NXP_SB_OTA_FLASH, nxp_msf1),
	     "the staging partition must sit on the flash controller the MCUX flash driver drives");

#define IFR0_BASE        DT_REG_ADDR(DT_NODELABEL(ifr0))
#define IFR0_SIZE        DT_REG_SIZE(DT_NODELABEL(ifr0))
#define IFR0_SECTOR_SIZE DT_PROP(DT_NODELABEL(ifr0), erase_block_size)
#define IFR0_PHRASE_SIZE DT_PROP(DT_NODELABEL(ifr0), write_block_size)

/* @c OTA_CFG is the fourth sector (index 3) of IFR0 on MCX W71 and MCX W72 (RM Table 54 /
 * Table 65). Everything about the shape of IFR0 is the devicetree's business:
 * the ifr0 node gives the base, the size, the erase sector and the write phrase.
 * What the node does not say is which sector carries an update request, and that
 * is the one number this backend supplies. Sector 0 is write-once and sector 2
 * holds the ROM CMAC and hash table, so an index that walked out of IFR0 must
 * never build.
 */
#define OTACFG_SECTOR_INDEX 3
#define OTACFG_ADDR         (IFR0_BASE + (OTACFG_SECTOR_INDEX * IFR0_SECTOR_SIZE))

BUILD_ASSERT((IFR0_SIZE % IFR0_SECTOR_SIZE) == 0, "IFR0 does not divide into whole erase sectors");
BUILD_ASSERT(OTACFG_SECTOR_INDEX < (IFR0_SIZE / IFR0_SECTOR_SIZE), "IFR0 has no OTA_CFG sector");

/* Written to the "update available" field to ask the ROM to run the container. */
#define OTACFG_REQUEST_MAGIC     0x746F4278u
/* Value of the "dump location" field that selects external flash; the container
 * staged here is always in internal flash, so the field is left erased.
 */
#define OTACFG_LOCATION_EXTERNAL 0x74784578u
/* Passphrase the ROM requires for its own firmware update feature (RM: "16-byte
 * key must be programmed").
 */
#define OTACFG_UPD_KEY           "activateSecretxM"
#define OTACFG_UPD_KEY_LEN       16

/**
 * @brief The @c OTA_CFG fields, laid out at the start of the sector exactly as
 *        the boot ROM documents them (MCX W71 RM Table 58 / MCX W72 RM Table 68).
 *
 * Reserved entries are spelled out so the fields behind them keep the offsets the
 * ROM expects. Fields this backend has no value for stay at the erased 0xFF: the
 * ROM reads an erased "dump location" as "container in internal flash", and an
 * erased "update status" as no update having run. The part and its ROM are both
 * little-endian, so the image goes to flash as it sits in RAM.
 */
struct nxp_ota_config {
	uint32_t update_available; /**< 0x00: OTACFG_REQUEST_MAGIC when an update is pending */
	uint32_t reserved1;        /**< 0x04: reserved */
	uint32_t reserved2;        /**< 0x08: reserved */
	uint32_t reserved3;        /**< 0x0C: reserved */
	uint32_t dump_location;    /**< 0x10: OTACFG_LOCATION_EXTERNAL for external flash */
	uint32_t baud_rate;        /**< 0x14: LPSPI baud rate, external flash only */
	uint32_t dump_address;     /**< 0x18: address the container was staged at */
	uint32_t file_size;        /**< 0x1C: container size in bytes */
	uint32_t update_status;    /**< 0x20: written by the ROM after the update */
	uint32_t reserved4;        /**< 0x24: reserved */
	uint32_t reserved5;        /**< 0x28: reserved */
	uint32_t reserved6;        /**< 0x2C: reserved */
	uint8_t unlock_key[OTACFG_UPD_KEY_LEN]; /**< 0x30: key the ROM requires */
} __packed;

/* Update status words the ROM writes to the status field, and what the reference
 * manual says they mean.
 */
#define OTACFG_STATUS_NONE       0xFFFFFFFFu /* erased: the ROM ran no update */
#define OTACFG_STATUS_SUCCESS    0x5AC3C35Au
/* The ROM could not use the container: not an SB file, wrong version, bad
 * hash or signature, or a command it refused to run.
 */
#define OTACFG_STATUS_FAIL_SB3   0x4412D283u
/* The ROM could not erase or program the @c OTA_CFG page it updates. */
#define OTACFG_STATUS_FAIL_ERASE 0x2D61E1ACu

BUILD_ASSERT(sizeof(struct nxp_ota_config) == 64,
	     "nxp_ota_config size mismatch with the IFR0 OTA_CFG layout");
BUILD_ASSERT(offsetof(struct nxp_ota_config, dump_location) == 0x10 &&
		     offsetof(struct nxp_ota_config, dump_address) == 0x18 &&
		     offsetof(struct nxp_ota_config, update_status) == 0x20 &&
		     offsetof(struct nxp_ota_config, unlock_key) == 0x30,
	     "nxp_ota_config field offsets mismatch the IFR0 OTA_CFG layout");
BUILD_ASSERT(sizeof(OTACFG_UPD_KEY) - 1 == OTACFG_UPD_KEY_LEN, "unexpected update key length");
/* The field block goes to flash in a single write, so it has to span a whole
 * number of FMU phrases and stay inside the sector it lives in.
 */
BUILD_ASSERT(sizeof(struct nxp_ota_config) <= IFR0_SECTOR_SIZE &&
		     (sizeof(struct nxp_ota_config) % IFR0_PHRASE_SIZE) == 0,
	     "OTA_CFG fields must span whole FMU phrases inside one IFR0 sector");

const char *nxp_sb_boot_get_name(void)
{
	return "MCX W7x boot ROM";
}

/**
 * Outcome of an update the boot ROM ran before this boot.
 *
 * The status field that carries it lives in the OTA_CFG sector, which is erased
 * as soon as it has been read (see otacfg_boot_check), so the outcome cannot be
 * read from flash again. It is kept here instead and reported for this boot
 * only: an update request is good for a single attempt.
 *
 * Written once during boot, before any protocol can ask for it, and read
 * afterwards.
 */
static enum nxp_sb_result otacfg_boot_result = NXP_SB_RESULT_NONE;

/** @brief Map a status word written by the ROM onto a result. */
static enum nxp_sb_result otacfg_map_status(uint32_t word)
{
	switch (word) {
	case OTACFG_STATUS_NONE:
		return NXP_SB_RESULT_NONE;
	case OTACFG_STATUS_SUCCESS:
		return NXP_SB_RESULT_SUCCESS;
	case OTACFG_STATUS_FAIL_SB3:
	case OTACFG_STATUS_FAIL_ERASE:
		return NXP_SB_RESULT_FAILURE;
	default:
		return NXP_SB_RESULT_UNKNOWN;
	}
}

static const struct device *otacfg_flash_dev(void)
{
	const struct device *dev = DEVICE_DT_GET(NXP_SB_OTA_FLASH);

	if (!device_is_ready(dev)) {
		LOG_ERR("Flash controller owning OTA_CFG is not ready");
		return NULL;
	}

	return dev;
}

static int otacfg_read_word(uint32_t addr, uint32_t *word)
{
	const struct device *dev = otacfg_flash_dev();
	uint8_t buf[4];
	int rc;

	if (dev == NULL) {
		return -ENODEV;
	}

	/* Erased phrases come back as 0xFF rather than as an error. */
	rc = flash_read(dev, addr, buf, sizeof(buf));
	if (rc != 0) {
		LOG_ERR("Reading OTA_CFG word at 0x%08x failed: %d", addr, rc);
		return rc;
	}

	*word = sys_get_le32(buf);

	return 0;
}

static int otacfg_sector_erase(const struct device *dev)
{
	int rc = flash_erase(dev, OTACFG_ADDR, IFR0_SECTOR_SIZE);

	if (rc != 0) {
		LOG_ERR("Erasing OTA_CFG sector at 0x%08x failed: %d", OTACFG_ADDR, rc);
	}

	return rc;
}

/* Program the whole field block in one request: the address is the start of an
 * FMU sector and the length a whole number of FMU phrases, which is what the
 * flash driver's program request asks for.
 */
static int otacfg_write_config(const struct device *dev, const struct nxp_ota_config *cfg)
{
	int rc = flash_write(dev, OTACFG_ADDR, cfg, sizeof(*cfg));

	if (rc != 0) {
		LOG_ERR("Programming OTA_CFG fields at 0x%08x failed: %d", OTACFG_ADDR, rc);
	}

	return rc;
}

static bool otacfg_request_pending(void)
{
	uint32_t word;

	if (otacfg_read_word(OTACFG_ADDR + offsetof(struct nxp_ota_config, update_available),
			     &word) != 0) {
		return false;
	}

	return word == OTACFG_REQUEST_MAGIC;
}

int nxp_sb_boot_commit(const struct nxp_sb_boot_req *req)
{
	/* __packed leaves the struct with alignment 1; keep the copy word aligned,
	 * as the flash controller reads the source of a program one word at a time.
	 */
	__aligned(4) struct nxp_ota_config cfg;
	const struct device *dev;
	uint32_t previous = OTACFG_STATUS_NONE;
	int rc;

	if (req == NULL || req->size == 0U) {
		return -EINVAL;
	}

	dev = otacfg_flash_dev();
	if (dev == NULL) {
		return -ENODEV;
	}

	/* Defensive: the boot check erases the status word as the system starts,
	 * so finding one here means that check could not run. Report it before the
	 * erase discards it.
	 */
	if (otacfg_read_word(OTACFG_ADDR + offsetof(struct nxp_ota_config, update_status),
			     &previous) == 0 &&
	    previous != OTACFG_STATUS_NONE) {
		LOG_WRN("Discarding previous update status word 0x%08x", previous);
	}

	/* Erase first: the sector may hold a previous request or its result, and
	 * an ECC phrase can only be programmed once per erase.
	 */
	rc = otacfg_sector_erase(dev);
	if (rc != 0) {
		return rc;
	}

	otacfg_boot_result = NXP_SB_RESULT_NONE;

	memset(&cfg, 0xFF, sizeof(cfg));
	cfg.update_available = sys_cpu_to_le32(OTACFG_REQUEST_MAGIC);
	cfg.dump_address = sys_cpu_to_le32(req->addr);
	cfg.file_size = sys_cpu_to_le32(req->size);
	memcpy(cfg.unlock_key, OTACFG_UPD_KEY, sizeof(cfg.unlock_key));

	/* Everything else keeps the erased pattern: an empty dump location is how
	 * the ROM is told the container sits in internal flash, and an empty status
	 * field leaves room for the verdict the ROM writes back.
	 */
	return otacfg_write_config(dev, &cfg);
}

int nxp_sb_boot_get_result(enum nxp_sb_result *result)
{
	/* The status field was read, reported and erased during boot; what is
	 * left to tell is the outcome kept in RAM for this boot.
	 */
	*result = otacfg_boot_result;

	return 0;
}

int nxp_sb_boot_cancel(void)
{
	const struct device *dev = otacfg_flash_dev();
	uint32_t word;
	int rc;

	if (dev == NULL) {
		return -ENODEV;
	}

	otacfg_boot_result = NXP_SB_RESULT_NONE;

	/* With neither a request nor a ROM status word in the sector there is
	 * nothing to cancel. Skip the erase then, because every erase of the
	 * sector uses up one of its limited erase cycles and nxp_sb_erase() calls
	 * this function each time.
	 */
	rc = otacfg_read_word(OTACFG_ADDR + offsetof(struct nxp_ota_config, update_available),
			      &word);
	if (rc == 0 && word == OTACFG_STATUS_NONE) {
		rc = otacfg_read_word(OTACFG_ADDR + offsetof(struct nxp_ota_config, update_status),
				      &word);
		if (rc == 0 && word == OTACFG_STATUS_NONE) {
			return 0;
		}
	}

	return otacfg_sector_erase(dev);
}

/**
 * Report the outcome of an update the boot ROM ran, and make it a one-shot.
 *
 * The ROM leaves its verdict in the @c OTA_CFG sector, and on failure it leaves
 * the request there too, so left alone the same container is run again after
 * every reset. A container the ROM refused is not going to do any better the
 * next time round, so the verdict is read here, remembered in RAM for the
 * application to pick up through nxp_sb_boot_get_result(), and the sector is
 * erased: one attempt per container, and no reset loop.
 *
 * A request with no verdict at all is left as it is. That is the shape of a
 * commit followed by a reset or a power loss before the ROM got to it, and the
 * ROM should still be given its one chance at it.
 */
static int otacfg_boot_check(void)
{
	uint32_t status = OTACFG_STATUS_NONE;
	int rc = otacfg_read_word(OTACFG_ADDR + offsetof(struct nxp_ota_config, update_status),
				  &status);

	if (rc != 0) {
		return rc;
	}

	if (status == OTACFG_STATUS_NONE) {
		if (otacfg_request_pending()) {
			LOG_WRN("Update request stored with no result from the boot ROM; it "
				"runs the staged container on the next reset");
		}

		return 0;
	}

	otacfg_boot_result = otacfg_map_status(status);

	if (otacfg_boot_result == NXP_SB_RESULT_SUCCESS) {
		LOG_INF("Boot loader update succeeded (status word 0x%08x)", status);
	} else {
		LOG_WRN("Boot loader update %s (status word 0x%08x): request and result are "
			"erased, the container is not run again",
			nxp_sb_result_name(otacfg_boot_result), status);
	}

	const struct device *dev = otacfg_flash_dev();

	if (dev == NULL) {
		return -ENODEV;
	}

	return otacfg_sector_erase(dev);
}

/* The flash controller is a POST_KERNEL device initialized at
 * CONFIG_FLASH_INIT_PRIORITY, so 999 leaves this last in the same level: after
 * every driver, and before any thread or application code can ask for an update
 * result.
 */
SYS_INIT(otacfg_boot_check, POST_KERNEL, 999);
