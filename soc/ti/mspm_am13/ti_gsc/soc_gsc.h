/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Texas Instruments Incorporated
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SOC_TI_MSPM_AM13_SOC_GSC_H_
#define ZEPHYR_SOC_TI_MSPM_AM13_SOC_GSC_H_

#include <zephyr/arch/cpu.h>
#include <zephyr/devicetree.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#define GSC_NODE	DT_NODELABEL(gsc)
#define GSC_BASE	DT_REG_ADDR(GSC_NODE)

#define MSPM_AM13_GSC_SPC_ATTRIBVIOLP_CONFIG		0x1004
#define MSPM_AM13_GSC_PPC_ATTRIBVIOLP_CONFIG		0x1014
#define MSPM_AM13_GSC_FPC_ATTRIBVIOLP_CONFIG		0x1024
#define MSPM_AM13_GSC_FPC_HDPPROT0_CONFIG		0x1040
#define MSPM_AM13_GSC_FPC_HDPPROT1_CONFIG		0x1044
#define MSPM_AM13_GSC_FPC_HDPPROT_CONTROL		0x104C
#define MSPM_AM13_GSC_FPC_HDPEN_CONTROL			0x1050
#define MSPM_AM13_GSC_PPC_PRIVATTRIB_ADC		0x1104
#define MSPM_AM13_GSC_PPC_PRIVATTRIB_TIMER		0x110C
#define MSPM_AM13_GSC_PPC_PRIVATTRIB_UNICOMM		0x1114
#define MSPM_AM13_GSC_PPC_PRIVATTRIB_GPIO		0x111C
#define MSPM_AM13_GSC_PPC_PRIVATTRIB_MCAN		0x1124
#define MSPM_AM13_GSC_PPC_PRIVATTRIB_CMPSS		0x1134
#define MSPM_AM13_GSC_PPC_PRIVATTRIB_WDT		0x113C
#define MSPM_AM13_GSC_PPC_PRIVATTRIB_CRC		0x114C
#define MSPM_AM13_GSC_PPC_PRIVATTRIB_AES		0x1154
#define MSPM_AM13_GSC_PPC_PRIVATTRIB_IOMUX		0x116C
#define MSPM_AM13_GSC_PPC_PRIVATTRIB_DEBUGSS		0x1184
#define MSPM_AM13_GSC_PPC_PRIVATTRIB_KEYSTORECTL	0x1194
#define MSPM_AM13_GSC_PPC_PRIVATTRIB_EAM		0x119C
#define MSPM_AM13_GSC_PPC_PRIVATTRIB_FRIREGS		0x11AC
#define MSPM_AM13_GSC_PPC_PRIVATTRIB_MEMCFG		0x11B4
#define MSPM_AM13_GSC_PPC_PRIVATTRIB_SYSCTL		0x120C
#define MSPM_AM13_GSC_PPC_PRIVATTRIB_DMA		0x1214
#define MSPM_AM13_GSC_PPC_PRIVATTRIB_GSC		0x121C
#define MSPM_AM13_GSC_PPC_PRIVATTRIB_COPROC		0x1224
#define MSPM_AM13_GSC_PPC_PRIVATTRIB_EPI		0x122C
#define MSPM_AM13_GSC_PPC_PRIVATTRIB_PGA		0x1234
#define MSPM_AM13_GSC_PPC_PRIVATTRIB_XBAR		0x123C
#define MSPM_AM13_GSC_SPC_PRIVATTRIB0			0x12C0
#define MSPM_AM13_GSC_SPC_PRIVATTRIB1			0x12C4
#define MSPM_AM13_GSC_FPC_PRIVATTRIBA0			0x1400
#define MSPM_AM13_GSC_FPC_PRIVATTRIBA1			0x1404
#define MSPM_AM13_GSC_FPC_PRIVATTRIBB0			0x1408
#define MSPM_AM13_GSC_FPC_PRIVATTRIBB1			0x140C
#define MSPM_AM13_GSC_FPC_WEPROTA0			0x1600
#define MSPM_AM13_GSC_FPC_WEPROTA1			0x1604
#define MSPM_AM13_GSC_FPC_WEPROTB0			0x1608
#define MSPM_AM13_GSC_FPC_WEPROTB1			0x160C
#define MSPM_AM13_GSC_FPC_FLSEMREQ			0x1800
#define MSPM_AM13_GSC_FPC_FLSEMCLR			0x1804
#define MSPM_AM13_GSC_FPC_FLSEMSTAT			0x1808
#define MSPM_AM13_GSC_VTOR_NS				0x1B84
#define MSPM_AM13_GSC_LOCK				0x1D80
#define MSPM_AM13_GSC_COMMIT				0x1D84
#define MSPM_AM13_GSC_REVISION				0x1FFC

