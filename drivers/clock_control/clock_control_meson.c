/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/syscon.h>
#include <zephyr/dt-bindings/clock/amlogic-meson-g12b-clk.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

LOG_MODULE_REGISTER(clock_control_meson, CONFIG_CLOCK_CONTROL_LOG_LEVEL);

#define EE      DT_INST(0, amlogic_g12b_clkc)
#define AO      DT_INST(0, amlogic_meson_g12a_aoclkc)
#define XTAL    DT_CLOCKS_CTLR_BY_NAME(EE, xtal)
#define EXT_RTC DT_CLOCKS_CTLR_BY_NAME(AO, ext_32k_0)

#define XTAL_HZ 24000000U

#define MESON_BIT(n)       ((uint32_t)BIT(n))
#define MESON_MASK(hi, lo) ((uint32_t)GENMASK(hi, lo))

#define HHI_GP0_PLL    0x040U
#define HHI_GATES      0x140U
#define HHI_CLK81      0x174U
#define HHI_TS         0x190U
#define HHI_CPU        0x19cU
#define HHI_CPUB       0x208U
#define HHI_SD_EMMC_C  0x25cU
#define HHI_SD_EMMC_AB 0x264U
#define HHI_MPLL       0x278U
#define HHI_FIXED_PLL  0x2a0U
#define HHI_SYS_PLL    0x2f4U
#define HHI_SYS1_PLL   0x380U
#define HHI_SPICC      0x3dcU
#define AO_POWER       0x010U
#define AO_GATES       0x04cU
#define AO_SAR_CLK     0x090U
#define AO_RTC         0x094U

#define TS_CLK_DIV MESON_MASK(7, 0)

#define SAR_CLK_SOURCE MESON_MASK(10, 9)
#define SAR_CLK_DIV    MESON_MASK(7, 0)

#define CLK81_LONG_DIV   MESON_BIT(31)
#define CLK81_DIV15      MESON_MASK(30, 16)
#define CLK81_SOURCE     MESON_MASK(14, 12)
#define CLK81_RTC        MESON_BIT(9)
#define CLK81_USE_DIV    MESON_BIT(8)
#define CLK81_DIV_ENABLE MESON_BIT(7)
#define CLK81_DIV7       MESON_MASK(6, 0)
#define AO_USE_RTC       MESON_BIT(8)
#define AO_XTAL_ENABLE   MESON_BIT(14)

#define PLL_LOCK        MESON_BIT(31)
#define GP0_LOCK_STATUS MESON_MASK(31, 30)
#define PLL_ENABLE      MESON_BIT(28)
#define PLL_RESET       MESON_BIT(29)
#define PLL_DIV_MODE    MESON_BIT(25)
#define PLL_WIDE_OD     MESON_MASK(18, 16)
#define PLL_OD          MESON_MASK(17, 16)
#define PLL_N           MESON_MASK(14, 10)
#define PLL_M           MESON_MASK(7, 0)
/* A311D Rev. 08, HHI_SYS1_PLL_CNTL0 uses [8:0] for M, HHI_SYS_PLL_CNTL0 uses [7:0]. */
#define SYS1_PLL_M      MESON_MASK(8, 0)
/* A311D Table 8-11 assigns the sign to bit 18 and unit weight to bit 17. */
#define PLL_FRAC_NEG    MESON_BIT(18)
#define PLL_FRAC        MESON_MASK(17, 0)
#define PLL_SCALE       MESON_BIT(17)

#define CPU_MUX_STATUS MESON_MASK(31, 30)
#define CPU_MUX_SELECT MESON_MASK(11, 10)
#define CPU_BUSY       MESON_BIT(28)
#define CPU_DYN_ENABLE MESON_BIT(26)
#define CPU_MANUAL     MESON_BIT(15)
#define CPU_SYS        MESON_BIT(11)
#define CPU_PATH1      MESON_BIT(10)
#define CPU_DIV        MESON_MASK(9, 4)
#define CPU_USE_DIV    MESON_BIT(2)
#define CPU_SRC        MESON_MASK(1, 0)

#define GP0_MIN_DCO_HZ      3000000000ULL
#define GP0_MAX_OD          5U
#define GP0_LOCK_POLL_US    20U
#define GP0_LOCK_TIMEOUT_US 100000U

#define MPLL_LDO_ENABLE    MESON_BIT(1)
#define MPLL_LDO_MASK      (MESON_MASK(11, 6) | MESON_MASK(1, 0))
#define MPLL_LDO_SETTLE_US 10U
#define MPLL_ENABLE        MESON_BIT(31)
#define MPLL_SDM_ENABLE    MESON_BIT(30)
#define MPLL_SS_ENABLE     MESON_BIT(29)
#define MPLL_LDO_TRIM      0x543U
#define MPLL_LOAD_VREF     0x40000033U
#define MPLL_VREF_MASK     (MESON_MASK(31, 28) | MESON_MASK(20, 12) | MESON_MASK(10, 0))
#define MPLL_CTRL_MASK     (MESON_MASK(31, 20) | MPLL_SDM)
#define MPLL_N2            MESON_MASK(28, 20)
#define MPLL_SDM           MESON_MASK(13, 0)
#define MPLL_SCALE         MESON_BIT(14)

/* AO_RTI_PWR_CNTL_REG0 defines ALT_32K_INPUT_SEL across all three bits. */
#define RTC_SOURCE MESON_MASK(12, 10)
#define RTC_GATES  (MESON_BIT(31) | MESON_BIT(30))
#define RTC_DUAL   MESON_BIT(28)
#define RTC_BYPASS MESON_BIT(24)
#define RTC_FIRST  MESON_MASK(11, 0)
#define RTC_SECOND MESON_MASK(23, 12)

/* Zero denotes the crystal in the hardware selector tables. */
#define SRC_XTAL 0U

struct meson_divider {
	uint8_t parents[8];
	uint8_t selectable;
	uint8_t mux_shift;
	uint8_t div_mask;
};

struct meson_gate {
	uint16_t id;
	uint16_t reg;
	uint8_t bit;
	const struct meson_divider *divider;
};

struct meson_clock_config {
	const struct device *syscon;
	const struct meson_gate *gates;
	uint8_t count;
	uint8_t bus_id;
};

struct meson_clock_data {
	mm_reg_t base;
	struct k_spinlock lock;
	atomic_t cpu_busy;
	uint32_t cpu_limit[2];
	uint32_t cpu_boot[2];
	uint32_t programmed;
	uint32_t pll_busy;
	uint32_t pll_starting;
	uint32_t mpll_supply;
	bool ldo_owned;
};

static const struct meson_gate *meson_find_gate(const struct meson_clock_config *config,
						clock_control_subsys_t sys)
{
	for (uint8_t i = 0U; i < config->count; i++) {
		if ((uintptr_t)sys == config->gates[i].id) {
			return &config->gates[i];
		}
	}

	return NULL;
}

static uint8_t meson_gate_parent(const struct meson_gate *gate, uint32_t value)
{
	const struct meson_divider *divider = gate->divider;

	value >>= (gate->bit >= 16U) ? 16U : 0U;
	return divider->parents[(value >> divider->mux_shift) & 7U];
}

static bool meson_pll_busy(const struct meson_clock_data *data, uintptr_t id)
{
	return (id < 32U) && ((data->pll_busy & MESON_BIT(id)) != 0U);
}

BUILD_ASSERT((MESON_G12B_CLK_GP0_PLL < 32U) && (MESON_G12B_CLK_MPLL3 < 32U),
	     "Programmable PLL IDs must fit the ownership and busy masks");
