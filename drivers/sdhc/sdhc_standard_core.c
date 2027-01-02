/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 * SPDX-FileCopyrightText: Copyright 2026, Analog Devices Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/cache.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sd/sd_spec.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#ifdef CONFIG_MMU
#include <zephyr/kernel/internal/mm.h>
#endif

#include "sdhc_standard_core.h"

LOG_MODULE_REGISTER(sdhc_standard, CONFIG_SDHC_LOG_LEVEL);

uint8_t sdhc_standard_read8(const struct device *dev, uint32_t reg)
{
	__ASSERT_NO_MSG(dev != NULL);

	mem_addr_t base;
	uint32_t reg_byte_offset = reg % 4;
	uint32_t reg_addr = reg - reg_byte_offset;
	uint32_t reg_value;

#ifdef CONFIG_SDHC_STANDARD_CORE_IO_ACCESSORS
	const struct sdhc_standard_host_common_config *cfg = DEV_CFG(dev);

	if (cfg->ops != NULL && cfg->ops->read8 != NULL) {
		return cfg->ops->read8(dev, reg);
	}
#endif
	base = SDHC_STANDARD_DEV_MMIO_GET(dev);
	reg_value = sys_read32(base + reg_addr);
	reg_value = (reg_value >> (8 * reg_byte_offset)) & 0x000000ff;

	return reg_value;
}

void sdhc_standard_write8(const struct device *dev, uint32_t reg, uint8_t value)
{
	__ASSERT_NO_MSG(dev != NULL);

	mem_addr_t base;
	uint32_t reg_byte_offset = reg % 4;
	uint32_t reg_addr = reg - reg_byte_offset;
	uint32_t reg_value;

#ifdef CONFIG_SDHC_STANDARD_CORE_IO_ACCESSORS
	const struct sdhc_standard_host_common_config *cfg = DEV_CFG(dev);

	if (cfg->ops != NULL && cfg->ops->write8 != NULL) {
		cfg->ops->write8(dev, reg, value);
		return;
	}
#endif
	base = SDHC_STANDARD_DEV_MMIO_GET(dev);
	reg_value = sys_read32(base + reg_addr);
	reg_value &= ~(0x000000ffU << (8U * reg_byte_offset));
	reg_value |= ((uint32_t)value << (8U * reg_byte_offset));
	sys_write32(reg_value, base + reg_addr);
}

uint16_t sdhc_standard_read16(const struct device *dev, uint32_t reg)
{
	__ASSERT_NO_MSG(dev != NULL);

	mem_addr_t base;
	uint32_t reg_byte_offset = reg % 4;
	uint32_t reg_addr = reg - reg_byte_offset;
	uint32_t reg_value;

#ifdef CONFIG_SDHC_STANDARD_CORE_IO_ACCESSORS
	const struct sdhc_standard_host_common_config *cfg = DEV_CFG(dev);

	if (cfg->ops != NULL && cfg->ops->read16 != NULL) {
		return cfg->ops->read16(dev, reg);
	}
#endif
	base = SDHC_STANDARD_DEV_MMIO_GET(dev);
	reg_value = sys_read32(base + reg_addr);
	reg_value = (reg_value >> (8 * reg_byte_offset)) & 0x0000ffff;

	return reg_value;
}

void sdhc_standard_write16(const struct device *dev, uint32_t reg, uint16_t value)
{
	__ASSERT_NO_MSG(dev != NULL);

	mem_addr_t base;
	uint32_t reg_byte_offset = reg % 4;
	uint32_t reg_addr = reg - reg_byte_offset;
	uint32_t reg_value;

#ifdef CONFIG_SDHC_STANDARD_CORE_IO_ACCESSORS
	const struct sdhc_standard_host_common_config *cfg = DEV_CFG(dev);

	if (cfg->ops != NULL && cfg->ops->write16 != NULL) {
		cfg->ops->write16(dev, reg, value);
		return;
	}
#endif
	base = SDHC_STANDARD_DEV_MMIO_GET(dev);
	reg_value = sys_read32(base + reg_addr);
	reg_value &= ~(0x0000ffffU << (8U * reg_byte_offset));
	reg_value |= ((uint32_t)value << (8U * reg_byte_offset));
	sys_write32(reg_value, base + reg_addr);
}

uint32_t sdhc_standard_read32(const struct device *dev, uint32_t reg)
{
	__ASSERT_NO_MSG(dev != NULL);

	mem_addr_t base;

#ifdef CONFIG_SDHC_STANDARD_CORE_IO_ACCESSORS
	const struct sdhc_standard_host_common_config *cfg = DEV_CFG(dev);

	if (cfg->ops != NULL && cfg->ops->read32 != NULL) {
		return cfg->ops->read32(dev, reg);
	}
#endif
	base = SDHC_STANDARD_DEV_MMIO_GET(dev);
	return sys_read32(base + reg);
}

void sdhc_standard_write32(const struct device *dev, uint32_t reg, uint32_t value)
{
	__ASSERT_NO_MSG(dev != NULL);

	mem_addr_t base;

#ifdef CONFIG_SDHC_STANDARD_CORE_IO_ACCESSORS
	const struct sdhc_standard_host_common_config *cfg = DEV_CFG(dev);

	if (cfg->ops != NULL && cfg->ops->write32 != NULL) {
		cfg->ops->write32(dev, reg, value);
		return;
	}
#endif
	base = SDHC_STANDARD_DEV_MMIO_GET(dev);
	sys_write32(value, base + reg);
}

uint64_t sdhc_standard_read64(const struct device *dev, uint32_t reg)
{
	__ASSERT_NO_MSG(dev != NULL);

	mem_addr_t base;
	uint32_t lo;
	uint32_t hi;

#ifdef CONFIG_SDHC_STANDARD_CORE_IO_ACCESSORS
	const struct sdhc_standard_host_common_config *cfg = DEV_CFG(dev);

	if (cfg->ops != NULL && cfg->ops->read64 != NULL) {
		return cfg->ops->read64(dev, reg);
	}
#endif
	base = SDHC_STANDARD_DEV_MMIO_GET(dev);
	lo = sys_read32(base + reg);
	hi = sys_read32(base + reg + 4);
	return (((uint64_t)hi << 32) | lo);
}

void sdhc_standard_write64(const struct device *dev, uint32_t reg, uint64_t value)
{
	__ASSERT_NO_MSG(dev != NULL);

	mem_addr_t base;

#ifdef CONFIG_SDHC_STANDARD_CORE_IO_ACCESSORS
	const struct sdhc_standard_host_common_config *cfg = DEV_CFG(dev);

	if (cfg->ops != NULL && cfg->ops->write64 != NULL) {
		cfg->ops->write64(dev, reg, value);
		return;
	}
#endif
	base = SDHC_STANDARD_DEV_MMIO_GET(dev);
	sys_write32(value & 0xffffffff, base + reg);
	sys_write32((value >> 32) & 0xffffffff, base + reg + 4);
}

void sdhc_standard_capabilities_init(const struct device *dev)
{
	__ASSERT_NO_MSG(dev != NULL);

	const struct sdhc_standard_host_common_config *cfg = DEV_CFG(dev);
	struct sdhc_standard_host_common_data *data = DEV_DATA(dev);
	struct sdhc_host_caps *caps = &data->props.host_caps;
	uint64_t val = sdhc_standard_read64(dev, SDHC_REG_CAPABILITIES);

	LOG_DBG("SDHC standard capabilities: 0x%016" PRIx64, val);

	caps->timeout_clk_freq = (val & SDHC_REG_CAPABILITIES_TCF_MASK);
	caps->timeout_clk_unit = (val & SDHC_REG_CAPABILITIES_TCU_MASK) != 0 ? 1 : 0;
	caps->sd_base_clk =
		(val & SDHC_REG_CAPABILITIES_BCF_MASK) >> SDHC_REG_CAPABILITIES_BCF_SHIFT;
	caps->max_blk_len =
		(val & SDHC_REG_CAPABILITIES_MBL_MASK) >> SDHC_REG_CAPABILITIES_MBL_SHIFT;
	caps->bus_8_bit_support = (val & SDHC_REG_CAPABILITIES_8B_MASK) != 0 ? 1 : 0;
	caps->adma_2_support = (val & SDHC_REG_CAPABILITIES_ADMA2_MASK) != 0 ? 1 : 0;
	caps->high_spd_support = (val & SDHC_REG_CAPABILITIES_HSS_MASK) != 0 ? 1 : 0;
	caps->sdma_support = (val & SDHC_REG_CAPABILITIES_SDMA_MASK) != 0 ? 1 : 0;
	caps->suspend_res_support = (val & SDHC_REG_CAPABILITIES_SRS_MASK) != 0 ? 1 : 0;
	caps->vol_330_support = (val & SDHC_REG_CAPABILITIES_VS33_MASK) != 0 ? 1 : 0;
	caps->vol_300_support = (val & SDHC_REG_CAPABILITIES_VS30_MASK) != 0 ? 1 : 0;
	caps->vol_180_support = (val & SDHC_REG_CAPABILITIES_VS18_MASK) != 0 ? 1 : 0;
	caps->address_64_bit_support_v4 = 0; /* Not supported in SDHC Specification v3.00 */
	caps->address_64_bit_support_v3 = (val & SDHC_REG_CAPABILITIES_64B_MASK) != 0 ? 1 : 0;
	caps->sdio_async_interrupt_support = (val & SDHC_REG_CAPABILITIES_AIS_MASK) != 0 ? 1 : 0;
	caps->slot_type = (val & SDHC_REG_CAPABILITIES_ST_MASK) >> SDHC_REG_CAPABILITIES_ST_SHIFT;
	caps->sdr50_support = (val & SDHC_REG_CAPABILITIES_SDR50_MASK) != 0 ? 1 : 0;
	caps->sdr104_support = (val & SDHC_REG_CAPABILITIES_SDR104_MASK) != 0 ? 1 : 0;
	caps->ddr50_support = (val & SDHC_REG_CAPABILITIES_DDR50_MASK) != 0 ? 1 : 0;
	caps->uhs_2_support = 0; /* Not supported in SDHC Specification v3.00 */
	caps->drv_type_a_support = (val & SDHC_REG_CAPABILITIES_DTA_MASK) != 0 ? 1 : 0;
	caps->drv_type_c_support = (val & SDHC_REG_CAPABILITIES_DTC_MASK) != 0 ? 1 : 0;
	caps->drv_type_d_support = (val & SDHC_REG_CAPABILITIES_DTD_MASK) != 0 ? 1 : 0;
	caps->retune_timer_count =
		(val & SDHC_REG_CAPABILITIES_TCRT_MASK) >> SDHC_REG_CAPABILITIES_TCRT_SHIFT;
	caps->sdr50_needs_tuning = (val & SDHC_REG_CAPABILITIES_UTSDR50_MASK) != 0 ? 1 : 0;
	caps->retuning_mode =
		(val & SDHC_REG_CAPABILITIES_RTM_MASK) >> SDHC_REG_CAPABILITIES_RTM_SHIFT;
	caps->clk_multiplier =
		(val & SDHC_REG_CAPABILITIES_CM_MASK) >> SDHC_REG_CAPABILITIES_CM_SHIFT;
	caps->adma3_support = 0; /* Not supported in SDHC Specification v3.00 */
	caps->vdd2_180_support = 0; /* Not supported in SDHC Specification v3.00 */

	sdhc_common_dt_props_restrict(&data->props, &cfg->common);
}

