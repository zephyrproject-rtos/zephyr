/*
 * Copyright 2025-2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/pm/pm.h>
#include <zephyr/arch/arch_interface.h>
#include <fsl_cmc.h>
#include <fsl_spc.h>
#if DT_HAS_COMPAT_STATUS_OKAY(nxp_vbat)
#include <fsl_vbat.h>
#endif
#if defined(CONFIG_SOC_MCXW70AC)
#include <zephyr/sys/barrier.h>
#endif

#include <zephyr/logging/log.h>

LOG_MODULE_DECLARE(soc, CONFIG_SOC_LOG_LEVEL);

#define MCXW7_CMC_ADDR (CMC_Type *)DT_REG_ADDR(DT_INST(0, nxp_cmc))
#if DT_HAS_COMPAT_STATUS_OKAY(nxp_vbat)
#define MCXW7_VBAT_ADDR (VBAT_Type *)DT_REG_ADDR(DT_INST(0, nxp_vbat))
#endif
#define MCXW7_SPC_ADDR (SPC_Type *)DT_REG_ADDR(DT_INST(0, nxp_spc))

/*
 * SPC LPWKUP_DELAY in SPC timer cycles (nominal 10 MHz), taken from the
 * nxp,spc "wakeup-delay" device tree property. The SPC keeps its reset value
 * when the property is absent.
 */
#if DT_NODE_HAS_PROP(DT_INST(0, nxp_spc), wakeup_delay)
#define MCXW7_LPWKUP_DELAY_10MHz DT_PROP(DT_INST(0, nxp_spc), wakeup_delay)
#endif

#if defined(CONFIG_SOC_MCXW70AC)
/*
 * SPC power up to isolation wake up delay trim (PWR_DELAY_WKUP_TRIM PU2ISO).
 * The default value loaded from the IFR is incorrect on early MCXW70 samples
 * and leads to wake up issues, so it is overridden at init.
 *
 * TRIM_LOCK and PWR_DELAY_WKUP_TRIM are internal trim registers that are not
 * exposed in the SPC_Type structure, so they are accessed with explicit
 * offsets from the SPC base. Offsets and bit fields come from the SoC
 * reference manual.
 */
#define MCXW70_SPC_PWR_DELAY_WKUP_TRIM_PU2ISO (0x40U)

#define MCXW70_SPC_REG(offset) (*(volatile uint32_t *)((uintptr_t)MCXW7_SPC_ADDR + (offset)))

/* TRIM_LOCK register, offset 0x18 */
#define MCXW70_SPC_TRIM_LOCK             MCXW70_SPC_REG(0x18U)
#define MCXW70_SPC_TRIM_LOCK_KEY_MASK    (0xFFFF0000U)
#define MCXW70_SPC_TRIM_LOCK_KEY_SHIFT   (16U)
#define MCXW70_SPC_TRIM_LOCK_KEY(x)                                                                \
	(((uint32_t)(x) << MCXW70_SPC_TRIM_LOCK_KEY_SHIFT) & MCXW70_SPC_TRIM_LOCK_KEY_MASK)
/* Key pattern expected by the SPC to allow a trim register update */
#define MCXW70_SPC_TRIM_LOCK_KEY_PATTERN (0x5A5AU)
#define MCXW70_SPC_TRIM_UNLOCK_MASK      (0x1U)

/* PWR_DELAY_WKUP_TRIM register, offset 0x12C */
#define MCXW70_SPC_PWR_DELAY_WKUP_TRIM MCXW70_SPC_REG(0x12CU)
#define MCXW70_SPC_PU2ISO_TRIM_MASK    (0xFF0000U)
#define MCXW70_SPC_PU2ISO_TRIM_SHIFT   (16U)
#define MCXW70_SPC_PU2ISO_TRIM(x)                                                                  \
	(((uint32_t)(x) << MCXW70_SPC_PU2ISO_TRIM_SHIFT) & MCXW70_SPC_PU2ISO_TRIM_MASK)

