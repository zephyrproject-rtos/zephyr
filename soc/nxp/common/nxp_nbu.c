/*
 * Copyright 2024, 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * Interrupt Narrow Band Unit. This is meant for a RCP radio device.
 */

/* -------------------------------------------------------------------------- */
/*                                  Includes                                  */
/* -------------------------------------------------------------------------- */
#include <zephyr/init.h>
#include <zephyr/irq.h>
#include <zephyr/nvmem.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/wuc.h>
#include <zephyr/logging/log.h>
#include <soc.h>

#if defined(CONFIG_SOC_VENDOR_NXP_NBU_DEBUG)
#include <stdbool.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>
#include <cmsis_core.h>

#include "fwk_debug_struct.h"
#include "fwk_nbu_dbg.h"
#include "fwk_platform.h"
#include "fwk_platform_dbg.h"
#include "soc_common.h"

/* NBU debug structure, shared in SQRAM (devicetree node shmem_nbu_dbg). */
#define NBU_DBG_NODE DT_NODELABEL(shmem_nbu_dbg)

BUILD_ASSERT(DT_NODE_EXISTS(NBU_DBG_NODE), "shmem_nbu_dbg devicetree node is required");
BUILD_ASSERT(sizeof(nbu_debug_struct_t) <= DT_REG_SIZE(NBU_DBG_NODE),
	     "shmem_nbu_dbg region is too small for nbu_debug_struct_t");

/* Events latched by the idle path, consumed by the report work item. */
static atomic_t nbu_dbg_pending_warnings;
static atomic_t nbu_dbg_pending_fault;
static atomic_t nbu_dbg_pending_stall;

/* One CFSR bit with its description. */
struct nbu_dbg_cfsr_bit {
	uint32_t mask;
	const char *name;
	const char *cause;
};

static const struct nbu_dbg_cfsr_bit nbu_dbg_mmfsr_bits[] = {
	{SCB_CFSR_IACCVIOL_Msk, "Instruction access violation",
	 "Attempted to execute from a region marked as non-executable"},
	{SCB_CFSR_DACCVIOL_Msk, "Data access violation",
	 "Attempted to access a memory region without proper permissions"},
	{SCB_CFSR_MUNSTKERR_Msk, "Memory management fault on unstacking",
	 "Error during exception return stack pop operation"},
	{SCB_CFSR_MSTKERR_Msk, "Memory management fault on stacking",
	 "Error during exception entry stack push operation"},
	{SCB_CFSR_MLSPERR_Msk, "Memory management fault during lazy FP state preservation",
	 "Error during floating-point context save"},
};

static const struct nbu_dbg_cfsr_bit nbu_dbg_bfsr_bits[] = {
	{SCB_CFSR_IBUSERR_Msk, "Instruction bus error", "Bus fault on instruction fetch"},
	{SCB_CFSR_PRECISERR_Msk, "Precise data bus error",
	 "Bus fault on data access (address in BFAR is valid)"},
	{SCB_CFSR_IMPRECISERR_Msk, "Imprecise data bus error",
	 "Bus fault on data access (address in BFAR may not be valid)"},
	{SCB_CFSR_UNSTKERR_Msk, "Bus fault on unstacking", "Bus error during exception return"},
	{SCB_CFSR_STKERR_Msk, "Bus fault on stacking", "Bus error during exception entry"},
	{SCB_CFSR_LSPERR_Msk, "Bus fault during lazy FP state preservation",
	 "Bus error during floating-point context save"},
};

static const struct nbu_dbg_cfsr_bit nbu_dbg_ufsr_bits[] = {
	{SCB_CFSR_UNDEFINSTR_Msk, "Undefined instruction",
	 "Attempted to execute an undefined instruction"},
	{SCB_CFSR_INVSTATE_Msk, "Invalid state",
	 "Attempted to execute instruction with invalid EPSR state"},
	{SCB_CFSR_INVPC_Msk, "Invalid PC load", "Attempted to load invalid PC value"},
	{SCB_CFSR_NOCP_Msk, "No coprocessor", "Attempted to access unavailable coprocessor"},
#if defined(SCB_CFSR_STKOF_Msk)
	{SCB_CFSR_STKOF_Msk, "Stack overflow", "Stack pointer crossed its limit (MSPLIM/PSPLIM)"},
#endif
	{SCB_CFSR_UNALIGNED_Msk, "Unaligned access",
	 "Unaligned memory access with UNALIGN_TRP set"},
	{SCB_CFSR_DIVBYZERO_Msk, "Division by zero", "Division by zero with DIV_0_TRP set"},
};
#endif

