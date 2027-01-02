/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Texas Instruments Incorporated
 * SPDX-License-Identifier: Apache-2.0
 */

#include "soc_gsc.h"

static bool gsc_group_locked(uint32_t group)
{
	return (sys_read32(GSC_BASE + MSPM_AM13_GSC_LOCK) & group) != 0;
}

int gsc_privilege_context_protect(enum gsc_sub_block block)
{
	if (gsc_group_locked(GSC_LOCK_COMMIT_ATTRIBVIOL_CONFIG)) {
		return -EPERM;
	}

	switch (block) {
	case GSC_SUB_BLOCK_SPC:
		sys_write32(GSC_xPC_ATTRIBVIOLP_CONFIG_PRIVVIOL,
			    GSC_BASE + MSPM_AM13_GSC_SPC_ATTRIBVIOLP_CONFIG);
		break;
	case GSC_SUB_BLOCK_PPC:
		sys_write32(GSC_xPC_ATTRIBVIOLP_CONFIG_PRIVVIOL,
			    GSC_BASE + MSPM_AM13_GSC_PPC_ATTRIBVIOLP_CONFIG);
		break;
	case GSC_SUB_BLOCK_FPC:
		sys_write32(GSC_xPC_ATTRIBVIOLP_CONFIG_PRIVVIOL,
			    GSC_BASE + MSPM_AM13_GSC_FPC_ATTRIBVIOLP_CONFIG);
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

int gsc_privilege_context_unprotect(enum gsc_sub_block block)
{
	if (gsc_group_locked(GSC_LOCK_COMMIT_ATTRIBVIOL_CONFIG)) {
		return -EPERM;
	}

	switch (block) {
	case GSC_SUB_BLOCK_SPC:
		sys_write32(0, GSC_BASE + MSPM_AM13_GSC_SPC_ATTRIBVIOLP_CONFIG);
		break;
	case GSC_SUB_BLOCK_PPC:
		sys_write32(0, GSC_BASE + MSPM_AM13_GSC_PPC_ATTRIBVIOLP_CONFIG);
		break;
	case GSC_SUB_BLOCK_FPC:
		sys_write32(0, GSC_BASE + MSPM_AM13_GSC_FPC_ATTRIBVIOLP_CONFIG);
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

int gsc_flash_hide_protect(enum gsc_flash_region flash_region,
			   uint8_t start_sec, uint8_t end_sec)
{
	uint32_t hdpprot_temp;

	if (start_sec > end_sec || end_sec >= GSC_FLASH_MAX_SECTORS) {
		return -EINVAL;
	}

	switch (flash_region) {
	case GSC_MAIN_FLASH_BANK_0:
		sys_write32(FIELD_PREP(GSC_FPC_HDPPROTx_CONFIG_HDPSTART, start_sec) |
			    FIELD_PREP(GSC_FPC_HDPPROTx_CONFIG_HDPEND, end_sec),
			    GSC_BASE + MSPM_AM13_GSC_FPC_HDPPROT0_CONFIG);
		hdpprot_temp = sys_read32(GSC_BASE + MSPM_AM13_GSC_FPC_HDPPROT0_CONFIG);
		if (hdpprot_temp != (FIELD_PREP(GSC_FPC_HDPPROTx_CONFIG_HDPSTART, start_sec) |
				     FIELD_PREP(GSC_FPC_HDPPROTx_CONFIG_HDPEND, end_sec))) {
			return -EPERM;
		}
		sys_set_bits(GSC_BASE + MSPM_AM13_GSC_FPC_HDPPROT_CONTROL,
			     GSC_FPC_HDPPROT_CONTROL_HDPPROT0ACCDIS);
		break;
	case GSC_MAIN_FLASH_BANK_1:
		sys_write32(FIELD_PREP(GSC_FPC_HDPPROTx_CONFIG_HDPSTART, start_sec) |
			    FIELD_PREP(GSC_FPC_HDPPROTx_CONFIG_HDPEND, end_sec),
			    GSC_BASE + MSPM_AM13_GSC_FPC_HDPPROT1_CONFIG);
		hdpprot_temp = sys_read32(GSC_BASE + MSPM_AM13_GSC_FPC_HDPPROT1_CONFIG);
		if (hdpprot_temp != (FIELD_PREP(GSC_FPC_HDPPROTx_CONFIG_HDPSTART, start_sec) |
				     FIELD_PREP(GSC_FPC_HDPPROTx_CONFIG_HDPEND, end_sec))) {
			return -EPERM;
		}
		sys_set_bits(GSC_BASE + MSPM_AM13_GSC_FPC_HDPPROT_CONTROL,
			     GSC_FPC_HDPPROT_CONTROL_HDPPROT1ACCDIS);
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

int gsc_flash_hide_protect_enable(void)
{
	sys_write32(GSC_FPC_HDPEN_CONTROL_HDPEN,
		    GSC_BASE + MSPM_AM13_GSC_FPC_HDPEN_CONTROL);
	return 0;
}

int gsc_flash_write_protect(enum gsc_flash_region flash_region,
			    uint32_t sector_num)
{
	if (sector_num >= GSC_FLASH_MAX_SECTORS) {
		return -EINVAL;
	}

	switch (flash_region) {
	case GSC_MAIN_FLASH_BANK_0:
		if (sector_num < GSC_FLASH_WEPROTA_MAX_SECTORS) {
			sys_set_bit(GSC_BASE + MSPM_AM13_GSC_FPC_WEPROTA0, sector_num);
		} else {
			sys_set_bit(GSC_BASE + MSPM_AM13_GSC_FPC_WEPROTB0,
				    sector_num / GSC_FLASH_WEPROTB_SECTORS_PER_BIT);
		}
		break;
	case GSC_MAIN_FLASH_BANK_1:
		if (sector_num < GSC_FLASH_WEPROTA_MAX_SECTORS) {
			sys_set_bit(GSC_BASE + MSPM_AM13_GSC_FPC_WEPROTA1, sector_num);
		} else {
			sys_set_bit(GSC_BASE + MSPM_AM13_GSC_FPC_WEPROTB1,
				    sector_num / GSC_FLASH_WEPROTB_SECTORS_PER_BIT);
		}
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

int gsc_flash_privilege_access(enum gsc_flash_region flash_region,
			       uint32_t sector_num, bool set_privilege)
{
	mem_addr_t reg;
	uint32_t bit;

	if (sector_num >= GSC_FLASH_MAX_SECTORS) {
		return -EINVAL;
	}

	if (gsc_group_locked(GSC_LOCK_COMMIT_FPPC_AATRIB)) {
		return -EPERM;
	}

	switch (flash_region) {
	case GSC_MAIN_FLASH_BANK_0:
		reg = GSC_BASE + ((sector_num < GSC_FLASH_PRIVATTRIBA_MAX_SECTORS) ?
				  MSPM_AM13_GSC_FPC_PRIVATTRIBA0 :
				  MSPM_AM13_GSC_FPC_PRIVATTRIBB0);
		break;
	case GSC_MAIN_FLASH_BANK_1:
		reg = GSC_BASE + ((sector_num < GSC_FLASH_PRIVATTRIBA_MAX_SECTORS) ?
				  MSPM_AM13_GSC_FPC_PRIVATTRIBA1 :
				  MSPM_AM13_GSC_FPC_PRIVATTRIBB1);
		break;
	default:
		return -EINVAL;
	}

	bit = (sector_num < GSC_FLASH_PRIVATTRIBA_MAX_SECTORS) ?
	      sector_num : sector_num / GSC_FLASH_PRIVATTRIBB_SECTORS_PER_BIT;

	if (set_privilege) {
		sys_set_bit(reg, bit);
	} else {
		sys_clear_bit(reg, bit);
	}

	return 0;
}

int gsc_flash_semaphore_request(void)
{
	uint32_t stat = sys_read32(GSC_BASE + MSPM_AM13_GSC_FPC_FLSEMSTAT);

	if (stat & GSC_FPC_FLSEMSTAT_MATCH) {
		return 0;
	}

	if (stat & GSC_FPC_FLSEMSTAT_ASSIGNED) {
		return -EBUSY;
	}

	sys_write32(GSC_FPC_FLSEMREQ_REQ, GSC_BASE + MSPM_AM13_GSC_FPC_FLSEMREQ);

	/* Check ownership again */
	stat = sys_read32(GSC_BASE + MSPM_AM13_GSC_FPC_FLSEMSTAT);

	return (stat & GSC_FPC_FLSEMSTAT_MATCH) ? 0 : -EBUSY;
}

int gsc_flash_semaphore_clear(void)
{
	uint32_t stat = sys_read32(GSC_BASE + MSPM_AM13_GSC_FPC_FLSEMSTAT);

	if (!(stat & GSC_FPC_FLSEMSTAT_MATCH)) {
		return -EPERM;
	}

	sys_write32(GSC_FPC_FLSEMREQ_CLR, GSC_BASE + MSPM_AM13_GSC_FPC_FLSEMCLR);

	return 0;
}

int gsc_sram_privilege_access(uint32_t sram_offset, bool set_privilege)
{
	uint32_t page = sram_offset / GSC_SPC_SRAM_PAGE_SIZE;
	uint32_t in_page = sram_offset % GSC_SPC_SRAM_PAGE_SIZE;
	mem_addr_t reg;
	uint32_t mask;
	uint8_t chunk = 0;

	static const uint16_t chunk_offsets[GSC_SPC_SRAM_NUM_CHUNKS_PER_PAGE] = {
		GSC_SPC_SRAM_CHUNK0_512B,
		GSC_SPC_SRAM_CHUNK1_512B,
		GSC_SPC_SRAM_CHUNK2_1KB,
		GSC_SPC_SRAM_CHUNK3_2KB,
		GSC_SPC_SRAM_CHUNK4_4KB,
		GSC_SPC_SRAM_CHUNK5_4KB,
		GSC_SPC_SRAM_CHUNK6_4KB,
	};

	if (page >= GSC_SPC_SRAM_NUM_PAGES) {
		return -EINVAL;
	}

	if (gsc_group_locked(GSC_LOCK_COMMIT_SPC_AATRIB)) {
		return -EPERM;
	}

	for (uint8_t i = 0; i < GSC_SPC_SRAM_NUM_CHUNKS_PER_PAGE; i++) {
		if (in_page >=  chunk_offsets[i]) {
			chunk = i;
		}
	}

	reg = GSC_BASE + ((page < GSC_SPC_SRAM_PAGE_PER_REG) ?
			   MSPM_AM13_GSC_SPC_PRIVATTRIB0 :
			   MSPM_AM13_GSC_SPC_PRIVATTRIB1);
	mask = BIT((page % GSC_SPC_SRAM_PAGE_PER_REG) * 8 + chunk);

	if (set_privilege) {
		sys_set_bits(reg, mask);
	} else {
		sys_clear_bits(reg, mask);
	}

	return 0;
}

static int gsc_update_lock(uint32_t mask, bool lock)
{
	uint32_t val;

	if (mask & ~GSC_LOCK_COMMIT_ALL) {
		return -EINVAL;
	}

	if (sys_read32(GSC_BASE + MSPM_AM13_GSC_COMMIT) & mask) {
		return -EPERM;
	}

	/* read-modify-write lock register */
	val = sys_read32(GSC_BASE + MSPM_AM13_GSC_LOCK) & GSC_LOCK_COMMIT_ALL;
	val = lock ? (val | mask) : (val & ~mask);
	sys_write32(GSC_LOCK_KEY | val, GSC_BASE + MSPM_AM13_GSC_LOCK);

	return 0;
}

int gsc_lock_registers(uint32_t lock_mask)
{
	return gsc_update_lock(lock_mask, true);
}

int gsc_unlock_registers(uint32_t lock_mask)
{
	return gsc_update_lock(lock_mask, false);
}

uint32_t gsc_get_lock(void)
{
	return sys_read32(GSC_BASE + MSPM_AM13_GSC_LOCK) & GSC_LOCK_COMMIT_ALL;
}

int gsc_commit_registers(uint32_t commit_mask)
{
	if (commit_mask & ~GSC_LOCK_COMMIT_ALL) {
		return -EINVAL;
	}

	/* this register is write 1 to set */
	sys_write32(GSC_COMMIT_KEY | commit_mask, GSC_BASE + MSPM_AM13_GSC_COMMIT);

	return 0;
}

uint32_t gsc_get_commit(void)
{
	return sys_read32(GSC_BASE + MSPM_AM13_GSC_COMMIT) & GSC_LOCK_COMMIT_ALL;
}

int gsc_set_vtor_ns(uint32_t vtor_ns_address)
{
	if (gsc_group_locked(GSC_LOCK_COMMIT_VTOR)) {
		return -EPERM;
	}

	sys_write32(vtor_ns_address, GSC_BASE + MSPM_AM13_GSC_VTOR_NS);

	return 0;
}

int gsc_ppc_privilege_access(uint32_t id, bool set_privilege)
{
	uint32_t offset = GSC_PPC_ID_OFF(id);
	uint32_t bit = GSC_PPC_ID_BIT(id);

	if (gsc_group_locked(GSC_LOCK_COMMIT_PPC_AATRIB)) {
		return -EPERM;
	}

	if (set_privilege) {
		sys_set_bits(GSC_BASE + offset, BIT(bit));
	} else {
		sys_clear_bits(GSC_BASE + offset, BIT(bit));
	}

	return 0;
}