/*
 * Override the PU2ISO wake up trim. Only this field is updated, the other
 * trim fields of the register keep the value loaded from the IFR.
 */
static void mcxw70_set_spc_wakeup_trim(void)
{
	uint32_t trim;

	/* The trim registers are write protected: unlock them with the key */
	MCXW70_SPC_TRIM_LOCK = MCXW70_SPC_TRIM_LOCK_KEY(MCXW70_SPC_TRIM_LOCK_KEY_PATTERN) |
			       MCXW70_SPC_TRIM_UNLOCK_MASK;
	barrier_dsync_fence_full();

	trim = MCXW70_SPC_PWR_DELAY_WKUP_TRIM;
	trim &= ~MCXW70_SPC_PU2ISO_TRIM_MASK;
	trim |= MCXW70_SPC_PU2ISO_TRIM(MCXW70_SPC_PWR_DELAY_WKUP_TRIM_PU2ISO);
	MCXW70_SPC_PWR_DELAY_WKUP_TRIM = trim;

	/* Commit the trim update before locking the registers again */
	barrier_dsync_fence_full();

	/* Lock the trim registers back by clearing the unlock bit */
	MCXW70_SPC_TRIM_LOCK = MCXW70_SPC_TRIM_LOCK_KEY(MCXW70_SPC_TRIM_LOCK_KEY_PATTERN);
}
#endif /* CONFIG_SOC_MCXW70AC */

#ifdef CONFIG_SOC_SERIES_MCXW7XX_SHUTDOWN_UNUSED_RAM

#define CMC_BANKS_NODE DT_NODELABEL(cmc)

BUILD_ASSERT(DT_NODE_HAS_PROP(CMC_BANKS_NODE, sram_banks),
	     "cmc node must define the sram-banks property");
BUILD_ASSERT((DT_PROP_LEN(CMC_BANKS_NODE, sram_banks) % 3) == 0,
	     "sram-banks must contain three cells (<start size disable-bit>) per bank");

/* Three cells per bank: <start-address size cmc-disable-bit>. */
#define MCXW7_BANK_CELLS 3U
#define MCXW7_BANK_NUM   (DT_PROP_LEN(CMC_BANKS_NODE, sram_banks) / MCXW7_BANK_CELLS)

/*
 * A memory region the linked image relies on: keep the SRAM banks it overlaps
 * powered across all modes. Built from devicetree, so it does not depend on any
 * region-scoped linker symbol (_image_ram_end only marks the end of use inside
 * zephyr,sram, not of every distinct linker region).
 */
struct mcxw7x_keep_region {
	uintptr_t start;
	size_t size;
};

/* Emit a {start, size} entry for a devicetree node's reg. */
#define MCXW7_KEEP_ENTRY(node_id) {DT_REG_ADDR(node_id), DT_REG_SIZE(node_id)},

/*
 * Regions to keep powered: the chosen RAM node (whole node, not up to
 * _image_ram_end), the chosen flash node when it is linked on-chip, and every
 * status-okay zephyr,memory-region (this is how an application keeps a distinct
 * region alive, e.g. an ECC region holding critical data). Banks overlapping
 * none of these are powered off.
 */
static const struct mcxw7x_keep_region mcxw7x_keep_regions[] = {
	MCXW7_KEEP_ENTRY(DT_CHOSEN(zephyr_sram))
#if DT_HAS_CHOSEN(zephyr_flash)
	MCXW7_KEEP_ENTRY(DT_CHOSEN(zephyr_flash))
#endif
	DT_FOREACH_STATUS_OKAY(zephyr_memory_region, MCXW7_KEEP_ENTRY)
};

/*
 * Compute the CMC bank mask of SRAM power partitions that no kept region uses.
 * Pure function of the devicetree memory map (bank geometry from the cmc
 * sram-banks list, kept regions from chosen/memory-region nodes); evaluated
 * once at init. A bank is kept when it overlaps any kept region and powered off
 * otherwise, so distinct regions such as a non-ECC/ECC split are respected.
 */