BUILD_ASSERT((MESON_G12B_CLK_FCLK_DIV2 == (MESON_G12B_CLK_FIXED_PLL + 1U)) &&
		     (MESON_G12B_CLK_GP0_PLL == (MESON_G12B_CLK_FCLK_DIV7 + 1U)) &&
		     (MESON_G12B_CLK_FCLK_DIV3 == (MESON_G12B_CLK_FCLK_DIV2 + 1U)) &&
		     (MESON_G12B_CLK_FCLK_DIV4 == (MESON_G12B_CLK_FCLK_DIV2 + 2U)) &&
		     (MESON_G12B_CLK_FCLK_DIV5 == (MESON_G12B_CLK_FCLK_DIV2 + 3U)) &&
		     (MESON_G12B_CLK_FCLK_DIV7 == (MESON_G12B_CLK_FCLK_DIV2 + 4U)),
	     "FCLK IDs must follow the divider table order");
BUILD_ASSERT((MESON_G12B_CLK_MPLL1 == (MESON_G12B_CLK_MPLL0 + 1U)) &&
		     (MESON_G12B_CLK_MPLL2 == (MESON_G12B_CLK_MPLL0 + 2U)) &&
		     (MESON_G12B_CLK_MPLL3 == (MESON_G12B_CLK_MPLL0 + 3U)),
	     "MPLL IDs must follow the register order");

static bool meson_programmable_pll(const struct device *dev, uintptr_t id)
{
	const struct meson_clock_config *config = dev->config;

	return (config->bus_id == MESON_G12B_CLK81) &&
	       ((id == MESON_G12B_CLK_GP0_PLL) ||
		((id >= MESON_G12B_CLK_MPLL0) && (id <= MESON_G12B_CLK_MPLL3)));
}

static mm_reg_t meson_mpll_reg(mm_reg_t base, uintptr_t id)
{
	return base + HHI_MPLL + 4U + (id - MESON_G12B_CLK_MPLL0) * 8U;
}

static int meson_dco_rate(uint32_t ctrl, uint32_t frac, uint32_t m_mask, uint64_t *hz)
{
	uint32_t n = FIELD_GET(PLL_N, ctrl);
	uint32_t m = (ctrl & m_mask) * PLL_SCALE;
	uint32_t delta = FIELD_GET(PLL_FRAC, frac);

	if (((ctrl & (PLL_LOCK | PLL_ENABLE | PLL_RESET)) != (PLL_LOCK | PLL_ENABLE)) ||
	    (n == 0U) || (m == 0U)) {
		return -EAGAIN;
	}

	if ((frac & PLL_FRAC_NEG) != 0U) {
		if (delta >= m) {
			return -EAGAIN;
		}
		m -= delta;
	} else {
		m += delta;
	}

	/* MPLLs and the /2.5 output tap the DCO before the output divider. */
	*hz = (uint64_t)XTAL_HZ * (uint64_t)m / ((uint64_t)n * (uint64_t)PLL_SCALE);
	return 0;
}

/* GP0 and the system PLLs ignore CNTL1 in integer divider mode. */
static uint32_t meson_pll_fraction(mm_reg_t pll)
{
	return ((sys_read32(pll + 12U) & PLL_DIV_MODE) != 0U) ? sys_read32(pll + 4U) : 0U;
}

static int meson_pll_rate(mm_reg_t base, uintptr_t id, uint32_t *rate)
{
	static const struct {
		uint8_t bit;
		uint8_t divisor;
	} fclk[] = {{24U, 2U}, {20U, 3U}, {21U, 4U}, {22U, 5U}, {23U, 7U}};
	bool gp0 = id == MESON_G12B_CLK_GP0_PLL;
	mm_reg_t pll = base + (gp0 ? HHI_GP0_PLL : HHI_FIXED_PLL);
	uint32_t ctrl = sys_read32(pll);
	uint32_t frac = gp0 ? meson_pll_fraction(pll) : sys_read32(pll + 4U);
	uint32_t od = FIELD_GET(gp0 ? PLL_WIDE_OD : PLL_OD, ctrl);
	uint64_t hz;
	int ret = meson_dco_rate(ctrl, frac, PLL_M, &hz);

	if (ret != 0) {
		return ret;
	}
	if ((id >= MESON_G12B_CLK_MPLL0) && (id <= MESON_G12B_CLK_MPLL3)) {
		uint32_t cfg = sys_read32(meson_mpll_reg(base, id));
		uint32_t n2 = FIELD_GET(MPLL_N2, cfg);
		uint32_t sdm = ((cfg & MPLL_SDM_ENABLE) != 0U) ? FIELD_GET(MPLL_SDM, cfg) : 0U;

		if (((cfg & MPLL_ENABLE) == 0U) || (n2 < 4U)) {
			return -EAGAIN;
		}
		hz = hz * (uint64_t)MPLL_SCALE /
		     (2ULL * ((uint64_t)n2 * (uint64_t)MPLL_SCALE + (uint64_t)sdm));
	} else if (id == MESON_G12B_CLK_FCLK_DIV2P5) {
		if ((frac & MESON_BIT(25)) == 0U) {
			return -EAGAIN;
		}
		hz /= 5ULL;
	} else {
		hz >>= od;
		if ((id >= MESON_G12B_CLK_FCLK_DIV2) && (id <= MESON_G12B_CLK_FCLK_DIV7)) {
			size_t index = id - MESON_G12B_CLK_FCLK_DIV2;

			if ((frac & MESON_BIT(fclk[index].bit)) == 0U) {
				return -EAGAIN;
			}
			hz /= (uint64_t)fclk[index].divisor;
		}
	}

	if (hz > UINT32_MAX) {
		return -ERANGE;
	}
	*rate = (uint32_t)hz;
	return 0;
}

static uint8_t meson_bus_parent(uint32_t ctrl)
{
	static const uint8_t parents[] = {
		SRC_XTAL,
		UINT8_MAX,
		MESON_G12B_CLK_FCLK_DIV7,
		MESON_G12B_CLK_MPLL1,
		MESON_G12B_CLK_MPLL2,
		MESON_G12B_CLK_FCLK_DIV4,
		MESON_G12B_CLK_FCLK_DIV3,
		MESON_G12B_CLK_FCLK_DIV5,
	};

	return ((ctrl & CLK81_USE_DIV) != 0U) ? parents[FIELD_GET(CLK81_SOURCE, ctrl)] : SRC_XTAL;
}

static int meson_ee_rate(mm_reg_t base, uint32_t *rate)
{
	uint32_t ctrl = sys_read32(base + HHI_CLK81);
	uint8_t parent = meson_bus_parent(ctrl);
	uint32_t divisor = 1U;
	int ret = 0;

	if ((ctrl & CLK81_USE_DIV) != 0U) {
		if ((ctrl & CLK81_DIV_ENABLE) == 0U) {
			return -EAGAIN;
		}
		divisor += ((ctrl & CLK81_LONG_DIV) != 0U) ? FIELD_GET(CLK81_DIV15, ctrl)
							   : FIELD_GET(CLK81_DIV7, ctrl);
	}

	if (parent == UINT8_MAX) {
		return -ENOTSUP;
	}
	/* Bit 9 selects the slow input shared by the bypass and divider source 0. */
	if (parent != SRC_XTAL) {
		ret = meson_pll_rate(base, parent, rate);
	} else if ((ctrl & CLK81_RTC) != 0U) {
#if DT_NODE_HAS_STATUS_OKAY(AO)
		const struct device *ao = DEVICE_DT_GET(AO);

		if (!device_is_ready(ao)) {
			LOG_ERR_DEVICE_NOT_READY(ao);
			return -ENODEV;
		}
		ret = clock_control_get_rate(ao, UINT_TO_POINTER(MESON_G12B_AO_CLK_RTC), rate);
#else
		return -ENOTSUP;
#endif /* DT_NODE_HAS_STATUS_OKAY(AO) */
	} else {
		*rate = XTAL_HZ;
	}
	if (ret == 0) {
		*rate /= divisor;
	}
	return ret;
}