#define GSC_xPC_ATTRIBVIOLP_CONFIG_PRIVVIOL		BIT(0)

#define GSC_FPC_HDPEN_CONTROL_HDPEN			BIT(0)
#define GSC_FPC_HDPPROT_CONTROL_HDPPROT0ACCDIS		BIT(0)
#define GSC_FPC_HDPPROT_CONTROL_HDPPROT1ACCDIS		BIT(1)
#define GSC_FPC_HDPPROTx_CONFIG_HDPSTART		GENMASK(23, 16)
#define GSC_FPC_HDPPROTx_CONFIG_HDPEND			GENMASK(7, 0)
#define GSC_FPC_FLSEMREQ_REQ				BIT(0)
#define GSC_FPC_FLSEMREQ_CLR				BIT(0)
#define GSC_FPC_FLSEMSTAT_MATCH				BIT(30)
#define GSC_FPC_FLSEMSTAT_ASSIGNED			BIT(31)

#if defined(CONFIG_SOC_SERIES_AM13E)
#define GSC_FLASH_MAX_SECTORS				128
#define GSC_SPC_SRAM_NUM_PAGES				8
#else
#define GSC_FLASH_MAX_SECTORS				256
#define GSC_SPC_SRAM_NUM_PAGES				16
#endif

#define GSC_FLASH_SECTOR_SIZE				2048
#define GSC_FLASH_WEPROTA_MAX_SECTORS			32
#define GSC_FLASH_WEPROTB_SECTORS_PER_BIT		8
#define GSC_FLASH_PRIVATTRIBA_MAX_SECTORS		GSC_FLASH_WEPROTA_MAX_SECTORS
#define GSC_FLASH_PRIVATTRIBB_SECTORS_PER_BIT		GSC_FLASH_WEPROTB_SECTORS_PER_BIT
#define GSC_FLASH_BANK_SIZE			(GSC_FLASH_MAX_SECTORS * GSC_FLASH_SECTOR_SIZE)

#define GSC_SPC_SRAM_PAGE_SIZE				0x4000	/* 16 KB */
#define GSC_SPC_SRAM_PAGE_PER_REG			4
#define GSC_SPC_SRAM_NUM_CHUNKS_PER_PAGE		7
/* Chunk Offsets */
#define GSC_SPC_SRAM_CHUNK0_512B			0x0
#define GSC_SPC_SRAM_CHUNK1_512B			0x200
#define GSC_SPC_SRAM_CHUNK2_1KB				0x400
#define GSC_SPC_SRAM_CHUNK3_2KB				0x800
#define GSC_SPC_SRAM_CHUNK4_4KB				0x1000
#define GSC_SPC_SRAM_CHUNK5_4KB				0x2000
#define GSC_SPC_SRAM_CHUNK6_4KB				0x3000

#define GSC_SRAM_SIZE		(GSC_SPC_SRAM_NUM_PAGES * GSC_SPC_SRAM_PAGE_SIZE)