void sdhc_standard_host_init(const struct device *dev)
{
	const struct sdhc_standard_host_common_config *cfg = DEV_CFG(dev);
	struct sdhc_standard_host_common_data *data = DEV_DATA(dev);

	DEVICE_MMIO_NAMED_MAP(dev, sdhc_base, K_MEM_CACHE_NONE);

	/* Device tree properties init */
	sdhc_common_dt_props_init(&data->props, &cfg->common);

	/* Host capabilities init */
	sdhc_standard_capabilities_init(dev);
}

/* Timeout of a software reset, in milliseconds */
#define SDHC_STANDARD_RESET_TIMEOUT_MS 100U
/* Timeout for a transaction on the SD bus to end before stopping the SD clock, in milliseconds */
#define SDHC_STANDARD_IDLE_TIMEOUT_MS 100
/* Regulator settling time of the Signal Voltage Switch Procedure, in milliseconds */
#define SDHC_STANDARD_VOLTAGE_SWITCH_DELAY_MS 5
/* Timeout of the Sampling Clock Tuning Procedure, in milliseconds */
#define SDHC_STANDARD_TUNING_TIMEOUT_MS 150
/* Largest Timer Count for Re-Tuning, 2^(n - 1) seconds */
#define SDHC_STANDARD_RETUNE_TIMER_MAX 0xbU
/* Timeout of an abort command, in milliseconds */
#define SDHC_STANDARD_ABORT_TIMEOUT_MS 100
/* Time for the DAT lines to be released after an abort command, in microseconds */
#define SDHC_STANDARD_ABORT_DAT_DELAY_US 50U
/* Interval of interrupt status polls, in microseconds */
#define SDHC_STANDARD_POLL_INTERVAL_US 10U
/* Largest count of the 16-bit Block Count register */
#define SDHC_STANDARD_MAX_BLOCKS UINT16_MAX
/* Base of the data timeout counter: TMCLK * 2^13 */
#define SDHC_STANDARD_TIMEOUT_BASE_SHIFT 13U

/* Interrupt statuses used to run transactions, combined layout */
#define SDHC_STANDARD_INT_ERRORS                                                                   \
	SDHC_INT_STAT_ERROR(SDHC_REG_ERROR_INT_STAT_CMD_LINE_MASK |                                \
			    SDHC_REG_ERROR_INT_STAT_DAT_LINE_MASK |                                \
			    SDHC_REG_ERROR_INT_STAT_AUTO_CMD | SDHC_REG_ERROR_INT_STAT_ADMA)
#define SDHC_STANDARD_INT_TRANSFER                                                                 \
	(SDHC_REG_NORMAL_INT_STAT_CMD_COMPLETE | SDHC_REG_NORMAL_INT_STAT_TRANSFER_COMPLETE |      \
	 SDHC_REG_NORMAL_INT_STAT_BUF_WRITE_READY | SDHC_REG_NORMAL_INT_STAT_BUF_READ_READY |      \
	 SDHC_STANDARD_INT_ERRORS)
#define SDHC_STANDARD_INT_CARD_DETECT                                                              \
	(SDHC_REG_NORMAL_INT_STAT_CARD_INSERTION | SDHC_REG_NORMAL_INT_STAT_CARD_REMOVAL)
#define SDHC_STANDARD_INT_SOURCES (SDHC_INT_SDIO | SDHC_INT_INSERTED | SDHC_INT_REMOVED)

static k_timeout_t sdhc_standard_timeout(int timeout_ms)
{
	return (timeout_ms == SDHC_TIMEOUT_FOREVER) ? K_FOREVER : K_MSEC(timeout_ms);
}

/* Write the interrupt status enable shadow to the controller. Call with irq_lock held. */
static void sdhc_standard_irq_enable_apply(const struct device *dev)
{
	struct sdhc_standard_host_common_data *data = DEV_DATA(dev);

	sdhc_standard_write32(dev, SDHC_REG_NORMAL_INT_STAT_EN, data->irq_enable);
	sdhc_standard_write32(dev, SDHC_REG_NORMAL_INT_SIG_EN,
			      data->polling ? 0U : data->irq_enable);
}

void sdhc_standard_isr(const struct device *dev)
{
	struct sdhc_standard_host_common_data *data = DEV_DATA(dev);
	sdhc_interrupt_cb_t callback;
	void *user_data;
	int reason = 0;
	uint32_t status;
	k_spinlock_key_t key = k_spin_lock(&data->irq_lock);

	status = sdhc_standard_read32(dev, SDHC_REG_NORMAL_INT_STAT) & data->irq_enable;
	if (status == 0U) {
		k_spin_unlock(&data->irq_lock, key);
		return;
	}

	/*
	 * Card Interrupt is not cleared by writing 1: it stays set until the card function
	 * is serviced, so stop it with its status enable.
	 */
	sdhc_standard_write32(dev, SDHC_REG_NORMAL_INT_STAT,
			      status & ~SDHC_REG_NORMAL_INT_STAT_CARD);
	if ((status & SDHC_REG_NORMAL_INT_STAT_CARD) != 0U) {
		data->irq_enable &= ~SDHC_REG_NORMAL_INT_STAT_CARD;
		sdhc_standard_irq_enable_apply(dev);
		reason |= SDHC_INT_SDIO;
	}

	if ((status & SDHC_STANDARD_INT_CARD_DETECT) != 0U) {
		/* SD Card Detection: Card Inserted tells insertion from removal */
		if ((sdhc_standard_read32(dev, SDHC_REG_PRESENT_STATE) &
		     SDHC_REG_PRESENT_STATE_CARD_INSERTED) != 0U) {
			reason |= SDHC_INT_INSERTED;
		} else {
			reason |= SDHC_INT_REMOVED;
		}
	}

	data->irq_status |= status & SDHC_STANDARD_INT_TRANSFER;
	reason &= data->callback_sources;
	callback = data->callback;
	user_data = data->callback_user_data;
	k_spin_unlock(&data->irq_lock, key);

	if ((status & SDHC_STANDARD_INT_TRANSFER) != 0U) {
		k_sem_give(&data->irq_sem);
	}

	if ((callback != NULL) && (reason != 0)) {
		callback(dev, reason, user_data);
	}
}

/* Discard the interrupt statuses of the previous transaction */
static void sdhc_standard_irq_status_clear(const struct device *dev)
{
	struct sdhc_standard_host_common_data *data = DEV_DATA(dev);
	k_spinlock_key_t key = k_spin_lock(&data->irq_lock);

	sdhc_standard_write32(dev, SDHC_REG_NORMAL_INT_STAT, SDHC_STANDARD_INT_TRANSFER);
	data->irq_status = 0U;
	k_spin_unlock(&data->irq_lock, key);
	k_sem_reset(&data->irq_sem);
}

static int sdhc_standard_error_to_errno(uint16_t error)
{
	if ((error & (SDHC_REG_ERROR_INT_STAT_CMD_TIMEOUT |
		      SDHC_REG_ERROR_INT_STAT_DATA_TIMEOUT)) != 0U) {
		return -ETIMEDOUT;
	}

	return -EIO;
}

/*
 * Wait for one of the normal interrupts in mask. Error interrupts end the wait: their Error
 * Interrupt Status bits are stored in error.
 */
static int sdhc_standard_irq_wait(const struct device *dev, uint32_t mask, k_timepoint_t end,
				  uint16_t *error)
{
	struct sdhc_standard_host_common_data *data = DEV_DATA(dev);
	k_spinlock_key_t key;
	uint32_t status;

	while (true) {
		if (data->polling) {
			sdhc_standard_isr(dev);
		}

		key = k_spin_lock(&data->irq_lock);
		status = data->irq_status & (mask | SDHC_STANDARD_INT_ERRORS);
		data->irq_status &= ~status;
		k_spin_unlock(&data->irq_lock, key);

		if ((status & SDHC_STANDARD_INT_ERRORS) != 0U) {
			*error = (uint16_t)(status >> SDHC_INT_STAT_ERROR_SHIFT);
			return sdhc_standard_error_to_errno(*error);
		}

		if (status != 0U) {
			return 0;
		}

		if (sys_timepoint_expired(end)) {
			return -ETIMEDOUT;
		}

		if (data->polling) {
			k_busy_wait(SDHC_STANDARD_POLL_INTERVAL_US);
		} else {
			(void)k_sem_take(&data->irq_sem, sys_timepoint_timeout(end));
		}
	}
}

int sdhc_standard_sw_reset(const struct device *dev, uint8_t mask)
{
	sdhc_standard_write8(dev, SDHC_REG_SW_RESET, mask);

	if (!WAIT_FOR((sdhc_standard_read8(dev, SDHC_REG_SW_RESET) & mask) == 0U,
		      SDHC_STANDARD_RESET_TIMEOUT_MS * USEC_PER_MSEC, k_busy_wait(10U))) {
		LOG_ERR("Software reset 0x%02x timed out", mask);
		return -ETIMEDOUT;
	}

	return 0;
}

static int sdhc_standard_reset_mask(const struct device *dev, uint8_t mask)
{
#ifdef CONFIG_SDHC_STANDARD_CORE_HOST_OPS
	const struct sdhc_standard_host_common_config *cfg = DEV_CFG(dev);

	if ((cfg->ops != NULL) && (cfg->ops->reset != NULL)) {
		return cfg->ops->reset(dev, mask);
	}
#endif

	return sdhc_standard_sw_reset(dev, mask);
}

int sdhc_standard_wait_inhibit(const struct device *dev, uint32_t mask, int timeout_ms)
{
	k_timepoint_t end = sys_timepoint_calc(sdhc_standard_timeout(timeout_ms));

	while ((sdhc_standard_read32(dev, SDHC_REG_PRESENT_STATE) & mask) != 0U) {
		if (sys_timepoint_expired(end)) {
			return -EBUSY;
		}
		k_busy_wait(SDHC_STANDARD_POLL_INTERVAL_US);
	}

	return 0;
}

uint32_t sdhc_standard_base_clock_get(const struct device *dev)
{
	struct sdhc_standard_host_common_data *data = DEV_DATA(dev);

	if (data->base_clock_hz != 0U) {
		return data->base_clock_hz;
	}

	return MHZ(data->props.host_caps.sd_base_clk);
}