static int meson_parent_rate(mm_reg_t base, uint8_t parent, uint32_t *rate)
{
	switch (parent) {
	case SRC_XTAL:
		*rate = XTAL_HZ;
		return 0;
	case MESON_G12B_CLK81:
		return meson_ee_rate(base, rate);
	default:
		return meson_pll_rate(base, parent, rate);
	}
}

static int meson_clock_update_fields(struct meson_clock_data *data, const struct meson_gate *gate,
				     uint32_t mask, uint32_t bits, uint32_t busy_mask)
{
	mm_reg_t addr = data->base + gate->reg;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	uint32_t value = sys_read32(addr);

	if (gate->divider != NULL) {
		uint8_t parent = meson_gate_parent(gate, value);

		if (meson_pll_busy(data, parent)) {
			k_spin_unlock(&data->lock, key);
			return -EBUSY;
		}
		/* An open gate pins its PLL and would prevent starting a stopped parent. */
		if ((bits & mask & MESON_BIT(gate->bit)) != 0U) {
			uint32_t rate;
			int ret;

			if (parent == MESON_G12B_CLK81) {
				/* CLK81 may query the AO device for the RTC rate. */
				k_spin_unlock(&data->lock, key);
				ret = meson_parent_rate(data->base, parent, &rate);
				key = k_spin_lock(&data->lock);
				value = sys_read32(addr);
				if (meson_gate_parent(gate, value) != parent) {
					ret = -EBUSY;
				}
			} else {
				ret = meson_parent_rate(data->base, parent, &rate);
			}

			if (ret != 0) {
				k_spin_unlock(&data->lock, key);
				return ret;
			}
		}
	}
	if ((value & mask) != (bits & mask)) {
		if ((value & busy_mask) != 0U) {
			k_spin_unlock(&data->lock, key);
			return -EBUSY;
		}
		sys_write32((value & ~mask) | (bits & mask), addr);
		value = sys_read32(addr);
	}
	k_spin_unlock(&data->lock, key);

	/* Firmware can lock clock registers against non-secure writes. */
	return ((value & mask) == (bits & mask)) ? 0 : -EIO;
}

#if DT_NODE_HAS_STATUS_OKAY(AO)
static int meson_rtc_rate(mm_reg_t base, bool internal, uint32_t *rate)
{
	uint32_t power;
	uint32_t ctrl;
	uint32_t counts;
	uint32_t n1;

	power = sys_read32(base + AO_POWER);
	if (!internal) {
		uint32_t source = FIELD_GET(RTC_SOURCE, power);

#if DT_CLOCKS_HAS_NAME(AO, ext_32k_0)
		if (source == 1U) {
			*rate = (uint32_t)DT_PROP_OR(EXT_RTC, clock_frequency, 0);
			return 0;
		}
#endif /* DT_CLOCKS_HAS_NAME(AO, ext_32k_0) */
		if (source != 0U) {
			return -ENOTSUP;
		}
	}

	if ((power & AO_XTAL_ENABLE) == 0U) {
		return -EAGAIN;
	}

	ctrl = sys_read32(base + AO_RTC);
	counts = sys_read32(base + AO_RTC + 4U);
	if ((ctrl & RTC_GATES) != RTC_GATES) {
		return -EAGAIN;
	}

	n1 = FIELD_GET(RTC_FIRST, ctrl) + 1U;
	if ((counts & RTC_BYPASS) != 0U) {
		*rate = XTAL_HZ;
	} else if ((ctrl & RTC_DUAL) == 0U) {
		*rate = XTAL_HZ / n1;
	} else {
		uint32_t n2 = FIELD_GET(RTC_SECOND, ctrl) + 1U;
		uint64_t m1 = (uint64_t)FIELD_GET(RTC_FIRST, counts) + 1ULL;
		uint64_t m2 = (uint64_t)FIELD_GET(RTC_SECOND, counts) + 1ULL;

		/* Alternate m1 periods of divide-by-n1 with m2 periods of divide-by-n2. */
		*rate = (uint32_t)DIV_ROUND_CLOSEST((uint64_t)XTAL_HZ * (m1 + m2),
						    (uint64_t)n1 * m1 + (uint64_t)n2 * m2);
	}
	return 0;
}

static int meson_ao_bus_rate(const struct device *dev, uint32_t *rate)
{
	const struct meson_clock_data *data = dev->data;
	const struct device *parent = DEVICE_DT_GET(EE);

	if ((sys_read32(data->base + AO_POWER) & AO_USE_RTC) != 0U) {
		return meson_rtc_rate(data->base, false, rate);
	}
	if (!device_is_ready(parent)) {
		LOG_ERR_DEVICE_NOT_READY(parent);
		return -ENODEV;
	}
	return clock_control_get_rate(parent, UINT_TO_POINTER(MESON_G12B_CLK81), rate);
}

static int meson_ao_get_rate(const struct device *dev, clock_control_subsys_t sys, uint32_t *rate)
{
	const struct meson_clock_data *data = dev->data;
	uintptr_t id = (uintptr_t)sys;

	if (rate == NULL) {
		return -EINVAL;
	}
	if ((id == MESON_G12B_AO_CLK_32K) || (id == MESON_G12B_AO_CLK_RTC)) {
		return meson_rtc_rate(data->base, id == MESON_G12B_AO_CLK_32K, rate);
	}
	if ((id == MESON_G12B_AO_CLK_SAR_ADC_SEL) || (id == MESON_G12B_AO_CLK_SAR_ADC_CLK)) {
		uint32_t value = sys_read32(data->base + AO_SAR_CLK);
		uint32_t source = FIELD_GET(SAR_CLK_SOURCE, value);

		if (source == 0U) {
			*rate = XTAL_HZ;
		} else if (source == 1U) {
			int ret = meson_ao_bus_rate(dev, rate);

			if (ret != 0) {
				return ret;
			}
		} else {
			return -ENOTSUP;
		}
		if (id == MESON_G12B_AO_CLK_SAR_ADC_CLK) {
			*rate /= (value & SAR_CLK_DIV) + 1U;
		}
		return 0;
	}
	if ((id != MESON_G12B_AO_CLK81) && (meson_find_gate(dev->config, sys) == NULL)) {
		return -ENOTSUP;
	}
	return meson_ao_bus_rate(dev, rate);
}

static int meson_ao_set_rate(const struct device *dev, clock_control_subsys_t sys,
			     clock_control_subsys_rate_t rate)
{
	const struct meson_gate *gate = meson_find_gate(dev->config, sys);
	uintptr_t target = (uintptr_t)rate;
	uint32_t divisor;

	if ((target == 0U) || (target > UINT32_MAX)) {
		return -EINVAL;
	}
	if (((uintptr_t)sys != MESON_G12B_AO_CLK_SAR_ADC_CLK) || (gate == NULL)) {
		return -ENOTSUP;
	}

	/* Use the crystal so bus clock changes cannot affect conversions. */
	divisor = (uint32_t)DIV_ROUND_UP((uint64_t)XTAL_HZ, (uint64_t)target);
	if (divisor > (SAR_CLK_DIV + 1U)) {
		return -ERANGE;
	}
	/* Only switch the source or divider while the conversion clock is gated off. */
	return meson_clock_update_fields(dev->data, gate, SAR_CLK_SOURCE | SAR_CLK_DIV,
					 FIELD_PREP(SAR_CLK_SOURCE, 0U) |
						 FIELD_PREP(SAR_CLK_DIV, divisor - 1U),
					 MESON_BIT(gate->bit));
}
#endif /* DT_NODE_HAS_STATUS_OKAY(AO) */

static mm_reg_t meson_cpu_reg(mm_reg_t base, bool big)
{
	return base + (big ? HHI_CPUB : HHI_CPU);
}