LOG_MODULE_REGISTER(nxp_nbu, CONFIG_NXP_NBU_LOG_LEVEL);

/* -------------------------------------------------------------------------- */
/*                                  Definitions                               */
/* -------------------------------------------------------------------------- */
#define DT_DRV_COMPAT nxp_nbu

#define NBU_RX_IRQ_N DT_IRQ_BY_NAME(DT_DRV_INST(0), nbu_rx_int, irq)
#define NBU_RX_IRQ_P DT_IRQ_BY_NAME(DT_DRV_INST(0), nbu_rx_int, priority)
#if DT_INST_IRQ_HAS_NAME(0, wakeup_int)
#define NBU_WAKE_UP_IRQ_N DT_IRQ_BY_NAME(DT_DRV_INST(0), wakeup_int, irq)
#define NBU_WAKE_UP_IRQ_P DT_IRQ_BY_NAME(DT_DRV_INST(0), wakeup_int, priority)
#endif

/* Check if XTAL properties are set and get values */
#if DT_INST_NODE_HAS_PROP(0, rfmc_xo_cdac)
#define NBU_RFMC_XO_CDAC_VALUE DT_INST_PROP(0, rfmc_xo_cdac)
#endif

#if DT_INST_NODE_HAS_PROP(0, rfmc_xo_isel)
#define NBU_RFMC_XO_ISEL_VALUE DT_INST_PROP(0, rfmc_xo_isel)
#endif

/* Check if TX power is supported*/
#if DT_INST_NODE_HAS_PROP(0, max_tx_power_dbm)
#define NBU_MAX_TX_POWER_DBM DT_INST_PROP(0, max_tx_power_dbm)
#endif

#if DT_INST_NODE_HAS_PROP(0, max_tx_power_support) && defined(NBU_MAX_TX_POWER_DBM)
#define TX_POWER_SUPPORTED_LEN DT_INST_PROP_LEN(0, max_tx_power_support)

#define IS_EQUAL_TO_SUPPORTED(node_id, prop, idx)                                                  \
	(NBU_MAX_TX_POWER_DBM == DT_INST_PROP_BY_IDX(0, prop, idx))

#define IS_TX_POWER_VALID()                                                                        \
	(DT_INST_FOREACH_PROP_ELEM_SEP(0, max_tx_power_support, IS_EQUAL_TO_SUPPORTED, (||)))

/* Validation only if supported values exists */
BUILD_ASSERT(IS_TX_POWER_VALID(), "max-tx-power-dbm must be one of the supported values");
#endif

/* -------------------------------------------------------------------------- */
/*                             Private prototypes                             */
/* -------------------------------------------------------------------------- */
extern int32_t nbu_handler(void);
extern int32_t nbu_wakeup_done_handler(void);

#if DT_INST_NODE_HAS_PROP(0, pinctrl_0)
PINCTRL_DT_INST_DEFINE(0);
#endif

#if defined(CONFIG_SOC_VENDOR_NXP_NBU_DEBUG)
static void nbu_dbg_init(void);
#endif

/* -------------------------------------------------------------------------- */
/*                             Public function                                */
/* -------------------------------------------------------------------------- */