int sdhc_standard_clock_params_get(const struct device *dev, uint32_t hz, uint16_t *params)
{
	struct sdhc_standard_host_common_data *data = DEV_DATA(dev);
	uint16_t version = sdhc_standard_read16(dev, SDHC_REG_HOST_CTRL_VER) &
			   SDHC_REG_HOST_CTRL_VER_SPEC_MASK;
	uint32_t base = sdhc_standard_base_clock_get(dev);
	uint16_t generator = 0U;
	uint64_t select;

	if ((base == 0U) || (hz == 0U)) {
		return -ENOTSUP;
	}

	if (data->programmable_clock && (data->props.host_caps.clk_multiplier != 0U)) {
		/* Programmable Clock Mode: SD clock = base clock * M / (select + 1) */
		uint64_t multiplied = (uint64_t)base * (data->props.host_caps.clk_multiplier + 1U);

		select = DIV_ROUND_UP(multiplied, hz) - 1U;
		generator = SDHC_REG_CLOCK_CTRL_CLK_GEN_SEL;
		if (select > SDHC_CLOCK_DIV_MAX_10BIT) {
			return -ENOTSUP;
		}
	} else {
		/* SD clock = base clock / (2 * select), or the base clock when select is zero */
		select = (base <= hz) ? 0U : DIV_ROUND_UP((uint64_t)base, 2U * (uint64_t)hz);

		if (version >= SDHC_REG_HOST_CTRL_VER_SPEC_300) {
			if (select > SDHC_CLOCK_DIV_MAX_10BIT) {
				return -ENOTSUP;
			}
		} else {
			/* 8-bit Divided Clock Mode: only one bit of the field may be set */
			if (select > SDHC_CLOCK_DIV_MAX_8BIT) {
				return -ENOTSUP;
			}
			if ((select != 0U) && !is_power_of_two((unsigned int)select)) {
				select = BIT(find_msb_set((uint32_t)select));
			}
		}
	}

	*params = generator |
		  (uint16_t)(FIELD_PREP(SDHC_REG_CLOCK_CTRL_DIV_LO_MASK, select & 0xffU) |
			     FIELD_PREP(SDHC_REG_CLOCK_CTRL_DIV_HI_MASK, select >> 8));

	return 0;
}

static int sdhc_standard_clock_stable_wait(const struct device *dev)
{
	if (!WAIT_FOR((sdhc_standard_read16(dev, SDHC_REG_CLOCK_CTRL) &
		       SDHC_REG_CLOCK_CTRL_INT_CLK_STABLE) != 0U,
		      SDHC_CLOCK_STABLE_TIMEOUT_MS * USEC_PER_MSEC, k_busy_wait(10U))) {
		LOG_ERR("Internal clock not stable");
		return -ETIMEDOUT;
	}

	return 0;
}

int sdhc_standard_internal_clock_setup(const struct device *dev, uint16_t params)
{
	uint16_t clk = params & SDHC_REG_CLOCK_CTRL_PARAMS_MASK;
	int ret;

	/* (2) Set the clock parameters, (3) set Internal Clock Enable */
	sdhc_standard_write16(dev, SDHC_REG_CLOCK_CTRL, clk);
	clk |= SDHC_REG_CLOCK_CTRL_INT_CLK_EN;
	sdhc_standard_write16(dev, SDHC_REG_CLOCK_CTRL, clk);

	/* (4) Wait for Internal Clock Stable */
	ret = sdhc_standard_clock_stable_wait(dev);
	if (ret != 0) {
		return ret;
	}

	/* (5) Set PLL Enable; no effect on controllers that do not support it */
	clk |= SDHC_REG_CLOCK_CTRL_PLL;
	sdhc_standard_write16(dev, SDHC_REG_CLOCK_CTRL, clk);

	/* (6) Wait for the PLL to lock */
	return sdhc_standard_clock_stable_wait(dev);
}

void sdhc_standard_sd_clock_supply(const struct device *dev)
{
	sdhc_standard_write16(dev, SDHC_REG_CLOCK_CTRL,
			      sdhc_standard_read16(dev, SDHC_REG_CLOCK_CTRL) |
				      SDHC_REG_CLOCK_CTRL_SD_CLK_EN);
}

int sdhc_standard_sd_clock_stop(const struct device *dev)
{
	uint16_t clk = sdhc_standard_read16(dev, SDHC_REG_CLOCK_CTRL);
	int ret;

	if ((clk & SDHC_REG_CLOCK_CTRL_SD_CLK_EN) == 0U) {
		return 0;
	}

	/* SD Clock Enable shall not be cleared while a transaction is executing */
	ret = sdhc_standard_wait_inhibit(
		dev, SDHC_REG_PRESENT_STATE_CMD_INHIBIT | SDHC_REG_PRESENT_STATE_DAT_INHIBIT,
		SDHC_STANDARD_IDLE_TIMEOUT_MS);
	if (ret != 0) {
		return ret;
	}

	sdhc_standard_write16(dev, SDHC_REG_CLOCK_CTRL, clk & ~SDHC_REG_CLOCK_CTRL_SD_CLK_EN);

	return 0;
}

int sdhc_standard_clock_set(const struct device *dev, uint32_t hz)
{
	uint16_t params;
	uint16_t clk;
	int ret;

	if (hz == 0U) {
		return sdhc_standard_sd_clock_stop(dev);
	}

	ret = sdhc_standard_clock_params_get(dev, hz, &params);
	if (ret != 0) {
		return ret;
	}

	/* (1) Execute the SD Clock Stop Sequence */
	ret = sdhc_standard_sd_clock_stop(dev);
	if (ret != 0) {
		return ret;
	}

	clk = sdhc_standard_read16(dev, SDHC_REG_CLOCK_CTRL);
	if ((clk & SDHC_REG_CLOCK_CTRL_INT_CLK_EN) == 0U) {
		ret = sdhc_standard_internal_clock_setup(dev, params);
	} else {
		/* (2) Clear PLL Enable */
		clk &= ~SDHC_REG_CLOCK_CTRL_PLL;
		sdhc_standard_write16(dev, SDHC_REG_CLOCK_CTRL, clk);

		/* (3) Change the clock parameters */
		clk &= ~SDHC_REG_CLOCK_CTRL_PARAMS_MASK;
		clk |= params;
		sdhc_standard_write16(dev, SDHC_REG_CLOCK_CTRL, clk);

		/* (4) Set PLL Enable */
		clk |= SDHC_REG_CLOCK_CTRL_PLL;
		sdhc_standard_write16(dev, SDHC_REG_CLOCK_CTRL, clk);

		/* (5) Wait for Internal Clock Stable */
		ret = sdhc_standard_clock_stable_wait(dev);
	}
	if (ret != 0) {
		return ret;
	}

	sdhc_standard_sd_clock_supply(dev);

	return 0;
}

int sdhc_standard_power_on(const struct device *dev)
{
	const struct sdhc_host_caps *caps = &DEV_DATA(dev)->props.host_caps;
	uint8_t power;

	/* (1) Get the VDD1 voltage support bits */
	if (caps->vol_330_support != 0U) {
		power = SDHC_REG_POWER_CTRL_VOLT_330;
	} else if (caps->vol_300_support != 0U) {
		power = SDHC_REG_POWER_CTRL_VOLT_300;
	} else if (caps->vol_180_support != 0U) {
		power = SDHC_REG_POWER_CTRL_VOLT_180;
	} else {
		return -ENOTSUP;
	}

	/* (2) Set VDD1 Voltage Select, (3) set VDD1 Power On */
	sdhc_standard_write8(dev, SDHC_REG_POWER_CTRL, power);
	sdhc_standard_write8(dev, SDHC_REG_POWER_CTRL, power | SDHC_REG_POWER_CTRL_BUS_POWER);

	/* The controller keeps VDD1 Power On at zero when it cannot supply the voltage */
	if ((sdhc_standard_read8(dev, SDHC_REG_POWER_CTRL) & SDHC_REG_POWER_CTRL_BUS_POWER) == 0U) {
		return -EIO;
	}

	return 0;
}

void sdhc_standard_power_off(const struct device *dev)
{
	/* A card that is powered off cannot complete a transaction: stop the clock anyway */
	sdhc_standard_write16(dev, SDHC_REG_CLOCK_CTRL,
			      sdhc_standard_read16(dev, SDHC_REG_CLOCK_CTRL) &
				      ~SDHC_REG_CLOCK_CTRL_SD_CLK_EN);
	sdhc_standard_write8(dev, SDHC_REG_POWER_CTRL, 0U);
}

/* Write an 8-bit register with the interrupt statuses in mask disabled during the write */
static void sdhc_standard_write8_masked(const struct device *dev, uint32_t reg, uint8_t value,
					uint32_t mask)
{
	struct sdhc_standard_host_common_data *data = DEV_DATA(dev);
	k_spinlock_key_t key = k_spin_lock(&data->irq_lock);
	uint32_t enable = sdhc_standard_read32(dev, SDHC_REG_NORMAL_INT_STAT_EN);

	sdhc_standard_write32(dev, SDHC_REG_NORMAL_INT_STAT_EN, enable & ~mask);
	sdhc_standard_write8(dev, reg, value);
	sdhc_standard_write32(dev, SDHC_REG_NORMAL_INT_STAT_EN, enable);
	k_spin_unlock(&data->irq_lock, key);
}

int sdhc_standard_bus_width_set(const struct device *dev, enum sdhc_bus_width width)
{
	struct sdhc_standard_host_common_data *data = DEV_DATA(dev);
	uint8_t control;

	if (((width == SDHC_BUS_WIDTH8BIT) && (data->props.host_caps.bus_8_bit_support == 0U)) ||
	    ((width == SDHC_BUS_WIDTH4BIT) && !data->props.bus_4_bit_support)) {
		return -ENOTSUP;
	}

	control = sdhc_standard_read8(dev, SDHC_REG_HOST_CTRL1);
	control &= ~(SDHC_REG_HOST_CTRL1_4BIT_BUS | SDHC_REG_HOST_CTRL1_8BIT_BUS);
	switch (width) {
	case SDHC_BUS_WIDTH1BIT:
		break;
	case SDHC_BUS_WIDTH4BIT:
		control |= SDHC_REG_HOST_CTRL1_4BIT_BUS;
		break;
	case SDHC_BUS_WIDTH8BIT:
		control |= SDHC_REG_HOST_CTRL1_8BIT_BUS;
		break;
	default:
		return -ENOTSUP;
	}

	/* (1) Mask the card interrupt, (5) change the width, (8) unmask the card interrupt */
	sdhc_standard_write8_masked(dev, SDHC_REG_HOST_CTRL1, control,
				    SDHC_REG_NORMAL_INT_STAT_CARD);

	return 0;
}