static int meson_cpu_sys_rate(mm_reg_t base, bool big, uint32_t *rate)
{
	mm_reg_t pll = base + (big ? HHI_SYS_PLL : HHI_SYS1_PLL);
	uint32_t cfg = sys_read32(pll);
	uint64_t hz;
	int ret = meson_dco_rate(cfg, meson_pll_fraction(pll), big ? PLL_M : SYS1_PLL_M, &hz);

	if (ret != 0) {
		return ret;
	}
	hz >>= FIELD_GET(PLL_WIDE_OD, cfg);
	if (hz > UINT32_MAX) {
		return -ERANGE;
	}
	*rate = (uint32_t)hz;
	return 0;
}

static bool meson_cpu_stable(uint32_t ctrl)
{
	return ((ctrl & CPU_BUSY) == 0U) &&
	       (FIELD_GET(CPU_MUX_STATUS, ctrl) == FIELD_GET(CPU_MUX_SELECT, ctrl));
}

static int meson_cpu_rate(mm_reg_t base, bool big, uint32_t ctrl, uint32_t *rate)
{
	if (!meson_cpu_stable(ctrl)) {
		return -EBUSY;
	}
	if ((ctrl & CPU_SYS) != 0U) {
		return meson_cpu_sys_rate(base, big, rate);
	}

	uint32_t path = ((ctrl & CPU_PATH1) != 0U) ? (ctrl >> 16U) : ctrl;
	uint32_t sel = FIELD_GET(CPU_SRC, path);
	int ret;

	if (sel == 0U) {
		*rate = XTAL_HZ;
		ret = 0;
	} else if (sel <= 2U) {
		ret = meson_pll_rate(
			base, (uintptr_t)MESON_G12B_CLK_FCLK_DIV2 + (uintptr_t)sel - 1U, rate);
	} else {
		return -ENOTSUP;
	}
	if ((ret == 0) && ((path & CPU_USE_DIV) != 0U)) {
		*rate /= FIELD_GET(CPU_DIV, path) + 1U;
	}
	return ret;
}

static void meson_cpu_write(mm_reg_t addr, uint32_t ctrl)
{
	sys_write32(ctrl & ~MESON_MASK(31, 28), addr);
}

static int meson_cpu_select_path(mm_reg_t addr, uint32_t next)
{
	meson_cpu_write(addr, next);
	for (uint32_t i = 0U; i < 100U; i++) {
		uint32_t value = sys_read32(addr);

		if ((value & CPU_BUSY) == 0U) {
			if (((value ^ next) & CPU_MUX_SELECT) != 0U) {
				return -EIO;
			}
			if (meson_cpu_stable(value)) {
				return 0;
			}
		}
		k_busy_wait(1U);
	}
	return -ETIMEDOUT;
}

static int meson_cpu_select(mm_reg_t addr, uint32_t ctrl, uint32_t selector)
{
	int ret = meson_cpu_select_path(addr, ctrl ^ selector);

	/* Undo only this mux stage so its input is stable during recovery. */
	if ((ret == -ETIMEDOUT) && (meson_cpu_select_path(addr, ctrl) != 0)) {
		ret = -EIO;
	}
	barrier_dsync_fence_full();
	barrier_isync_fence_full();
	return ret;
}

static int meson_cpu_switch(struct meson_clock_data *data, bool big, uint32_t req)
{
	mm_reg_t addr = meson_cpu_reg(data->base, big);
	uint32_t old = sys_read32(addr);
	uint32_t index = big ? 1U : 0U;
	uint32_t limit = data->cpu_limit[index];
	uint32_t current;
	uint32_t ctrl;
	uint32_t mask;
	int ret = meson_cpu_rate(data->base, big, old, &current);

	if (ret != 0) {
		return ret;
	}
	if ((old & CPU_MANUAL) != 0U) {
		return -ENOTSUP;
	}
	/* The first transition starts at the firmware's fixed-voltage operating point. */
	if (limit == 0U) {
		limit = current;
		data->cpu_limit[index] = limit;
		data->cpu_boot[index] = old;
	}
	if (req > limit) {
		return -ERANGE;
	}
	if (req == current) {
		return 0;
	}

	uint32_t shift = ((old & CPU_PATH1) != 0U) ? 0U : 16U;
	uint32_t best = 0U;
	uint32_t path = 0U;

	if (req == limit) {
		uint32_t boot = data->cpu_boot[index];
		uint32_t hz;

		/* Preserve the original divider even when its rate rounded down. */
		ret = meson_cpu_rate(data->base, big, boot, &hz);
		if ((ret != 0) || (hz != limit)) {
			return -EAGAIN;
		}
		if ((boot & CPU_SYS) != 0U) {
			return meson_cpu_select(addr, old, CPU_SYS);
		}
		path = (boot >> (((boot & CPU_PATH1) != 0U) ? 16U : 0U)) &
		       (CPU_SRC | CPU_USE_DIV | CPU_DIV);
		best = limit;
	}

	for (uint32_t sel = 1U; (sel <= 2U) && (best < req); sel++) {
		uint32_t parent;
		uint32_t divisor;

		ret = meson_pll_rate(data->base,
				     (uintptr_t)MESON_G12B_CLK_FCLK_DIV2 + (uintptr_t)sel - 1U,
				     &parent);
		if (ret != 0) {
			continue;
		}
		divisor = (uint32_t)DIV_ROUND_UP((uint64_t)parent, (uint64_t)req);
		if ((divisor == 0U) || (divisor > 64U) || ((parent / divisor) <= best)) {
			continue;
		}
		best = parent / divisor;
		path = sel | ((divisor > 1U) ? CPU_USE_DIV : 0U) |
		       FIELD_PREP(CPU_DIV, divisor - 1U);
	}
	if (best == 0U) {
		return -ERANGE;
	}
	if (best == current) {
		return 0;
	}
	/* Arm the dynamic divider before changing the inactive path. */
	if ((old & CPU_DYN_ENABLE) == 0U) {
		meson_cpu_write(addr, old | CPU_DYN_ENABLE);
		if ((sys_read32(addr) & CPU_DYN_ENABLE) == 0U) {
			return -EIO;
		}
	}
	mask = ((CPU_SRC | CPU_USE_DIV | CPU_DIV) << shift) | CPU_DYN_ENABLE;
	ctrl = (old & ~mask) | (path << shift);
	meson_cpu_write(addr, ctrl);
	if (((sys_read32(addr) ^ ctrl) & mask) != 0U) {
		meson_cpu_write(addr, old);
		return -EIO;
	}

	/* The final mux must stay on the system PLL until the dynamic mux settles. */
	ret = meson_cpu_select(addr, ctrl, CPU_PATH1);
	if ((ret != 0) || ((old & CPU_SYS) == 0U)) {
		return ret;
	}
	return meson_cpu_select(addr, ctrl ^ CPU_PATH1, CPU_SYS);
}

/* Reserve only the affected cluster. Mux polling must not mask interrupts. */
static int meson_cpu_access(struct meson_clock_data *data, bool big, uint32_t req, uint32_t *rate)
{
	int cluster = big ? 1 : 0;
	int ret;

	if (atomic_test_and_set_bit(&data->cpu_busy, cluster)) {
		return -EBUSY;
	}
	if (req == 0U) {
		uint32_t ctrl = sys_read32(meson_cpu_reg(data->base, big));

		ret = meson_cpu_rate(data->base, big, ctrl, rate);
	} else {
		ret = meson_cpu_switch(data, big, req);
	}
	atomic_clear_bit(&data->cpu_busy, cluster);
	return ret;
}

/*
 * Only CLK81, SPI and SD/eMMC are modeled. Firmware-owned PLLs stay reserved
 * for other consumers such as display, audio and Ethernet.
 */