static uint32_t mcxw7x_compute_unused_ram_mask(void)
{
	/*
	 * Materialize the flat device tree bank list into a C array so it can be
	 * indexed at run time; DT_PROP_BY_IDX() only accepts compile-time indices.
	 */
	static const uint32_t sram_banks[] = DT_PROP(CMC_BANKS_NODE, sram_banks);
	uint32_t mask = 0U;

	for (size_t i = 0U; i < MCXW7_BANK_NUM; i++) {
		uintptr_t bank_start = (uintptr_t)sram_banks[(i * MCXW7_BANK_CELLS) + 0U];
		size_t bank_size = (size_t)sram_banks[(i * MCXW7_BANK_CELLS) + 1U];
		uint32_t bit = sram_banks[(i * MCXW7_BANK_CELLS) + 2U];
		uintptr_t bank_end = bank_start + bank_size;
		bool keep = false;

		for (size_t r = 0U; r < ARRAY_SIZE(mcxw7x_keep_regions); r++) {
			uintptr_t reg_start = mcxw7x_keep_regions[r].start;
			uintptr_t reg_end = reg_start + mcxw7x_keep_regions[r].size;

			/* Half-open overlap: bank_start < reg_end && reg_start < bank_end. */
			if ((bank_start < reg_end) && (reg_start < bank_end)) {
				keep = true;
				break;
			}
		}

		if (!keep) {
			mask |= BIT(bit);
		}
	}

	return mask;
}

#endif /* CONFIG_SOC_SERIES_MCXW7XX_SHUTDOWN_UNUSED_RAM */

/*
 * 1. Set power mode protection
 * 2. Disable low power mode debug
 * 3. Enable Flash Doze mode.
 */
static void set_cmc_configuration(void)
{
	CMC_SetPowerModeProtection(MCXW7_CMC_ADDR, kCMC_AllowAllLowPowerModes);
	CMC_LockPowerModeProtectionSetting(MCXW7_CMC_ADDR);
	CMC_ConfigFlashMode(MCXW7_CMC_ADDR, false, false, false);
}

#if DT_HAS_COMPAT_STATUS_OKAY(nxp_vbat)
/*
 * Disable Backup SRAM regulator, FRO16K and Bandgap which
 * locates in VBAT power domain for most of power modes.
 *
 */
static void deinit_vbat(void)
{
	VBAT_EnableBackupSRAMRegulator(MCXW7_VBAT_ADDR, false);
	VBAT_EnableFRO16k(MCXW7_VBAT_ADDR, false);
	while (VBAT_CheckFRO16kEnabled(MCXW7_VBAT_ADDR)) {
	};
	VBAT_EnableBandgap(MCXW7_VBAT_ADDR, false);
	while (VBAT_CheckBandgapEnabled(MCXW7_VBAT_ADDR)) {
	};
}
#endif /* DT_HAS_COMPAT_STATUS_OKAY(nxp_vbat) */

/*
 * Without the NBU firmware the radio CPU is held in reset and the host has to
 * manage the radio domain low power. With the NBU, the NBU firmware manages it.
 */
#if defined(CONFIG_SOC_MCXW70AC) && !defined(CONFIG_NXP_NBU)
#define MCXW70_HOST_RADIO_LP 1
#endif

#if defined(MCXW70_HOST_RADIO_LP)
/*
 * The radio domain low-power entry is requested for each host low-power entry:
 * without it the system does not resume from Deep Sleep, it falls back to a
 * normal boot.
 */
static void mcxw70_radio_lp_enter(uint32_t radio_lp_mode)
{
	RFMC->RF2P4GHZ_CTRL = (RFMC->RF2P4GHZ_CTRL & ~RFMC_RF2P4GHZ_CTRL_LP_MODE_MASK) |
			      RFMC_RF2P4GHZ_CTRL_LP_MODE(radio_lp_mode);
	RFMC->RF2P4GHZ_CTRL |= RFMC_RF2P4GHZ_CTRL_LP_ENTER_MASK;
}