void nxp_nbu_init(void)
{
#if defined(NBU_RFMC_XO_CDAC_VALUE) || defined(NBU_RFMC_XO_ISEL_VALUE)
	uint32_t rfmc_xo;

	rfmc_xo = RFMC->XO_TEST;

#if defined(NBU_RFMC_XO_CDAC_VALUE)
	/* Apply a Trim value/ Current selection for the crystal oscillator */
	rfmc_xo &= ~(RFMC_XO_TEST_CDAC_MASK);
	rfmc_xo |= RFMC_XO_TEST_CDAC(NBU_RFMC_XO_CDAC_VALUE);
#endif

#if defined(NBU_RFMC_XO_ISEL_VALUE)
	rfmc_xo &= ~(RFMC_XO_TEST_ISEL_MASK);
	rfmc_xo |= RFMC_XO_TEST_ISEL(NBU_RFMC_XO_ISEL_VALUE);
#endif

	RFMC->XO_TEST = rfmc_xo;
#endif
	/* NBU interface Interrupt */
	IRQ_CONNECT(NBU_RX_IRQ_N, NBU_RX_IRQ_P, nbu_handler, 0, 0);

#if DT_INST_IRQ_HAS_NAME(0, wakeup_int)
	/* Wake up done interrupt */
	IRQ_CONNECT(NBU_WAKE_UP_IRQ_N, NBU_WAKE_UP_IRQ_P, nbu_wakeup_done_handler, 0, 0);
#endif
#if (DT_INST_PROP(0, wakeup_source)) && CONFIG_PM
#if DT_INST_NODE_HAS_PROP(0, wakeup_ctrls)
	{
		const struct wuc_dt_spec wuc = WUC_DT_SPEC_INST_GET(0);
		int ret = wuc_enable_wakeup_source_dt(&wuc);

		if (ret != 0) {
			LOG_ERR("nbu: failed to enable wuc wakeup source (%d)", ret);
			return;
		}
	}
#else
	NXP_ENABLE_WAKEUP_SIGNAL(NBU_RX_IRQ_N);
#endif
#endif
#if DT_INST_NODE_HAS_PROP(0, pinctrl_0)
	/* NBU HDI pin configuration */
	const struct pinctrl_dev_config *pincfg = PINCTRL_DT_DEV_CONFIG_GET(DT_DRV_INST(0));
	(void)pinctrl_apply_state(pincfg, PINCTRL_STATE_DEFAULT);
#endif
#if defined(CONFIG_SOC_VENDOR_NXP_NBU_DEBUG)
	nbu_dbg_init();
#endif
}

#if DT_INST_NODE_HAS_PROP(0, nvmem_cells) && defined(CONFIG_NVMEM_FLASH)
/*
 * The factory 32 MHz crystal trim lives in a non-volatile memory which is only readable once
 * its provider is initialized. The rfmc-xo-cdac value from the devicetree, if any, is applied
 * by nxp_nbu_init() and refined here, at POST_KERNEL, when a valid trim is available. This
 * requires the flash driver, hence CONFIG_FLASH, to be enabled by the application.
 */
/* Bit 7 of the stored byte flags the trim as valid, the CDAC value is in the low bits */
#define NBU_XO_CDAC_TRIM_VALID 0x80U
#define NBU_XO_CDAC_TRIM_MAX   (RFMC_XO_TEST_CDAC_MASK >> RFMC_XO_TEST_CDAC_SHIFT)

BUILD_ASSERT(NBU_XO_CDAC_TRIM_MAX < NBU_XO_CDAC_TRIM_VALID,
	     "The CDAC field must not overlap the trim valid flag");

#if defined(CONFIG_FLASH_INIT_PRIORITY)
BUILD_ASSERT(CONFIG_NXP_NBU_IFR_TRIM_INIT_PRIORITY > CONFIG_FLASH_INIT_PRIORITY,
	     "The XTAL32M trim must be applied after the flash driver is initialized");
#endif