static bool meson_pll_in_use(const struct device *dev, uintptr_t id)
{
	const struct meson_clock_config *config = dev->config;
	const struct meson_clock_data *data = dev->data;

	if (meson_bus_parent(sys_read32(data->base + HHI_CLK81)) == id) {
		return true;
	}
	for (size_t i = 0U; i < config->count; i++) {
		const struct meson_gate *gate = &config->gates[i];
		uint32_t value;

		if (gate->divider == NULL) {
			continue;
		}
		value = sys_read32(data->base + gate->reg);
		if (((value & MESON_BIT(gate->bit)) != 0U) &&
		    (meson_gate_parent(gate, value) == id)) {
			return true;
		}
	}
	return false;
}

static int meson_write_fields(mm_reg_t addr, uint32_t mask, uint32_t bits)
{
	uint32_t value = (sys_read32(addr) & ~mask) | (bits & mask);

	sys_write32(value, addr);
	return (((sys_read32(addr) ^ value) & mask) == 0U) ? 0 : -EIO;
}

static int meson_gp0_start(mm_reg_t pll, uint32_t ctrl)
{
	uint32_t enabled = (ctrl | PLL_ENABLE) & ~PLL_RESET;
	uint32_t polls = GP0_LOCK_TIMEOUT_US / GP0_LOCK_POLL_US;

	sys_write32(enabled | PLL_RESET, pll);
	if ((sys_read32(pll) & (PLL_RESET | PLL_ENABLE)) != (PLL_RESET | PLL_ENABLE)) {
		return -EIO;
	}
	k_busy_wait(10U);
	sys_write32(enabled, pll);
	if ((sys_read32(pll) & (PLL_RESET | PLL_ENABLE)) != PLL_ENABLE) {
		return -EIO;
	}

	while ((sys_read32(pll) & PLL_LOCK) == 0U) {
		if (polls == 0U) {
			return -ETIMEDOUT;
		}
		k_busy_wait(GP0_LOCK_POLL_US);
		polls--;
	}

	return 0;
}

static int meson_gp0_change(mm_reg_t pll, uint32_t req, bool enable)
{
	/* Writable fields and tuning values for GP0 CNTL2 through CNTL6. */
	static const struct {
		uint32_t mask;
		uint32_t value;
	} tuning[] = {
		{0x0073f1f3U, 0U},          {0xfffffc00U, 0x48681c00U | PLL_DIV_MODE},
		{0x77773ff3U, 0x33771290U}, {0x7f3fffffU, 0x39272000U},
		{0xffff777fU, 0x56540000U},
	};
	uint32_t old = sys_read32(pll) & ~GP0_LOCK_STATUS;
	uint32_t old_frac = 0U;
	uint32_t ctrl = old;
	uint32_t frac = 0U;
	uint32_t saved[ARRAY_SIZE(tuning)];
	bool start = enable && ((old & PLL_ENABLE) == 0U);
	int ret = 0;

	if (req != 0U) {
		uint64_t dco = (uint64_t)req;
		uint32_t od = 0U;
		uint32_t scaled;

		if ((dco < (GP0_MIN_DCO_HZ >> GP0_MAX_OD)) || (req > 1000000000U)) {
			return -ERANGE;
		}
		/* Keep the DCO in the 3..6 GHz band with N = 1. */
		while (dco < GP0_MIN_DCO_HZ) {
			dco *= 2ULL;
			od++;
		}
		scaled = (uint32_t)(dco * (uint64_t)PLL_SCALE / (uint64_t)XTAL_HZ);
		ctrl &= ~(PLL_WIDE_OD | PLL_N | PLL_M);
		ctrl |= FIELD_PREP(PLL_WIDE_OD, od) | FIELD_PREP(PLL_N, 1U) |
			FIELD_PREP(PLL_M, scaled / PLL_SCALE);
		old_frac = sys_read32(pll + 4U);
		frac = (old_frac & ~(PLL_FRAC_NEG | PLL_FRAC)) | (scaled % PLL_SCALE);
	}

	/* Keep GP0 disabled and in reset until all tuning words are in place. */
	ctrl = (ctrl | PLL_RESET) & ~PLL_ENABLE;
	sys_write32(ctrl, pll);
	if (((sys_read32(pll) ^ ctrl) & (PLL_RESET | PLL_ENABLE | PLL_WIDE_OD | PLL_N | PLL_M)) !=
	    0U) {
		sys_write32(old, pll);
		return -EIO;
	}
	if (req != 0U) {
		sys_write32(frac, pll + 4U);
		if (((sys_read32(pll + 4U) ^ frac) & (PLL_FRAC_NEG | PLL_FRAC)) != 0U) {
			ret = -EIO;
		}
	}
	if (start) {
		for (size_t i = 0U; i < ARRAY_SIZE(tuning); i++) {
			mm_reg_t addr = pll + 8U + i * sizeof(uint32_t);

			saved[i] = sys_read32(addr);
			if (meson_write_fields(addr, tuning[i].mask, tuning[i].value) != 0) {
				ret = -EIO;
			}
		}
	}
	if (enable && (ret == 0)) {
		ret = meson_gp0_start(pll, ctrl);
	}
	if (ret != 0) {
		sys_write32((old | PLL_RESET) & ~PLL_ENABLE, pll);
		if (req != 0U) {
			sys_write32(old_frac, pll + 4U);
		}
		if (start) {
			for (size_t i = 0U; i < ARRAY_SIZE(saved); i++) {
				sys_write32(saved[i], pll + 8U + i * sizeof(uint32_t));
			}
		}
		if ((old & PLL_ENABLE) != 0U) {
			if (meson_gp0_start(pll, old) != 0) {
				/* Do not leave an unlocked output driving consumers. */
				sys_write32((old | PLL_RESET) & ~PLL_ENABLE, pll);
				return -EIO;
			}
		} else {
			sys_write32(old, pll);
		}
	}
	return ret;
}

static bool meson_mpll_active(mm_reg_t base)
{
	for (uintptr_t id = MESON_G12B_CLK_MPLL0; id <= MESON_G12B_CLK_MPLL3; id++) {
		if ((sys_read32(meson_mpll_reg(base, id)) & MPLL_ENABLE) != 0U) {
			return true;
		}
	}
	return false;
}

static int meson_mpll_release_ldo(struct meson_clock_data *data)
{
	int ret;

	if (!data->ldo_owned || meson_mpll_active(data->base)) {
		return 0;
	}

	ret = meson_write_fields(data->base + HHI_MPLL, MPLL_LDO_MASK, data->mpll_supply);
	if (ret == 0) {
		data->ldo_owned = false;
	}
	return ret;
}

