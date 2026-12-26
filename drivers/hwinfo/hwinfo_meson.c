/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT amlogic_meson_gxbb_sm

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/arch/arm64/arm-smccc.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/init.h>
#include <zephyr/kernel/mm.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

#define MESON_SM_OUTPUT_ADDRESS 0x82000021UL
#define MESON_SM_READ_CHIP_ID   0x82000044UL
#define MESON_SM_ID_VERSION_1   1U
#define MESON_SM_ID_VERSION_2   2U
#define MESON_SM_SERIAL_SIZE    12U
#define MESON_SM_VERSION_SIZE   4U
#define MESON_SM_CPU_ID_SIZE    4U
#define MESON_SM_RECORD_V1      (MESON_SM_VERSION_SIZE + MESON_SM_SERIAL_SIZE)
#define MESON_SM_RECORD_V2      (MESON_SM_RECORD_V1 + MESON_SM_CPU_ID_SIZE)
#define MESON_SM_BUFFER_SIZE    4096U

#define MESON_SM_REGION      DT_INST_PHANDLE(0, memory_region)
#define MESON_SM_REGION_BASE ((uintptr_t)DT_REG_ADDR(MESON_SM_REGION))
#define MESON_SM_REGION_SIZE ((size_t)DT_REG_SIZE(MESON_SM_REGION))
#define MESON_RAM_BASE       ((uintptr_t)DT_REG_ADDR(DT_CHOSEN(zephyr_sram)))
#define MESON_RAM_SIZE       ((size_t)DT_REG_SIZE(DT_CHOSEN(zephyr_sram)))

BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) == 1,
	     "Exactly one Meson secure monitor must be enabled");
BUILD_ASSERT(DT_NUM_REGS(MESON_SM_REGION) == 1 && (DT_NODE_HAS_PROP(MESON_SM_REGION, no_map) != 0),
	     "Secure monitor requires a single no-map reserved memory region");
BUILD_ASSERT(MESON_SM_REGION_SIZE >= MESON_SM_BUFFER_SIZE, "Secure monitor region is too small");
BUILD_ASSERT(MESON_SM_REGION_SIZE <= UINTPTR_MAX - MESON_SM_REGION_BASE,
	     "Secure monitor region overflows the physical address range");
BUILD_ASSERT((MESON_SM_REGION_BASE % (uintptr_t)CONFIG_MMU_PAGE_SIZE) == 0U &&
		     (MESON_SM_REGION_SIZE % (size_t)CONFIG_MMU_PAGE_SIZE) == 0U,
	     "Secure monitor region must be MMU page aligned");
BUILD_ASSERT(MESON_RAM_SIZE <= UINTPTR_MAX - MESON_RAM_BASE,
	     "Zephyr RAM range overflows the physical address range");
BUILD_ASSERT(MESON_SM_REGION_BASE + MESON_SM_REGION_SIZE <= MESON_RAM_BASE ||
		     MESON_RAM_BASE + MESON_RAM_SIZE <= MESON_SM_REGION_BASE,
	     "Secure monitor region overlaps Zephyr RAM");

static uint8_t meson_serial[MESON_SM_SERIAL_SIZE];
static int meson_serial_status = -EAGAIN;

static int meson_serial_decode(const uint8_t *record, size_t length)
{
	uint32_t version = sys_get_le32(record);
	bool nonzero = false;
	bool programmed = false;

	if (version == MESON_SM_ID_VERSION_1) {
		memcpy(meson_serial, &record[MESON_SM_VERSION_SIZE], sizeof(meson_serial));
	} else if (version == MESON_SM_ID_VERSION_2) {
		if (length < MESON_SM_RECORD_V2) {
			return -EIO;
		}

		/* Version 2 encodes the serial in little-endian order after the CPU ID. */
		sys_memcpy_swap(meson_serial, &record[MESON_SM_VERSION_SIZE + MESON_SM_CPU_ID_SIZE],
				sizeof(meson_serial));
	} else {
		return -ENOTSUP;
	}

	for (size_t i = 0U; i < sizeof(meson_serial); i++) {
		nonzero = nonzero || (meson_serial[i] != 0U);
		programmed = programmed || (meson_serial[i] != UINT8_MAX);
	}

	return nonzero && programmed ? 0 : -ENODATA;
}