void sdhc_standard_data_timeout_set(const struct device *dev, int timeout_ms)
{
	struct sdhc_standard_host_common_data *data = DEV_DATA(dev);
	const struct sdhc_host_caps *caps = &data->props.host_caps;
	uint32_t tmclk = data->timeout_clock_hz;
	uint8_t counter = SDHC_REG_TIMEOUT_CTRL_MAX;

	/* (1) Get the timeout clock */
	if (tmclk == 0U) {
		tmclk = (caps->timeout_clk_unit != 0U) ? MHZ(caps->timeout_clk_freq)
						       : KHZ(caps->timeout_clk_freq);
	}

	if ((tmclk != 0U) && (timeout_ms != SDHC_TIMEOUT_FOREVER)) {
		uint64_t cycles =
			DIV_ROUND_UP((uint64_t)tmclk * (uint32_t)timeout_ms, MSEC_PER_SEC);

		/* The timeout is TMCLK * 2^(13 + counter) */
		for (counter = 0U; counter < SDHC_REG_TIMEOUT_CTRL_MAX; counter++) {
			if (BIT64(SDHC_STANDARD_TIMEOUT_BASE_SHIFT + counter) >= cycles) {
				break;
			}
		}
	}

	/* (2) Set Data Timeout Counter Value with the Data Timeout Error status disabled */
	sdhc_standard_write8_masked(dev, SDHC_REG_TIMEOUT_CTRL, counter,
				    SDHC_INT_STAT_ERROR(SDHC_REG_ERROR_INT_STAT_DATA_TIMEOUT));

}

/* True if the host supports a bus speed mode that uses 1.8V signaling */
static bool sdhc_standard_has_1v8_mode(const struct sdhc_host_props *props)
{
	return (props->host_caps.sdr50_support != 0U) || (props->host_caps.sdr104_support != 0U) ||
	       (props->host_caps.ddr50_support != 0U) || props->hs200_support ||
	       props->hs400_support;
}

int sdhc_standard_signal_voltage_set(const struct device *dev, enum sd_voltage voltage)
{
	const struct sdhc_host_props *props = &DEV_DATA(dev)->props;
	uint16_t control = sdhc_standard_read16(dev, SDHC_REG_HOST_CTRL2);
	uint16_t clk = sdhc_standard_read16(dev, SDHC_REG_CLOCK_CTRL);
	bool v18;
	int ret;

	switch (voltage) {
	case SD_VOL_3_3_V:
	case SD_VOL_3_0_V:
		v18 = false;
		break;
	case SD_VOL_1_8_V:
		/* A host that supplies VDD1 at 1.8V only signals at 1.8V already */
		if ((props->host_caps.vol_330_support == 0U) &&
		    (props->host_caps.vol_300_support == 0U) &&
		    (props->host_caps.vol_180_support != 0U)) {
			return 0;
		}

		/* Switching down from a higher voltage requires a 1.8V bus speed mode */
		if (!sdhc_standard_has_1v8_mode(props)) {
			return -ENOTSUP;
		}
		v18 = true;
		break;
	default:
		return -ENOTSUP;
	}

	if (v18 == ((control & SDHC_REG_HOST_CTRL2_18V_SIG_EN) != 0U)) {
		return 0;
	}

	/* (4) Stop providing the SD clock */
	ret = sdhc_standard_sd_clock_stop(dev);
	if (ret != 0) {
		return ret;
	}

	/* (6) Change 1.8V Signaling Enable, (7) wait for the regulator */
	if (v18) {
		control |= SDHC_REG_HOST_CTRL2_18V_SIG_EN;
	} else {
		control &= ~SDHC_REG_HOST_CTRL2_18V_SIG_EN;
	}
	sdhc_standard_write16(dev, SDHC_REG_HOST_CTRL2, control);
	k_msleep(SDHC_STANDARD_VOLTAGE_SWITCH_DELAY_MS);

	/* (8) The controller reverts 1.8V Signaling Enable when the switch fails */
	control = sdhc_standard_read16(dev, SDHC_REG_HOST_CTRL2);
	if (v18 != ((control & SDHC_REG_HOST_CTRL2_18V_SIG_EN) != 0U)) {
		LOG_ERR("Signal voltage switch to %s failed", sd_voltage_str(voltage));
		/* Don't exit here, continue to provide the SD clock */
		ret = -EIO;
	}

	/* (9) Provide the SD clock */
	if ((clk & SDHC_REG_CLOCK_CTRL_SD_CLK_EN) != 0U) {
		sdhc_standard_sd_clock_supply(dev);
	}

	return ret;
}

int sdhc_standard_timing_set(const struct device *dev, enum sdhc_timing_mode timing)
{
	const struct sdhc_host_props *props = &DEV_DATA(dev)->props;
	const struct sdhc_host_caps *caps = &props->host_caps;
	uint16_t control2 = sdhc_standard_read16(dev, SDHC_REG_HOST_CTRL2);
	uint8_t control1 = sdhc_standard_read8(dev, SDHC_REG_HOST_CTRL1);
	bool supported = true;

	control1 &= ~SDHC_REG_HOST_CTRL1_HIGH_SPEED;
	control2 &= ~SDHC_REG_HOST_CTRL2_UHS_MASK;

	switch (timing) {
	case SDHC_TIMING_LEGACY:
	case SDHC_TIMING_SDR12:
		break;
	case SDHC_TIMING_HS:
		supported = caps->high_spd_support != 0U;
		control1 |= SDHC_REG_HOST_CTRL1_HIGH_SPEED;
		break;
	case SDHC_TIMING_SDR25:
		control2 |= SDHC_REG_HOST_CTRL2_UHS_SDR25;
		break;
	case SDHC_TIMING_SDR50:
		supported = caps->sdr50_support != 0U;
		control2 |= SDHC_REG_HOST_CTRL2_UHS_SDR50;
		break;
	case SDHC_TIMING_SDR104:
		supported = caps->sdr104_support != 0U;
		control2 |= SDHC_REG_HOST_CTRL2_UHS_SDR104;
		break;
	case SDHC_TIMING_HS200:
		supported = props->hs200_support;
		control2 |= SDHC_REG_HOST_CTRL2_UHS_SDR104;
		break;
	case SDHC_TIMING_DDR50:
	case SDHC_TIMING_DDR52:
		supported = caps->ddr50_support != 0U;
		control2 |= SDHC_REG_HOST_CTRL2_UHS_DDR50;
		break;
	default:
		/* HS400 has no encoding in the standard UHS Mode Select field */
		supported = false;
		break;
	}

	if (!supported) {
		return -ENOTSUP;
	}

	sdhc_standard_write8(dev, SDHC_REG_HOST_CTRL1, control1);
	sdhc_standard_write16(dev, SDHC_REG_HOST_CTRL2, control2);

	return 0;
}

int sdhc_standard_driver_type_set(const struct device *dev, enum sd_driver_type type)
{
	const struct sdhc_host_caps *caps = &DEV_DATA(dev)->props.host_caps;
	uint16_t control = sdhc_standard_read16(dev, SDHC_REG_HOST_CTRL2);
	bool supported = true;

	control &= ~SDHC_REG_HOST_CTRL2_DRV_MASK;

	switch (type) {
	case SD_DRIVER_TYPE_B:
		break;
	case SD_DRIVER_TYPE_A:
		supported = caps->drv_type_a_support != 0U;
		control |= SDHC_REG_HOST_CTRL2_DRV_TYPE_A;
		break;
	case SD_DRIVER_TYPE_C:
		supported = caps->drv_type_c_support != 0U;
		control |= SDHC_REG_HOST_CTRL2_DRV_TYPE_C;
		break;
	case SD_DRIVER_TYPE_D:
		supported = caps->drv_type_d_support != 0U;
		control |= SDHC_REG_HOST_CTRL2_DRV_TYPE_D;
		break;
	default:
		supported = false;
		break;
	}

	if (!supported) {
		return -ENOTSUP;
	}

	sdhc_standard_write16(dev, SDHC_REG_HOST_CTRL2, control);

	return 0;
}

bool sdhc_standard_is_abort(const struct sdhc_command *cmd)
{
	if (cmd->opcode == SD_STOP_TRANSMISSION) {
		return true;
	}

	return (cmd->opcode == SDIO_RW_DIRECT) && ((cmd->arg & BIT(SDIO_CMD_ARG_RW_SHIFT)) != 0U) &&
	       (((cmd->arg >> SDIO_CMD_ARG_FUNC_NUM_SHIFT) & 0x7U) == 0U) &&
	       (((cmd->arg >> SDIO_CMD_ARG_REG_ADDR_SHIFT) & SDIO_CMD_ARG_REG_ADDR_MASK) ==
		SDIO_CCCR_ABORT);
}

int sdhc_standard_command_flags(const struct sdhc_command *cmd, bool has_data, uint16_t *flags)
{
	uint16_t value;

	switch (cmd->response_type & SDHC_NATIVE_RESPONSE_MASK) {
	case SD_RSP_TYPE_NONE:
		value = SDHC_REG_COMMAND_RESP_NONE;
		break;
	case SD_RSP_TYPE_R2:
		value = SDHC_REG_COMMAND_RESP_136 | SDHC_REG_COMMAND_CRC_CHECK_EN;
		break;
	case SD_RSP_TYPE_R3:
	case SD_RSP_TYPE_R4:
		value = SDHC_REG_COMMAND_RESP_48;
		break;
	case SD_RSP_TYPE_R1:
	case SD_RSP_TYPE_R5:
	case SD_RSP_TYPE_R6:
	case SD_RSP_TYPE_R7:
		value = SDHC_REG_COMMAND_RESP_48 | SDHC_REG_COMMAND_CRC_CHECK_EN |
			SDHC_REG_COMMAND_INDEX_CHECK_EN;
		break;
	case SD_RSP_TYPE_R1b:
	case SD_RSP_TYPE_R5b:
		value = SDHC_REG_COMMAND_RESP_48_BUSY | SDHC_REG_COMMAND_CRC_CHECK_EN |
			SDHC_REG_COMMAND_INDEX_CHECK_EN;
		break;
	default:
		return -ENOTSUP;
	}

	if (has_data) {
		value |= SDHC_REG_COMMAND_DATA_PRESENT;
	}

	if (sdhc_standard_is_abort(cmd)) {
		value |= SDHC_REG_COMMAND_ABORT;
	}

	*flags = value;

	return 0;
}

void sdhc_standard_response_read(const struct device *dev, struct sdhc_command *cmd)
{
	uint32_t rep[4];

	switch (cmd->response_type & SDHC_NATIVE_RESPONSE_MASK) {
	case SD_RSP_TYPE_NONE:
		break;
	case SD_RSP_TYPE_R2:
		/* R[127:8] is stored in REP[119:0]: realign it to R[127:0] */
		for (size_t i = 0; i < ARRAY_SIZE(rep); i++) {
			rep[i] = sdhc_standard_read32(dev, SDHC_REG_RESPONSE_0_1 + (4U * i));
		}
		cmd->response[0] = rep[0] << 8;
		for (size_t i = 1; i < ARRAY_SIZE(rep); i++) {
			cmd->response[i] = (rep[i] << 8) | (rep[i - 1U] >> 24);
		}
		break;
	default:
		cmd->response[0] = sdhc_standard_read32(dev, SDHC_REG_RESPONSE_0_1);
		break;
	}
}