static void mcxw70_radio_lp_exit(void)
{
	RFMC->RF2P4GHZ_CTRL &=
		~(RFMC_RF2P4GHZ_CTRL_LP_MODE_MASK | RFMC_RF2P4GHZ_CTRL_LP_ENTER_MASK);
}
#endif /* MCXW70_HOST_RADIO_LP */

/* Invoke Low Power/System Off specific Tasks */
__weak void pm_state_set(enum pm_state state, uint8_t substate_id)
{
	cmc_power_domain_config_t config;
	unsigned int key;

	set_cmc_configuration();
#if DT_HAS_COMPAT_STATUS_OKAY(nxp_vbat)
	deinit_vbat();
#endif

	switch (state) {
	case PM_STATE_SUSPEND_TO_IDLE:
		/* Set MAIN_CORE and MAIN_WAKE power domain into sleep mode. */
		config.clock_mode  = kCMC_GateAllSystemClocksEnterLowPowerMode;
		config.main_domain = kCMC_SleepMode;
		config.wake_domain = kCMC_SleepMode;
#if defined(MCXW70_HOST_RADIO_LP)
		/* Radio domain into Sleep */
		mcxw70_radio_lp_enter(0x1U);
#endif
		break;
	case PM_STATE_STANDBY:
		/* Enable CORE VDD Voltage scaling. */
		SPC_EnableLowPowerModeCoreVDDInternalVoltageScaling(MCXW7_SPC_ADDR, true);

		/* Set MAIN_CORE and MAIN_WAKE power domain into Deep Sleep Mode. */
		config.clock_mode  = kCMC_GateAllSystemClocksEnterLowPowerMode;
		config.main_domain = kCMC_DeepSleepMode;
		config.wake_domain = kCMC_DeepSleepMode;
#if defined(MCXW70_HOST_RADIO_LP)
		/* Deep Sleep regulator settings need the radio domain in Deep Sleep too */
		mcxw70_radio_lp_enter(0x3U);
#endif
		break;
	default:
		LOG_DBG("Unsupported power state %u", state);
		return;
	}

	key = arch_pm_state_set_prepare();
	CMC_EnterLowPowerMode(MCXW7_CMC_ADDR, &config);
	/* Do not leave the CMC low-power entry mode armed for ordinary idle WFI. */
	CMC_SetClockMode(MCXW7_CMC_ADDR, kCMC_GateNoneClock);
	arch_pm_state_set_finish(key);
}

/* Handle SOC specific activity after Low Power Mode Exit */
__weak void pm_state_exit_post_ops(enum pm_state state, uint8_t substate_id)
{
	ARG_UNUSED(state);
	ARG_UNUSED(substate_id);

	for (uint32_t i = 0U; i < SPC_PD_STATUS_COUNT; i++) {
		spc_power_domain_id_t domain = (spc_power_domain_id_t)i;

		if (SPC_CheckPowerDomainLowPowerRequest(MCXW7_SPC_ADDR, domain)) {
#if defined(MCXW70_HOST_RADIO_LP)
			if (domain == kSPC_PowerDomain2) {
				/* Radio domain back to active */
				mcxw70_radio_lp_exit();
			}
#endif
			SPC_ClearPowerDomainLowPowerRequestFlag(MCXW7_SPC_ADDR, domain);
		}
	}
	SPC_ClearLowPowerRequest(MCXW7_SPC_ADDR);
}

static void wait_spc_ready(void)
{
	while (SPC_GetBusyStatusFlag(MCXW7_SPC_ADDR)) {
	}
}

/*
 * In active mode, all HVDs/LVDs are disabled, Core LDO regulated to 1.1V.
 * The active-mode DCDC output voltage is configured separately and earlier by
 * nxp_mcxw7x_dcdc_init() (see soc_dcdc.c), driven by the SPC device tree node,
 * so it is intentionally not touched here.
 * In low power modes, all HVDs/LVDs are disabled.
 * Bandgap is disabled, DCDC regulated to 1.25V, Core LDO regulated to 1.05V.
 */