static int meson_mpll_change(struct meson_clock_data *data, uintptr_t id, uint32_t req, bool enable)
{
	mm_reg_t base = data->base;
	mm_reg_t supply = base + HHI_MPLL;
	mm_reg_t addr = meson_mpll_reg(base, id);
	uint32_t old = sys_read32(addr);
	uint32_t ctrl = old;
	uint32_t saved_vref = 0U;
	bool start = enable && ((old & MPLL_ENABLE) == 0U);
	int ret = 0;

	if (req != 0U) {
		mm_reg_t fixed = base + HHI_FIXED_PLL;
		uint64_t hz;
		uint64_t divisor;

		ret = meson_dco_rate(sys_read32(fixed), sys_read32(fixed + 4U), PLL_M, &hz);

		if (ret != 0) {
			return ret;
		}
		/* Round the 9.14 divisor up so the output never exceeds the request. */
		divisor = DIV_ROUND_UP(hz * (uint64_t)MPLL_SCALE, 2ULL * (uint64_t)req);
		if ((req > 500000000U) || (divisor < (4ULL * (uint64_t)MPLL_SCALE)) ||
		    (divisor >= (512ULL * (uint64_t)MPLL_SCALE))) {
			return -ERANGE;
		}
		ctrl &= ~(MPLL_N2 | MPLL_SDM | MPLL_SS_ENABLE);
		ctrl |= MPLL_SDM_ENABLE | FIELD_PREP(MPLL_N2, (uint32_t)divisor / MPLL_SCALE) |
			((uint32_t)divisor % MPLL_SCALE);
	}
	if (start) {
		uint32_t trim;

		/* Finish any failed restore before saving a new trim value. */
		ret = meson_mpll_release_ldo(data);
		if (ret != 0) {
			return ret;
		}
		trim = sys_read32(supply);
		/* Preserve the shared LDO if firmware already enabled it. */
		if ((trim & MPLL_LDO_ENABLE) == 0U) {
			if (meson_mpll_active(base)) {
				return -EBUSY;
			}
			data->mpll_supply = trim;
			data->ldo_owned = true;
			ret = meson_write_fields(supply, MPLL_LDO_MASK, MPLL_LDO_TRIM);
			if (ret != 0) {
				return (meson_mpll_release_ldo(data) == 0) ? ret : -EIO;
			}
			k_busy_wait(MPLL_LDO_SETTLE_US);
		}
		saved_vref = sys_read32(addr + 4U);
		if (meson_write_fields(addr + 4U, MPLL_VREF_MASK, MPLL_LOAD_VREF) != 0) {
			ret = -EIO;
			goto restore;
		}
	}
	ctrl = enable ? (ctrl | MPLL_ENABLE) : (ctrl & ~MPLL_ENABLE);
	sys_write32(ctrl, addr);
	if (((sys_read32(addr) ^ ctrl) & MPLL_CTRL_MASK) != 0U) {
		sys_write32(old, addr);
		ret = -EIO;
	}
restore:
	if ((ret != 0) && start) {
		sys_write32(saved_vref, addr + 4U);
	}
	if ((req == 0U) && (meson_mpll_release_ldo(data) != 0)) {
		return -EIO;
	}
	return ret;
}

/* A nonzero request changes only the rate. Zero selects a gate operation. */
static int meson_pll_change(const struct device *dev, uintptr_t id, uint32_t req, bool enable)
{
	struct meson_clock_data *data = dev->data;
	bool gp0 = id == MESON_G12B_CLK_GP0_PLL;
	mm_reg_t addr = gp0 ? data->base + HHI_GP0_PLL : meson_mpll_reg(data->base, id);
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	bool programmed = (data->programmed & MESON_BIT(id)) != 0U;
	bool running;
	uint32_t ctrl;
	int ret;

	if (meson_pll_busy(data, id)) {
		k_spin_unlock(&data->lock, key);
		return -EBUSY;
	}
	ctrl = sys_read32(addr);
	running = (ctrl & (gp0 ? PLL_ENABLE : MPLL_ENABLE)) != 0U;
	if ((req == 0U) && enable && running) {
		k_spin_unlock(&data->lock, key);
		if (gp0 && ((ctrl & (PLL_LOCK | PLL_RESET)) != PLL_LOCK)) {
			return -EAGAIN;
		}
		return 0;
	}

	/* Only MPLL gate changes share the supply and its saved trim. */
	if (!gp0 && (req == 0U) &&
	    ((data->pll_busy & MESON_MASK(MESON_G12B_CLK_MPLL3, MESON_G12B_CLK_MPLL0)) != 0U)) {
		k_spin_unlock(&data->lock, key);
		return -EBUSY;
	}

	if ((req == 0U) && !enable && !running) {
		/* A previous off may have stopped the PLL but failed to restore trim. */
		ret = gp0 ? 0 : meson_mpll_release_ldo(data);
		k_spin_unlock(&data->lock, key);
		return ret;
	}
	if ((running && !programmed) || meson_pll_in_use(dev, id)) {
		k_spin_unlock(&data->lock, key);
		return -EBUSY;
	}
	if ((req == 0U) && enable && !programmed) {
		k_spin_unlock(&data->lock, key);
		return -EAGAIN;
	}

	/* Keep unrelated gates available while the PLL settles. */
	if ((req == 0U) && enable) {
		data->pll_starting |= MESON_BIT(id);
	}
	enable = (req != 0U) ? running : enable;
	data->pll_busy |= MESON_BIT(id);
	k_spin_unlock(&data->lock, key);
	ret = gp0 ? meson_gp0_change(addr, req, enable) : meson_mpll_change(data, id, req, enable);
	key = k_spin_lock(&data->lock);
	if (ret == 0) {
		data->programmed |= MESON_BIT(id);
	}
	data->pll_starting &= ~MESON_BIT(id);
	data->pll_busy &= ~MESON_BIT(id);
	k_spin_unlock(&data->lock, key);
	return ret;
}

static int meson_gate_set(const struct device *dev, clock_control_subsys_t sys, bool enable)
{
	const struct meson_gate *gate = meson_find_gate(dev->config, sys);

	if (meson_programmable_pll(dev, (uintptr_t)sys)) {
		return meson_pll_change(dev, (uintptr_t)sys, 0U, enable);
	}
	if (gate == NULL) {
		return -ENOTSUP;
	}

	return meson_clock_update_fields(dev->data, gate, MESON_BIT(gate->bit),
					 enable ? MESON_BIT(gate->bit) : 0U, 0U);
}

static int meson_clock_on(const struct device *dev, clock_control_subsys_t sys)
{
	return meson_gate_set(dev, sys, true);
}

static int meson_clock_off(const struct device *dev, clock_control_subsys_t sys)
{
	return meson_gate_set(dev, sys, false);
}

static enum clock_control_status meson_clock_status(const struct device *dev,
						    clock_control_subsys_t sys)
{
	const struct meson_gate *gate = meson_find_gate(dev->config, sys);
	struct meson_clock_data *data = dev->data;
	uintptr_t id = (uintptr_t)sys;

	if (meson_programmable_pll(dev, id)) {
		bool gp0 = id == MESON_G12B_CLK_GP0_PLL;
		mm_reg_t addr = gp0 ? data->base + HHI_GP0_PLL : meson_mpll_reg(data->base, id);
		k_spinlock_key_t key = k_spin_lock(&data->lock);
		uint32_t value;

		if (meson_pll_busy(data, id)) {
			bool starting = (data->pll_starting & MESON_BIT(id)) != 0U;

			k_spin_unlock(&data->lock, key);
			return starting ? CLOCK_CONTROL_STATUS_STARTING
					: CLOCK_CONTROL_STATUS_UNKNOWN;
		}
		value = sys_read32(addr);
		k_spin_unlock(&data->lock, key);
		if ((value & (gp0 ? PLL_ENABLE : MPLL_ENABLE)) == 0U) {
			return CLOCK_CONTROL_STATUS_OFF;
		}
		if (gp0 && ((value & (PLL_LOCK | PLL_RESET)) != PLL_LOCK)) {
			return CLOCK_CONTROL_STATUS_STARTING;
		}
		return CLOCK_CONTROL_STATUS_ON;
	}
	if (gate == NULL) {
		const struct meson_clock_config *config = dev->config;
		uint32_t rate;

		if ((config->bus_id == MESON_G12B_CLK81) && (id == MESON_G12B_CLK_FIXED_PLL)) {
			uint32_t ctrl = sys_read32(data->base + HHI_FIXED_PLL);

			if ((ctrl & PLL_ENABLE) == 0U) {
				return CLOCK_CONTROL_STATUS_OFF;
			}
			return ((ctrl & (PLL_LOCK | PLL_RESET)) == PLL_LOCK)
				       ? CLOCK_CONTROL_STATUS_ON
				       : CLOCK_CONTROL_STATUS_STARTING;
		}
		switch (clock_control_get_rate(dev, sys, &rate)) {
		case 0:
			return CLOCK_CONTROL_STATUS_ON;
		case -EAGAIN:
			return CLOCK_CONTROL_STATUS_OFF;
		default:
			return CLOCK_CONTROL_STATUS_UNKNOWN;
		}
	}

	return ((sys_read32(data->base + gate->reg) & MESON_BIT(gate->bit)) != 0U)
		       ? CLOCK_CONTROL_STATUS_ON
		       : CLOCK_CONTROL_STATUS_OFF;
}