#define GSC_LOCK_COMMIT_ATTRIBVIOL_CONFIG		BIT(0)
#define GSC_LOCK_COMMIT_PPC_AATRIB			BIT(1)
#define GSC_LOCK_COMMIT_SPC_AATRIB			BIT(2)
#define GSC_LOCK_COMMIT_FPPC_AATRIB			BIT(3)
#define GSC_LOCK_COMMIT_VTOR				BIT(5)
#define GSC_LOCK_COMMIT_KEY_MASK			GENMASK(31, 16)
#define GSC_LOCK_KEY_VALUE				0xA551
#define GSC_COMMIT_KEY_VALUE				0xA442
#define GSC_LOCK_KEY	FIELD_PREP(GSC_LOCK_COMMIT_KEY_MASK, GSC_LOCK_KEY_VALUE)
#define GSC_COMMIT_KEY	FIELD_PREP(GSC_LOCK_COMMIT_KEY_MASK, GSC_COMMIT_KEY_VALUE)
#define GSC_LOCK_COMMIT_ALL	(GSC_LOCK_COMMIT_VTOR | GSC_LOCK_COMMIT_FPPC_AATRIB |\
				 GSC_LOCK_COMMIT_SPC_AATRIB | GSC_LOCK_COMMIT_PPC_AATRIB |\
				 GSC_LOCK_COMMIT_ATTRIBVIOL_CONFIG)

#define GSC_PPC_ID(reg_off, bit)   (((reg_off) << 16) | (bit))
#define GSC_PPC_ID_OFF(id)         ((id) >> 16)
#define GSC_PPC_ID_BIT(id)         ((id) & UINT16_MAX)

/* Peripheral IDs and bit positions */
#define GSC_PPC_ADC0			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_ADC, 0)
#define GSC_PPC_ADC1			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_ADC, 1)
#define GSC_PPC_ADC2			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_ADC, 2)
#define GSC_PPC_PWM0			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_TIMER, 0)
#define GSC_PPC_PWM1			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_TIMER, 1)
#define GSC_PPC_PWM2			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_TIMER, 2)
#define GSC_PPC_PWM3			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_TIMER, 3)
#define GSC_PPC_PWM4			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_TIMER, 4)
#define GSC_PPC_ECAP0			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_TIMER, 8)
#define GSC_PPC_ECAP1			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_TIMER, 9)
#define GSC_PPC_EQEP0			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_TIMER, 16)
#define GSC_PPC_EQEP1			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_TIMER, 17)
#define GSC_PPC_EQEP2			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_TIMER, 18)
#define GSC_PPC_TIMG4_0			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_TIMER, 24)
#define GSC_PPC_TIMG12_0		GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_TIMER, 25)
#define GSC_PPC_S0U0			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_UNICOMM, 0)
#define GSC_PPC_S0U1			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_UNICOMM, 1)
#define GSC_PPC_S0U2			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_UNICOMM, 2)
#define GSC_PPC_S1U3			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_UNICOMM, 3)
#define GSC_PPC_S1U4			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_UNICOMM, 4)
#define GSC_PPC_S1U5			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_UNICOMM, 5)
#define GSC_PPC_S0_COMMON		GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_UNICOMM, 24)
#define GSC_PPC_S1_COMMON		GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_UNICOMM, 25)
#define GSC_PPC_GPIO0			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_GPIO, 0)
#define GSC_PPC_GPIO1			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_GPIO, 1)
#define GSC_PPC_GPIO2			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_GPIO, 2)
#define GSC_PPC_GPIO3			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_GPIO, 3)
#define GSC_PPC_MCAN			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_MCAN, 0)
#define GSC_PPC_CMPSS0			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_CMPSS, 0)
#define GSC_PPC_CMPSS1			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_CMPSS, 1)
#define GSC_PPC_CMPSS2			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_CMPSS, 2)
#define GSC_PPC_CMPSS3			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_CMPSS, 3)
#define GSC_PPC_WWDT			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_WDT, 0)
#define GSC_PPC_CRC			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_CRC, 0)
#define GSC_PPC_AES			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_AES, 0)
#define GSC_PPC_IOMUX			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_IOMUX, 0)
#define GSC_PPC_DEBUGSS			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_DEBUGSS, 0)
#define GSC_PPC_KEYSTORECTL		GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_KEYSTORECTL, 0)
#define GSC_PPC_EAM			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_EAM, 0)
#define GSC_PPC_FRIREGS			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_FRIREGS, 0)
#define GSC_PPC_MEMCFG			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_MEMCFG, 0)
#define GSC_PPC_SYSCTL			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_SYSCTL, 0)
#define GSC_PPC_DMA			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_DMA, 0)
#define GSC_PPC_GSC			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_GSC, 0)
#define GSC_PPC_COPROC			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_COPROC, 0)
#define GSC_PPC_EPI			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_EPI, 0)
#define GSC_PPC_PGA0			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_PGA, 0)
#define GSC_PPC_PGA1			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_PGA, 1)
#define GSC_PPC_PGA2			GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_PGA, 2)
#define GSC_PPC_ALL_XBAR_CONFIG		GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_XBAR, 0)
#define GSC_PPC_XBAR_INPUT_FLAGS	GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_XBAR, 1)
#define GSC_PPC_OUTPUT_XBAR_FLAGS	GSC_PPC_ID(MSPM_AM13_GSC_PPC_PRIVATTRIB_XBAR, 2)