static int nxp_nbu_xtal32m_ifr_trim(void)
{
	static const struct nvmem_cell trim_cell = NVMEM_CELL_GET_BY_IDX(DT_DRV_INST(0), 0);
	uint8_t raw;
	uint32_t trim;
	uint32_t rfmc_xo;
	int ret;

	ret = nvmem_cell_read(&trim_cell, &raw, 0, sizeof(raw));
	if (ret < 0) {
		LOG_DBG("XTAL32M trim not readable (%d), keeping default", ret);
		return 0;
	}

	if (raw == 0xFFU) {
		LOG_DBG("XTAL32M trim not provisioned, keeping default");
		return 0;
	}

	if ((raw & NBU_XO_CDAC_TRIM_VALID) == 0U) {
		LOG_DBG("XTAL32M trim 0x%02x not valid, keeping default", raw);
		return 0;
	}

	/* 0 is a valid CDAC value */
	trim = (uint32_t)raw & ~NBU_XO_CDAC_TRIM_VALID;
	if (trim > NBU_XO_CDAC_TRIM_MAX) {
		LOG_DBG("XTAL32M trim 0x%02x out of range, keeping default", raw);
		return 0;
	}

	rfmc_xo = RFMC->XO_TEST;
	rfmc_xo &= ~(RFMC_XO_TEST_CDAC_MASK);
	rfmc_xo |= RFMC_XO_TEST_CDAC(trim);
	RFMC->XO_TEST = rfmc_xo;

	LOG_DBG("XTAL32M trim 0x%02x applied (CDAC %u)", raw, trim);

	return 0;
}

SYS_INIT(nxp_nbu_xtal32m_ifr_trim, POST_KERNEL, CONFIG_NXP_NBU_IFR_TRIM_INIT_PRIORITY);
#endif /* nvmem-cells && CONFIG_NVMEM_FLASH */

#if defined(CONFIG_SOC_VENDOR_NXP_NBU_DEBUG)
/* -------------------------------------------------------------------------- */
/*                               NBU debug service                            */
/* -------------------------------------------------------------------------- */

/*
 * Host side glue for the connectivity framework NBU debug service
 * (services/DBG/nbu_dbg). The idle thread calls the framework
 * NBUDBG_StateCheck() directly (z_arm_on_enter_cpu_idle() /
 * pm_policy_next_state()) and the
 * nbu_debug_struct_t analysis is logged when the NBU reports a fault,
 * an assert or a warning, using Zephyr logging.
 */

static void nbu_dbg_log_cfsr_bits(uint32_t cfsr, const struct nbu_dbg_cfsr_bit *bits, size_t n)
{
	for (size_t i = 0U; i < n; i++) {
		if ((cfsr & bits[i].mask) != 0U) {
			LOG_ERR("    - %s", bits[i].name);
			LOG_ERR("      Cause: %s", bits[i].cause);
		}
	}
}

static void nbu_dbg_log_fault_status(const reg_info_t *regs)
{
	uint32_t cfsr = regs->cfsr;

	LOG_ERR("Fault Status Analysis:");
	LOG_ERR("  CFSR (Configurable Fault Status): 0x%08x", cfsr);

	if (cfsr == 0U) {
		LOG_ERR("  No fault status flags set in CFSR");
		return;
	}

	if ((cfsr & SCB_CFSR_MEMFAULTSR_Msk) != 0U) {
		LOG_ERR("  Memory Management Faults Detected:");
		nbu_dbg_log_cfsr_bits(cfsr, nbu_dbg_mmfsr_bits, ARRAY_SIZE(nbu_dbg_mmfsr_bits));
		if ((cfsr & SCB_CFSR_MMARVALID_Msk) != 0U) {
			LOG_ERR("    Faulting Address (MMFAR): 0x%08x", regs->xfar.mmfar);
		}
	}

	if ((cfsr & SCB_CFSR_BUSFAULTSR_Msk) != 0U) {
		LOG_ERR("  Bus Faults Detected:");
		nbu_dbg_log_cfsr_bits(cfsr, nbu_dbg_bfsr_bits, ARRAY_SIZE(nbu_dbg_bfsr_bits));
		if ((cfsr & SCB_CFSR_BFARVALID_Msk) != 0U) {
			LOG_ERR("    Faulting Address (BFAR): 0x%08x", regs->xfar.bfar);
		}
	}

	if ((cfsr & SCB_CFSR_USGFAULTSR_Msk) != 0U) {
		LOG_ERR("  Usage Faults Detected:");
		nbu_dbg_log_cfsr_bits(cfsr, nbu_dbg_ufsr_bits, ARRAY_SIZE(nbu_dbg_ufsr_bits));
	}
}