/*
 * Translate a buffer to its physical address. k_mem_phys_addr() is defined only for the permanent
 * mapping of kernel RAM, so check the whole buffer before using it. Returns false when the buffer
 * is elsewhere, for example in flash or in a dynamic mapping.
 */
static bool sdhc_standard_dma_addr(void *virt, size_t len, uintptr_t *phys)
{
	uintptr_t addr = (uintptr_t)virt;
#ifdef CONFIG_MMU
	uintptr_t offset = addr - (uintptr_t)CONFIG_KERNEL_VM_BASE;
#endif

	if ((len == 0U) || ((addr + len - 1U) < addr)) {
		return false;
	}

#if defined(CONFIG_KERNEL_VM_USE_CUSTOM_MEM_RANGE_CHECK)
	if (!sys_mm_is_virt_addr_in_range(virt) ||
	    !sys_mm_is_virt_addr_in_range((void *)(addr + len - 1U))) {
		return false;
	}
#elif defined(CONFIG_MMU)
	if ((offset >= (uintptr_t)CONFIG_KERNEL_VM_SIZE) ||
	    (len > ((uintptr_t)CONFIG_KERNEL_VM_SIZE - offset))) {
		return false;
	}
#else
	if (!IS_SRAM_ADDRESS(addr) || !IS_SRAM_ADDRESS(addr + len - 1U)) {
		return false;
	}
#endif

	*phys = k_mem_phys_addr(virt);

	return true;
}

static bool sdhc_standard_is_sg(const struct sdhc_data *xfer)
{
#ifdef CONFIG_SDHC_SCATTER_GATHER_TRANSFER
	return xfer->is_sg_data;
#else
	ARG_UNUSED(xfer);
	return false;
#endif
}

/* Invalidate the data cache of the data a DMA transfer has read */
static void sdhc_standard_dma_invalidate(const struct sdhc_data *xfer)
{
	if (!sdhc_standard_is_sg(xfer)) {
		(void)sys_cache_data_invd_range(xfer->data,
						(size_t)xfer->block_size * xfer->blocks);
		return;
	}

	for (struct net_buf *frag = xfer->data; frag != NULL; frag = frag->frags) {
		(void)sys_cache_data_invd_range(frag->data, frag->len);
	}
}

/* Flush the data cache before starting DMA transfer */
static void sdhc_standard_dma_flush(const struct sdhc_data *xfer)
{
	if (!sdhc_standard_is_sg(xfer)) {
		(void)sys_cache_data_flush_range(xfer->data,
						 (size_t)xfer->block_size * xfer->blocks);
		return;
	}

	for (struct net_buf *frag = xfer->data; frag != NULL; frag = frag->frags) {
		(void)sys_cache_data_flush_range(frag->data, frag->len);
	}
}

/*
 * Append the descriptor lines of one contiguous segment to the table. A descriptor describes at
 * most 64 KiB and must not cross the boundary. Returns the next free line, or NULL if the table
 * is full.
 */
static uint8_t *sdhc_standard_adma2_add(struct sdhc_standard_host_common_data *data, uint8_t *line,
					uintptr_t addr, size_t len)
{
	size_t line_size = data->adma2_64 ? sizeof(struct sdhc_adma2_desc64)
					  : sizeof(struct sdhc_adma2_desc);
	uint8_t *end = data->adma2_table + (data->adma2_table_size / line_size) * line_size;
	size_t boundary = data->adma2_boundary;

	while (len > 0U) {
		size_t chunk = MIN(len, SDHC_ADMA2_MAX_LENGTH_16BIT);

		if (line == end) {
			return NULL;
		}
		if (boundary != 0U) {
			chunk = MIN(chunk, boundary - (addr & (boundary - 1U)));
		}

		/* A zero length encodes 64 KiB */
		sys_put_le16(SDHC_ADMA2_ATTR_VALID | SDHC_ADMA2_ATTR_TRAN,
			     &line[offsetof(struct sdhc_adma2_desc, attribute)]);
		sys_put_le16((uint16_t)chunk, &line[offsetof(struct sdhc_adma2_desc, length)]);
		sys_put_le32((uint32_t)addr, &line[offsetof(struct sdhc_adma2_desc, address)]);
		if (data->adma2_64) {
			sys_put_le32((uint32_t)((uint64_t)addr >> 32),
				     &line[offsetof(struct sdhc_adma2_desc64, address_high)]);
		}

		addr += chunk;
		len -= chunk;
		line += line_size;
	}

	return line;
}

/*
 * Add one contiguous memory segment to the ADMA2 descriptor table.
 * Returns the next free line, or NULL if the segment cannot be transferred with ADMA2.
 */
static uint8_t *sdhc_standard_adma2_segment(struct sdhc_standard_host_common_data *data,
					    uint8_t *line, void *buf, size_t len)
{
	size_t cache_line = sys_cache_data_line_size_get();
	uintptr_t addr;

	if (!sdhc_standard_dma_addr(buf, len, &addr)) {
		return NULL;
	}

	/* The minimum unit of a descriptor address is 4 bytes */
	if (!IS_ALIGNED(addr, sizeof(uint32_t))) {
		return NULL;
	}

	/* 32-bit ADMA2 only reaches data below 4 GiB */
	if (!data->adma2_64 && (((uint64_t)addr + len - 1U) > UINT32_MAX)) {
		return NULL;
	}

	if ((cache_line != 0U) && (!IS_ALIGNED(buf, cache_line) || !IS_ALIGNED(len, cache_line))) {
		/* Flushing/Invalidating partial cache lines would overwrite adjacent buffers */
		return NULL;
	}

	line = sdhc_standard_adma2_add(data, line, addr, len);
	if (line == NULL) {
		return NULL;
	}

	return line;
}

/*
 * Create the ADMA2 descriptor table of a data transfer and set its address. Returns -ENOTSUP
 * when the data shall be transferred through the Buffer Data Port instead. The data of a
 * scatter-gather transfer cannot use the Buffer Data Port, the caller has to fail it.
 */
static int sdhc_standard_adma2_setup(const struct device *dev, const struct sdhc_data *xfer)
{
	struct sdhc_standard_host_common_data *data = DEV_DATA(dev);
	size_t line_size = data->adma2_64 ? sizeof(struct sdhc_adma2_desc64)
					  : sizeof(struct sdhc_adma2_desc);
	size_t expected = (size_t)xfer->block_size * xfer->blocks;
	uint8_t *line = data->adma2_table;
	uintptr_t table;

	if (!data->adma2) {
		return -ENOTSUP;
	}

	if (!sdhc_standard_dma_addr(data->adma2_table, data->adma2_table_size, &table)) {
		return -ENOTSUP;
	}

	/* 32-bit ADMA2 only reaches descriptors below 4 GiB */
	if (!data->adma2_64 && (((uint64_t)table + data->adma2_table_size - 1U) > UINT32_MAX)) {
		return -ENOTSUP;
	}

	/* (1) Create the descriptor table, one segment at a time */
	if (!sdhc_standard_is_sg(xfer)) {
		line = sdhc_standard_adma2_segment(data, line, xfer->data, expected);
		if (line == NULL) {
			return -ENOTSUP;
		}
	} else {
		size_t total = 0U;

		for (struct net_buf *frag = xfer->data; frag != NULL; frag = frag->frags) {
			if (frag->len == 0U) {
				continue;
			}

			/* The total length must be the length of the transfer */
			total += frag->len;

			line = sdhc_standard_adma2_segment(data, line, frag->data, frag->len);
			if (line == NULL) {
				return -ENOTSUP;
			}
		}

		if (total != expected) {
			return -EINVAL;
		}
	}

	/* Terminate the table */
	line -= line_size;
	sys_put_le16(SDHC_ADMA2_ATTR_VALID | SDHC_ADMA2_ATTR_TRAN | SDHC_ADMA2_ATTR_END,
		     &line[offsetof(struct sdhc_adma2_desc, attribute)]);
	line += line_size;

	(void)sys_cache_data_flush_range(data->adma2_table, line - data->adma2_table);
	sdhc_standard_dma_flush(xfer);

	/* (2) Set the descriptor address */
	if (data->adma2_64) {
		sdhc_standard_write64(dev, SDHC_REG_ADMA_SYS_ADDR, table);
	} else {
		sdhc_standard_write32(dev, SDHC_REG_ADMA_SYS_ADDR, (uint32_t)table);
	}

	return 0;
}

void sdhc_standard_buffer_read(const struct device *dev, uint8_t *buf, size_t len)
{
	uint32_t word;

	for (size_t i = 0; i < len; i += sizeof(word)) {
		word = sys_cpu_to_le32(sdhc_standard_read32(dev, SDHC_REG_BUF_DATA_PORT));
		memcpy(&buf[i], &word, MIN(len - i, sizeof(word)));
	}
}

void sdhc_standard_buffer_write(const struct device *dev, const uint8_t *buf, size_t len)
{
	uint32_t word;

	for (size_t i = 0; i < len; i += sizeof(word)) {
		word = 0U;
		memcpy(&word, &buf[i], MIN(len - i, sizeof(word)));
		sdhc_standard_write32(dev, SDHC_REG_BUF_DATA_PORT, sys_le32_to_cpu(word));
	}
}

/* Transfer the data of a transaction that does not use DMA */
static int sdhc_standard_pio_transfer(const struct device *dev, struct sdhc_data *xfer, bool read,
				      k_timepoint_t end, uint16_t *error)
{
	uint32_t ready = read ? SDHC_REG_NORMAL_INT_STAT_BUF_READ_READY
			      : SDHC_REG_NORMAL_INT_STAT_BUF_WRITE_READY;
	uint8_t *buf = xfer->data;
	int ret;

	for (uint32_t block = 0U; block < xfer->blocks; block++) {
		/* Wait for and clear Buffer Read Ready or Buffer Write Ready */
		ret = sdhc_standard_irq_wait(dev, ready, end, error);
		if (ret != 0) {
			return ret;
		}

		if (read) {
			sdhc_standard_buffer_read(dev, buf, xfer->block_size);
		} else {
			sdhc_standard_buffer_write(dev, buf, xfer->block_size);
		}
		buf += xfer->block_size;
		xfer->bytes_xfered += xfer->block_size;
	}

	return 0;
}

/* Returns true when a DMA engine outside the controller moves the data */
static bool sdhc_standard_ext_dma_start(const struct device *dev, struct sdhc_data *data,
					bool read)
{
#ifdef CONFIG_SDHC_STANDARD_CORE_EXTERNAL_DMA
	struct sdhc_standard_host_common_data *host_data = DEV_DATA(dev);

	if (host_data->ext_dma_start != NULL) {
		return host_data->ext_dma_start(dev, data, read) == 0;
	}
#endif

	return false;
}