enum gsc_sub_block {
	GSC_SUB_BLOCK_SPC = 0,
	GSC_SUB_BLOCK_PPC = 1,
	GSC_SUB_BLOCK_FPC = 2,
};

enum gsc_flash_region {
	GSC_MAIN_FLASH_BANK_0 = 0,
	GSC_MAIN_FLASH_BANK_1 = 1,
};

/*
 * Global Security Controller (GSC) API
 *
 * Bring-up order, because lock and commit freeze earlier settings:
 *   1. Configure: privilege attributes, flash write protect, HDP range, SRAM and PPC privilege.
 *   2. Lock the configured groups with gsc_lock_registers().
 *   3. Commit the groups with gsc_commit_registers() (permanent until BOOTRST).
 *   4. Start hide protection with gsc_flash_hide_protect_enable() when the code that must stay
 *      hidden has run.
 *
 * Writes to a locked group are ignored by the hardware, so every function that configures a
 * lockable group (ATTRIBVIOL, PPC, SPC, FPPC and VTOR) reads the lock bit first and returns
 * -EPERM when it is set. The flash write protect, hide protect and semaphore functions are not
 * covered by any lock group and are never rejected for that reason.
 *
 * Example:
 *
 *   gsc_ppc_privilege_access(GSC_PPC_AES, true);
 *   gsc_sram_privilege_access(0x4000, true);
 *   gsc_flash_write_protect(GSC_MAIN_FLASH_BANK_0, 0);
 *   gsc_lock_registers(GSC_LOCK_COMMIT_PPC_AATRIB | GSC_LOCK_COMMIT_SPC_AATRIB);
 *   gsc_commit_registers(GSC_LOCK_COMMIT_PPC_AATRIB | GSC_LOCK_COMMIT_SPC_AATRIB);
 */

/**
 * @brief Block privileged access to non-privileged memory for one sub-block.
 *
 * Sets PRIVVIOL in the ATTRIBVIOLP_CONFIG register of the SRAM (SPC), peripheral (PPC) or
 * flash (FPC) protection controller, so a privileged initiator that touches a non-privileged
 * region generates a violation.
 *
 * @param block Sub-block to configure.
 *
 * @retval 0 on success.
 * @retval -EPERM the ATTRIBVIOL group is locked.
 * @retval -EINVAL @p block is not a valid sub-block.
 */
int gsc_privilege_context_protect(enum gsc_sub_block block);