static int meson_sm_output_address(uintptr_t *phys)
{
	struct arm_smccc_res res;

	arm_smccc_smc(MESON_SM_OUTPUT_ADDRESS, 0UL, 0UL, 0UL, 0UL, 0UL, 0UL, 0UL, &res);
	*phys = (uintptr_t)(uint32_t)res.a0;

	if (*phys == (uintptr_t)UINT32_MAX) {
		return -ENOSYS;
	}
	if ((*phys == 0U) || ((*phys % MESON_SM_BUFFER_SIZE) != 0U) ||
	    (*phys < MESON_SM_REGION_BASE) ||
	    ((*phys - MESON_SM_REGION_BASE) > (MESON_SM_REGION_SIZE - MESON_SM_BUFFER_SIZE))) {
		return -EIO;
	}

	return 0;
}

static int meson_serial_read(const uint8_t *buffer)
{
	struct arm_smccc_res res;
	size_t length;
	uint32_t result;

	arm_smccc_smc(MESON_SM_READ_CHIP_ID, (unsigned long)MESON_SM_ID_VERSION_2, 0UL, 0UL, 0UL,
		      0UL, 0UL, 0UL, &res);
	result = (uint32_t)res.a0;
	if (result == UINT32_MAX) {
		return -ENOSYS;
	}
	if ((result != 0U) && ((result < MESON_SM_RECORD_V1) || (result > MESON_SM_RECORD_V2))) {
		return -EIO;
	}

	/* Some firmware returns success instead of the record size. */
	length = result == 0U ? MESON_SM_RECORD_V2 : (size_t)result;
	barrier_dsync_fence_full();

	return meson_serial_decode(buffer, length);
}

#if DT_INST_NODE_HAS_PROP(0, zephyr_eui48_ascii_efuse_offset)

#define MESON_SM_READ_EFUSE    0x82000030UL
#define MESON_EUI48_SIZE       6U
#define MESON_EUI48_ASCII_SIZE (2U * MESON_EUI48_SIZE)
#define MESON_EUI64_SIZE       8U
#define MESON_EUI48_OFFSET     DT_INST_PROP(0, zephyr_eui48_ascii_efuse_offset)

static uint8_t meson_eui64[MESON_EUI64_SIZE];
static int meson_eui64_status = -EAGAIN;

static int meson_eui64_decode(const char *record)
{
	uint8_t mac[MESON_EUI48_SIZE];
	const uint8_t zero[MESON_EUI48_SIZE] = {0};

	if (hex2bin(record, MESON_EUI48_ASCII_SIZE, mac, sizeof(mac)) != sizeof(mac)) {
		return -ENODATA;
	}

	/* An IEEE EUI-48 must be globally administered and individual. */
	if (((mac[0] & 0x03U) != 0U) || (memcmp(mac, zero, sizeof(mac)) == 0)) {
		return -ENODATA;
	}

	memcpy(meson_eui64, mac, 3U);
	meson_eui64[3] = 0xffU;
	meson_eui64[4] = 0xfeU;
	memcpy(&meson_eui64[5], &mac[3], 3U);

	return 0;
}

static int meson_eui64_read(const uint8_t *buffer)
{
	struct arm_smccc_res res;
	uint32_t result;

	arm_smccc_smc(MESON_SM_READ_EFUSE, (unsigned long)MESON_EUI48_OFFSET,
		      (unsigned long)MESON_EUI48_ASCII_SIZE, 0UL, 0UL, 0UL, 0UL, 0UL, &res);
	result = (uint32_t)res.a0;
	if (result == UINT32_MAX) {
		return -ENOSYS;
	}
	if (result != MESON_EUI48_ASCII_SIZE) {
		return -EIO;
	}

	barrier_dsync_fence_full();

	return meson_eui64_decode((const char *)buffer);
}

int z_impl_hwinfo_get_device_eui64(uint8_t *buffer)
{
	if (buffer == NULL) {
		return -EINVAL;
	}
	if (meson_eui64_status != 0) {
		return meson_eui64_status;
	}

	memcpy(buffer, meson_eui64, sizeof(meson_eui64));

	return 0;
}

#endif /* DT_INST_NODE_HAS_PROP(0, zephyr_eui48_ascii_efuse_offset) */

#if DT_INST_NODE_HAS_PROP(0, amlogic_ao_secure)

#define MESON_AO_SECURE          DT_INST_PHANDLE(0, amlogic_ao_secure)
#define MESON_AO_REASON_OFFSET   0xfcU
#define MESON_AO_REASON_MASK     ((uint32_t)GENMASK(15, 12))
#define MESON_AO_REASON_WATCHDOG 13U

BUILD_ASSERT(DT_NODE_HAS_STATUS_OKAY(MESON_AO_SECURE) != 0,
	     "AO secure register block must be enabled");