static int sdhc_standard_ext_dma_stop(const struct device *dev, k_timepoint_t end, int status)
{
#ifdef CONFIG_SDHC_STANDARD_CORE_EXTERNAL_DMA
	struct sdhc_standard_host_common_data *host_data = DEV_DATA(dev);

	return host_data->ext_dma_stop(dev, end, status);
#else
	return status;
#endif
}

int sdhc_standard_transfer(const struct device *dev, struct sdhc_command *cmd,
			   struct sdhc_data *data, uint16_t *error)
{
	struct sdhc_standard_host_common_data *host_data = DEV_DATA(dev);
	const struct sdhc_host_caps *caps = &host_data->props.host_caps;
	bool busy = ((cmd->response_type & SDHC_NATIVE_RESPONSE_MASK) == SD_RSP_TYPE_R1b) ||
		    ((cmd->response_type & SDHC_NATIVE_RESPONSE_MASK) == SD_RSP_TYPE_R5b);
	uint32_t inhibit = SDHC_REG_PRESENT_STATE_CMD_INHIBIT;
	uint16_t mode = 0U;
	uint16_t flags;
	uint16_t version;
	bool read = false;
	bool dma = false;
	bool ext_dma = false;
	k_timepoint_t end;
	int ret;

	*error = 0U;

	ret = sdhc_standard_command_flags(cmd, data != NULL, &flags);
	if (ret != 0) {
		return ret;
	}

	if (data != NULL) {
		if ((data->blocks == 0U) || (data->blocks > SDHC_STANDARD_MAX_BLOCKS) ||
		    (data->block_size == 0U) ||
		    (data->block_size > (512U << caps->max_blk_len))) {
			return -EINVAL;
		}

		data->bytes_xfered = 0U;
	}

	/*
	 * The Sequence to Issue an SD Command: (1) wait for Command Inhibit (CMD), (2)-(4) and
	 * for Command Inhibit (DAT) if the command uses the DAT lines and is not an abort command.
	 */
	if (((data != NULL) || busy) && ((flags & SDHC_REG_COMMAND_ABORT) == 0U)) {
		inhibit |= SDHC_REG_PRESENT_STATE_DAT_INHIBIT;
	}

	ret = sdhc_standard_wait_inhibit(dev, inhibit, cmd->timeout_ms);
	if (ret != 0) {
		return ret;
	}

	sdhc_standard_irq_status_clear(dev);

	/* (5) Set the registers of the transaction, in ascending order */
	if (data != NULL) {
		read = (cmd->opcode != SD_WRITE_SINGLE_BLOCK) &&
		       (cmd->opcode != SD_WRITE_MULTIPLE_BLOCK) &&
		       !((cmd->opcode == SDIO_RW_EXTENDED) &&
			 ((cmd->arg & BIT(SDIO_CMD_ARG_RW_SHIFT)) != 0U));

		sdhc_standard_data_timeout_set(dev, data->timeout_ms);

		ret = sdhc_standard_adma2_setup(dev, data);
		if ((ret != 0) && ((ret != -ENOTSUP) || sdhc_standard_is_sg(data))) {
			/* Scatter-gather data cannot use the Buffer Data Port */
			return ret;
		}
		dma = ret == 0;
		if (!dma) {
			ext_dma = sdhc_standard_ext_dma_start(dev, data, read);
		}

		sdhc_standard_write32(dev, SDHC_REG_BLOCK_SIZE,
				      ((uint32_t)data->blocks << 16) | data->block_size);

		if (dma) {
			mode |= SDHC_REG_TRANSFER_MODE_DMA_EN;
		}
		if (read) {
			mode |= SDHC_REG_TRANSFER_MODE_DTD_READ;
		}
		if (data->blocks > 1U) {
			mode |= SDHC_REG_TRANSFER_MODE_MULTI_BLK_SEL |
				SDHC_REG_TRANSFER_MODE_BLK_CNT_EN;
		}
		/* Memory multiple block transfers have no length: stop them with CMD12 */
		if ((cmd->opcode == SD_READ_MULTIPLE_BLOCK) ||
		    (cmd->opcode == SD_WRITE_MULTIPLE_BLOCK)) {
			version = sdhc_standard_read16(dev, SDHC_REG_HOST_CTRL_VER) &
				SDHC_REG_HOST_CTRL_VER_SPEC_MASK;
			if ((host_data->io.timing == SDHC_TIMING_SDR104) &&
			    version >= SDHC_REG_HOST_CTRL_VER_SPEC_300) {
				/* Card and host support CMD23, use that */
				sdhc_standard_write32(dev, SDHC_REG_SDMA_SYS_ADDR_ARG2,
						      data->blocks);
				mode |= SDHC_REG_TRANSFER_MODE_AUTO_CMD23;
			} else {
				mode |= SDHC_REG_TRANSFER_MODE_AUTO_CMD12;
			}
		}
	} else if (busy) {
		/* The busy signal is subject to the data timeout */
		sdhc_standard_data_timeout_set(dev, cmd->timeout_ms);
	} else {
		/* No DAT line use */
	}

	sdhc_standard_write32(dev, SDHC_REG_ARGUMENT1, cmd->arg);

	/* (6) Writing the upper byte of the Command register issues the command */
	flags |= (uint16_t)(cmd->opcode << SDHC_REG_COMMAND_OPCODE_SHIFT);
	sdhc_standard_write32(dev, SDHC_REG_TRANSFER_MODE, ((uint32_t)flags << 16) | mode);

	/* The Sequence to Finalize a Command: wait for Command Complete, get the response */
	end = sys_timepoint_calc(sdhc_standard_timeout(cmd->timeout_ms));
	ret = sdhc_standard_irq_wait(dev, SDHC_REG_NORMAL_INT_STAT_CMD_COMPLETE, end, error);
	if (ret != 0) {
		goto out;
	}

	sdhc_standard_response_read(dev, cmd);

	if ((data == NULL) && !busy) {
		return 0;
	}

	if (data != NULL) {
		end = sys_timepoint_calc(sdhc_standard_timeout(data->timeout_ms));
		if (!dma && !ext_dma) {
			ret = sdhc_standard_pio_transfer(dev, data, read, end, error);
			if (ret != 0) {
				return ret;
			}
		}
	}

	/* Wait for Transfer Complete: end of the data, of Auto CMD12 or of the busy signal */
	ret = sdhc_standard_irq_wait(dev, SDHC_REG_NORMAL_INT_STAT_TRANSFER_COMPLETE, end, error);

out:
	if (ext_dma) {
		int dma_ret = sdhc_standard_ext_dma_stop(dev, end, ret);

		if (ret == 0) {
			ret = dma_ret;
		}
	}

	if ((ret == 0) && (dma || ext_dma)) {
		data->bytes_xfered = data->block_size * data->blocks;
		if (read) {
			sdhc_standard_dma_invalidate(data);
		}
	}

	return ret;
}

int sdhc_standard_error_recovery(const struct device *dev, const struct sdhc_command *cmd,
				 const struct sdhc_data *data, uint16_t error)
{
	/* An SDIO card signals its interrupt by driving DAT[1] low: this line is not checked */
	uint32_t dat_mask = (DEV_DATA(dev)->io.bus_width > SDHC_BUS_WIDTH1BIT)
				    ? (SDHC_REG_PRESENT_STATE_DAT_MASK &
				       ~SDHC_REG_PRESENT_STATE_DAT1)
				    : SDHC_REG_PRESENT_STATE_DAT0_LEVEL;
	uint16_t abort_error = 0U;
	int ret;

	/* (2)-(4) Reset the CMD line; Auto CMD12 Error Recovery starts with it as well */
	if ((error & (SDHC_REG_ERROR_INT_STAT_CMD_LINE_MASK |
		      SDHC_REG_ERROR_INT_STAT_AUTO_CMD)) != 0U) {
		ret = sdhc_standard_reset_mask(dev, SDHC_REG_SW_RESET_CMD);
		if (ret != 0) {
			return ret;
		}
	}

	/* (5)-(7) Reset the DAT line */
	if ((error & (SDHC_REG_ERROR_INT_STAT_DAT_LINE_MASK |
		      SDHC_REG_ERROR_INT_STAT_ADMA)) != 0U) {
		ret = sdhc_standard_reset_mask(dev, SDHC_REG_SW_RESET_DAT);
		if (ret != 0) {
			return ret;
		}
	}

	/* (8)-(9) The error status is saved in error; clear it */
	sdhc_standard_irq_status_clear(dev);

	/* (10) Issue the abort command; only a data transfer can be aborted */
	if ((data != NULL) && !sdhc_standard_is_abort(cmd)) {
		struct sdhc_command stop_cmd = {
			.opcode = SD_STOP_TRANSMISSION,
			.response_type = SD_RSP_TYPE_R1b,
			.timeout_ms = SDHC_STANDARD_ABORT_TIMEOUT_MS,
		};

		if (cmd->opcode == SDIO_RW_EXTENDED) {
			/* Write the function number to the I/O Abort register of the CCCR */
			stop_cmd.opcode = SDIO_RW_DIRECT;
			stop_cmd.response_type = SD_RSP_TYPE_R5b;
			stop_cmd.arg = BIT(SDIO_CMD_ARG_RW_SHIFT) |
				    (SDIO_CCCR_ABORT << SDIO_CMD_ARG_REG_ADDR_SHIFT) |
				    ((cmd->arg >> SDIO_CMD_ARG_FUNC_NUM_SHIFT) & 0x7U);
		}

		(void)sdhc_standard_transfer(dev, &stop_cmd, NULL, &abort_error);

		/* Asynchronous Abort: discard the data in the controller buffer */
		ret = sdhc_standard_reset_mask(dev, SDHC_REG_SW_RESET_CMD | SDHC_REG_SW_RESET_DAT);
		if (ret != 0) {
			return ret;
		}
		sdhc_standard_irq_status_clear(dev);
	}

	/* (11) Wait for the controller to accept commands again */
	ret = sdhc_standard_wait_inhibit(
		dev, SDHC_REG_PRESENT_STATE_CMD_INHIBIT | SDHC_REG_PRESENT_STATE_DAT_INHIBIT,
		SDHC_STANDARD_ABORT_TIMEOUT_MS);
	if (ret != 0) {
		return -EIO;
	}

	/*
	 * (12) CMD line errors of the abort command are non-recoverable. A card that is not
	 * transferring data does not respond to the abort command, which is not an error.
	 */
	abort_error &= ~SDHC_REG_ERROR_INT_STAT_CMD_TIMEOUT;
	if ((abort_error & SDHC_REG_ERROR_INT_STAT_CMD_LINE_MASK) != 0U) {
		return -EIO;
	}

	/* (13) A busy timeout of the abort command is non-recoverable */
	if ((abort_error & SDHC_REG_ERROR_INT_STAT_DATA_TIMEOUT) != 0U) {
		return -EIO;
	}

	/* (14) Wait for more than 40 us, (15) the DAT lines in use shall be high */
	k_busy_wait(SDHC_STANDARD_ABORT_DAT_DELAY_US);
	if ((sdhc_standard_read32(dev, SDHC_REG_PRESENT_STATE) & dat_mask) != dat_mask) {
		return -EIO;
	}

	return 0;
}