/**
 * @brief Allow privileged access to non-privileged memory for one sub-block.
 *
 * Clears PRIVVIOL, undoing gsc_privilege_context_protect().
 *
 * @param block Sub-block to configure.
 *
 * @retval 0 on success.
 * @retval -EPERM the ATTRIBVIOL group is locked.
 * @retval -EINVAL @p block is not a valid sub-block.
 */
int gsc_privilege_context_unprotect(enum gsc_sub_block block);

/**
 * @brief Configure the hide-protected (HDP) flash sector range of one bank.
 *
 * Writes the start and end sector (inclusive) and marks the range valid in
 * FPC_HDPPROT_CONTROL. The range takes effect only after gsc_flash_hide_protect_enable().
 * These registers are write-once, so a BOOTRST is needed to change them.
 *
 * @param flash_region Flash bank to configure.
 * @param start_sec First sector of the hidden range (0 to 127, 2 KB sectors).
 * @param end_sec Last sector of the hidden range (0 to 127), must be >= @p start_sec.
 *
 * @retval 0 on success.
 * @retval -EINVAL @p start_sec is greater than @p end_sec, or @p flash_region is invalid.
 */
int gsc_flash_hide_protect(enum gsc_flash_region flash_region, uint8_t start_sec,
			   uint8_t end_sec);

/**
 * @brief Enable the flash hide protection mechanism.
 *
 * Call this after the ranges are configured, once for all banks. The hide-protected code can
 * run until the CPU first branches out of the region. From then on any read or execute of the
 * region raises an NMI, until BOOTRST.
 *
 * @retval 0 always.
 */
int gsc_flash_hide_protect_enable(void);

/**
 * @brief Write-protect the flash sector that contains a sector number.
 *
 * Sectors 0 to 31 are protected one at a time. For sectors 32 to 127 one hardware bit covers
 * 8 sectors, so the whole group of 8 containing @p sector_num is protected. The bits are
 * write-1-to-set, so protection cannot be removed without a reset.
 *
 * @param flash_region Flash bank to configure.
 * @param sector_num Sector number (0 to 127, 2 KB sectors).
 *
 * @retval 0 on success.
 * @retval -EINVAL @p sector_num is out of range, or @p flash_region is invalid.
 */
int gsc_flash_write_protect(enum gsc_flash_region flash_region, uint32_t sector_num);

/**
 * @brief Set or clear the privileged-only attribute of the flash sector that contains a sector
 *        number.
 *
 * Same granularity as gsc_flash_write_protect(): single sectors for 0 to 31, groups of 8
 * above that.
 *
 * @param flash_region Flash bank to configure.
 * @param sector_num Sector number (0 to 127).
 * @param set_privilege true to make the sector privileged-only, false to allow unprivileged
 *                      access.
 *
 * @retval 0 on success.
 * @retval -EPERM the FPPC group is locked.
 * @retval -EINVAL @p sector_num is out of range, or @p flash_region is invalid.
 */
int gsc_flash_privilege_access(enum gsc_flash_region flash_region, uint32_t sector_num,
			       bool set_privilege);

/**
 * @brief Take ownership of the flash controller semaphore.
 *
 * Returns success if the caller already owns it. Otherwise it requests ownership and reads the
 * status back to confirm. Pair with gsc_flash_semaphore_clear().
 *
 * @retval 0 the caller owns the semaphore.
 * @retval -EBUSY another initiator owns it, or the request was not granted.
 */
int gsc_flash_semaphore_request(void);

/**
 * @brief Release the flash controller semaphore.
 *
 * @retval 0 on success.
 * @retval -EPERM the caller does not own the semaphore.
 */
int gsc_flash_semaphore_clear(void);