/*
 * Raw dump framed with start/end markers so that the console log can be
 * parsed offline.
 */
static void nbu_dbg_log_raw(const char *label, const char *start_marker, const char *end_marker,
			    const uint8_t *data, size_t size)
{
	LOG_ERR("%s (Raw - %u bytes):", label, (unsigned int)size);
	LOG_ERR("%s", start_marker);

	for (size_t off = 0U; off < size; off += 16U) {
		char line[16U * 3U + 1U];
		size_t n = MIN(16U, size - off);
		size_t pos = 0U;

		for (size_t i = 0U; i < n; i++) {
			pos += snprintk(&line[pos], sizeof(line) - pos, "%02X ", data[off + i]);
		}
		LOG_ERR("%04X: %s", (unsigned int)off, line);
	}

	LOG_ERR("%s", end_marker);
}

/*
 * Log the analysis of the NBU debug structure.
 *
 * fault: an NBU fault or assert was reported (fault/assert analysis).
 * warning: new NBU warnings were reported (warning circular table).
 * dump_ble: also dump the raw BLE debug data.
 */
static void nbu_dbg_log_struct(const nbu_debug_struct_t *dbg, bool fault, bool warning,
			       bool dump_ble)
{
	const nbu_dbg_info_t *info = &dbg->nbu_dbg_info;
	const reg_info_t *regs = &info->u.reg_info;

	LOG_ERR("NBU Debug version: 0x%04x", dbg->version);
	if (dbg->version != (uint16_t)NBUDBG_VERSION) {
		LOG_WRN("!! Host Debug version 0x%04x != NBU debug version 0x%04x !!",
			(uint16_t)NBUDBG_VERSION, dbg->version);
		LOG_WRN("!! The following analysis may be incorrect !!");
	}

	if (warning) {
		LOG_WRN("=== Warning Circular Table ===");
		for (uint8_t i = 0U; i < NBUDBG_MAX_NB_WARNINGS; i++) {
			LOG_WRN("%s%u", (i == info->warning_index) ? "->" : "  ",
				info->warnings[i]);
		}
	}

	if (fault) {
		LOG_ERR("=== NBU Fault/Assert Analysis ===");

		if (info->exception_id == NBUDBG_EXCEPTION_ID_FOR_ASSERT_MAGIC) {
			LOG_ERR("NBU Assert Detected");
			LOG_ERR("  Line: %u", info->u.assert_info.line);
			LOG_ERR("  File name: %.*s", NBUDBG_ASSERT_FILE_NAME_SIZE,
				info->u.assert_info.file_name);
		} else {
			LOG_ERR("NBU Fault Detected");
			LOG_ERR("Exception Information:");
			LOG_ERR("  Exception ID: 0x%08x", info->exception_id);
			LOG_ERR("  NBU SHA1    : 0x%08x", info->nbu_sha1);

			LOG_ERR("Processor State:");
			LOG_ERR("  PC  (Program Counter) : 0x%08x", regs->pc);
			LOG_ERR("  LR  (Link Register)   : 0x%08x", regs->lr);
			LOG_ERR("  SP  (Stack Pointer)   : 0x%08x", regs->sp);
			LOG_ERR("  PSR (Program Status)  : 0x%08x", regs->psr);

			LOG_ERR("General Purpose Registers:");
			LOG_ERR("  R0:  0x%08x  R1:  0x%08x  R2:  0x%08x  R3:  0x%08x", regs->r0,
				regs->r1, regs->r2, regs->r3);
			LOG_ERR("  R4:  0x%08x  R5:  0x%08x  R6:  0x%08x  R7:  0x%08x", regs->r4,
				regs->r5, regs->r6, regs->r7);
			LOG_ERR("  R8:  0x%08x  R9:  0x%08x  R10: 0x%08x  R11: 0x%08x", regs->r8,
				regs->r9, regs->r10, regs->r11);
			LOG_ERR("  R12: 0x%08x", regs->r12);

			nbu_dbg_log_fault_status(regs);
		}

		LOG_ERR("Execution Context:");
		if (NBUDBG_IS_HANDLER_MODE(info->execution_context.u.handler_irq)) {
			LOG_ERR("  Mode: Handler Mode (Interrupt Context)");
			LOG_ERR("  IRQ Number: %u",
				NBUDBG_GET_IRQ_NUMBER(info->execution_context.u.handler_irq));
		} else {
			LOG_ERR("  Mode: Thread Mode");
			LOG_ERR("  Thread Address: 0x%08x",
				info->execution_context.u.thread_info.thread_addr);
			LOG_ERR("  Thread Name: %.8s",
				info->execution_context.u.thread_info.thread_name);
		}

		LOG_ERR("=== End of NBU Fault/Assert Analysis ===");
	}

	if (dump_ble) {
		nbu_dbg_log_raw("BLE Debug Data", "DBG_BLE_START", "DBG_BLE_END", dbg->dbg_ble,
				NBUDBG_BLE_STRUCT_SIZE);
	}
}