/* Whether the sampling clock has to be tuned again before a data transfer */
static bool sdhc_standard_retune_needed(const struct device *dev)
{
	struct sdhc_standard_host_common_data *host = DEV_DATA(dev);

	if (!host->tuned || host->retune_hold) {
		return false;
	}

	return host->retune || sys_timepoint_expired(host->retune_end) ||
	       ((sdhc_standard_read32(dev, SDHC_REG_PRESENT_STATE) &
		 SDHC_REG_PRESENT_STATE_RETUNING_REQ) != 0U);
}

int sdhc_standard_request(const struct device *dev, struct sdhc_command *cmd,
			  struct sdhc_data *data)
{
	struct sdhc_standard_host_common_data *host = DEV_DATA(dev);
	unsigned int attempts = cmd->retries + 1U;
	bool app_cmd;
	uint16_t error;
	int ret;

	(void)k_mutex_lock(&host->lock, K_FOREVER);

	app_cmd = host->app_cmd && (cmd->opcode != SD_APP_CMD);

	do {
		if ((data != NULL) && sdhc_standard_retune_needed(dev)) {
			ret = sdhc_standard_execute_tuning(dev);
			if (ret != 0) {
				break;
			}
		}

		ret = sdhc_standard_transfer(dev, cmd, data, &error);
		if ((ret == 0) || (ret == -EINVAL) || (ret == -ENOTSUP)) {
			break;
		}

		if (ret == -EBUSY) {
			/* Inhibit wait timed out, retry the transfer */
			attempts--;
			continue;
		}

		/* The sampling point may have drifted */
		host->retune = true;

		LOG_DBG("CMD%u failed: %d, error status 0x%04x, auto CMD error 0x%04x", cmd->opcode,
			ret, error, sdhc_standard_read16(dev, SDHC_REG_AUTO_CMD_ERR_STAT));

		if (sdhc_standard_error_recovery(dev, cmd, data, error) != 0) {
			LOG_WRN("CMD%u: non-recoverable error", cmd->opcode);
			break;
		}

		/* The card needs a new CMD55 before it takes the application command again */
		if (app_cmd) {
			break;
		}

		attempts--;
	} while (attempts > 0U);

	host->app_cmd = (ret == 0) && (cmd->opcode == SD_APP_CMD);
	host->retune_hold = (ret == 0) && ((cmd->opcode == SD_APP_CMD) ||
					   (cmd->opcode == SD_SET_BLOCK_COUNT));

	k_mutex_unlock(&host->lock);

	return ret;
}

int sdhc_standard_reset(const struct device *dev)
{
	struct sdhc_standard_host_common_data *data = DEV_DATA(dev);
	int ret;

	(void)k_mutex_lock(&data->lock, K_FOREVER);

	/* Reset the command and data circuits: Software Reset For All drops the I/O settings */
	ret = sdhc_standard_reset_mask(dev, SDHC_REG_SW_RESET_CMD | SDHC_REG_SW_RESET_DAT);
	sdhc_standard_irq_status_clear(dev);

	k_mutex_unlock(&data->lock);

	return ret;
}

static int sdhc_standard_set_io_timing(const struct device *dev, enum sdhc_timing_mode timing)
{
#ifdef CONFIG_SDHC_STANDARD_CORE_HOST_OPS
	const struct sdhc_standard_host_common_config *cfg = DEV_CFG(dev);

	if ((cfg->ops != NULL) && (cfg->ops->set_timing != NULL)) {
		return cfg->ops->set_timing(dev, timing);
	}
#endif

	return sdhc_standard_timing_set(dev, timing);
}

static int sdhc_standard_set_io_clock(const struct device *dev, uint32_t hz)
{
#ifdef CONFIG_SDHC_STANDARD_CORE_HOST_OPS
	const struct sdhc_standard_host_common_config *cfg = DEV_CFG(dev);

	if ((cfg->ops != NULL) && (cfg->ops->set_clock != NULL)) {
		return cfg->ops->set_clock(dev, hz);
	}
#endif

	return sdhc_standard_clock_set(dev, hz);
}

static bool sdhc_standard_has_timing_op(const struct device *dev)
{
#ifdef CONFIG_SDHC_STANDARD_CORE_HOST_OPS
	const struct sdhc_standard_host_common_config *cfg = DEV_CFG(dev);

	return (cfg->ops != NULL) && (cfg->ops->set_timing != NULL);
#else
	ARG_UNUSED(dev);

	return false;
#endif
}

static bool sdhc_standard_has_enhanced_strobe_op(const struct device *dev)
{
#ifdef CONFIG_SDHC_STANDARD_CORE_HOST_OPS
	const struct sdhc_standard_host_common_config *cfg = DEV_CFG(dev);

	return (cfg->ops != NULL) && (cfg->ops->set_enhanced_strobe != NULL);
#else
	ARG_UNUSED(dev);

	return false;
#endif
}

static int sdhc_standard_set_io_enhanced_strobe(const struct device *dev, bool enable)
{
#ifdef CONFIG_SDHC_STANDARD_CORE_HOST_OPS
	const struct sdhc_standard_host_common_config *cfg = DEV_CFG(dev);

	if ((cfg->ops != NULL) && (cfg->ops->set_enhanced_strobe != NULL)) {
		return cfg->ops->set_enhanced_strobe(dev, enable);
	}
#else
	ARG_UNUSED(dev);
	ARG_UNUSED(enable);
#endif

	return 0;
}

int sdhc_standard_set_io(const struct device *dev, struct sdhc_io *ios)
{
	struct sdhc_standard_host_common_data *data = DEV_DATA(dev);
	struct sdhc_io *io = &data->io;
	int ret = 0;

	LOG_DBG("clock %u, bus mode %d, power %d, width %d, timing %s, driver %d, signal %s",
		(uint32_t)ios->clock, ios->bus_mode, ios->power_mode, ios->bus_width,
		sdhc_timing_mode_str(ios->timing), ios->driver_type,
		sd_voltage_str(ios->signal_voltage));

	/* The standard controller drives CMD in push-pull mode only */
	if ((ios->bus_mode == SDHC_BUSMODE_OPENDRAIN) ||
	    ((ios->timing == SDHC_TIMING_HS400) && !data->props.hs400_support) ||
	    (ios->enhanced_strobe &&
	     ((ios->timing != SDHC_TIMING_HS400) || !data->props.hs400_enhanced_strobe_support))) {
		return -ENOTSUP;
	}

	if ((ios->clock != 0) &&
	    (((uint32_t)ios->clock > data->props.f_max) ||
	     ((uint32_t)ios->clock < data->props.f_min))) {
		return -ENOTSUP;
	}

	(void)k_mutex_lock(&data->lock, K_FOREVER);

	if ((ios->power_mode != 0) && (ios->power_mode != io->power_mode)) {
		if (ios->power_mode == SDHC_POWER_OFF) {
			sdhc_standard_power_off(dev);
			io->clock = 0;
			data->tuned = false;
		} else {
			data->init_clocks_needed = true;
			ret = sdhc_standard_power_on(dev);
			if (ret != 0) {
				goto out;
			}
		}
		io->power_mode = ios->power_mode;
	}

	if ((ios->signal_voltage != 0) && (ios->signal_voltage != io->signal_voltage)) {
		ret = sdhc_standard_signal_voltage_set(dev, ios->signal_voltage);
		if (ret != 0) {
			goto out;
		}
		io->signal_voltage = ios->signal_voltage;
	}

	if ((ios->driver_type != 0) && (ios->driver_type != io->driver_type)) {
		ret = sdhc_standard_driver_type_set(dev, ios->driver_type);
		if (ret != 0) {
			goto out;
		}
		io->driver_type = ios->driver_type;
	}

	if ((ios->timing != 0) && (ios->timing != io->timing)) {
		/* Stop the SD clock while the bus speed mode changes to avoid glitches */
		ret = sdhc_standard_sd_clock_stop(dev);
		if (ret != 0) {
			goto out;
		}
		io->clock = 0;

		data->tuned = false;
		ret = sdhc_standard_set_io_timing(dev, ios->timing);
		if (ret != 0) {
			goto out;
		}
		io->timing = ios->timing;
	}

	if ((io->power_mode != SDHC_POWER_OFF) && (ios->clock != io->clock)) {
		ret = sdhc_standard_set_io_clock(dev, ios->clock);
		if (ret != 0) {
			io->clock = 0;
			goto out;
		}
		io->clock = ios->clock;
	}

	if ((ios->bus_width != 0) && (ios->bus_width != io->bus_width)) {
		ret = sdhc_standard_bus_width_set(dev, ios->bus_width);
		if (ret != 0) {
			goto out;
		}
		io->bus_width = ios->bus_width;
	}

	if (data->init_clocks_needed && (ios->clock != 0)) {
		/* Delay 74 clock cycles for SD card initialization */
		uint32_t delay_us =
			MAX(DIV_ROUND_UP(SDHC_STANDARD_INIT_CLOCK_CYCLES * USEC_PER_SEC,
			    ios->clock), SDHC_STANDARD_MIN_INIT_DELAY_US);

		k_usleep(delay_us);
		data->init_clocks_needed = false;
	}

	ret = sdhc_standard_set_io_enhanced_strobe(dev, ios->enhanced_strobe);
	if (ret != 0) {
		goto out;
	}
	io->enhanced_strobe = ios->enhanced_strobe;

out:
	k_mutex_unlock(&data->lock);

	return ret;
}

int sdhc_standard_get_card_present(const struct device *dev)
{
	const struct sdhc_standard_host_common_config *cfg = DEV_CFG(dev);

	if (cfg->common.non_removable) {
		return 1;
	}

#ifdef CONFIG_SDHC_STANDARD_CORE_HOST_OPS
	if ((cfg->ops != NULL) && (cfg->ops->get_card_present != NULL)) {
		return cfg->ops->get_card_present(dev);
	}
#endif

	return ((sdhc_standard_read32(dev, SDHC_REG_PRESENT_STATE) &
		 SDHC_REG_PRESENT_STATE_CARD_INSERTED) != 0U)
		       ? 1
		       : 0;
}

int sdhc_standard_card_busy(const struct device *dev)
{
	return ((sdhc_standard_read32(dev, SDHC_REG_PRESENT_STATE) &
		 SDHC_REG_PRESENT_STATE_DAT0_LEVEL) == 0U)
		       ? 1
		       : 0;
}