/**
 * @brief Set or clear the privileged-only attribute of an SRAM chunk.
 *
 * SRAM is split into 16 KB pages, and each page into 7 chunks (2 x 512 B, 1 KB, 2 KB,
 * 3 x 4 KB). The chunk that contains @p sram_offset is changed, so any address inside a chunk
 * affects all of it. Before changing a chunk, make sure no unprivileged initiator depends on
 * it and that its contents are zeroed.
 *
 * @param sram_offset Byte offset from the start of SRAM.
 * @param set_privilege true to make the chunk privileged-only, false to allow unprivileged access.
 *
 * @retval 0 on success.
 * @retval -EPERM the SPC group is locked.
 * @retval -EINVAL @p sram_offset is beyond the last SRAM page.
 */
int gsc_sram_privilege_access(uint32_t sram_offset, bool set_privilege);

/**
 * @brief Lock configuration groups.
 *
 * Further writes to the registers of a locked group are ignored. Groups can be unlocked again
 * with gsc_unlock_registers() until they are committed.
 *
 * @param lock_mask OR of GSC_LOCK_COMMIT_* group bits.
 *
 * @retval 0 on success.
 * @retval -EINVAL @p lock_mask has bits that are not lock groups.
 * @retval -EPERM the lock register has already been committed.
 */
int gsc_lock_registers(uint32_t lock_mask);

/**
 * @brief Unlock configuration groups that are locked but not committed.
 *
 * @param lock_mask OR of GSC_LOCK_COMMIT_* group bits.
 *
 * @retval 0 on success.
 * @retval -EINVAL @p lock_mask has bits that are not lock groups.
 * @retval -EPERM the lock register has already been committed.
 */
int gsc_unlock_registers(uint32_t lock_mask);

/**
 * @brief Get the groups that are currently locked.
 *
 * @return OR of the GSC_LOCK_COMMIT_* group bits that are locked. Test a group with, for
 *         example, `gsc_get_lock() & GSC_LOCK_COMMIT_VTOR`.
 */
uint32_t gsc_get_lock(void);

/**
 * @brief Permanently commit the lock state of configuration groups.
 *
 * A committed group can no longer be locked or unlocked until BOOTRST. Lock a group before
 * committing it, otherwise it stays unlocked for good. Do not call this during bring-up.
 *
 * @param commit_mask OR of GSC_LOCK_COMMIT_* group bits.
 *
 * @retval 0 on success.
 * @retval -EINVAL @p commit_mask has bits that are not lock groups.
 */
int gsc_commit_registers(uint32_t commit_mask);

/**
 * @brief Get the groups whose lock state has been committed.
 *
 * @return OR of the GSC_LOCK_COMMIT_* group bits that are committed.
 */
uint32_t gsc_get_commit(void);

/**
 * @brief Set the non-secure vector table address.
 *
 * @param vtor_ns_offset Address of the non-secure vector table. It must meet the Cortex-M33
 *                       vector table alignment.
 *
 * @retval 0 on success.
 * @retval -EPERM the VTOR group is locked.
 */
int gsc_set_vtor_ns(uint32_t vtor_ns_offset);

/**
 * @brief Set or clear the privileged-only attribute of a peripheral.
 *
 * @param id Peripheral ID from the GSC_PPC_* macros (for example GSC_PPC_GPIO0). The ID packs
 *           the PPC_PRIVATTRIB register offset and the bit position, and it is not range
 *           checked, so pass only GSC_PPC_* values.
 * @param set_privilege true to make the peripheral privileged-only, false to allow
 *                      unprivileged access.
 *
 * @retval 0 on success.
 * @retval -EPERM the PPC attribute group is locked.
 */
int gsc_ppc_privilege_access(uint32_t id, bool set_privilege);

/**
 * @brief Apply the protection policy described by the ti,am13-gsc devicetree node.
 *
 * Built when CONFIG_SOC_GSC_POLICY is enabled.
 *
 * @retval 0 on success.
 * @retval negative errno from the first GSC call that failed. The policy is then only partly
 *         applied.
 */
int gsc_policy_apply(void);

#endif /* ZEPHYR_SOC_TI_MSPM_AM13_SOC_GSC_H_ */