static int meson_ee_get_rate(const struct device *dev, clock_control_subsys_t sys, uint32_t *rate)
{
	const struct meson_clock_config *config = dev->config;
	struct meson_clock_data *data = dev->data;
	const struct meson_gate *gate;
	uintptr_t id = (uintptr_t)sys;

	if (rate == NULL) {
		return -EINVAL;
	}

	gate = meson_find_gate(config, sys);

	uint32_t divisor = 1U;
	int ret;

	if ((id == MESON_G12B_CLK_CPU) || (id == MESON_G12B_CLK_CPUB)) {
		return meson_cpu_access(data, id == MESON_G12B_CLK_CPUB, 0U, rate);
	}

	if (id == MESON_G12B_CLK_TS) {
		*rate = XTAL_HZ / ((sys_read32(data->base + HHI_TS) & TS_CLK_DIV) + 1U);
		return 0;
	}

	if ((id == config->bus_id) || ((gate != NULL) && (gate->divider == NULL))) {
		return meson_ee_rate(data->base, rate);
	}
	if ((gate == NULL) && !meson_programmable_pll(dev, id) &&
	    ((id < MESON_G12B_CLK_FIXED_PLL) || (id > MESON_G12B_CLK_FCLK_DIV7)) &&
	    (id != MESON_G12B_CLK_FCLK_DIV2P5)) {
		return -ENOTSUP;
	}

	/* Sample the mux and its programmable parent in the same critical section. */
	K_SPINLOCK(&data->lock) {
		if (gate != NULL) {
			uint32_t value = sys_read32(data->base + gate->reg);
			uint32_t shift = (gate->bit >= 16U) ? 16U : 0U;

			id = meson_gate_parent(gate, value);
			divisor += (value >> shift) & gate->divider->div_mask;
		}
		if (id != MESON_G12B_CLK81) {
			ret = meson_pll_busy(data, id)
				      ? -EBUSY
				      : meson_parent_rate(data->base, (uint8_t)id, rate);
		}
	}
	/* CLK81 pins its source and may need to query the AO controller. */
	if (id == MESON_G12B_CLK81) {
		ret = meson_ee_rate(data->base, rate);
	}
	if (ret == 0) {
		*rate /= divisor;
	}
	return ret;
}

static int meson_ee_set_rate(const struct device *dev, clock_control_subsys_t sys,
			     clock_control_subsys_rate_t rate)
{
	const struct meson_gate *gate = meson_find_gate(dev->config, sys);
	struct meson_clock_data *data = dev->data;
	const struct meson_divider *divider;
	uintptr_t target = (uintptr_t)rate;
	uintptr_t id = (uintptr_t)sys;
	uint32_t req;
	uint32_t best = 0U;
	uint32_t bits = 0U;
	uint32_t mask;
	uint32_t shift;

	if ((target == 0U) || (target > UINT32_MAX)) {
		return -EINVAL;
	}

	if ((id == MESON_G12B_CLK_CPU) || (id == MESON_G12B_CLK_CPUB)) {
		return meson_cpu_access(data, id == MESON_G12B_CLK_CPUB, (uint32_t)target, NULL);
	}
	if (meson_programmable_pll(dev, id)) {
		return meson_pll_change(dev, id, (uint32_t)target, false);
	}
	if ((gate == NULL) || (gate->divider == NULL)) {
		return -ENOTSUP;
	}

	/* Decode all firmware selections, but never select shared dynamic PLLs here. */
	req = (uint32_t)target;
	divider = gate->divider;
	for (uint8_t i = 0U; i < divider->selectable; i++) {
		uint32_t parent;
		uint32_t divisor;

		if (meson_parent_rate(data->base, divider->parents[i], &parent) != 0) {
			continue;
		}
		divisor = (uint32_t)DIV_ROUND_UP((uint64_t)parent, (uint64_t)req);
		if ((divisor == 0U) || (divisor > (divider->div_mask + 1U))) {
			continue;
		}
		if ((parent / divisor) > best) {
			best = parent / divisor;
			bits = ((uint32_t)i << divider->mux_shift) | (divisor - 1U);
			if (best == req) {
				break;
			}
		}
	}
	if (best == 0U) {
		return -ERANGE;
	}

	/* Each output occupies one half-word. Preserve both gates and the other output. */
	shift = (gate->bit >= 16U) ? 16U : 0U;
	mask = (7U << divider->mux_shift) | divider->div_mask;
	return meson_clock_update_fields(data, gate, mask << shift, bits << shift, 0U);
}

static DEVICE_API(clock_control, meson_ee_clock_api) = {
	.on = meson_clock_on,
	.off = meson_clock_off,
	.get_status = meson_clock_status,
	.get_rate = meson_ee_get_rate,
	.set_rate = meson_ee_set_rate,
};

BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(amlogic_g12b_clkc) == 1, "Expected one EE clock controller");
BUILD_ASSERT((DT_NODE_HAS_COMPAT(XTAL, fixed_clock) != 0) && (DT_NODE_HAS_STATUS_OKAY(XTAL) != 0) &&
		     ((uint32_t)DT_PROP_OR(XTAL, clock_frequency, 0) == XTAL_HZ),
	     "EE clock input must be an enabled 24 MHz fixed clock");

BUILD_ASSERT(IS_ENABLED(CONFIG_SYSCON_GENERIC), "Meson clocks require the syscon driver");
BUILD_ASSERT(CONFIG_SYSCON_INIT_PRIORITY <= CONFIG_CLOCK_CONTROL_INIT_PRIORITY,
	     "System controllers must initialize before their clocks");

#define SYSCON_SIZE(node) COND_CODE_1(DT_REG_HAS_IDX(node, 0), ((size_t)DT_REG_SIZE(node)), (0U))

#define CHECK_SYSCON(node, end, size)                                                              \
	BUILD_ASSERT((DT_NODE_HAS_COMPAT(DT_PARENT(node), syscon) != 0) &&                         \
			     (DT_NODE_HAS_STATUS_OKAY(DT_PARENT(node)) != 0) &&                    \
			     (SYSCON_SIZE(DT_PARENT(node)) >= (end)) &&                            \
			     (SYSCON_SIZE(DT_PARENT(node)) <= (size)),                             \
		     DT_NODE_PATH(node) " requires an enabled syscon with a valid register range")

CHECK_SYSCON(EE, HHI_SPICC + 4U, 0x400U);

static int meson_clock_init(const struct device *dev)
{
	const struct meson_clock_config *config = dev->config;
	struct meson_clock_data *data = dev->data;

	if (!device_is_ready(config->syscon)) {
		LOG_ERR_DEVICE_NOT_READY(config->syscon);
		return -ENODEV;
	}
	/* The syscon owns the mapping. Only this driver writes the clock registers. */
	return syscon_get_base(config->syscon, &data->base);
}

static const struct meson_divider spi = {
	.parents = {SRC_XTAL, MESON_G12B_CLK81, MESON_G12B_CLK_FCLK_DIV4, MESON_G12B_CLK_FCLK_DIV3,
		    MESON_G12B_CLK_FCLK_DIV2, MESON_G12B_CLK_FCLK_DIV5, MESON_G12B_CLK_FCLK_DIV7,
		    MESON_G12B_CLK_GP0_PLL},
	.selectable = 7U,
	.mux_shift = 7U,
	.div_mask = (uint8_t)MESON_MASK(5, 0),
};