int sdhc_standard_execute_tuning(const struct device *dev)
{
	struct sdhc_standard_host_common_data *data = DEV_DATA(dev);
	const struct sdhc_host_caps *caps = &data->props.host_caps;
	k_timepoint_t end = sys_timepoint_calc(K_MSEC(SDHC_STANDARD_TUNING_TIMEOUT_MS));
	bool mmc = data->io.timing == SDHC_TIMING_HS200;
	uint32_t opcode = mmc ? MMC_SEND_TUNING_BLOCK : SD_SEND_TUNING_BLOCK;
	uint32_t block_size = (mmc && (data->io.bus_width == SDHC_BUS_WIDTH8BIT)) ? 128U : 64U;
	uint16_t command = (uint16_t)(opcode << SDHC_REG_COMMAND_OPCODE_SHIFT) |
			   SDHC_REG_COMMAND_RESP_48 | SDHC_REG_COMMAND_CRC_CHECK_EN |
			   SDHC_REG_COMMAND_INDEX_CHECK_EN | SDHC_REG_COMMAND_DATA_PRESENT;
	uint16_t control;
	uint16_t error;
	int ret;

	(void)k_mutex_lock(&data->lock, K_FOREVER);

	/* First-Tuning: set Execute Tuning and clear Sampling Clock Select */
	control = sdhc_standard_read16(dev, SDHC_REG_HOST_CTRL2);
	control &= ~SDHC_REG_HOST_CTRL2_SAMP_CLK_SEL;
	control |= SDHC_REG_HOST_CTRL2_EXEC_TUNING;
	sdhc_standard_write16(dev, SDHC_REG_HOST_CTRL2, control);

	/* Per SDMMC spec, tuning should complete within 40 attempts */
	for (uint32_t i = 0; i < SDHC_STANDARD_TUNING_MAX_ATTEMPTS; i++) {
		ret = sdhc_standard_wait_inhibit(dev,
						 SDHC_REG_PRESENT_STATE_CMD_INHIBIT,
						 SDHC_STANDARD_TUNING_TIMEOUT_MS);
		if (ret != 0) {
			break;
		}

		sdhc_standard_irq_status_clear(dev);

		/* Issue the tuning command */
		sdhc_standard_write32(dev, SDHC_REG_BLOCK_SIZE, block_size);
		sdhc_standard_write32(dev, SDHC_REG_ARGUMENT1, 0U);
		sdhc_standard_write32(dev, SDHC_REG_TRANSFER_MODE,
				      ((uint32_t)command << 16) | SDHC_REG_TRANSFER_MODE_DTD_READ);

		/*
		 * Wait for and clear Buffer Read Ready, the only interrupt generated while
		 * tuning. The tuning block stays in the controller.
		 */
		ret = sdhc_standard_irq_wait(dev, SDHC_REG_NORMAL_INT_STAT_BUF_READ_READY, end,
					     &error);
		if (ret != 0) {
			break;
		}

		ret = -ETIMEDOUT;
		control = sdhc_standard_read16(dev, SDHC_REG_HOST_CTRL2);
		if ((control & SDHC_REG_HOST_CTRL2_EXEC_TUNING) == 0) {
			/* Tuning has completed */
			ret = 0;
			break;
		}
	}

	if (ret != 0) {
		/* Abort tuning and use the fixed sampling clock */
		control = sdhc_standard_read16(dev, SDHC_REG_HOST_CTRL2);
		control &= ~(SDHC_REG_HOST_CTRL2_EXEC_TUNING | SDHC_REG_HOST_CTRL2_SAMP_CLK_SEL);
		sdhc_standard_write16(dev, SDHC_REG_HOST_CTRL2, control);
		(void)sdhc_standard_reset_mask(dev, SDHC_REG_SW_RESET_CMD | SDHC_REG_SW_RESET_DAT);
		sdhc_standard_irq_status_clear(dev);
		LOG_ERR("Tuning did not complete: %d", ret);
	} else if ((control & SDHC_REG_HOST_CTRL2_SAMP_CLK_SEL) == 0U) {
		/* Sampling Clock Select is cleared when tuning fails */
		LOG_ERR("Tuning failed");
		ret = -EIO;
	} else {
		/* Tuning completed */
	}

	if (ret == 0) {
		/* Re-Tuning Mode 1 has a timer only: the controller does not ask for tuning */
		data->tuned = true;
		data->retune = false;
		data->retune_end = sys_timepoint_calc(
			((caps->retuning_mode == 0U) && (caps->retune_timer_count > 0U) &&
			 (caps->retune_timer_count <= SDHC_STANDARD_RETUNE_TIMER_MAX))
				? K_SECONDS(BIT(caps->retune_timer_count - 1U))
				: K_FOREVER);
	} else if (data->tuned) {
		/* The fixed sampling clock is in use: tune again before the next data transfer */
		data->retune = true;
	} else {
		/* The mode was never tuned, the caller handles the failure */
	}

	k_mutex_unlock(&data->lock);

	return ret;
}

int sdhc_standard_get_host_props(const struct device *dev, struct sdhc_host_props *props)
{
	*props = DEV_DATA(dev)->props;
	props->is_spi = false;

	/*
	 * The SD stack takes Voltage Support 1.8V, which describes the VDD1 supply, as support
	 * for 1.8V signaling. A controller that also supports a higher voltage reports it only
	 * with a bus speed mode that uses 1.8V signaling.
	 */
	if (((props->host_caps.vol_330_support != 0U) ||
	     (props->host_caps.vol_300_support != 0U)) &&
	     (!sdhc_standard_has_1v8_mode(props))) {
		props->host_caps.vol_180_support = 0U;
	}

	return 0;
}

static uint32_t sdhc_standard_sources_to_irq(int sources)
{
	uint32_t irq = 0U;

	if ((sources & SDHC_INT_SDIO) != 0) {
		irq |= SDHC_REG_NORMAL_INT_STAT_CARD;
	}
	if ((sources & SDHC_INT_INSERTED) != 0) {
		irq |= SDHC_REG_NORMAL_INT_STAT_CARD_INSERTION;
	}
	if ((sources & SDHC_INT_REMOVED) != 0) {
		irq |= SDHC_REG_NORMAL_INT_STAT_CARD_REMOVAL;
	}

	return irq;
}

int sdhc_standard_enable_interrupt(const struct device *dev, sdhc_interrupt_cb_t callback,
				   int sources, void *user_data)
{
	struct sdhc_standard_host_common_data *data = DEV_DATA(dev);
	k_spinlock_key_t key;

	if ((callback == NULL) || ((sources & ~SDHC_STANDARD_INT_SOURCES) != 0)) {
		return -EINVAL;
	}

	if (data->polling) {
		return -ENOSYS;
	}

	key = k_spin_lock(&data->irq_lock);
	data->callback = callback;
	data->callback_user_data = user_data;
	data->callback_sources = sources;
	data->irq_enable &= ~(SDHC_REG_NORMAL_INT_STAT_CARD | SDHC_STANDARD_INT_CARD_DETECT);
	data->irq_enable |= sdhc_standard_sources_to_irq(sources);
	sdhc_standard_irq_enable_apply(dev);
	k_spin_unlock(&data->irq_lock, key);

	return 0;
}

int sdhc_standard_disable_interrupt(const struct device *dev, int sources)
{
	struct sdhc_standard_host_common_data *data = DEV_DATA(dev);
	k_spinlock_key_t key;

	if ((sources & ~SDHC_STANDARD_INT_SOURCES) != 0) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->irq_lock);
	data->callback_sources &= ~sources;
	data->irq_enable &= ~sdhc_standard_sources_to_irq(sources);
	sdhc_standard_irq_enable_apply(dev);
	k_spin_unlock(&data->irq_lock, key);

	return 0;
}

int sdhc_standard_init(const struct device *dev)
{
	struct sdhc_standard_host_common_data *data = DEV_DATA(dev);
	const struct sdhc_host_caps *caps = &data->props.host_caps;
	k_spinlock_key_t key;
	uint8_t control;
	int ret;

	k_mutex_init(&data->lock);
	k_sem_init(&data->irq_sem, 0, 1);

	/* The Capabilities register is valid once Software Reset For All completes */
	ret = sdhc_standard_reset_mask(dev, SDHC_REG_SW_RESET_ALL);
	if (ret != 0) {
		return ret;
	}

	/*
	 * The restriction of host_init() used capabilities read before the reset, which may have
	 * cleared the HS400 properties: set them from the devicetree again.
	 */
	data->props.hs400_support = DEV_CFG(dev)->common.mmc_hs400_1_8v;
	data->props.hs400_enhanced_strobe_support = DEV_CFG(dev)->common.mmc_hs400_enhanced_strobe;
	sdhc_standard_capabilities_init(dev);
	/* sdhc_standard_set_io() configures HS400 only through the host operations */
	if (DEVICE_API_GET(sdhc, dev)->set_io == sdhc_standard_set_io) {
		if (!sdhc_standard_has_timing_op(dev)) {
			data->props.hs400_support = false;
		}
		if (!data->props.hs400_support || !sdhc_standard_has_enhanced_strobe_op(dev)) {
			data->props.hs400_enhanced_strobe_support = false;
		}
	}
	data->io = (struct sdhc_io){0};
	data->tuned = false;
	data->retune_hold = false;
	data->app_cmd = false;
	data->callback = NULL;
	data->callback_sources = 0;

	/*
	 * Host Version 4 Enable stays clear: DMA Select chooses between 32-bit and 64-bit
	 * ADMA2, and the 16-bit Block Count register is used.
	 */
	data->adma2 = (data->adma2_table != NULL) && (caps->adma_2_support != 0U) &&
		      IS_ALIGNED(data->adma2_table, sizeof(uint32_t));
	data->adma2_64 = (sizeof(uintptr_t) > sizeof(uint32_t)) &&
			 (caps->address_64_bit_support_v3 != 0U);
	if (data->adma2) {
		control = sdhc_standard_read8(dev, SDHC_REG_HOST_CTRL1);
		control &= ~SDHC_REG_HOST_CTRL1_DMA_SEL_MASK;
		control |= data->adma2_64 ? SDHC_REG_HOST_CTRL1_DMA_SEL_ADMA2_64
					  : SDHC_REG_HOST_CTRL1_DMA_SEL_ADMA2_32;
		sdhc_standard_write8(dev, SDHC_REG_HOST_CTRL1, control);
	}

	key = k_spin_lock(&data->irq_lock);
	data->irq_status = 0U;
	data->irq_enable = SDHC_STANDARD_INT_TRANSFER;
	sdhc_standard_write32(dev, SDHC_REG_NORMAL_INT_STAT, UINT32_MAX);
	sdhc_standard_irq_enable_apply(dev);
	k_spin_unlock(&data->irq_lock, key);

	sdhc_standard_data_timeout_set(dev, SDHC_TIMEOUT_FOREVER);

	LOG_DBG("SDHC standard host: version 0x%04x, %s",
		sdhc_standard_read16(dev, SDHC_REG_HOST_CTRL_VER),
		data->adma2 ? (data->adma2_64 ? "64-bit ADMA2" : "32-bit ADMA2") : "PIO");

	return 0;
}