__weak void set_spc_configuration(void)
{
	status_t status;

	/* Disable LVDs and HVDs in Active mode. */
	SPC_EnableActiveModeCoreHighVoltageDetect(MCXW7_SPC_ADDR, false);
	SPC_EnableActiveModeCoreLowVoltageDetect(MCXW7_SPC_ADDR, false);
#if defined(FSL_FEATURE_SPC_HAS_VDD_SYS) && FSL_FEATURE_SPC_HAS_VDD_SYS
	SPC_EnableActiveModeSystemHighVoltageDetect(MCXW7_SPC_ADDR, false);
	SPC_EnableActiveModeSystemLowVoltageDetect(MCXW7_SPC_ADDR, false);
#endif
#if defined(FSL_FEATURE_SPC_HAS_VDD1P8_LVD) && FSL_FEATURE_SPC_HAS_VDD1P8_LVD
	SPC_EnableActiveModeVDD1P8LowVoltageDetect(MCXW7_SPC_ADDR, false);
#endif
	SPC_EnableActiveModeIOHighVoltageDetect(MCXW7_SPC_ADDR, false);
	SPC_EnableActiveModeIOLowVoltageDetect(MCXW7_SPC_ADDR, false);
	wait_spc_ready();

	spc_active_mode_regulators_config_t active_mode_regulator;

	active_mode_regulator.bandgapMode = kSPC_BandgapEnabledBufferDisabled;
#if defined(FSL_FEATURE_SPC_HAS_LPBUFF) && FSL_FEATURE_SPC_HAS_LPBUFF
	active_mode_regulator.lpBuff = false;
#endif
#if defined(FSL_FEATURE_SPC_HAS_SYS_LDO) && FSL_FEATURE_SPC_HAS_SYS_LDO
	active_mode_regulator.SysLDOOption.SysLDOVoltage = kSPC_SysLDO_NormalVoltage;
	active_mode_regulator.SysLDOOption.SysLDODriveStrength = kSPC_SysLDO_NormalDriveStrength;
#endif
	/* Core LDO regulate to 1.1V. */
	active_mode_regulator.CoreLDOOption.CoreLDOVoltage = kSPC_CoreLDO_MidDriveVoltage;
#if defined(FSL_FEATURE_SPC_HAS_CORELDO_VDD_DS) && FSL_FEATURE_SPC_HAS_CORELDO_VDD_DS
	active_mode_regulator.CoreLDOOption.CoreLDODriveStrength = kSPC_CoreLDO_NormalDriveStrength;
#endif /* FSL_FEATURE_SPC_HAS_CORELDO_VDD_DS */

	/*
	 * Active-mode DCDC voltage is owned by nxp_mcxw7x_dcdc_init(); do not
	 * reconfigure it here so the device tree configured value is preserved.
	 */

#if defined(FSL_FEATURE_SPC_HAS_SYS_LDO) && FSL_FEATURE_SPC_HAS_SYS_LDO
	SPC_SetActiveModeSystemLDORegulatorConfig(MCXW7_SPC_ADDR,
						  &active_mode_regulator.SysLDOOption);
#endif

	SPC_SetActiveModeBandgapModeConfig(MCXW7_SPC_ADDR, active_mode_regulator.bandgapMode);

#if !defined(CONFIG_SOC_MCXW70AC)
	SPC_SetActiveModeCoreLDORegulatorConfig(MCXW7_SPC_ADDR,
						&active_mode_regulator.CoreLDOOption);
#endif
	/*
	 * On MCXW70 the active Core LDO level is left to the clock setup: the boot
	 * ROM may hand over at 96 MHz in overdrive (IFR BOOT_SPEED), and lowering the
	 * level here, before the clock is configured, would undervolt the core.
	 */

#if defined(FSL_FEATURE_SPC_HAS_LPBUFF) && FSL_FEATURE_SPC_HAS_LPBUFF
	SPC_EnableActiveModeCMPBandgapBuffer(MCXW7_SPC_ADDR, active_mode_regulator.lpBuff);
#endif

	spc_lowpower_mode_regulators_config_t low_power_regulator;

	low_power_regulator.lpIREF = false;
	low_power_regulator.bandgapMode = kSPC_BandgapDisabled;
#if defined(FSL_FEATURE_SPC_HAS_LPBUFF) && FSL_FEATURE_SPC_HAS_LPBUFF
	low_power_regulator.lpBuff = false;
#endif
	low_power_regulator.CoreIVS = false;
	low_power_regulator.DCDCOption.DCDCVoltage = kSPC_DCDC_LowUnderVoltage;
	low_power_regulator.DCDCOption.DCDCDriveStrength = kSPC_DCDC_LowDriveStrength;
#if defined(FSL_FEATURE_SPC_HAS_SYS_LDO) && FSL_FEATURE_SPC_HAS_SYS_LDO
	low_power_regulator.SysLDOOption.SysLDODriveStrength = kSPC_SysLDO_LowDriveStrength;
#endif
	low_power_regulator.CoreLDOOption.CoreLDOVoltage = kSPC_CoreLDO_MidDriveVoltage;
	low_power_regulator.CoreLDOOption.CoreLDODriveStrength = kSPC_CoreLDO_LowDriveStrength;

	/*
	 * The low-power Core LDO level can only change while its drive strength is
	 * normal, which needs the bandgap. LP_CFG survives a software reset and its
	 * reset level differs between parts (normal on MCXW70), so first move the
	 * level with normal drive strength when it does not match the target.
	 */
	if (SPC_GetLowPowerCoreLDOVDDVoltageLevel(MCXW7_SPC_ADDR) !=
	    low_power_regulator.CoreLDOOption.CoreLDOVoltage) {
		spc_lowpower_mode_core_ldo_option_t core_ldo = low_power_regulator.CoreLDOOption;

		core_ldo.CoreLDODriveStrength = kSPC_CoreLDO_NormalDriveStrength;

		wait_spc_ready();
		status = SPC_SetLowPowerModeBandgapmodeConfig(MCXW7_SPC_ADDR,
							      kSPC_BandgapEnabledBufferDisabled);
		if (status == kStatus_Success) {
			wait_spc_ready();
			status = SPC_SetLowPowerModeCoreLDORegulatorConfig(MCXW7_SPC_ADDR,
									   &core_ldo);
		}
		if (status != kStatus_Success) {
			LOG_ERR("SPC low-power Core LDO level change failed (%d)", status);
		}
	}

	wait_spc_ready();
	status = SPC_SetLowPowerModeRegulatorsConfig(MCXW7_SPC_ADDR, &low_power_regulator);
	if (status != kStatus_Success) {
		LOG_ERR("SPC low-power regulator config failed (%d)", status);
	}

#if defined(MCXW7_LPWKUP_DELAY_10MHz)
	SPC_SetLowPowerWakeUpDelay(MCXW7_SPC_ADDR, MCXW7_LPWKUP_DELAY_10MHz);
#endif

#if defined(CONFIG_SOC_MCXW70AC)
	mcxw70_set_spc_wakeup_trim();
#endif
}

void nxp_mcxw7x_power_init(void)
{
	set_spc_configuration();

#if defined(CONFIG_SOC_MCXW70AC)
	/*
	 * Deep Sleep only retains part of the system SRAM by default on MCXW70,
	 * while the image uses most of it: keep every SRAM partition powered in
	 * low-power modes.
	 */
	CMC_PowerOnSRAMLowPowerOnly(MCXW7_CMC_ADDR, CMC_SRAMRET_RET_MASK);
#endif

#ifdef CONFIG_SOC_SERIES_MCXW7XX_SHUTDOWN_UNUSED_RAM
	uint32_t unused_ram_mask = mcxw7x_compute_unused_ram_mask();

	if (unused_ram_mask != 0U) {
		/* Power off unused SRAM banks in all modes to reduce leakage. */
		CMC_PowerOffSRAMAllMode(MCXW7_CMC_ADDR, unused_ram_mask);
	}
#endif /* CONFIG_SOC_SERIES_MCXW7XX_SHUTDOWN_UNUSED_RAM */
}