BUILD_ASSERT(DT_NUM_REGS(MESON_AO_SECURE) == 1,
	     "AO secure register block requires one register window");
BUILD_ASSERT((size_t)DT_REG_SIZE(MESON_AO_SECURE) >=
		     (size_t)MESON_AO_REASON_OFFSET + sizeof(uint32_t),
	     "AO secure register window is too small");
BUILD_ASSERT((uintptr_t)DT_REG_ADDR(MESON_AO_SECURE) % sizeof(uint32_t) == 0U,
	     "AO secure register window must be word aligned");
BUILD_ASSERT((size_t)DT_REG_SIZE(MESON_AO_SECURE) <=
		     UINTPTR_MAX - (uintptr_t)DT_REG_ADDR(MESON_AO_SECURE),
	     "AO secure register window overflows the physical address range");

static atomic_t meson_reset_cause;

static void meson_reset_cause_read(void)
{
	uintptr_t phys = (uintptr_t)DT_REG_ADDR(MESON_AO_SECURE) + MESON_AO_REASON_OFFSET;
	uint8_t *reg;
	uint32_t reason;

	k_mem_map_phys_bare(&reg, phys, sizeof(uint32_t), K_MEM_CACHE_NONE);
	reason = (uint32_t)FIELD_GET(MESON_AO_REASON_MASK, sys_read32((uintptr_t)reg));
	k_mem_unmap_phys_bare(reg, sizeof(uint32_t));

	/* Other values may describe firmware boot modes, e.g. a cold software reset. */
	if (reason == MESON_AO_REASON_WATCHDOG) {
		(void)atomic_set(&meson_reset_cause, (atomic_val_t)RESET_WATCHDOG);
	}
}

int z_impl_hwinfo_get_reset_cause(uint32_t *cause)
{
	if (cause == NULL) {
		return -EINVAL;
	}

	*cause = (uint32_t)atomic_get(&meson_reset_cause);

	return 0;
}

int z_impl_hwinfo_clear_reset_cause(void)
{
	/* Firmware replaces the boot reason on reset. Never alter its scratch register. */
	(void)atomic_clear(&meson_reset_cause);

	return 0;
}

int z_impl_hwinfo_get_supported_reset_cause(uint32_t *supported)
{
	if (supported == NULL) {
		return -EINVAL;
	}

	*supported = (uint32_t)RESET_WATCHDOG;

	return 0;
}

#endif /* DT_INST_NODE_HAS_PROP(0, amlogic_ao_secure) */

static int meson_hwinfo_init(void)
{
	uintptr_t phys;
	uint8_t *buffer;
	int ret;

#if DT_INST_NODE_HAS_PROP(0, amlogic_ao_secure)
	meson_reset_cause_read();
#endif /* DT_INST_NODE_HAS_PROP(0, amlogic_ao_secure) */
	ret = meson_sm_output_address(&phys);
	if (ret != 0) {
		meson_serial_status = ret;
#if DT_INST_NODE_HAS_PROP(0, zephyr_eui48_ascii_efuse_offset)
		meson_eui64_status = ret;
#endif /* DT_INST_NODE_HAS_PROP(0, zephyr_eui48_ascii_efuse_offset) */
		return ret;
	}

	/* Match the firmware's cache attributes and map its response buffer read-only. */
	k_mem_map_phys_bare(&buffer, phys, MESON_SM_BUFFER_SIZE, K_MEM_CACHE_WB);
	/* Cache the serial before the eFuse call overwrites the shared response. */
	meson_serial_status = meson_serial_read(buffer);
#if DT_INST_NODE_HAS_PROP(0, zephyr_eui48_ascii_efuse_offset)
	meson_eui64_status = meson_eui64_read(buffer);
#endif /* DT_INST_NODE_HAS_PROP(0, zephyr_eui48_ascii_efuse_offset) */
	k_mem_unmap_phys_bare(buffer, MESON_SM_BUFFER_SIZE);

	return meson_serial_status;
}

SYS_INIT(meson_hwinfo_init, PRE_KERNEL_1, 0);

ssize_t z_impl_hwinfo_get_device_id(uint8_t *buffer, size_t length)
{
	if (length == 0U) {
		return 0;
	}
	if (buffer == NULL) {
		return -EINVAL;
	}
	if (meson_serial_status != 0) {
		return meson_serial_status;
	}

	length = MIN(length, sizeof(meson_serial));
	memcpy(buffer, meson_serial, length);

	return (ssize_t)length;
}