/*
 * Report work item, run by the system workqueue (thread context): read the
 * debug structure and log its analysis.
 */
static void nbu_dbg_report_work_handler(struct k_work *work)
{
	static nbu_debug_struct_t dbg;
	atomic_val_t warn_count;
	bool fault;

	ARG_UNUSED(work);

	warn_count = atomic_clear(&nbu_dbg_pending_warnings);
	fault = atomic_clear(&nbu_dbg_pending_fault) != 0;

	if (atomic_clear(&nbu_dbg_pending_stall) != 0) {
		LOG_ERR("NBU stall detected (no handcheck update)");
		(void)NBUDBG_SendStallEvent();
		fault = true;
	}

	if (!fault && (warn_count == 0)) {
		return;
	}

	if (warn_count > 0) {
		LOG_WRN("%u new NBU warning(s)", (unsigned int)warn_count);
	}

	/*
	 * Framework dump: wakes the NBU domain (OSA mutex, thread context
	 * only), optionally sends the HCI vendor events, copies the struct.
	 */
	(void)NBUDBG_StructDump(&dbg);
	nbu_dbg_log_struct(&dbg, fault, warn_count > 0, fault);
}

static K_WORK_DELAYABLE_DEFINE(nbu_dbg_report_work, nbu_dbg_report_work_handler);

/*
 * Framework NBUDBG_StateCheck() notification callback, run synchronously from
 * the idle path (IRQs locked): latches the events and defers the report to
 * the work item. The framework reports a fault and a stall only once; new
 * warnings are reported each time they are raised.
 *
 * The work item is scheduled one tick ahead rather than submitted at once:
 * the expiry then runs from the timer ISR, whose exit switches to the
 * workqueue thread, while an immediate submit from the idle thread with IRQs
 * locked would only run at the next unrelated interrupt.
 */
static void nbu_dbg_notification_cb(const nbu_dbg_context_t *nbu_event)
{
	if (nbu_event->nbu_warning_count > 0U) {
		(void)atomic_add(&nbu_dbg_pending_warnings, nbu_event->nbu_warning_count);
	}

	if (nbu_event->nbu_error_count > 0U) {
		(void)atomic_set(&nbu_dbg_pending_fault, 1);
	}

	if (nbu_event->nbu_is_halted > 0U) {
		(void)atomic_set(&nbu_dbg_pending_stall, 1);
	}

	(void)k_work_schedule(&nbu_dbg_report_work, K_TICKS(1));
}

/* Register the framework notification callback, called by nxp_nbu_init(). */
static void nbu_dbg_init(void)
{
	NBUDBG_RegisterNbuDebugNotificationCb(nbu_dbg_notification_cb);
}

bool nxp_nbu_dbg_report_pending(void)
{
	return k_work_delayable_is_pending(&nbu_dbg_report_work);
}

#endif /* CONFIG_SOC_VENDOR_NXP_NBU_DEBUG */