static const struct meson_divider sd = {
	.parents = {SRC_XTAL, MESON_G12B_CLK_FCLK_DIV2, MESON_G12B_CLK_FCLK_DIV3,
		    MESON_G12B_CLK_FCLK_DIV5, MESON_G12B_CLK_FCLK_DIV7, MESON_G12B_CLK_MPLL2,
		    MESON_G12B_CLK_MPLL3, MESON_G12B_CLK_GP0_PLL},
	.selectable = 5U,
	.mux_shift = 9U,
	.div_mask = (uint8_t)MESON_MASK(6, 0),
};

static const struct meson_gate ee_gates[] = {
	{.id = MESON_G12B_CLK_ETH_PHY, .reg = HHI_GATES, .bit = 4U},
	{.id = MESON_G12B_CLK_SPICC0, .reg = HHI_GATES, .bit = 8U},
	{.id = MESON_G12B_CLK_I2C, .reg = HHI_GATES, .bit = 9U},
	{.id = MESON_G12B_CLK_RNG0, .reg = HHI_GATES, .bit = 12U},
	{.id = MESON_G12B_CLK_UART0, .reg = HHI_GATES, .bit = 13U},
	{.id = MESON_G12B_CLK_SPICC1, .reg = HHI_GATES, .bit = 14U},
	{.id = MESON_G12B_CLK_SD_EMMC_A, .reg = HHI_GATES, .bit = 24U},
	{.id = MESON_G12B_CLK_SD_EMMC_B, .reg = HHI_GATES, .bit = 25U},
	{.id = MESON_G12B_CLK_SD_EMMC_C, .reg = HHI_GATES, .bit = 26U},
	{.id = MESON_G12B_CLK_AUDIO, .reg = HHI_GATES + 4U, .bit = 0U},
	{.id = MESON_G12B_CLK_ETH, .reg = HHI_GATES + 4U, .bit = 3U},
	{.id = MESON_G12B_CLK_UART1, .reg = HHI_GATES + 4U, .bit = 16U},
	{.id = MESON_G12B_CLK_USB, .reg = HHI_GATES + 4U, .bit = 26U},
	{.id = MESON_G12B_CLK_HTX_PCLK, .reg = HHI_GATES + 8U, .bit = 4U},
	{.id = MESON_G12B_CLK_USB1_DDR, .reg = HHI_GATES + 8U, .bit = 8U},
	{.id = MESON_G12B_CLK_UART2, .reg = HHI_GATES + 8U, .bit = 15U},
	{.id = MESON_G12B_CLK_VPU_INTR, .reg = HHI_GATES + 8U, .bit = 25U},
	{.id = MESON_G12B_CLK_TS, .reg = HHI_TS, .bit = 8U},
	{.id = MESON_G12B_CLK_SPICC0_SCLK, .reg = HHI_SPICC, .bit = 6U, .divider = &spi},
	{.id = MESON_G12B_CLK_SPICC1_SCLK, .reg = HHI_SPICC, .bit = 22U, .divider = &spi},
	{.id = MESON_G12B_CLK_SD_EMMC_A_CLK0, .reg = HHI_SD_EMMC_AB, .bit = 7U, .divider = &sd},
	{.id = MESON_G12B_CLK_SD_EMMC_B_CLK0, .reg = HHI_SD_EMMC_AB, .bit = 23U, .divider = &sd},
	{.id = MESON_G12B_CLK_SD_EMMC_C_CLK0, .reg = HHI_SD_EMMC_C, .bit = 7U, .divider = &sd},
};

static const struct meson_clock_config ee_config = {
	.syscon = DEVICE_DT_GET(DT_PARENT(EE)),
	.gates = ee_gates,
	.count = ARRAY_SIZE(ee_gates),
	.bus_id = MESON_G12B_CLK81,
};
static struct meson_clock_data ee_data;

DEVICE_DT_DEFINE(EE, meson_clock_init, NULL, &ee_data, &ee_config, PRE_KERNEL_1,
		 CONFIG_CLOCK_CONTROL_INIT_PRIORITY, &meson_ee_clock_api);

#if DT_NODE_HAS_STATUS_OKAY(AO)
BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(amlogic_meson_g12a_aoclkc) == 1,
	     "Expected one AO clock controller");
BUILD_ASSERT((DT_CLOCKS_HAS_NAME(AO, xtal) != 0) && (DT_CLOCKS_HAS_NAME(AO, mpeg_clk) != 0) &&
		     ((DT_NUM_CLOCKS(AO) == 3) == (DT_CLOCKS_HAS_NAME(AO, ext_32k_0) != 0)),
	     "AO requires distinct xtal, mpeg-clk and optional ext-32k-0 inputs");
#if DT_CLOCKS_HAS_NAME(AO, mpeg_clk) && DT_CLOCKS_HAS_NAME(AO, xtal)
BUILD_ASSERT((DT_SAME_NODE(DT_CLOCKS_CTLR_BY_NAME(AO, mpeg_clk), EE) != 0) &&
		     ((uint32_t)DT_PHA_BY_NAME_OR(AO, clocks, mpeg_clk, id, UINT32_MAX) ==
		      MESON_G12B_CLK81),
	     "AO bus clock must be sourced from EE CLK81");
BUILD_ASSERT(DT_SAME_NODE(DT_CLOCKS_CTLR_BY_NAME(AO, xtal), XTAL) != 0,
	     "AO and EE must share the same crystal");
#endif /* mpeg-clk and xtal */
#if DT_CLOCKS_HAS_NAME(AO, ext_32k_0)
BUILD_ASSERT((DT_NODE_HAS_COMPAT(EXT_RTC, fixed_clock) != 0) &&
		     (DT_NODE_HAS_STATUS_OKAY(EXT_RTC) != 0) &&
		     (DT_PROP_OR(EXT_RTC, clock_frequency, 0) > 0),
	     "External RTC input must be an enabled fixed clock with a positive rate");
#endif /* DT_CLOCKS_HAS_NAME(AO, ext_32k_0) */
CHECK_SYSCON(AO, AO_RTC + 8U, 0x100U);

static DEVICE_API(clock_control, meson_ao_clock_api) = {
	.on = meson_clock_on,
	.off = meson_clock_off,
	.get_status = meson_clock_status,
	.get_rate = meson_ao_get_rate,
	.set_rate = meson_ao_set_rate,
};

static const struct meson_gate ao_gates[] = {
	{.id = MESON_G12B_AO_CLK_IR_IN, .reg = AO_GATES, .bit = 1U},
	{.id = MESON_G12B_AO_CLK_I2C_M0, .reg = AO_GATES, .bit = 2U},
	{.id = MESON_G12B_AO_CLK_UART, .reg = AO_GATES, .bit = 4U},
	{.id = MESON_G12B_AO_CLK_UART2, .reg = AO_GATES, .bit = 6U},
	{.id = MESON_G12B_AO_CLK_SAR_ADC, .reg = AO_GATES, .bit = 8U},
	{.id = MESON_G12B_AO_CLK_SAR_ADC_CLK, .reg = AO_SAR_CLK, .bit = 8U},
};

static const struct meson_clock_config ao_config = {
	.syscon = DEVICE_DT_GET(DT_PARENT(AO)),
	.gates = ao_gates,
	.count = ARRAY_SIZE(ao_gates),
	.bus_id = MESON_G12B_AO_CLK81,
};
static struct meson_clock_data ao_data;

DEVICE_DT_DEFINE(AO, meson_clock_init, NULL, &ao_data, &ao_config, PRE_KERNEL_1,
		 CONFIG_CLOCK_CONTROL_INIT_PRIORITY, &meson_ao_clock_api);
#endif /* DT_NODE_HAS_STATUS_OKAY(AO) */
