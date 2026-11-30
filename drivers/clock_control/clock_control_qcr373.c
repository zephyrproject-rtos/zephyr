/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT qcom_qcr373_clock_controller

#include <errno.h>

#include <zephyr/arch/common/sys_io.h>
#include <zephyr/arch/riscv/csr.h>
#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/dt-bindings/clock/qcr373-clock.h>
#include <zephyr/irq.h>
#include <zephyr/logging/log.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/clock.h>
#include <zephyr/sys/util.h>

#include <qualcomm/qcr373/bflb_soc.h>
#include <qualcomm/qcr373/aon_reg.h>
#include <qualcomm/qcr373/cci_reg.h>
#include <qualcomm/qcr373/glb_reg.h>
#include <qualcomm/qcr373/hbn_reg.h>
#include <qualcomm/qcr373/pds_reg.h>
#include <qualcomm/qcr373/qcr373_ef_ctrl.h>

#include <soc.h>

LOG_MODULE_REGISTER(clock_control_qcr373, CONFIG_CLOCK_CONTROL_LOG_LEVEL);

#define QCR373_DIV_TIMEOUT		1024U
#define QCR373_XTAL_TIMEOUT_US		1200U
#define QCR373_PLL_SETTLE_US		270U
#define QCR373_NP_RESET			BIT(8)
#define QCR373_AP_MAX_BCLK		MHZ(160)
#define QCR373_NP_MAX_BCLK		MHZ(240)
#define QCR373_CPUPLL_READY_MASK	(CCI_PU_CPUPLL_MSK | CCI_CPUPLL_RSTB_MSK)
#define QCR373_WIFIPLL_READY_MASK	(CCI_PU_WIFIPLL_MSK | CCI_WIFIPLL_RSTB_MSK)

#define QCR373_FLASH_CLOCK_MASK (GLB_SF_CLK_EN_MSK | GLB_SF_CLK_DIV_MSK | \
				 GLB_SF_CLK_SEL_MSK | GLB_SF_CLK_SEL2_MSK)
#define QCR373_FLASH_CLOCK_XTAL FIELD_PREP(GLB_SF_CLK_SEL2_MSK, 1U)
#define QCR373_FLASH_CLOCK_BCLK FIELD_PREP(GLB_SF_CLK_SEL_MSK, 2U)

/* AP clock source bits in HBN_ROOT_CLK_SEL. */
#define HBN_ROOT_CLK_SEL_XCLK_XTAL BIT(HBN_ROOT_CLK_SEL_POS)
#define HBN_ROOT_CLK_SEL_ROOT_PLL  BIT(HBN_ROOT_CLK_SEL_POS + 1U)

#define CCI_CPUPLL_SDM_SCALE 2048U

enum qcr373_root_source {
	QCR373_ROOT_RC32M,
	QCR373_ROOT_XTAL,
	QCR373_ROOT_PLL,
};

enum qcr373_cpupll_refclk {
	CCI_CPUPLL_REFCLK_RC32M = 0,
	CCI_CPUPLL_REFCLK_XTAL = 1,
};

enum qcr373_cpupll_reference {
	QCR373_CPUPLL_REF_24M,
	QCR373_CPUPLL_REF_32M,
	QCR373_CPUPLL_REF_52M,
	QCR373_CPUPLL_REF_40M,
	QCR373_CPUPLL_REF_26M,
	QCR373_CPUPLL_REF_RC32M,
};

struct qcr373_wifipll_config {
	uint32_t sdm;
	uint8_t refdiv;
	uint8_t trim;
	bool sdm_bypass;
};

struct qcr373_cpupll_params {
	uint8_t refdiv;
	uint8_t vco_speed;
	uint8_t dtc_r_sel;
	uint8_t lf_alpha_base;
	uint8_t lf_alpha_exp;
	uint8_t lf_alpha_fast;
	uint8_t lf_beta_base;
	uint8_t lf_beta_exp;
	uint8_t lf_beta_fast;
	uint8_t spd_gain;
	uint8_t coarse_gain;
	uint8_t mom_update_period;
	uint8_t lms_ext_en;
	uint8_t lms_ext_value;
	uint8_t resv0_5_4;
};

struct qcr373_cpupll_config {
	uint32_t sdm;
	struct qcr373_cpupll_params params;
	bool use_xtal;
};

#define QCR373_EFUSE_READY_TIMEOUT_US	1000U

#define QCR373_EFUSE_RC32M_OFFSET	0x1F4U
#define QCR373_EFUSE_RC32M_CODE		GENMASK(11, 4)
#define QCR373_EFUSE_RC32M_ENABLE	BIT(12)
#define QCR373_EFUSE_RC32M_PARITY	BIT(13)

#define QCR373_EFUSE_RC32K_OFFSET	0x74U
#define QCR373_EFUSE_RC32K_CODE		GENMASK(14, 11)
#define QCR373_EFUSE_RC32K_ENABLE	BIT(15)
#define QCR373_EFUSE_RC32K_PARITY	BIT(16)

#define QCR373_XTAL32K_STARTUP_US	500U
#define QCR373_XTAL32K_TIMEOUT_US	1200000U
#define QCR373_MTIME_SAMPLE_US		32U
#define QCR373_MTIME_TIMEOUT_US		10000U

#define QCR373_MTIME_LOW DT_REG_ADDR_BY_NAME(DT_NODELABEL(mtimer), mtime)

enum qcr373_f32k_source {
	QCR373_F32K_RC32K = 0,
	QCR373_F32K_XTAL32K = 1,
};

struct qcr373_clock_config {
	uint32_t xtal_rate;
	uint32_t mtimer_rate;
	uint32_t cpupll_nominal_rate;
	uintptr_t efuse_base;
	enum qcr373_f32k_source f32k_source;
	enum qcr373_root_source root_source;
	uint8_t pll_select;
	uint16_t cpu_divider;
	uint16_t bclk_divider;
	bool xtal_enabled;
	bool xtal32k_enabled;
	bool cpupll_enabled;
	bool cpupll_uses_xtal;
	bool wifipll_enabled;
};

struct qcr373_clock_state {
	enum qcr373_root_source root;
	uint8_t pll_select;
	bool xtal_enabled;
	bool cpupll_enabled;
	bool wifipll_enabled;
};

struct qcr373_clock_data {
	struct k_spinlock lock;
	struct qcr373_clock_state ap_state;
	uint32_t adc_users;
	uint32_t ir_users;
	bool ap_state_valid;
	bool mtimer_pending;
};

static ALWAYS_INLINE void clock_control_qcr373_update_bits(uintptr_t addr, uint32_t mask,
							   uint32_t value)
{
	sys_write32((sys_read32(addr) & ~mask) | (value & mask), addr);
}

static uint32_t clock_control_qcr373_get_xclk(const struct qcr373_clock_config *config, bool np)
{
	uint32_t xtal_sel;

	if (np) {
		xtal_sel = sys_read32(GLB_WL_BASE + GLB_WL_CLK_CTRL_CPU_OFFSET) &
			   GLB_WL_REG_XCLK_CLK_SEL_MSK;
	} else {
		xtal_sel = sys_read32(HBN_BASE + HBN_GLB_OFFSET) & HBN_ROOT_CLK_SEL_XCLK_XTAL;
	}

	return xtal_sel != 0U ? config->xtal_rate : BFLB_RC32M_FREQUENCY;
}

static ALWAYS_INLINE bool clock_control_qcr373_pll_enabled(uint32_t ana, uint32_t mask)
{
	return (ana & mask) == mask;
}

static uint32_t clock_control_qcr373_cpupll_rate(uint32_t ref_rate, uint32_t sdm,
						 uint32_t refdiv)
{
	uint64_t rate = (uint64_t)ref_rate * sdm / (CCI_CPUPLL_SDM_SCALE * refdiv);

	return rate <= UINT32_MAX ? (uint32_t)rate : 0U;
}

static uint32_t clock_control_qcr373_get_cpupll(const struct qcr373_clock_config *config)
{
	uint32_t ana = sys_read32(CCI_BASE + CCI_CPUPLL_ANA_CTRL_OFFSET);
	uint32_t refdiv = FIELD_GET(CCI_CPUPLL_REFCLK_DIV_RATIO_MSK, ana);
	uint32_t sdm = FIELD_GET(CCI_CPUPLL_SDM_IN_MSK,
				 sys_read32(CCI_BASE + CCI_CPUPLL_SDM1_OFFSET));
	uint32_t refclk;

	if (refdiv == 0U || !clock_control_qcr373_pll_enabled(ana, QCR373_CPUPLL_READY_MASK)) {
		return 0U;
	}

	switch (FIELD_GET(CCI_CPUPLL_REFCLK_SEL_MSK, ana)) {
	case CCI_CPUPLL_REFCLK_RC32M:
		refclk = BFLB_RC32M_FREQUENCY;
		break;
	case CCI_CPUPLL_REFCLK_XTAL:
		refclk = config->xtal_rate;
		break;
	default:
		return 0U;
	}

	return clock_control_qcr373_cpupll_rate(refclk, sdm, refdiv);
}

static uint32_t clock_control_qcr373_get_wifipll(void)
{
	uint32_t ana = sys_read32(CCI_BASE + CCI_WIFIPLL_ANA_CTRL_OFFSET);

	/* The SDK uses the nominal Wi-Fi PLL rates for the clock tree. */
	return clock_control_qcr373_pll_enabled(ana, QCR373_WIFIPLL_READY_MASK)
		       ? QCR373_WIFIPLL_TOP_FREQ
		       : 0U;
}

static uint32_t clock_control_qcr373_get_ap_pll_rate(const struct qcr373_clock_config *config,
						     uint32_t sel)
{
	switch (sel) {
	case QCR373_AP_PLL_SEL_CPUPLL:
		return clock_control_qcr373_get_cpupll(config);
	case QCR373_AP_PLL_SEL_CPUPLL_DIV3:
		return clock_control_qcr373_get_cpupll(config) / 3U;
	case QCR373_AP_PLL_SEL_WIFIPLL_DIV2:
		return clock_control_qcr373_get_wifipll() / 2U;
	case QCR373_AP_PLL_SEL_WIFIPLL_DIV3:
		return clock_control_qcr373_get_wifipll() / 3U;
	default:
		return 0U;
	}
}

static uint32_t clock_control_qcr373_get_ap_root_rate(const struct qcr373_clock_config *config)
{
	uint32_t sel;

	if ((sys_read32(HBN_BASE + HBN_GLB_OFFSET) & HBN_ROOT_CLK_SEL_ROOT_PLL) == 0U) {
		return clock_control_qcr373_get_xclk(config, false);
	}

	sel = FIELD_GET(PDS_REG_PLL_SEL_MSK, sys_read32(PDS_BASE + PDS_CPU_CORE_CFG1_OFFSET));
	return clock_control_qcr373_get_ap_pll_rate(config, sel);
}

static uint32_t clock_control_qcr373_get_np_pll_rate(const struct qcr373_clock_config *config,
						     uint32_t sel)
{
	switch (sel) {
	case QCR373_NP_PLL_SEL_WIFIPLL_DIV2:
		return clock_control_qcr373_get_wifipll() / 2U;
	case QCR373_NP_PLL_SEL_CPUPLL_DIV2:
		return clock_control_qcr373_get_cpupll(config) / 2U;
	case QCR373_NP_PLL_SEL_CPUPLL_DIV3:
		return clock_control_qcr373_get_cpupll(config) / 3U;
	default:
		return 0U;
	}
}

static uint32_t clock_control_qcr373_get_np_root_rate(const struct qcr373_clock_config *config)
{
	uint32_t ctrl = sys_read32(GLB_WL_BASE + GLB_WL_CLK_CTRL_CPU_OFFSET);

	if ((ctrl & GLB_WL_REG_CPU_ROOT_CLK_SEL_MSK) == 0U) {
		return clock_control_qcr373_get_xclk(config, true);
	}

	return clock_control_qcr373_get_np_pll_rate(config,
						    FIELD_GET(GLB_WL_REG_CPU_CLK_SEL_MSK, ctrl));
}

static uint32_t clock_control_qcr373_get_cpu_rate(const struct qcr373_clock_config *config, bool np)
{
	uint32_t sys_cfg;

	if (np) {
		sys_cfg = sys_read32(GLB_WL_BASE + GLB_WL_CLK_CPU_OFFSET);
		return clock_control_qcr373_get_np_root_rate(config) /
		       (FIELD_GET(GLB_WL_REG_CPU_CLK_DIV_MSK, sys_cfg) + 1U);
	}

	sys_cfg = sys_read32(GLB_BASE + GLB_SYS_CFG0_OFFSET);
	return clock_control_qcr373_get_ap_root_rate(config) /
	       (FIELD_GET(GLB_REG_MAIN_FCLK_DIV_MSK, sys_cfg) + 1U);
}

static uint32_t clock_control_qcr373_get_bclk_rate(const struct qcr373_clock_config *config,
						  bool np)
{
	uint32_t sys_cfg;

	if (np) {
		sys_cfg = sys_read32(GLB_WL_BASE + GLB_WL_CLK_CPU_OFFSET);
		return clock_control_qcr373_get_cpu_rate(config, true) /
		       (FIELD_GET(GLB_WL_REG_BCLK_DIV_MSK, sys_cfg) + 1U);
	}

	sys_cfg = sys_read32(GLB_BASE + GLB_SYS_CFG0_OFFSET);
	return clock_control_qcr373_get_cpu_rate(config, false) /
	       (FIELD_GET(GLB_REG_BCLK_DIV_MSK, sys_cfg) + 1U);
}

static uint32_t clock_control_qcr373_get_160m(void)
{
	uint32_t cfg = sys_read32(GLB_BASE + GLB_DIG_CLK_CFG1_OFFSET);

	/* Only mux selection zero is defined for this output on QCR373. */
	return FIELD_GET(GLB_REG_TOP_MUXPLL_160M_SEL_MSK, cfg) == 0U
		       ? clock_control_qcr373_get_wifipll() / 6U
		       : 0U;
}

static uint32_t clock_control_qcr373_mtime_ticks(const struct qcr373_clock_config *config,
						uint32_t us)
{
	return DIV_ROUND_UP((uint64_t)us * config->mtimer_rate, USEC_PER_SEC);
}

static void clock_control_qcr373_wait_mtime(const struct qcr373_clock_config *config,
					    uint32_t us)
{
	uint32_t start = sys_read32(QCR373_MTIME_LOW);
	uint32_t delay = clock_control_qcr373_mtime_ticks(config, us) + 1U;

	while ((uint32_t)(sys_read32(QCR373_MTIME_LOW) - start) < delay) {
	}
}

static bool clock_control_qcr373_valid_trim(uint32_t word, uint32_t enable, uint32_t parity,
					     uint32_t code)
{
	return (word & enable) != 0U && ((word & parity) != 0U) == ((POPCOUNT(code) & 1U) != 0U);
}

static int clock_control_qcr373_trim_rc32m(const struct qcr373_clock_config *config,
					  uint32_t word)
{
	uint32_t code = FIELD_GET(QCR373_EFUSE_RC32M_CODE, word);
	const uintptr_t aon_ctrl = AON_BASE + AON_RC32M_CTRL2_AON_OFFSET;
	const uint32_t code_mask = AON_RC32M_CODE_FR_EXT2_MSK | AON_RC32M_EXT_CODE_SEL_MSK;
	uint32_t setting = FIELD_PREP(AON_RC32M_CODE_FR_EXT2_MSK, code) |
			   AON_RC32M_EXT_CODE_SEL_MSK;

	if (!clock_control_qcr373_valid_trim(word, QCR373_EFUSE_RC32M_ENABLE,
					    QCR373_EFUSE_RC32M_PARITY, code)) {
		LOG_ERR("RC32M eFuse trim disabled or invalid parity");
		return -EINVAL;
	}
	if ((sys_read32(PDS_BASE + PDS_RC32M_CTRL0_OFFSET) & PDS_RC32M_EXT_CODE_EN_MSK) != 0U &&
	    (sys_read32(aon_ctrl) & code_mask) == setting) {
		return 0;
	}

	clock_control_qcr373_update_bits(PDS_BASE + PDS_RC32M_CTRL0_OFFSET,
					 PDS_RC32M_EXT_CODE_EN_MSK, PDS_RC32M_EXT_CODE_EN_MSK);
	clock_control_qcr373_wait_mtime(config, 2U);
	clock_control_qcr373_update_bits(aon_ctrl, AON_RC32M_CODE_FR_EXT2_MSK,
					 FIELD_PREP(AON_RC32M_CODE_FR_EXT2_MSK, code));
	clock_control_qcr373_update_bits(aon_ctrl, AON_RC32M_EXT_CODE_SEL_MSK,
					 AON_RC32M_EXT_CODE_SEL_MSK);
	clock_control_qcr373_wait_mtime(config, 1U);
	return 0;
}

static int clock_control_qcr373_trim_rc32k(const struct qcr373_clock_config *config,
					  uint32_t word)
{
	uint32_t code = FIELD_GET(QCR373_EFUSE_RC32K_CODE, word);
	uint32_t setting = FIELD_PREP(AON_RC32K_CAP_SEL_AON_MSK, code);

	if (!clock_control_qcr373_valid_trim(word, QCR373_EFUSE_RC32K_ENABLE,
					    QCR373_EFUSE_RC32K_PARITY, code)) {
		LOG_ERR("RC32K eFuse trim disabled or invalid parity");
		return -EINVAL;
	}
	if ((sys_read32(HBN_BASE + HBN_RC32K_CTRL0_OFFSET) & HBN_RC32K_EXT_CODE_EN_MSK) != 0U &&
	    (sys_read32(AON_BASE + AON_RC32K_0_OFFSET) & AON_RC32K_CAP_SEL_AON_MSK) == setting) {
		return 0;
	}

	clock_control_qcr373_update_bits(AON_BASE + AON_RC32K_0_OFFSET, AON_RC32K_CAP_SEL_AON_MSK,
					 FIELD_PREP(AON_RC32K_CAP_SEL_AON_MSK, code));
	clock_control_qcr373_wait_mtime(config, 2U);
	clock_control_qcr373_update_bits(HBN_BASE + HBN_RC32K_CTRL0_OFFSET,
					 HBN_RC32K_EXT_CODE_EN_MSK, HBN_RC32K_EXT_CODE_EN_MSK);
	clock_control_qcr373_wait_mtime(config, 2U);
	return 0;
}

static int clock_control_qcr373_trim_oscillators(const struct qcr373_clock_config *config)
{
	const uintptr_t efuse_base = config->efuse_base;
	const uint32_t timeout = clock_control_qcr373_mtime_ticks(config,
								QCR373_EFUSE_READY_TIMEOUT_US);
	const uint32_t mask = EF_CTRL_EF_IF_0_AUTOLOAD_DONE_MSK | EF_CTRL_EF_IF_0_BUSY_MSK;
	uint32_t start;
	int ret;

	if (efuse_base == 0U) {
		LOG_ERR("Missing eFuse for oscillator calibration");
		return -ENODEV;
	}

	/* Use the eFuse shadow registers loaded by boot firmware. */
	start = sys_read32(QCR373_MTIME_LOW);
	while ((sys_read32(efuse_base + EF_CTRL_EF_IF_CTRL_0_OFFSET) & mask) !=
	       EF_CTRL_EF_IF_0_AUTOLOAD_DONE_MSK) {
		if ((uint32_t)(sys_read32(QCR373_MTIME_LOW) - start) >= timeout) {
			LOG_ERR("eFuse autoload timed out");
			return -ETIMEDOUT;
		}
	}
	if (config->f32k_source == QCR373_F32K_RC32K) {
		ret = clock_control_qcr373_trim_rc32k(
			config, sys_read32(efuse_base + QCR373_EFUSE_RC32K_OFFSET));
		if (ret < 0) {
			return ret;
		}
	}

	start = sys_read32(QCR373_MTIME_LOW);
	while ((sys_read32(efuse_base + EF_CTRL_EF_IF_CTRL_1_OFFSET) &
		EF_CTRL_EF_IF_1_BUSY_MSK) != 0U) {
		if ((uint32_t)(sys_read32(QCR373_MTIME_LOW) - start) >= timeout) {
			LOG_ERR("eFuse bank 1 remained busy");
			return -ETIMEDOUT;
		}
	}

	return clock_control_qcr373_trim_rc32m(config,
					     sys_read32(efuse_base + QCR373_EFUSE_RC32M_OFFSET));
}

static void clock_control_qcr373_stop_xtal32k(const struct qcr373_clock_config *config)
{
	const uintptr_t xtal = AON_BASE + AON_XTAL32K_OFFSET;
	const uintptr_t power = AON_BASE + AON_0_OFFSET;
	const uint32_t control = AON_XTAL32K_HIZ_EN_AON_MSK |
				 AON_XTAL32K_AC_CAP_SHORT_AON_MSK |
				 AON_XTAL32K_FAST_STARTUP_AON_MSK |
				 AON_XTAL32K_RDY_RSTB_AON_MSK;
	const uint32_t off = AON_XTAL32K_HIZ_EN_AON_MSK | AON_XTAL32K_RDY_RSTB_AON_MSK;

	if ((sys_read32(power) & AON_PU_XTAL32K_AON_MSK) == 0U &&
	    (sys_read32(xtal) & control) == off) {
		return;
	}

	clock_control_qcr373_update_bits(power, AON_PU_XTAL32K_AON_MSK, 0U);
	clock_control_qcr373_update_bits(xtal, control, off);
	clock_control_qcr373_wait_mtime(config, 2U);
	clock_control_qcr373_update_bits(xtal, AON_XTAL32K_RDY_RSTB_AON_MSK, 0U);
	clock_control_qcr373_wait_mtime(config, 2U);
	clock_control_qcr373_update_bits(xtal, AON_XTAL32K_RDY_RSTB_AON_MSK,
					 AON_XTAL32K_RDY_RSTB_AON_MSK);
}

static int clock_control_qcr373_start_xtal32k(const struct qcr373_clock_config *config)
{
	const uintptr_t xtal = AON_BASE + AON_XTAL32K_OFFSET;
	const uintptr_t power = AON_BASE + AON_0_OFFSET;
	const uint32_t startup = AON_XTAL32K_AC_CAP_SHORT_AON_MSK |
				 AON_XTAL32K_RDY_RSTB_AON_MSK | AON_XTAL32K_FAST_STARTUP_AON_MSK;
	uint32_t start;
	uint32_t timeout;

	if ((sys_read32(xtal) & AON_XTAL32K_CLK_RDY_MSK) != 0U) {
		return 0;
	}

	clock_control_qcr373_update_bits(xtal, AON_XTAL32K_HIZ_EN_AON_MSK | startup, startup);
	clock_control_qcr373_update_bits(power, AON_PU_XTAL32K_AON_MSK, AON_PU_XTAL32K_AON_MSK);
	clock_control_qcr373_wait_mtime(config, 2U);
	clock_control_qcr373_update_bits(xtal, AON_XTAL32K_RDY_RSTB_AON_MSK, 0U);
	clock_control_qcr373_wait_mtime(config, 2U);
	clock_control_qcr373_update_bits(xtal, AON_XTAL32K_RDY_RSTB_AON_MSK,
					 AON_XTAL32K_RDY_RSTB_AON_MSK);
	clock_control_qcr373_wait_mtime(config, QCR373_XTAL32K_STARTUP_US);
	clock_control_qcr373_update_bits(xtal, AON_XTAL32K_FAST_STARTUP_AON_MSK, 0U);

	start = sys_read32(QCR373_MTIME_LOW);
	timeout = clock_control_qcr373_mtime_ticks(config, QCR373_XTAL32K_TIMEOUT_US);
	do {
		if ((sys_read32(xtal) & AON_XTAL32K_CLK_RDY_MSK) != 0U) {
			return 0;
		}
	} while ((uint32_t)(sys_read32(QCR373_MTIME_LOW) - start) < timeout);

	clock_control_qcr373_stop_xtal32k(config);
	return -ETIMEDOUT;
}

static int clock_control_qcr373_update_f32k(const struct qcr373_clock_config *config)
{
	const uintptr_t glb = HBN_BASE + HBN_GLB_OFFSET;
	enum qcr373_f32k_source select = config->f32k_source;
	int ret = 0;

	if (select == QCR373_F32K_XTAL32K &&
	    (sys_read32(AON_BASE + AON_XTAL32K_OFFSET) & AON_XTAL32K_CLK_RDY_MSK) != 0U) {
		clock_control_qcr373_update_bits(glb, HBN_F32K_SEL_MSK,
						 FIELD_PREP(HBN_F32K_SEL_MSK, select));
		return 0;
	}

	clock_control_qcr373_update_bits(glb, HBN_F32K_SEL_MSK,
					 FIELD_PREP(HBN_F32K_SEL_MSK, QCR373_F32K_RC32K));
	if (config->xtal32k_enabled) {
		ret = clock_control_qcr373_start_xtal32k(config);
		if (ret < 0 && select == QCR373_F32K_RC32K) {
			LOG_WRN("32 kHz crystal did not start, using RC32K for F32K");
			return 0;
		}
		if (ret == 0 && select == QCR373_F32K_XTAL32K) {
			clock_control_qcr373_update_bits(glb, HBN_F32K_SEL_MSK,
							 FIELD_PREP(HBN_F32K_SEL_MSK, select));
		}
	} else {
		clock_control_qcr373_stop_xtal32k(config);
	}
	return ret;
}

static int clock_control_qcr373_update_oscillators(const struct qcr373_clock_config *config)
{
	int ret = clock_control_qcr373_trim_oscillators(config);

	if (ret < 0) {
		return ret;
	}
	return clock_control_qcr373_update_f32k(config);
}

static uint32_t clock_control_qcr373_flash_rate(uint32_t cfg, uint32_t xtal_rate,
						uint32_t bclk_rate, uint32_t wifipll_rate)
{
	uint32_t dig;
	uint32_t rate;

	switch (FIELD_GET(GLB_SF_CLK_SEL_MSK, cfg)) {
	case 0:
		switch (FIELD_GET(GLB_SF_CLK_SEL2_MSK, cfg)) {
		case 1:
			rate = xtal_rate;
			break;
		case 3:
			rate = wifipll_rate / 20U;
			break;
		default:
			rate = wifipll_rate / 8U;
			break;
		}
		break;
	case 1:
		dig = sys_read32(GLB_BASE + GLB_DIG_CLK_CFG1_OFFSET);
		rate = FIELD_GET(GLB_REG_TOP_MUXPLL_80M_SEL_MSK, dig) == 0U
			       ? wifipll_rate / 12U
			       : 0U;
		break;
	case 2:
		rate = bclk_rate;
		break;
	default:
		rate = wifipll_rate / 10U;
		break;
	}

	return rate / (FIELD_GET(GLB_SF_CLK_DIV_MSK, cfg) + 1U);
}

static uint32_t clock_control_qcr373_get_flash_rate(const struct qcr373_clock_config *config)
{
	uint32_t cfg = sys_read32(GLB_BASE + GLB_SF_CFG0_OFFSET);

	return clock_control_qcr373_flash_rate(cfg, config->xtal_rate,
					       clock_control_qcr373_get_bclk_rate(config, false),
					       clock_control_qcr373_get_wifipll());
}

static uint32_t clock_control_qcr373_mtimer_divider(const struct qcr373_clock_config *config,
						   uint32_t xclk)
{
	uint32_t divider = xclk / config->mtimer_rate;

	if (divider > BIT(MCU_MISC_MTIME_DIV_LEN) || xclk % config->mtimer_rate != 0U) {
		return 0U;
	}
	return divider;
}

/* Each machine timer uses its core's XCLK and a literal divider. */
static int clock_control_qcr373_set_mtimer_from_xclk(const struct qcr373_clock_config *config)
{
	const bool np = IS_ENABLED(CONFIG_SOC_QCR373_NP);
	const uintptr_t misc_base = np ? NP_MISC_BASE : MCU_MISC_BASE;
	uint32_t xclk = clock_control_qcr373_get_xclk(config, np);
	uint32_t divider = clock_control_qcr373_mtimer_divider(config, xclk);

	if (divider == 0U) {
		return -EINVAL;
	}

	/* A zero register value encodes a divide by 65536. */
	clock_control_qcr373_update_bits(misc_base + MCU_MISC_MTIME_DIV_OFFSET,
					 MCU_MISC_MTIME_DIV_MSK,
					 FIELD_PREP(MCU_MISC_MTIME_DIV_MSK, divider));
	return 0;
}

static ALWAYS_INLINE void clock_control_qcr373_wait_us(uint32_t ticks_per_us, uint32_t us)
{
	if (ticks_per_us != 0U) {
		uint32_t start = sys_read32(QCR373_MTIME_LOW);
		uint32_t delay = us * ticks_per_us + 1U;

		while ((uint32_t)(sys_read32(QCR373_MTIME_LOW) - start) < delay) {
		}
		return;
	}

	/* AP root is RC32M during early clock initialization. */
	for (uint32_t cycles = us * 32U; cycles != 0U; cycles--) {
		__asm__ volatile("nop");
	}
}

static __ramfunc int clock_control_qcr373_init_xtal(uint32_t ticks_per_us)
{
	clock_control_qcr373_update_bits(AON_BASE + AON_XTAL_PU_OFFSET,
					 AON_PU_XTAL_AON_MSK, AON_PU_XTAL_AON_MSK);

	for (uint32_t elapsed = 0U; elapsed < QCR373_XTAL_TIMEOUT_US; elapsed += 10U) {
		if ((sys_read32(AON_BASE + AON_TSEN_OFFSET) & AON_XTAL_RDY_MSK) != 0U) {
			return 0;
		}
		clock_control_qcr373_wait_us(ticks_per_us, 10U);
	}

	return -ETIMEDOUT;
}

static ALWAYS_INLINE void clock_control_qcr373_start_pll(uint32_t ticks_per_us,
					   uintptr_t addr, uint32_t power, uint32_t reset)
{
	clock_control_qcr373_update_bits(addr, power | reset, power | reset);
	clock_control_qcr373_wait_us(ticks_per_us, 3U);
	clock_control_qcr373_update_bits(addr, reset, 0U);
	clock_control_qcr373_wait_us(ticks_per_us, 2U);
	clock_control_qcr373_update_bits(addr, reset, reset);
}

static bool clock_control_qcr373_find_wifipll_config(uint32_t xtal_rate,
						    struct qcr373_wifipll_config *pll)
{
	static const struct {
		uint32_t xtal_rate;
		struct qcr373_wifipll_config pll;
	} configs[] = {
		{MHZ(24), {.sdm = 0x500000U, .refdiv = 1U, .trim = 2U, .sdm_bypass = true}},
		{MHZ(26), {.sdm = 0x49d89dU, .refdiv = 1U, .trim = 2U}},
		{MHZ(32), {.sdm = 0x780000U, .refdiv = 2U, .sdm_bypass = true}},
		{MHZ(40), {.sdm = 0x600000U, .refdiv = 2U, .sdm_bypass = true}},
		{MHZ(52), {.sdm = 0x49d89dU, .refdiv = 2U}},
	};

	for (size_t i = 0U; i < ARRAY_SIZE(configs); i++) {
		if (xtal_rate == configs[i].xtal_rate) {
			*pll = configs[i].pll;
			return true;
		}
	}

	return false;
}

struct qcr373_cpupll_profile {
	const struct qcr373_cpupll_params *params;
	uint32_t sdm;
};

static const struct qcr373_cpupll_params cpupll_320m_24m_26m = {
	.refdiv = 2U,
	.vco_speed = 1U,
	.dtc_r_sel = 3U,
	.lf_alpha_base = 1U,
	.lf_alpha_exp = 2U,
	.lf_alpha_fast = 3U,
	.lf_beta_base = 0U,
	.lf_beta_exp = 2U,
	.lf_beta_fast = 1U,
	.spd_gain = 2U,
	.coarse_gain = 0U,
	.mom_update_period = 0U,
	.lms_ext_en = 0U,
	.lms_ext_value = 35U,
	.resv0_5_4 = 0U,
};

static const struct qcr373_cpupll_params cpupll_480m_24m_26m = {
	.refdiv = 2U,
	.vco_speed = 4U,
	.dtc_r_sel = 3U,
	.lf_alpha_base = 1U,
	.lf_alpha_exp = 2U,
	.lf_alpha_fast = 3U,
	.lf_beta_base = 0U,
	.lf_beta_exp = 2U,
	.lf_beta_fast = 1U,
	.spd_gain = 2U,
	.coarse_gain = 0U,
	.mom_update_period = 0U,
	.lms_ext_en = 0U,
	.lms_ext_value = 35U,
	.resv0_5_4 = 0U,
};

static const struct qcr373_cpupll_params cpupll_640m_24m_26m = {
	.refdiv = 2U,
	.vco_speed = 7U,
	.dtc_r_sel = 1U,
	.lf_alpha_base = 0U,
	.lf_alpha_exp = 3U,
	.lf_alpha_fast = 3U,
	.lf_beta_base = 3U,
	.lf_beta_exp = 2U,
	.lf_beta_fast = 1U,
	.spd_gain = 2U,
	.coarse_gain = 0U,
	.mom_update_period = 0U,
	.lms_ext_en = 0U,
	.lms_ext_value = 40U,
	.resv0_5_4 = 0U,
};

static const struct qcr373_cpupll_params cpupll_320m_32m_40m_52m = {
	.refdiv = 4U,
	.vco_speed = 1U,
	.dtc_r_sel = 3U,
	.lf_alpha_base = 1U,
	.lf_alpha_exp = 2U,
	.lf_alpha_fast = 3U,
	.lf_beta_base = 3U,
	.lf_beta_exp = 2U,
	.lf_beta_fast = 1U,
	.spd_gain = 2U,
	.coarse_gain = 3U,
	.mom_update_period = 3U,
	.lms_ext_en = 0U,
	.lms_ext_value = 35U,
	.resv0_5_4 = 1U,
};

static const struct qcr373_cpupll_params cpupll_480m_32m_40m_52m = {
	.refdiv = 4U,
	.vco_speed = 4U,
	.dtc_r_sel = 3U,
	.lf_alpha_base = 1U,
	.lf_alpha_exp = 2U,
	.lf_alpha_fast = 3U,
	.lf_beta_base = 3U,
	.lf_beta_exp = 2U,
	.lf_beta_fast = 1U,
	.spd_gain = 2U,
	.coarse_gain = 3U,
	.mom_update_period = 3U,
	.lms_ext_en = 0U,
	.lms_ext_value = 35U,
	.resv0_5_4 = 1U,
};

static const struct qcr373_cpupll_params cpupll_640m_32m_40m_52m = {
	.refdiv = 4U,
	.vco_speed = 7U,
	.dtc_r_sel = 1U,
	.lf_alpha_base = 0U,
	.lf_alpha_exp = 3U,
	.lf_alpha_fast = 3U,
	.lf_beta_base = 3U,
	.lf_beta_exp = 2U,
	.lf_beta_fast = 1U,
	.spd_gain = 2U,
	.coarse_gain = 3U,
	.mom_update_period = 3U,
	.lms_ext_en = 0U,
	.lms_ext_value = 40U,
	.resv0_5_4 = 1U,
};

static const struct qcr373_cpupll_profile cpupll_638p976m_configs[] = {
	[QCR373_CPUPLL_REF_24M] = {&cpupll_640m_24m_26m, 0x1a9fbU},
	[QCR373_CPUPLL_REF_32M] = {&cpupll_640m_32m_40m_52m, 0x27ef9U},
	[QCR373_CPUPLL_REF_52M] = {&cpupll_640m_32m_40m_52m, 0x18937U},
	[QCR373_CPUPLL_REF_40M] = {&cpupll_640m_32m_40m_52m, 0x1ff2eU},
	[QCR373_CPUPLL_REF_26M] = {&cpupll_640m_24m_26m, 0x18937U},
	[QCR373_CPUPLL_REF_RC32M] = {&cpupll_640m_32m_40m_52m, 0x27ef9U},
};

static const struct qcr373_cpupll_profile cpupll_640m_configs[] = {
	[QCR373_CPUPLL_REF_24M] = {&cpupll_640m_24m_26m, 0x1aaaaU},
	[QCR373_CPUPLL_REF_32M] = {&cpupll_640m_32m_40m_52m, 0x28000U},
	[QCR373_CPUPLL_REF_52M] = {&cpupll_640m_32m_40m_52m, 0x189d8U},
	[QCR373_CPUPLL_REF_40M] = {&cpupll_640m_32m_40m_52m, 0x20000U},
	[QCR373_CPUPLL_REF_26M] = {&cpupll_640m_24m_26m, 0x189d8U},
	[QCR373_CPUPLL_REF_RC32M] = {&cpupll_640m_32m_40m_52m, 0x28000U},
};

static const struct qcr373_cpupll_profile cpupll_480m_configs[] = {
	[QCR373_CPUPLL_REF_24M] = {&cpupll_480m_24m_26m, 0x14000U},
	[QCR373_CPUPLL_REF_32M] = {&cpupll_480m_32m_40m_52m, 0x1e000U},
	[QCR373_CPUPLL_REF_52M] = {&cpupll_480m_32m_40m_52m, 0x12762U},
	[QCR373_CPUPLL_REF_40M] = {&cpupll_480m_32m_40m_52m, 0x18000U},
	[QCR373_CPUPLL_REF_26M] = {&cpupll_480m_24m_26m, 0x12762U},
	[QCR373_CPUPLL_REF_RC32M] = {&cpupll_480m_32m_40m_52m, 0x1e000U},
};

static const struct qcr373_cpupll_profile cpupll_320m_configs[] = {
	[QCR373_CPUPLL_REF_24M] = {&cpupll_320m_24m_26m, 0x0d555U},
	[QCR373_CPUPLL_REF_32M] = {&cpupll_320m_32m_40m_52m, 0x14000U},
	[QCR373_CPUPLL_REF_52M] = {&cpupll_320m_32m_40m_52m, 0x0c4ecU},
	[QCR373_CPUPLL_REF_40M] = {&cpupll_320m_32m_40m_52m, 0x10000U},
	[QCR373_CPUPLL_REF_26M] = {&cpupll_320m_24m_26m, 0x0c4ecU},
	[QCR373_CPUPLL_REF_RC32M] = {&cpupll_320m_32m_40m_52m, 0x14000U},
};

static bool clock_control_qcr373_find_cpupll_config(uint32_t xtal_rate, bool use_xtal,
						   uint32_t nominal_rate,
						   struct qcr373_cpupll_config *pll)
{
	static const uint32_t xtal_rates[] = {
		[QCR373_CPUPLL_REF_24M] = MHZ(24),
		[QCR373_CPUPLL_REF_32M] = MHZ(32),
		[QCR373_CPUPLL_REF_52M] = MHZ(52),
		[QCR373_CPUPLL_REF_40M] = MHZ(40),
		[QCR373_CPUPLL_REF_26M] = MHZ(26),
	};
	const struct qcr373_cpupll_profile *configs;
	size_t ref = QCR373_CPUPLL_REF_RC32M;

	switch (nominal_rate) {
	case QCR373_CPUPLL_TOP_FREQ:
		configs = cpupll_638p976m_configs;
		break;
	case MHZ(640):
		configs = cpupll_640m_configs;
		break;
	case MHZ(480):
		configs = cpupll_480m_configs;
		break;
	case MHZ(320):
		configs = cpupll_320m_configs;
		break;
	default:
		return false;
	}

	if (use_xtal) {
		for (ref = 0U; ref < ARRAY_SIZE(xtal_rates); ref++) {
			if (xtal_rate == xtal_rates[ref]) {
				break;
			}
		}
		if (ref == ARRAY_SIZE(xtal_rates)) {
			return false;
		}
	}

	/* Copy the selected values to SRAM before switching the XIP clock. */
	pll->params = *configs[ref].params;
	pll->sdm = configs[ref].sdm;
	pll->use_xtal = use_xtal;

	return true;
}

static __ramfunc void clock_control_qcr373_init_wifipll(const struct qcr373_wifipll_config *pll,
						       uint32_t ticks_per_us)
{
	const uint32_t lf_mask = CCI_WIFIPLL_LF_ALPHA_BASE_MSK | CCI_WIFIPLL_LF_ALPHA_EXP_MSK |
				 CCI_WIFIPLL_LF_ALPHA_FAST_MSK | CCI_WIFIPLL_LF_BETA_BASE_MSK |
				 CCI_WIFIPLL_LF_BETA_EXP_MSK | CCI_WIFIPLL_LF_BETA_FAST_MSK;
	const uint32_t output_mask = CCI_WIFIPLL_EN_DIV1_MSK | CCI_WIFIPLL_EN_DIV2_MSK |
				     CCI_WIFIPLL_EN_DIV3_MSK | CCI_WIFIPLL_EN_DIV4_MSK |
				     CCI_WIFIPLL_EN_DIV5_MSK | CCI_WIFIPLL_EN_DIV6_MSK |
				     CCI_WIFIPLL_EN_DIV8_MSK | CCI_WIFIPLL_EN_DIV10_MSK |
				     CCI_WIFIPLL_EN_DIV12_MSK | CCI_WIFIPLL_EN_DIV20_MSK |
				     CCI_WIFIPLL_EN_DIV30_MSK;
	const uint32_t vco_idac_mask = 3U << CCI_WIFIPLL_RESV1_POS;

	/* WIFIPLL uses the SoC crystal input and produces 960 MHz. */
	clock_control_qcr373_update_bits(CCI_BASE + CCI_WIFIPLL_ANA_CTRL_OFFSET,
					 CCI_PU_WIFIPLL_MSK | CCI_WIFIPLL_REFCLK_SEL_MSK |
						 CCI_WIFIPLL_REFCLK_DIV_RATIO_MSK |
						 CCI_WIFIPLL_VCO_SPEED_MSK |
						 CCI_WIFIPLL_DTC_R_SEL_MSK |
						 CCI_WIFIPLL_VCO_480M_EN_MSK,
					 FIELD_PREP(CCI_WIFIPLL_REFCLK_DIV_RATIO_MSK, pll->refdiv) |
						 FIELD_PREP(CCI_WIFIPLL_VCO_SPEED_MSK, 5U));
	clock_control_qcr373_update_bits(CCI_BASE + CCI_WIFIPLL_SPD_FCAL_OFFSET,
					 CCI_WIFIPLL_SPD_GAIN_MSK,
					 FIELD_PREP(CCI_WIFIPLL_SPD_GAIN_MSK, 1U));
	clock_control_qcr373_update_bits(CCI_BASE + CCI_WIFIPLL_LF_VCTRL_OFFSET, lf_mask,
					 FIELD_PREP(CCI_WIFIPLL_LF_ALPHA_EXP_MSK, 3U) |
						 FIELD_PREP(CCI_WIFIPLL_LF_ALPHA_FAST_MSK, 3U) |
						 FIELD_PREP(CCI_WIFIPLL_LF_BETA_BASE_MSK, 3U) |
						 FIELD_PREP(CCI_WIFIPLL_LF_BETA_EXP_MSK, 2U) |
						 CCI_WIFIPLL_LF_BETA_FAST_MSK);
	clock_control_qcr373_update_bits(CCI_BASE + CCI_WIFIPLL_SDMIN_OFFSET,
					 CCI_WIFIPLL_SDM_IN_MSK, pll->sdm);
	clock_control_qcr373_update_bits(CCI_BASE + CCI_WIFIPLL_PI_SDM_LMS_OFFSET,
					 CCI_WIFIPLL_SDM_BYPASS_MSK,
					 pll->sdm_bypass ? CCI_WIFIPLL_SDM_BYPASS_MSK : 0U);
	clock_control_qcr373_update_bits(CCI_BASE + CCI_WIFIPLL_RESERVE_OFFSET,
					vco_idac_mask,
					(uint32_t)pll->trim << CCI_WIFIPLL_RESV1_POS);
	clock_control_qcr373_start_pll(ticks_per_us, CCI_BASE + CCI_WIFIPLL_ANA_CTRL_OFFSET,
				       CCI_PU_WIFIPLL_MSK, CCI_WIFIPLL_RSTB_MSK);
	clock_control_qcr373_update_bits(CCI_BASE + CCI_WIFIPLL_CLKTREE_DIG_OFFSET,
					 output_mask, output_mask);
}

static __ramfunc void clock_control_qcr373_init_cpupll(const struct qcr373_cpupll_config *pll,
						      uint32_t ticks_per_us)
{
	const struct qcr373_cpupll_params *params = &pll->params;
	const uint32_t ana_mask = CCI_PU_CPUPLL_MSK | CCI_CPUPLL_REFCLK_SEL_MSK |
				  CCI_CPUPLL_REFCLK_DIV_RATIO_MSK | CCI_CPUPLL_VCO_SPEED_MSK |
				  CCI_CPUPLL_DTC_R_SEL_MSK;
	const uint32_t refclk = pll->use_xtal ? CCI_CPUPLL_REFCLK_XTAL : CCI_CPUPLL_REFCLK_RC32M;
	const uint32_t lf_mask = CCI_CPUPLL_LF_ALPHA_BASE_MSK | CCI_CPUPLL_LF_ALPHA_EXP_MSK |
				 CCI_CPUPLL_LF_ALPHA_FAST_MSK | CCI_CPUPLL_LF_BETA_BASE_MSK |
				 CCI_CPUPLL_LF_BETA_EXP_MSK | CCI_CPUPLL_LF_BETA_FAST_MSK |
				 CCI_CPUPLL_MOM_UPDATE_PERIOD_MSK;
	const uint32_t output_mask = CCI_CPUPLL_EN_DIV1_MSK | CCI_CPUPLL_EN_DIV2_MSK |
				     CCI_CPUPLL_EN_DIV3_MSK | CCI_CPUPLL_EN_DIV4_MSK |
				     CCI_CPUPLL_EN_DIV5_MSK | CCI_CPUPLL_EN_DIV6_MSK |
				     CCI_CPUPLL_EN_DIV8_MSK | CCI_CPUPLL_EN_DIV10_MSK |
				     CCI_CPUPLL_EN_DIV12_MSK | CCI_CPUPLL_EN_DIV20_MSK |
				     CCI_CPUPLL_EN_DIV30_MSK;
	const uintptr_t resv_reg = CCI_BASE + CCI_CPUPLL_RESV_OFFSET;
	uint32_t ana_value = FIELD_PREP(CCI_CPUPLL_REFCLK_SEL_MSK, refclk) |
			     FIELD_PREP(CCI_CPUPLL_REFCLK_DIV_RATIO_MSK, params->refdiv) |
			     FIELD_PREP(CCI_CPUPLL_VCO_SPEED_MSK, params->vco_speed) |
			     FIELD_PREP(CCI_CPUPLL_DTC_R_SEL_MSK, params->dtc_r_sel);
	uint32_t spd_value = FIELD_PREP(CCI_CPUPLL_SPD_GAIN_MSK, params->spd_gain) |
			     FIELD_PREP(CCI_CPUPLL_COARSE_GAIN_MSK, params->coarse_gain);
	uint32_t lf_value = FIELD_PREP(CCI_CPUPLL_LF_ALPHA_BASE_MSK, params->lf_alpha_base) |
			    FIELD_PREP(CCI_CPUPLL_LF_ALPHA_EXP_MSK, params->lf_alpha_exp) |
			    FIELD_PREP(CCI_CPUPLL_LF_ALPHA_FAST_MSK, params->lf_alpha_fast) |
			    FIELD_PREP(CCI_CPUPLL_LF_BETA_BASE_MSK, params->lf_beta_base) |
			    FIELD_PREP(CCI_CPUPLL_LF_BETA_EXP_MSK, params->lf_beta_exp) |
			    FIELD_PREP(CCI_CPUPLL_LF_BETA_FAST_MSK, params->lf_beta_fast) |
			    FIELD_PREP(CCI_CPUPLL_MOM_UPDATE_PERIOD_MSK, params->mom_update_period);
	uint32_t resv_reg_value;
	uint32_t resv0;

	clock_control_qcr373_update_bits(CCI_BASE + CCI_CPUPLL_ANA_CTRL_OFFSET,
					 ana_mask, ana_value);
	clock_control_qcr373_update_bits(CCI_BASE + CCI_CPUPLL_SPD_FCAL_OFFSET,
					 CCI_CPUPLL_SPD_GAIN_MSK | CCI_CPUPLL_COARSE_GAIN_MSK,
					 spd_value);
	clock_control_qcr373_update_bits(CCI_BASE + CCI_CPUPLL_LF_VCTRL_OFFSET, lf_mask,
					lf_value);
	clock_control_qcr373_update_bits(CCI_BASE + CCI_CPUPLL_SDM1_OFFSET, CCI_CPUPLL_SDM_IN_MSK,
					 pll->sdm);
	clock_control_qcr373_update_bits(CCI_BASE + CCI_CPUPLL_SDM_LMS_OFFSET,
					 CCI_CPUPLL_LMS_EXT_EN_MSK | CCI_CPUPLL_LMS_EXT_VALUE_MSK,
					 FIELD_PREP(CCI_CPUPLL_LMS_EXT_EN_MSK, params->lms_ext_en) |
					 FIELD_PREP(CCI_CPUPLL_LMS_EXT_VALUE_MSK,
						    params->lms_ext_value));
	resv_reg_value = sys_read32(resv_reg);
	resv0 = FIELD_GET(CCI_CPUPLL_RESV0_MSK, resv_reg_value);
	resv0 = (resv0 & ~GENMASK(4, 1)) | ((uint32_t)params->resv0_5_4 << 4U);
	sys_write32((resv_reg_value & ~CCI_CPUPLL_RESV0_MSK) |
			    FIELD_PREP(CCI_CPUPLL_RESV0_MSK, resv0),
		    resv_reg);
	clock_control_qcr373_start_pll(ticks_per_us, CCI_BASE + CCI_CPUPLL_ANA_CTRL_OFFSET,
				       CCI_PU_CPUPLL_MSK, CCI_CPUPLL_RSTB_MSK);
	clock_control_qcr373_update_bits(CCI_BASE + CCI_CPUPLL_CLKTREE_DIG_OFFSET,
					 output_mask, output_mask);
}

static __ramfunc int clock_control_qcr373_set_ap_dividers(uint32_t cpu_div, uint32_t bclk_div)
{
	const uintptr_t sys_cfg1 = GLB_BASE + GLB_SYS_CFG1_OFFSET;

	clock_control_qcr373_update_bits(GLB_BASE + GLB_SYS_CFG0_OFFSET,
					 GLB_REG_MAIN_FCLK_DIV_MSK | GLB_REG_BCLK_DIV_MSK,
					 FIELD_PREP(GLB_REG_MAIN_FCLK_DIV_MSK, cpu_div - 1U) |
						 FIELD_PREP(GLB_REG_BCLK_DIV_MSK, bclk_div - 1U));
	clock_control_qcr373_update_bits(sys_cfg1, GLB_REG_BCLK_DIV_ACT_PULSE_MSK,
					 GLB_REG_BCLK_DIV_ACT_PULSE_MSK);

	for (uint32_t i = 0U; i < QCR373_DIV_TIMEOUT; i++) {
		if ((sys_read32(sys_cfg1) & GLB_STS_BCLK_PROT_DONE_MSK) != 0U) {
			return 0;
		}
	}

	return -ETIMEDOUT;
}

static __ramfunc void clock_control_qcr373_set_flash_clock(uint32_t config)
{
	const uintptr_t addr = GLB_BASE + GLB_SF_CFG0_OFFSET;
	uint32_t old = sys_read32(addr);

	if ((old & QCR373_FLASH_CLOCK_MASK) == config) {
		return;
	}

	sys_write32(old & ~GLB_SF_CLK_EN_MSK, addr);
	sys_write32((old & ~QCR373_FLASH_CLOCK_MASK) | (config & ~GLB_SF_CLK_EN_MSK), addr);
	sys_write32((old & ~QCR373_FLASH_CLOCK_MASK) | config, addr);
	__asm__ volatile("fence iorw, iorw" ::: "memory");
}

struct qcr373_ap_clock_config {
	const struct qcr373_cpupll_config *cpupll;
	const struct qcr373_wifipll_config *wifipll;
	uint32_t cpu_divider;
	uint32_t bclk_divider;
	uint32_t pll_select;
	uint32_t root_mux;
	uint32_t flash_during_switch;
	uint32_t flash_after_switch;
	bool xtal_enabled;
	bool keep_cpupll;
	bool keep_wifipll;
};

/* The configuration and PLL parameters live on the stack during XIP clock changes. */
static __ramfunc int clock_control_qcr373_apply_ap_clocks(
	const struct qcr373_ap_clock_config *clocks, bool startup)
{
	const struct qcr373_cpupll_config *cpupll = clocks->cpupll;
	const struct qcr373_wifipll_config *wifipll = clocks->wifipll;
	const uintptr_t hbn_glb = HBN_BASE + HBN_GLB_OFFSET;
	const uintptr_t sys_cfg0 = GLB_BASE + GLB_SYS_CFG0_OFFSET;
	const uint32_t clock_en = GLB_REG_FCLK_EN_MSK | GLB_REG_HCLK_EN_MSK | GLB_REG_BCLK_EN_MSK;
	const uint32_t wifi_clocks = GLB_CGEN_TOP_WIFIPLL_480M_MSK | GLB_CGEN_TOP_WIFIPLL_320M_MSK;
	uint32_t previous_root = sys_read32(hbn_glb) & HBN_ROOT_CLK_SEL_MSK;
	uint32_t previous_div = sys_read32(sys_cfg0);
	uint32_t previous_flash =
		sys_read32(GLB_BASE + GLB_SF_CFG0_OFFSET) & QCR373_FLASH_CLOCK_MASK;
	bool init_wifipll = wifipll != NULL &&
		(!clocks->keep_wifipll || !clock_control_qcr373_pll_enabled(
				sys_read32(CCI_BASE + CCI_WIFIPLL_ANA_CTRL_OFFSET),
				QCR373_WIFIPLL_READY_MASK));
	bool init_cpupll = cpupll != NULL &&
		(!clocks->keep_cpupll || !clock_control_qcr373_pll_enabled(
				sys_read32(CCI_BASE + CCI_CPUPLL_ANA_CTRL_OFFSET),
				QCR373_CPUPLL_READY_MASK));
	int ret;

	clock_control_qcr373_update_bits(sys_cfg0, clock_en, clock_en);
	if (clocks->flash_during_switch != 0U && IS_ENABLED(CONFIG_XIP)) {
		clock_control_qcr373_set_flash_clock(clocks->flash_during_switch);
	}
	/* Switch to RC32M before touching either PLL or the dividers. */
	clock_control_qcr373_update_bits(hbn_glb, HBN_ROOT_CLK_SEL_MSK, 0U);
	clock_control_qcr373_wait_us(0U, 1U);

	if (!IS_ENABLED(CONFIG_XIP) && clocks->xtal_enabled &&
	    (startup || (sys_read32(AON_BASE + AON_TSEN_OFFSET) & AON_XTAL_RDY_MSK) == 0U)) {
		ret = clock_control_qcr373_init_xtal(0U);
		if (ret < 0) {
			clock_control_qcr373_update_bits(hbn_glb, HBN_ROOT_CLK_SEL_MSK,
							previous_root);
			return ret;
		}
	}

	ret = clock_control_qcr373_set_ap_dividers(clocks->cpu_divider, clocks->bclk_divider);
	if (ret < 0) {
		if (clock_control_qcr373_set_ap_dividers(
			    FIELD_GET(GLB_REG_MAIN_FCLK_DIV_MSK, previous_div) + 1U,
			    FIELD_GET(GLB_REG_BCLK_DIV_MSK, previous_div) + 1U) == 0) {
			clock_control_qcr373_update_bits(hbn_glb, HBN_ROOT_CLK_SEL_MSK,
							previous_root);
			if (clocks->flash_during_switch != 0U && IS_ENABLED(CONFIG_XIP)) {
				clock_control_qcr373_set_flash_clock(previous_flash);
			}
		}
		return ret;
	}

	if (init_wifipll) {
		clock_control_qcr373_init_wifipll(wifipll, 0U);
	} else if (wifipll == NULL) {
		clock_control_qcr373_update_bits(CCI_BASE + CCI_WIFIPLL_ANA_CTRL_OFFSET,
						 CCI_PU_WIFIPLL_MSK, 0U);
	}
	if (init_cpupll) {
		clock_control_qcr373_init_cpupll(cpupll, 0U);
	} else if (cpupll == NULL) {
		clock_control_qcr373_update_bits(CCI_BASE + CCI_CPUPLL_ANA_CTRL_OFFSET,
						 CCI_PU_CPUPLL_MSK, 0U);
	}
	if (init_cpupll || init_wifipll) {
		clock_control_qcr373_wait_us(0U, QCR373_PLL_SETTLE_US);
	}
	clock_control_qcr373_update_bits(GLB_BASE + GLB_SYS_CFG0_OFFSET, GLB_REG_PLL_EN_MSK,
					(cpupll != NULL || wifipll != NULL) ?
						GLB_REG_PLL_EN_MSK : 0U);
	clock_control_qcr373_update_bits(GLB_BASE + GLB_CGEN_CFG3_OFFSET, wifi_clocks,
					 wifipll != NULL ? wifi_clocks : 0U);
	clock_control_qcr373_update_bits(PDS_BASE + PDS_CPU_CORE_CFG1_OFFSET, PDS_REG_PLL_SEL_MSK,
					 FIELD_PREP(PDS_REG_PLL_SEL_MSK, clocks->pll_select));
	clock_control_qcr373_update_bits(hbn_glb, HBN_ROOT_CLK_SEL_MSK, clocks->root_mux);
	if (clocks->flash_after_switch != 0U) {
		clock_control_qcr373_set_flash_clock(clocks->flash_after_switch);
	}
	if (!clocks->xtal_enabled) {
		clock_control_qcr373_update_bits(AON_BASE + AON_XTAL_PU_OFFSET,
						 AON_PU_XTAL_AON_MSK, 0U);
	}
	__asm__ volatile("fence iorw, iorw" ::: "memory");
	return 0;
}

/* Keep the paths needed while setting up the AP clocks and flash. */
#define QCR373_CGEN0_BOOT (GLB_CGEN_M_CPU_MSK | GLB_CGEN_M_SEC_MSK | GLB_CGEN_M_CCI_MSK)
#define QCR373_CGEN1_BOOT                                                                          \
	(GLB_CGEN_S1_SEC_DBG_MSK | GLB_CGEN_S1_SEC_ENG_MSK | GLB_CGEN_S1_TZ_MSK |              \
	 GLB_CGEN_S1_EF_CTRL_MSK | GLB_CGEN_S1_SF_CTRL_MSK | GLB_CGEN_S1A_UART0_MSK)

#define QCR373_CGEN0_PERIPHERALS GLB_CGEN_M_DMA_MSK
#define QCR373_CGEN1_PERIPHERALS                                                                   \
	(GLB_CGEN_S1_GPIP_MSK | GLB_CGEN_S1_DMA_MSK | GLB_CGEN_S1A_UART1_MSK |                 \
	 GLB_CGEN_S1A_SPI_MSK | GLB_CGEN_S1A_I2C_MSK | GLB_CGEN_S1A_PWM_MSK |                 \
	 GLB_CGEN_S1A_TIMER_MSK | GLB_CGEN_S1A_IR_MSK | GLB_CGEN_S1A_DBI_MSK |                 \
	 GLB_CGEN_S1A_I2C1_MSK)
#define QCR373_CGEN2_PERIPHERALS                                                                   \
	(GLB_CGEN_S1_EXT_PSRAM_CTRL_MSK | GLB_CGEN_S1_EXT_USB_MSK | GLB_CGEN_S1_EXT_SDH_MSK)

/* AP before starting the NP or peripheral drivers. */
static void clock_control_qcr373_gate_peripherals(void)
{
	clock_control_qcr373_update_bits(GLB_BASE + GLB_CGEN_CFG0_OFFSET,
					 QCR373_CGEN0_BOOT | QCR373_CGEN0_PERIPHERALS,
					 QCR373_CGEN0_BOOT);
	clock_control_qcr373_update_bits(GLB_BASE + GLB_CGEN_CFG1_OFFSET,
					 QCR373_CGEN1_BOOT | QCR373_CGEN1_PERIPHERALS,
					 QCR373_CGEN1_BOOT);
	clock_control_qcr373_update_bits(GLB_BASE + GLB_CGEN_CFG2_OFFSET,
					 QCR373_CGEN2_PERIPHERALS, 0U);
}

static void clock_control_qcr373_peripheral_clock_init(void)
{
	clock_control_qcr373_update_bits(GLB_BASE + GLB_CGEN_CFG0_OFFSET,
					 QCR373_CGEN0_PERIPHERALS, QCR373_CGEN0_PERIPHERALS);
	clock_control_qcr373_update_bits(GLB_BASE + GLB_CGEN_CFG1_OFFSET,
					 QCR373_CGEN1_PERIPHERALS | GLB_CGEN_S1A_UART0_MSK,
					 QCR373_CGEN1_PERIPHERALS | GLB_CGEN_S1A_UART0_MSK);
	clock_control_qcr373_update_bits(GLB_BASE + GLB_CGEN_CFG2_OFFSET,
					 QCR373_CGEN2_PERIPHERALS, QCR373_CGEN2_PERIPHERALS);

	/* UARTs on both cores use the AP BCLK divided by four. */
	clock_control_qcr373_update_bits(GLB_BASE + GLB_UART_CFG0_OFFSET,
					 GLB_UART_CLK_EN_MSK, 0U);
	clock_control_qcr373_update_bits(GLB_BASE + GLB_UART_CFG0_OFFSET,
					 GLB_UART_CLK_DIV_MSK,
					 FIELD_PREP(GLB_UART_CLK_DIV_MSK, 3U));
	clock_control_qcr373_update_bits(HBN_BASE + HBN_GLB_OFFSET,
					 HBN_UART_CLK_SEL_MSK | HBN_UART_CLK_SEL2_MSK, 0U);
	clock_control_qcr373_update_bits(GLB_BASE + GLB_UART_CFG0_OFFSET,
					 GLB_UART_CLK_EN_MSK, GLB_UART_CLK_EN_MSK);
}

static int clock_control_qcr373_encode_flash_clock(uint32_t source, uint32_t div, uint32_t *config)
{
	if (div == 0U || div > BIT(GLB_SF_CLK_DIV_LEN)) {
		return -EINVAL;
	}

	*config = source | FIELD_PREP(GLB_SF_CLK_DIV_MSK, div - 1U) | GLB_SF_CLK_EN_MSK;

	return 0;
}

static bool clock_control_qcr373_memory_uses_pll(uint32_t emi, bool wifi)
{
	uint32_t emi_sel = FIELD_GET(GLB_EMI_CLK_SEL_MSK, emi);
	uint32_t psram_sel = FIELD_GET(GLB_PSRAM_CLK_SEL_MSK, emi);
	bool emi_uses_pll = wifi ? emi_sel == 1U || emi_sel == 2U : emi_sel == 3U;
	bool psram_uses_pll = wifi ? psram_sel == 1U || psram_sel == 2U : psram_sel == 3U;

	/* Both memory muxes have BCLK, WIFIPLL / 2, WIFIPLL / 3 and CPUPLL inputs. */
	return ((emi & GLB_EMI_CLK_EN_MSK) != 0U && emi_uses_pll) ||
	       ((emi & GLB_PSRAM_CLK_EN_MSK) != 0U && psram_uses_pll);
}

static bool clock_control_qcr373_adc_uses_cpupll(void)
{
	uint32_t adc = sys_read32(GLB_BASE + GLB_ADC_CFG0_OFFSET);

	return (adc & (GLB_GPADC_32M_DIV_EN_MSK | GLB_GPADC_32M_CLK_SEL_MSK)) ==
	       GLB_GPADC_32M_DIV_EN_MSK;
}

static bool clock_control_qcr373_uart_uses_wifipll(void)
{
	uint32_t uart = sys_read32(GLB_BASE + GLB_UART_CFG0_OFFSET);

	return (uart & (GLB_UART_CLK_EN_MSK | GLB_HBN_UART_CLK_SEL_MSK |
			GLB_HBN_UART_CLK_SEL2_MSK)) ==
	       (GLB_UART_CLK_EN_MSK | GLB_HBN_UART_CLK_SEL_MSK);
}

static bool clock_control_qcr373_flash_uses_wifipll(uint32_t flash)
{
	uint32_t select = FIELD_GET(GLB_SF_CLK_SEL_MSK, flash);
	bool uses_xtal = select == 0U && FIELD_GET(GLB_SF_CLK_SEL2_MSK, flash) == 1U;

	return select != 2U && !uses_xtal;
}

static bool clock_control_qcr373_np_in_reset(void)
{
	/* The NP reset request is bit 8 in the wireless reset register. */
	return (sys_read32(GLB_WL_BASE + GLB_WL_SW_SYS_RESET_OFFSET) & QCR373_NP_RESET) != 0U;
}

static bool clock_control_qcr373_root_uses_wifi(bool np, uint8_t pll_select)
{
	if (np) {
		return pll_select == QCR373_NP_PLL_SEL_WIFIPLL_DIV2;
	}
	return pll_select == QCR373_AP_PLL_SEL_WIFIPLL_DIV2 ||
	       pll_select == QCR373_AP_PLL_SEL_WIFIPLL_DIV3;
}

static int clock_control_qcr373_wait_mtimer_rate(uint32_t cpu_rate, uint32_t mtimer_rate)
{
	uint32_t sample_ticks =
		MAX(4U, DIV_ROUND_UP((uint64_t)mtimer_rate * QCR373_MTIME_SAMPLE_US, USEC_PER_SEC));
	uint32_t sample_cycles = DIV_ROUND_UP((uint64_t)cpu_rate * sample_ticks, mtimer_rate);
	uint32_t margin = sample_cycles / 4U;
	uint32_t timeout = DIV_ROUND_UP((uint64_t)cpu_rate * QCR373_MTIME_TIMEOUT_US,
					USEC_PER_SEC) + 2U * sample_cycles;
	uint32_t first_cycle = csr_read(mcycle);
	uint32_t start_cycle = first_cycle;
	uint32_t start_ticks = sys_read32(QCR373_MTIME_LOW);
	uint32_t cycle;

	/* MTIME can finish its old divider interval after the new setting reads back. */
	do {
		uint32_t ticks = sys_read32(QCR373_MTIME_LOW);

		cycle = csr_read(mcycle);
		if ((uint32_t)(ticks - start_ticks) >= sample_ticks) {
			uint32_t elapsed = cycle - start_cycle;

			if (elapsed >= sample_cycles - margin &&
			    elapsed <= sample_cycles + margin) {
				return 0;
			}
			start_cycle = cycle;
			start_ticks = ticks;
		}
	} while ((uint32_t)(cycle - first_cycle) < timeout);

	return -ETIMEDOUT;
}

static int clock_control_qcr373_retry_mtimer_setup(const struct device *dev)
{
	const struct qcr373_clock_config *config = dev->config;
	struct qcr373_clock_data *data = dev->data;
	uint32_t cpu_rate;
	int ret;

	if (!data->mtimer_pending) {
		return 0;
	}
	cpu_rate = clock_control_qcr373_get_cpu_rate(config, IS_ENABLED(CONFIG_SOC_QCR373_NP));
	if (cpu_rate == 0U) {
		return -EAGAIN;
	}
	ret = clock_control_qcr373_set_mtimer_from_xclk(config);
	if (ret == 0) {
		ret = clock_control_qcr373_wait_mtimer_rate(cpu_rate, config->mtimer_rate);
	}
	data->mtimer_pending = ret < 0;
	return ret;
}

static bool clock_control_qcr373_xtal_ready(void)
{
	return (sys_read32(AON_BASE + AON_TSEN_OFFSET) & AON_XTAL_RDY_MSK) != 0U;
}

static uint32_t clock_control_qcr373_get_ap_target_root_rate(
	const struct qcr373_clock_config *config, const struct qcr373_clock_state *state,
	const struct qcr373_cpupll_config *cpupll, uint32_t *root_mux)
{
	uint32_t wifi_rate = state->wifipll_enabled ? QCR373_WIFIPLL_TOP_FREQ : 0U;

	*root_mux = 0U;
	if (state->root == QCR373_ROOT_XTAL) {
		*root_mux = HBN_ROOT_CLK_SEL_XCLK_XTAL;
		return config->xtal_rate;
	}
	if (state->root != QCR373_ROOT_PLL) {
		return BFLB_RC32M_FREQUENCY;
	}

	*root_mux = HBN_ROOT_CLK_SEL_ROOT_PLL;
	if (clock_control_qcr373_root_uses_wifi(false, state->pll_select) ||
	    config->cpupll_uses_xtal) {
		*root_mux |= HBN_ROOT_CLK_SEL_XCLK_XTAL;
	}

	switch (state->pll_select) {
	case QCR373_AP_PLL_SEL_CPUPLL:
	case QCR373_AP_PLL_SEL_CPUPLL_DIV3: {
		uint32_t ref_rate = config->cpupll_uses_xtal ? config->xtal_rate :
				    BFLB_RC32M_FREQUENCY;
		uint32_t pll_div = state->pll_select == QCR373_AP_PLL_SEL_CPUPLL_DIV3 ? 3U : 1U;

		if (cpupll == NULL) {
			return 0U;
		}
		return clock_control_qcr373_cpupll_rate(ref_rate, cpupll->sdm,
							cpupll->params.refdiv) / pll_div;
	}
	case QCR373_AP_PLL_SEL_WIFIPLL_DIV2:
		return wifi_rate / 2U;
	default:
		return wifi_rate / 3U;
	}
}

static int clock_control_qcr373_prepare_ap_flash_clock(
	const struct qcr373_clock_config *config, struct qcr373_ap_clock_config *clocks,
	uint32_t target_bclk, bool startup)
{
	uint32_t current_rate = clock_control_qcr373_get_flash_rate(config);
	uint32_t flash;
	uint32_t sys_cfg;
	uint32_t current_cpu_div;
	uint32_t current_bclk_div;
	uint32_t flash_div;
	uint32_t transient_bclk;

	if (startup) {
		uint32_t source = QCR373_FLASH_CLOCK_XTAL;
		uint32_t source_rate = config->xtal_rate;

		if (current_rate == 0U) {
			return -EINVAL;
		}
		if (!clocks->xtal_enabled) {
			uint32_t current_bclk = clock_control_qcr373_get_bclk_rate(config, false);

			source = QCR373_FLASH_CLOCK_BCLK;
			source_rate = MAX(BFLB_RC32M_FREQUENCY, MAX(target_bclk, current_bclk));
		}
		return clock_control_qcr373_encode_flash_clock(
			source, DIV_ROUND_UP(source_rate, MIN(current_rate, MHZ(40))),
			&clocks->flash_during_switch);
	}

	flash = sys_read32(GLB_BASE + GLB_SF_CFG0_OFFSET);
	if (clocks->wifipll != NULL && !clocks->keep_wifipll &&
	    (flash & GLB_SF_CLK_EN_MSK) != 0U && clock_control_qcr373_flash_uses_wifipll(flash)) {
		if (current_rate == 0U || !clocks->xtal_enabled) {
			return -EBUSY;
		}
		/* Use XTAL while restarting WIFIPLL, then restore the active XIP clock. */
		clocks->flash_after_switch = flash & QCR373_FLASH_CLOCK_MASK;
		return clock_control_qcr373_encode_flash_clock(
			QCR373_FLASH_CLOCK_XTAL,
			DIV_ROUND_UP(config->xtal_rate, MIN(current_rate, MHZ(40))),
			&clocks->flash_during_switch);
	}

	if (FIELD_GET(GLB_SF_CLK_SEL_MSK, flash) != 2U) {
		return 0;
	}

	/* Check BCLK while RC32M is active with either set of dividers. */
	sys_cfg = sys_read32(GLB_BASE + GLB_SYS_CFG0_OFFSET);
	current_cpu_div = FIELD_GET(GLB_REG_MAIN_FCLK_DIV_MSK, sys_cfg) + 1U;
	current_bclk_div = FIELD_GET(GLB_REG_BCLK_DIV_MSK, sys_cfg) + 1U;
	flash_div = FIELD_GET(GLB_SF_CLK_DIV_MSK, flash) + 1U;
	transient_bclk = BFLB_RC32M_FREQUENCY / MIN(current_cpu_div, clocks->cpu_divider) /
			 MIN(current_bclk_div, clocks->bclk_divider);
	if (current_rate == 0U || target_bclk / flash_div > current_rate) {
		return -EBUSY;
	}
	if (transient_bclk / flash_div <= current_rate) {
		return 0;
	}

	transient_bclk = MAX(transient_bclk,
			     MAX(target_bclk, clock_control_qcr373_get_bclk_rate(config, false)));
	clocks->flash_after_switch = flash & QCR373_FLASH_CLOCK_MASK;
	return clock_control_qcr373_encode_flash_clock(
		QCR373_FLASH_CLOCK_BCLK, DIV_ROUND_UP(transient_bclk, current_rate),
		&clocks->flash_during_switch);
}

static int clock_control_qcr373_configure_ap_clocks(
	const struct device *dev, const struct qcr373_clock_state *state, bool startup)
{
	const struct qcr373_clock_config *config = dev->config;
	struct qcr373_clock_data *data = dev->data;
	struct qcr373_ap_clock_config clocks = {
		.cpu_divider = config->cpu_divider,
		.bclk_divider = config->bclk_divider,
		.pll_select = state->pll_select,
		.xtal_enabled = state->xtal_enabled,
	};
	struct qcr373_cpupll_config cpupll;
	struct qcr373_wifipll_config wifipll;
	uint32_t emi = sys_read32(GLB_BASE + GLB_SYS_CFG2_OFFSET);
	bool memory_uses_cpupll = clock_control_qcr373_memory_uses_pll(emi, false);
	bool memory_uses_wifipll = clock_control_qcr373_memory_uses_pll(emi, true);
	uint32_t cpu_rate;
	uint32_t bclk_rate;
	uint32_t xclk_rate;
	int timer_ret;
	int ret;

	if (!clock_control_qcr373_np_in_reset()) {
		return -EBUSY;
	}
	if ((!state->wifipll_enabled && memory_uses_wifipll) ||
	    (!state->cpupll_enabled && memory_uses_cpupll)) {
		return -EBUSY;
	}

	/* Keep PLLs running if active peripheral or memory clocks depend on them. */
	clocks.keep_cpupll = !startup &&
		(memory_uses_cpupll || clock_control_qcr373_adc_uses_cpupll());
	clocks.keep_wifipll = !startup &&
		(memory_uses_wifipll || clock_control_qcr373_uart_uses_wifipll());

	if (state->cpupll_enabled) {
		if (!clock_control_qcr373_find_cpupll_config(
			    config->xtal_rate, config->cpupll_uses_xtal,
			    config->cpupll_nominal_rate, &cpupll)) {
			return -EINVAL;
		}
		clocks.cpupll = &cpupll;
	}
	if (state->wifipll_enabled) {
		if (!clock_control_qcr373_find_wifipll_config(config->xtal_rate, &wifipll)) {
			return -EINVAL;
		}
		clocks.wifipll = &wifipll;
	}

	cpu_rate = clock_control_qcr373_get_ap_target_root_rate(config, state, clocks.cpupll,
							 &clocks.root_mux) / clocks.cpu_divider;
	if (!startup) {
		clocks.bclk_divider = MAX(clocks.bclk_divider,
					  DIV_ROUND_UP(cpu_rate, QCR373_AP_MAX_BCLK));
	}
	bclk_rate = cpu_rate / clocks.bclk_divider;
	if (bclk_rate == 0U || bclk_rate > QCR373_AP_MAX_BCLK) {
		return -EINVAL;
	}

	xclk_rate = BFLB_RC32M_FREQUENCY;
	if ((clocks.root_mux & HBN_ROOT_CLK_SEL_XCLK_XTAL) != 0U) {
		if (!clocks.xtal_enabled) {
			return -EINVAL;
		}
		xclk_rate = config->xtal_rate;
	}
	if (clock_control_qcr373_mtimer_divider(config, xclk_rate) == 0U) {
		return -EINVAL;
	}

	if (IS_ENABLED(CONFIG_XIP)) {
		ret = clock_control_qcr373_prepare_ap_flash_clock(config, &clocks, bclk_rate,
								  startup);
		if (ret < 0) {
			return ret;
		}
		if (clocks.xtal_enabled && (startup || !clock_control_qcr373_xtal_ready())) {
			uint32_t ticks_per_us = DIV_ROUND_UP(config->mtimer_rate, USEC_PER_SEC);

			ret = clock_control_qcr373_set_mtimer_from_xclk(config);
			if (ret < 0) {
				return ret;
			}
			ret = clock_control_qcr373_init_xtal(ticks_per_us);
			if (ret < 0) {
				return ret;
			}
		}
	}

	if (startup) {
		clock_control_qcr373_gate_peripherals();
	} else {
		ret = clock_control_qcr373_set_mtimer_from_xclk(config);
		if (ret < 0) {
			data->mtimer_pending = true;
			return ret;
		}
		ret = clock_control_qcr373_update_oscillators(config);
		if (ret < 0) {
			return ret;
		}
	}

	ret = clock_control_qcr373_apply_ap_clocks(&clocks, startup);
	/* Record the switch separately from the subsequent timer check. */
	data->ap_state_valid = ret == 0;
	if (data->ap_state_valid) {
		data->ap_state = *state;
	}
	timer_ret = clock_control_qcr373_set_mtimer_from_xclk(config);
	if (ret == 0) {
		ret = timer_ret;
	}
	if (ret == 0 && !startup) {
		ret = clock_control_qcr373_wait_mtimer_rate(cpu_rate, config->mtimer_rate);
	}
	data->mtimer_pending = ret < 0;
	if (ret == 0 && startup) {
		ret = clock_control_qcr373_update_oscillators(config);
	}
	return ret;
}

static __ramfunc int clock_control_qcr373_apply_np_clocks(uint32_t root_mux, uint8_t pll_select,
							 uint32_t cpu_div, uint32_t bclk_div,
							 uint32_t mtimer_div)
{
	const uintptr_t root = GLB_WL_BASE + GLB_WL_CLK_CTRL_CPU_OFFSET;
	const uintptr_t div_reg = GLB_WL_BASE + GLB_WL_CLK_CPU_OFFSET;
	const uint32_t root_mask = GLB_WL_REG_CPU_ROOT_CLK_SEL_MSK |
				   GLB_WL_REG_XCLK_CLK_SEL_MSK;
	const uint32_t div_mask = GLB_WL_REG_CPU_CLK_DIV_MSK | GLB_WL_REG_BCLK_DIV_MSK;
	const uint32_t pulse = GLB_WL_REG_BCLK_DIV_ACT_PULSE_MSK;
	uint32_t old_root = sys_read32(root);
	uint32_t old_div = sys_read32(div_reg);
	uint32_t div = FIELD_PREP(GLB_WL_REG_CPU_CLK_DIV_MSK, cpu_div - 1U) |
		       FIELD_PREP(GLB_WL_REG_BCLK_DIV_MSK, bclk_div - 1U);

	clock_control_qcr373_update_bits(root, root_mask, 0U);
	__asm__ volatile("fence iorw, iorw" ::: "memory");
	if ((old_div & div_mask) != div) {
		uint32_t timeout = QCR373_DIV_TIMEOUT;

		clock_control_qcr373_update_bits(div_reg, div_mask, div);
		clock_control_qcr373_update_bits(root, pulse, pulse);
		while ((sys_read32(root) & GLB_WL_STS_BCLK_PROT_DONE_MSK) == 0U) {
			if (--timeout == 0U) {
				clock_control_qcr373_update_bits(div_reg, div_mask, old_div);
				clock_control_qcr373_update_bits(root, pulse, pulse);
				clock_control_qcr373_update_bits(root, root_mask, old_root);
				return -ETIMEDOUT;
			}
		}
	}
	clock_control_qcr373_update_bits(root, GLB_WL_REG_CPU_CLK_SEL_MSK,
					 FIELD_PREP(GLB_WL_REG_CPU_CLK_SEL_MSK, pll_select));
	clock_control_qcr373_update_bits(root, root_mask, root_mux);
	clock_control_qcr373_update_bits(NP_MISC_BASE + MCU_MISC_MTIME_DIV_OFFSET,
					 MCU_MISC_MTIME_DIV_MSK, mtimer_div);
	__asm__ volatile("fence iorw, iorw" ::: "memory");
	return 0;
}

static int clock_control_qcr373_configure_np_clocks(
	const struct device *dev, enum qcr373_root_source source, uint8_t pll_select, bool startup)
{
	const struct qcr373_clock_config *config = dev->config;
	struct qcr373_clock_data *data = dev->data;
	bool use_pll = source == QCR373_ROOT_PLL;
	bool use_xtal = use_pll ? clock_control_qcr373_root_uses_wifi(true, pll_select) ||
				 config->cpupll_uses_xtal : source == QCR373_ROOT_XTAL;
	uint32_t xclk_rate = use_xtal ? config->xtal_rate : BFLB_RC32M_FREQUENCY;
	uint32_t mtimer_div = clock_control_qcr373_mtimer_divider(config, xclk_rate);
	uint32_t root_mux = (use_pll ? GLB_WL_REG_CPU_ROOT_CLK_SEL_MSK : 0U) |
			    (use_xtal ? GLB_WL_REG_XCLK_CLK_SEL_MSK : 0U);
	uint32_t root_rate = use_pll ? clock_control_qcr373_get_np_pll_rate(config, pll_select)
				     : xclk_rate;
	uint32_t cpu_rate = root_rate / config->cpu_divider;
	uint32_t bclk_div = config->bclk_divider;
	uint32_t bclk_rate;
	int ret;

	/* AP initializes the shared PLLs and crystal before releasing the NP. */
	if (root_rate == 0U || (use_xtal && !clock_control_qcr373_xtal_ready())) {
		return -EAGAIN;
	}
	if (!startup) {
		bclk_div = MAX(bclk_div, DIV_ROUND_UP(cpu_rate, QCR373_NP_MAX_BCLK));
	}
	bclk_rate = cpu_rate / bclk_div;
	if (mtimer_div == 0U || bclk_rate == 0U || bclk_rate > QCR373_NP_MAX_BCLK) {
		return -EINVAL;
	}
	if (!startup) {
		uint32_t root = sys_read32(GLB_WL_BASE + GLB_WL_CLK_CTRL_CPU_OFFSET);
		uint32_t div = sys_read32(GLB_WL_BASE + GLB_WL_CLK_CPU_OFFSET);

		if ((root & (GLB_WL_REG_CPU_ROOT_CLK_SEL_MSK | GLB_WL_REG_XCLK_CLK_SEL_MSK)) ==
			    root_mux &&
		    (!use_pll || FIELD_GET(GLB_WL_REG_CPU_CLK_SEL_MSK, root) == pll_select) &&
		    FIELD_GET(GLB_WL_REG_CPU_CLK_DIV_MSK, div) + 1U == config->cpu_divider &&
		    FIELD_GET(GLB_WL_REG_BCLK_DIV_MSK, div) + 1U == bclk_div) {
			return clock_control_qcr373_retry_mtimer_setup(dev);
		}
	}

	ret = clock_control_qcr373_apply_np_clocks(root_mux, pll_select, config->cpu_divider,
						  bclk_div, mtimer_div);
	if (ret == 0) {
		ret = clock_control_qcr373_wait_mtimer_rate(cpu_rate, config->mtimer_rate);
	}
	data->mtimer_pending = ret < 0;
	return ret;
}

static struct qcr373_clock_state clock_control_qcr373_get_ap_clock_state(const struct device *dev)
{
	const struct qcr373_clock_data *data = dev->data;
	uint32_t mux;

	if (data->ap_state_valid) {
		return data->ap_state;
	}

	mux = sys_read32(HBN_BASE + HBN_GLB_OFFSET);
	return (struct qcr373_clock_state) {
		.root = (mux & HBN_ROOT_CLK_SEL_ROOT_PLL) != 0U ? QCR373_ROOT_PLL :
			(mux & HBN_ROOT_CLK_SEL_XCLK_XTAL) != 0U ? QCR373_ROOT_XTAL :
								 QCR373_ROOT_RC32M,
		.pll_select = FIELD_GET(PDS_REG_PLL_SEL_MSK,
					sys_read32(PDS_BASE + PDS_CPU_CORE_CFG1_OFFSET)),
		.xtal_enabled = clock_control_qcr373_xtal_ready(),
		.cpupll_enabled = (sys_read32(CCI_BASE + CCI_CPUPLL_ANA_CTRL_OFFSET) &
				   CCI_PU_CPUPLL_MSK) != 0U,
		.wifipll_enabled = (sys_read32(CCI_BASE + CCI_WIFIPLL_ANA_CTRL_OFFSET) &
				    CCI_PU_WIFIPLL_MSK) != 0U,
	};
}

static int clock_control_qcr373_switch_root_clock(const struct device *dev, uintptr_t id)
{
	const struct qcr373_clock_config *config = dev->config;
	const bool np = IS_ENABLED(CONFIG_SOC_QCR373_NP);
	enum qcr373_root_source source = QCR373_ROOT_RC32M;
	uint8_t pll_select = config->pll_select;
	struct qcr373_clock_state state;

	if (id == BFLB_FORCE_ROOT_PLL) {
		source = QCR373_ROOT_PLL;
		pll_select = np ? QCR373_NP_PLL_SEL_CPUPLL_DIV2 : QCR373_AP_PLL_SEL_CPUPLL;
	} else if (id == BFLB_FORCE_ROOT_CRYSTAL) {
		source = QCR373_ROOT_XTAL;
	}

	if (np) {
		return clock_control_qcr373_configure_np_clocks(dev, source, pll_select, false);
	}
	state = clock_control_qcr373_get_ap_clock_state(dev);
	if (state.root == source && (source != QCR373_ROOT_PLL || state.pll_select == pll_select)) {
		return clock_control_qcr373_retry_mtimer_setup(dev);
	}
	state.root = source;
	if (source == QCR373_ROOT_PLL) {
		state.pll_select = pll_select;
	}
	return clock_control_qcr373_configure_ap_clocks(dev, &state, false);
}

static bool clock_control_qcr373_source_enabled(const struct qcr373_clock_state *state,
						uintptr_t id)
{
	if (id == BFLB_CLKID_CLK_CRYSTAL) {
		return state->xtal_enabled;
	}
	if (id == QCR373_CLK_WIFIPLL) {
		return state->wifipll_enabled;
	}
	return state->cpupll_enabled;
}

static bool clock_control_qcr373_source_ready(uintptr_t id)
{
	if (id == BFLB_CLKID_CLK_CRYSTAL) {
		return clock_control_qcr373_xtal_ready();
	}
	if (id == QCR373_CLK_WIFIPLL) {
		return clock_control_qcr373_pll_enabled(
			sys_read32(CCI_BASE + CCI_WIFIPLL_ANA_CTRL_OFFSET),
			QCR373_WIFIPLL_READY_MASK);
	}
	return clock_control_qcr373_pll_enabled(sys_read32(CCI_BASE + CCI_CPUPLL_ANA_CTRL_OFFSET),
						QCR373_CPUPLL_READY_MASK);
}

static int clock_control_qcr373_enable_source(const struct device *dev, uintptr_t id)
{
	const struct qcr373_clock_config *config = dev->config;
	const bool np = IS_ENABLED(CONFIG_SOC_QCR373_NP);
	const bool wifi = id == QCR373_CLK_WIFIPLL;
	const bool crystal = id == BFLB_CLKID_CLK_CRYSTAL;
	struct qcr373_clock_state state;

	if (np) {
		return clock_control_qcr373_source_ready(id) ?
			clock_control_qcr373_retry_mtimer_setup(dev) : -EPERM;
	}

	state = clock_control_qcr373_get_ap_clock_state(dev);
	if (clock_control_qcr373_source_enabled(&state, id)) {
		return clock_control_qcr373_retry_mtimer_setup(dev);
	}
	state.xtal_enabled = state.xtal_enabled || crystal || wifi || config->cpupll_uses_xtal;
	if (wifi) {
		state.wifipll_enabled = true;
	} else if (!crystal) {
		state.cpupll_enabled = true;
	}
	return clock_control_qcr373_configure_ap_clocks(dev, &state, false);
}

static int clock_control_qcr373_disable_source(const struct device *dev, uintptr_t id)
{
	struct qcr373_clock_state state;
	const uint32_t root = sys_read32(HBN_BASE + HBN_GLB_OFFSET);
	const uint32_t flash = sys_read32(GLB_BASE + GLB_SF_CFG0_OFFSET);
	const uint32_t emi = sys_read32(GLB_BASE + GLB_SYS_CFG2_OFFSET);
	uint32_t flash_sel = FIELD_GET(GLB_SF_CLK_SEL_MSK, flash);
	uint32_t flash_sel2 = FIELD_GET(GLB_SF_CLK_SEL2_MSK, flash);
	bool flash_xtal = flash_sel == 0U && flash_sel2 == 1U;
	bool flash_enabled = (flash & GLB_SF_CLK_EN_MSK) != 0U;
	bool wifi = id == QCR373_CLK_WIFIPLL;
	bool root_uses_pll = (root & HBN_ROOT_CLK_SEL_ROOT_PLL) != 0U;
	uint32_t pll_sel = FIELD_GET(PDS_REG_PLL_SEL_MSK,
				     sys_read32(PDS_BASE + PDS_CPU_CORE_CFG1_OFFSET));

	if (IS_ENABLED(CONFIG_SOC_QCR373_NP)) {
		return -EPERM;
	}
	state = clock_control_qcr373_get_ap_clock_state(dev);
	if (!clock_control_qcr373_source_enabled(&state, id)) {
		return clock_control_qcr373_retry_mtimer_setup(dev);
	}
	if (!clock_control_qcr373_np_in_reset()) {
		return -EBUSY;
	}

	if (id == BFLB_CLKID_CLK_CRYSTAL) {
		uint32_t cpupll = sys_read32(CCI_BASE + CCI_CPUPLL_ANA_CTRL_OFFSET);
		bool cpupll_uses_xtal = state.cpupll_enabled &&
			FIELD_GET(CCI_CPUPLL_REFCLK_SEL_MSK, cpupll) == CCI_CPUPLL_REFCLK_XTAL;

		if ((root & HBN_ROOT_CLK_SEL_XCLK_XTAL) != 0U ||
		    (flash_enabled && flash_xtal) || state.wifipll_enabled || cpupll_uses_xtal) {
			return -EBUSY;
		}
		state.xtal_enabled = false;
		return clock_control_qcr373_configure_ap_clocks(dev, &state, false);
	}

	if ((root_uses_pll && wifi == clock_control_qcr373_root_uses_wifi(false, pll_sel)) ||
	    (wifi && flash_enabled && clock_control_qcr373_flash_uses_wifipll(flash)) ||
	    clock_control_qcr373_memory_uses_pll(emi, wifi)) {
		return -EBUSY;
	}
	if (wifi) {
		if (clock_control_qcr373_uart_uses_wifipll()) {
			return -EBUSY;
		}
		state.wifipll_enabled = false;
	} else {
		if (clock_control_qcr373_adc_uses_cpupll()) {
			return -EBUSY;
		}
		state.cpupll_enabled = false;
	}
	return clock_control_qcr373_configure_ap_clocks(dev, &state, false);
}

static int clock_control_qcr373_set_shared_gate(uintptr_t reg, uint32_t mask, uint32_t bus_gate,
					       uint32_t *users, bool enable)
{
	if (!enable) {
		if (*users != 0U) {
			(*users)--;
		}
		if (*users == 0U) {
			/* Also allow drivers to stop a clock left enabled by the bootloader. */
			clock_control_qcr373_update_bits(reg, mask, 0U);
		}
		return 0;
	}

	if (*users == UINT32_MAX) {
		return -EOVERFLOW;
	}
	if (*users == 0U) {
		const uintptr_t cgen1 = GLB_BASE + GLB_CGEN_CFG1_OFFSET;

		/* AP owns writes to the shared GLB bus gates. */
		if (IS_ENABLED(CONFIG_SOC_QCR373_NP)) {
			if ((sys_read32(cgen1) & bus_gate) == 0U) {
				return -EAGAIN;
			}
		} else {
			clock_control_qcr373_update_bits(cgen1, bus_gate, bus_gate);
		}
		clock_control_qcr373_update_bits(reg, mask, mask);
	}
	(*users)++;

	return 0;
}

struct qcr373_bus_gate {
	uint32_t cgen0;
	uint32_t cgen1;
	uint32_t cgen2;
};

#define QCR373_BUS_GATE_ID_BASE QCR373_CLK_DMA0

/* The register definitions identify DMA2, UART2, and PSRAM0 bus gates. */
static const struct qcr373_bus_gate *clock_control_qcr373_bus_gate(uintptr_t id)
{
	static const struct qcr373_bus_gate gates[] = {
		[QCR373_CLK_DMA0 - QCR373_BUS_GATE_ID_BASE] = {
			.cgen0 = GLB_CGEN_M_DMA_MSK,
			.cgen1 = GLB_CGEN_S1_DMA_MSK,
		},
		[QCR373_CLK_DMA2 - QCR373_BUS_GATE_ID_BASE] = {.cgen2 = GLB_CGEN_S1_EXT_DMA2_MSK},
		[QCR373_CLK_UART0 - QCR373_BUS_GATE_ID_BASE] = {.cgen1 = GLB_CGEN_S1A_UART0_MSK},
		[QCR373_CLK_UART1 - QCR373_BUS_GATE_ID_BASE] = {.cgen1 = GLB_CGEN_S1A_UART1_MSK},
		[QCR373_CLK_UART2 - QCR373_BUS_GATE_ID_BASE] = {.cgen1 = GLB_CGEN_S1A_UART2_MSK},
		[QCR373_CLK_SPI - QCR373_BUS_GATE_ID_BASE] = {.cgen1 = GLB_CGEN_S1A_SPI_MSK},
		[QCR373_CLK_I2C0 - QCR373_BUS_GATE_ID_BASE] = {.cgen1 = GLB_CGEN_S1A_I2C_MSK},
		[QCR373_CLK_I2C1 - QCR373_BUS_GATE_ID_BASE] = {.cgen1 = GLB_CGEN_S1A_I2C1_MSK},
		[QCR373_CLK_PWM - QCR373_BUS_GATE_ID_BASE] = {.cgen1 = GLB_CGEN_S1A_PWM_MSK},
		[QCR373_CLK_TIMER - QCR373_BUS_GATE_ID_BASE] = {.cgen1 = GLB_CGEN_S1A_TIMER_MSK},
		[QCR373_CLK_CHECKSUM - QCR373_BUS_GATE_ID_BASE] = {.cgen1 = GLB_CGEN_S1A_CKS_MSK},
		[QCR373_CLK_DBI - QCR373_BUS_GATE_ID_BASE] = {.cgen1 = GLB_CGEN_S1A_DBI_MSK},
		[QCR373_CLK_USB - QCR373_BUS_GATE_ID_BASE] = {.cgen2 = GLB_CGEN_S1_EXT_USB_MSK},
		[QCR373_CLK_SDH - QCR373_BUS_GATE_ID_BASE] = {.cgen2 = GLB_CGEN_S1_EXT_SDH_MSK},
		[QCR373_CLK_EMAC - QCR373_BUS_GATE_ID_BASE] = {.cgen2 = GLB_CGEN_S1_EXT_EMAC_MSK},
		[QCR373_CLK_AUDIO - QCR373_BUS_GATE_ID_BASE] = {.cgen2 = GLB_CGEN_S1_EXT_AUDIO_MSK},
		[QCR373_CLK_WIFI - QCR373_BUS_GATE_ID_BASE] = {.cgen2 = GLB_CGEN_S2_WIFI_MSK},
		[QCR373_CLK_BLE2 - QCR373_BUS_GATE_ID_BASE] = {.cgen2 = GLB_CGEN_S3_BT_BLE2_MSK},
		[QCR373_CLK_M1542 - QCR373_BUS_GATE_ID_BASE] = {.cgen2 = GLB_CGEN_S3_M1542_MSK},
		[QCR373_CLK_PSRAM0 - QCR373_BUS_GATE_ID_BASE] = {
			.cgen2 = GLB_CGEN_S1_EXT_PSRAM0_CTRL_MSK,
		},
		[QCR373_CLK_PSRAM1 - QCR373_BUS_GATE_ID_BASE] = {
			.cgen2 = GLB_CGEN_S1_EXT_PSRAM_CTRL_MSK,
		},
		[QCR373_CLK_EMI - QCR373_BUS_GATE_ID_BASE] = {
			.cgen2 = GLB_CGEN_S1_EXT_EMI_MISC_MSK,
		},
		[QCR373_CLK_FLASH - QCR373_BUS_GATE_ID_BASE] = {.cgen1 = GLB_CGEN_S1_SF_CTRL_MSK},
		[QCR373_CLK_MIX2 - QCR373_BUS_GATE_ID_BASE] = {.cgen2 = GLB_CGEN_S1_EXT_MIX2_MSK},
		[QCR373_CLK_SDU_MASTER - QCR373_BUS_GATE_ID_BASE] = {.cgen0 = GLB_CGEN_M_SDU_MSK},
		[QCR373_CLK_SEC - QCR373_BUS_GATE_ID_BASE] = {
			.cgen0 = GLB_CGEN_M_SEC_MSK,
			.cgen1 = GLB_CGEN_S1_SEC_DBG_MSK | GLB_CGEN_S1_SEC_ENG_MSK,
		},
	};
	const struct qcr373_bus_gate *gate;

	if (id < QCR373_BUS_GATE_ID_BASE || id - QCR373_BUS_GATE_ID_BASE >= ARRAY_SIZE(gates)) {
		return NULL;
	}

	gate = &gates[id - QCR373_BUS_GATE_ID_BASE];
	return (gate->cgen0 | gate->cgen1 | gate->cgen2) != 0U ? gate : NULL;
}

static bool clock_control_qcr373_memory_gate_in_use(void)
{
	uint32_t sys_cfg2 = sys_read32(GLB_BASE + GLB_SYS_CFG2_OFFSET);
	uint32_t psram_cfg0 = sys_read32(GLB_BASE + GLB_PSRAM_CFG0_OFFSET);

	return (sys_cfg2 & (GLB_EMI_CLK_EN_MSK | GLB_PSRAM_CLK_EN_MSK)) != 0U ||
	       (psram_cfg0 & GLB_REG_PSRAMB_CLK_EN_MSK) != 0U;
}

static int clock_control_qcr373_set_bus_gate(uintptr_t id, bool enable)
{
	const struct qcr373_bus_gate *gate = clock_control_qcr373_bus_gate(id);

	if (gate == NULL) {
		return -EINVAL;
	}
	/* The AP owns the shared registers, including changes to unrelated clock bits. */
	if (IS_ENABLED(CONFIG_SOC_QCR373_NP)) {
		return -ENOTSUP;
	}
	if (!enable) {
		const bool memory_gate = id == QCR373_CLK_EMI || id == QCR373_CLK_PSRAM0 ||
					 id == QCR373_CLK_PSRAM1;

		if ((id == QCR373_CLK_UART1 || id == QCR373_CLK_WIFI || id == QCR373_CLK_BLE2 ||
		     id == QCR373_CLK_M1542 || id == QCR373_CLK_FLASH || memory_gate) &&
		    !clock_control_qcr373_np_in_reset()) {
			return -EBUSY;
		}
		if (id == QCR373_CLK_FLASH && IS_ENABLED(CONFIG_XIP)) {
			return -EBUSY;
		}
		if (memory_gate && clock_control_qcr373_memory_gate_in_use()) {
			return -EBUSY;
		}
	}

	if (gate->cgen0 != 0U) {
		clock_control_qcr373_update_bits(GLB_BASE + GLB_CGEN_CFG0_OFFSET, gate->cgen0,
						 enable ? gate->cgen0 : 0U);
	}
	if (gate->cgen1 != 0U) {
		clock_control_qcr373_update_bits(GLB_BASE + GLB_CGEN_CFG1_OFFSET, gate->cgen1,
						 enable ? gate->cgen1 : 0U);
	}
	if (gate->cgen2 != 0U) {
		clock_control_qcr373_update_bits(GLB_BASE + GLB_CGEN_CFG2_OFFSET, gate->cgen2,
						 enable ? gate->cgen2 : 0U);
	}

	return 0;
}

static uint32_t clock_control_qcr373_i2s_gate_mask(uintptr_t id)
{
	return id == QCR373_CLK_I2S_REF ? GLB_REG_I2S_REF_CLK_EN_MSK : GLB_REG_I2S_MCLK_EN_MSK;
}

static int clock_control_qcr373_set_peripheral(struct qcr373_clock_data *data, uintptr_t id,
					      bool enable)
{
	uint32_t mask;

	switch (id) {
	case QCR373_CLK_ADC:
		return clock_control_qcr373_set_shared_gate(GLB_BASE + GLB_ADC_CFG0_OFFSET,
							   GLB_GPADC_32M_DIV_EN_MSK,
							   GLB_CGEN_S1_GPIP_MSK, &data->adc_users,
							   enable);
	case QCR373_CLK_IR:
		return clock_control_qcr373_set_shared_gate(GLB_BASE + GLB_IR_CFG0_OFFSET,
							   GLB_IR_CLK_EN_MSK, GLB_CGEN_S1A_IR_MSK,
							   &data->ir_users, enable);
	case QCR373_CLK_UART:
		if (enable && (sys_read32(GLB_BASE + GLB_UART_CFG0_OFFSET) &
			       GLB_UART_CLK_EN_MSK) != 0U) {
			return 0;
		}
		/* AP owns the UART clock shared by both cores. */
		if (IS_ENABLED(CONFIG_SOC_QCR373_NP)) {
			return enable ? -EAGAIN : -ENOTSUP;
		}
		if (!enable && !clock_control_qcr373_np_in_reset()) {
			return -EBUSY;
		}
		clock_control_qcr373_update_bits(GLB_BASE + GLB_UART_CFG0_OFFSET,
						GLB_UART_CLK_EN_MSK,
						enable ? GLB_UART_CLK_EN_MSK : 0U);
		return 0;
	case QCR373_CLK_I2S_REF:
	case QCR373_CLK_I2S_MCLK:
		if (IS_ENABLED(CONFIG_SOC_QCR373_NP)) {
			return -ENOTSUP;
		}
		mask = clock_control_qcr373_i2s_gate_mask(id);
		clock_control_qcr373_update_bits(GLB_BASE + GLB_I2S_CFG0_OFFSET,
						mask, enable ? mask : 0U);
		return 0;
	default:
		return clock_control_qcr373_set_bus_gate(id, enable);
	}
}

static int clock_control_qcr373_on(const struct device *dev, clock_control_subsys_t sub)
{
	struct qcr373_clock_data *data = dev->data;
	uintptr_t id = (uintptr_t)sub;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	int ret;

	switch (id) {
	case BFLB_CLKID_CLK_CRYSTAL:
	case QCR373_CLK_CPUPLL:
	case QCR373_CLK_WIFIPLL:
		ret = clock_control_qcr373_enable_source(dev, id);
		break;
	case BFLB_FORCE_ROOT_RC32M:
	case BFLB_FORCE_ROOT_CRYSTAL:
	case BFLB_FORCE_ROOT_PLL:
		ret = clock_control_qcr373_switch_root_clock(dev, id);
		break;
	default:
		ret = clock_control_qcr373_set_peripheral(data, id, true);
		break;
	}
	k_spin_unlock(&data->lock, key);

	return ret;
}

static int clock_control_qcr373_off(const struct device *dev, clock_control_subsys_t sub)
{
	struct qcr373_clock_data *data = dev->data;
	uintptr_t id = (uintptr_t)sub;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	int ret;

	switch (id) {
	case BFLB_CLKID_CLK_CRYSTAL:
	case QCR373_CLK_CPUPLL:
	case QCR373_CLK_WIFIPLL:
		ret = clock_control_qcr373_disable_source(dev, id);
		break;
	default:
		ret = clock_control_qcr373_set_peripheral(data, id, false);
		break;
	}
	k_spin_unlock(&data->lock, key);

	return ret;
}

static enum clock_control_status clock_control_qcr373_get_status(const struct device *dev,
								clock_control_subsys_t sub)
{
	struct qcr373_clock_data *data = dev->data;
	const bool np = IS_ENABLED(CONFIG_SOC_QCR373_NP);
	uintptr_t id = (uintptr_t)sub;
	bool enabled;

	if (id == BFLB_CLKID_CLK_ROOT || id == BFLB_CLKID_CLK_BCLK ||
	    id == QCR373_CLK_NP_BCLK || id == BFLB_CLKID_CLK_RC32M) {
		return CLOCK_CONTROL_STATUS_ON;
	} else if (id == BFLB_CLKID_CLK_CRYSTAL || id == QCR373_CLK_CPUPLL ||
		   id == QCR373_CLK_WIFIPLL) {
		k_spinlock_key_t key = k_spin_lock(&data->lock);

		/* NP observes the shared sources controlled by AP. */
		enabled = np ? clock_control_qcr373_source_ready(id) :
			       clock_control_qcr373_source_enabled(&data->ap_state, id);
		k_spin_unlock(&data->lock, key);
	} else if (id == QCR373_CLK_UART) {
		enabled = (sys_read32(GLB_BASE + GLB_UART_CFG0_OFFSET) & GLB_UART_CLK_EN_MSK) != 0U;
	} else if (id == QCR373_CLK_I2S_REF || id == QCR373_CLK_I2S_MCLK) {
		uint32_t mask = clock_control_qcr373_i2s_gate_mask(id);

		enabled = (sys_read32(GLB_BASE + GLB_I2S_CFG0_OFFSET) & mask) != 0U;
	} else {
		const struct qcr373_bus_gate *gate = clock_control_qcr373_bus_gate(id);
		uint32_t cgen0, cgen1, cgen2;
		k_spinlock_key_t key;

		if (gate == NULL) {
			return -EINVAL;
		}
		key = k_spin_lock(&data->lock);
		cgen0 = sys_read32(GLB_BASE + GLB_CGEN_CFG0_OFFSET);
		cgen1 = sys_read32(GLB_BASE + GLB_CGEN_CFG1_OFFSET);
		cgen2 = sys_read32(GLB_BASE + GLB_CGEN_CFG2_OFFSET);
		enabled = (cgen0 & gate->cgen0) == gate->cgen0 &&
			  (cgen1 & gate->cgen1) == gate->cgen1 &&
			  (cgen2 & gate->cgen2) == gate->cgen2;
		k_spin_unlock(&data->lock, key);
	}

	return enabled ? CLOCK_CONTROL_STATUS_ON : CLOCK_CONTROL_STATUS_OFF;
}

static int clock_control_qcr373_get_rate(const struct device *dev, clock_control_subsys_t sub,
					uint32_t *rate)
{
	const struct qcr373_clock_config *config = dev->config;
	const bool np = IS_ENABLED(CONFIG_SOC_QCR373_NP);
	uintptr_t id = (uintptr_t)sub;

	switch (id) {
	case BFLB_CLKID_CLK_ROOT:
		*rate = clock_control_qcr373_get_cpu_rate(config, np);
		break;
	case BFLB_CLKID_CLK_BCLK:
		*rate = clock_control_qcr373_get_bclk_rate(config, false);
		break;
	case QCR373_CLK_NP_BCLK:
		*rate = clock_control_qcr373_get_bclk_rate(config, true);
		break;
	case BFLB_CLKID_CLK_RC32M:
		*rate = BFLB_RC32M_FREQUENCY;
		break;
	case BFLB_CLKID_CLK_CRYSTAL:
		*rate = config->xtal_rate;
		break;
	case QCR373_CLK_160M: {
		uint32_t rate_160m = clock_control_qcr373_get_160m();

		if (rate_160m == 0U) {
			return -EINVAL;
		}
		*rate = rate_160m;
		break;
	}
	default:
		return -EINVAL;
	}

	return 0;
}

static int clock_control_qcr373_init(const struct device *dev)
{
	const struct qcr373_clock_config *config = dev->config;
	const bool np = IS_ENABLED(CONFIG_SOC_QCR373_NP);
	unsigned int key;
	int ret;

	if (!np && !clock_control_qcr373_np_in_reset()) {
		(void)clock_control_qcr373_set_mtimer_from_xclk(config);
		return -EBUSY;
	}

	key = irq_lock();
	if (np) {
		ret = clock_control_qcr373_configure_np_clocks(
			dev, config->root_source, config->pll_select, true);
	} else {
		const struct qcr373_clock_state state = {
			.root = config->root_source,
			.pll_select = config->pll_select,
			.xtal_enabled = config->xtal_enabled,
			.cpupll_enabled = config->cpupll_enabled,
			.wifipll_enabled = config->wifipll_enabled,
		};

		ret = clock_control_qcr373_configure_ap_clocks(dev, &state, true);
		if (ret == 0) {
			clock_control_qcr373_peripheral_clock_init();
		}
	}
	irq_unlock(key);
	return ret;
}

static DEVICE_API(clock_control, clock_control_qcr373_api) = {
	.on = clock_control_qcr373_on,
	.off = clock_control_qcr373_off,
	.get_rate = clock_control_qcr373_get_rate,
	.get_status = clock_control_qcr373_get_status,
};

#define QCR373_CLOCK(name) DT_INST_CLOCKS_CTLR_BY_NAME(0, name)
#define QCR373_SOURCE_IS(clock, source) \
	DT_SAME_NODE(DT_CLOCKS_CTLR(QCR373_CLOCK(clock)), QCR373_CLOCK(source))
#define QCR373_MTIMER_RATE DT_PROP(DT_PATH(cpus), timebase_frequency)
#define QCR373_CPU_DIV     DT_PROP(QCR373_CLOCK(root), divider)
#define QCR373_BCLK_DIV    DT_PROP(QCR373_CLOCK(bclk), divider)
#define QCR373_XTAL_ENABLED   DT_NODE_HAS_STATUS_OKAY(QCR373_CLOCK(crystal))
#define QCR373_CPUPLL_ENABLED DT_NODE_HAS_STATUS_OKAY(QCR373_CLOCK(cpupll_top))
#define QCR373_WIFIPLL_ENABLED DT_NODE_HAS_STATUS_OKAY(QCR373_CLOCK(wifipll_top))
#define QCR373_ROOT_FROM_PLL (QCR373_SOURCE_IS(root, cpupll_top) || \
			      QCR373_SOURCE_IS(root, wifipll_top))
#define QCR373_DEFAULT_PLL_SEL                                                         \
	(IS_ENABLED(CONFIG_SOC_QCR373_NP)                                              \
		 ? (QCR373_WIFIPLL_ENABLED ? QCR373_NP_PLL_SEL_WIFIPLL_DIV2             \
					   : QCR373_NP_PLL_SEL_CPUPLL_DIV2)           \
		 : (QCR373_WIFIPLL_ENABLED ? QCR373_AP_PLL_SEL_WIFIPLL_DIV3                     \
					   : QCR373_AP_PLL_SEL_CPUPLL))
#define QCR373_PLL_SEL \
	DT_PHA_BY_IDX_OR(QCR373_CLOCK(root), clocks, 0, select, QCR373_DEFAULT_PLL_SEL)

BUILD_ASSERT(QCR373_MTIMER_RATE > 0, "Machine timer frequency must be positive");
#ifdef CONFIG_RISCV_MACHINE_TIMER
BUILD_ASSERT(CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC == QCR373_MTIMER_RATE,
	     "System clock frequency must match the devicetree timebase-frequency");
#endif

BUILD_ASSERT(QCR373_CPU_DIV >= 1 && QCR373_CPU_DIV <= 256 &&
		     QCR373_BCLK_DIV >= 1 && QCR373_BCLK_DIV <= 256,
	     "CPU and BCLK dividers must be between 1 and 256");
BUILD_ASSERT(QCR373_SOURCE_IS(root, rc32m) || QCR373_SOURCE_IS(root, crystal) ||
		     QCR373_ROOT_FROM_PLL, "Unsupported root clock source");
BUILD_ASSERT(!QCR373_SOURCE_IS(root, crystal) || QCR373_XTAL_ENABLED,
	     "The root clock requires the crystal");
BUILD_ASSERT(QCR373_SOURCE_IS(cpupll_top, crystal) || QCR373_SOURCE_IS(cpupll_top, rc32m),
	     "CPUPLL reference must be XTAL or RC32M");
BUILD_ASSERT(!QCR373_CPUPLL_ENABLED || !QCR373_SOURCE_IS(cpupll_top, crystal) ||
		     QCR373_XTAL_ENABLED, "CPUPLL requires its configured crystal reference");
BUILD_ASSERT(!QCR373_WIFIPLL_ENABLED ||
		     (QCR373_SOURCE_IS(wifipll_top, crystal) && QCR373_XTAL_ENABLED &&
		      DT_PROP(QCR373_CLOCK(wifipll_top), top_frequency) == QCR373_WIFIPLL_TOP_FREQ),
	     "WIFIPLL requires the crystal and the supported 960 MHz profile");
BUILD_ASSERT(!QCR373_SOURCE_IS(root, wifipll_top) ||
		     (QCR373_WIFIPLL_ENABLED &&
		      (IS_ENABLED(CONFIG_SOC_QCR373_NP)
			       ? QCR373_PLL_SEL == QCR373_NP_PLL_SEL_WIFIPLL_DIV2
			       : QCR373_PLL_SEL == QCR373_AP_PLL_SEL_WIFIPLL_DIV2 ||
					 QCR373_PLL_SEL == QCR373_AP_PLL_SEL_WIFIPLL_DIV3)),
	     "Unsupported WIFIPLL root clock output");
BUILD_ASSERT(!QCR373_SOURCE_IS(root, cpupll_top) ||
		     (QCR373_CPUPLL_ENABLED &&
		      (IS_ENABLED(CONFIG_SOC_QCR373_NP)
			       ? QCR373_PLL_SEL == QCR373_NP_PLL_SEL_CPUPLL_DIV2 ||
					 QCR373_PLL_SEL == QCR373_NP_PLL_SEL_CPUPLL_DIV3
			       : QCR373_PLL_SEL == QCR373_AP_PLL_SEL_CPUPLL ||
					 QCR373_PLL_SEL == QCR373_AP_PLL_SEL_CPUPLL_DIV3)),
	     "Unsupported CPUPLL root clock output");
BUILD_ASSERT(QCR373_SOURCE_IS(f32k, rc32k) ||
		     (QCR373_SOURCE_IS(f32k, xtal32k) &&
		      DT_NODE_HAS_STATUS_OKAY(QCR373_CLOCK(xtal32k))),
	     "F32K requires RC32K or an enabled XTAL32K");

static const struct qcr373_clock_config clock_control_qcr373_config = {
	.xtal_rate = DT_PROP(QCR373_CLOCK(crystal), clock_frequency),
	.mtimer_rate = QCR373_MTIMER_RATE,
	.cpupll_nominal_rate = DT_PROP(QCR373_CLOCK(cpupll_top), top_frequency),
	.efuse_base = COND_CODE_1(DT_INST_NODE_HAS_PROP(0, qcom_efuse),
				  (DT_REG_ADDR(DT_INST_PHANDLE(0, qcom_efuse))), (0U)),
#if QCR373_SOURCE_IS(f32k, xtal32k)
	.f32k_source = QCR373_F32K_XTAL32K,
#else
	.f32k_source = QCR373_F32K_RC32K,
#endif
#if QCR373_ROOT_FROM_PLL
	.root_source = QCR373_ROOT_PLL,
#elif QCR373_SOURCE_IS(root, crystal)
	.root_source = QCR373_ROOT_XTAL,
#else
	.root_source = QCR373_ROOT_RC32M,
#endif
	.pll_select = QCR373_PLL_SEL,
	.cpu_divider = QCR373_CPU_DIV,
	.bclk_divider = QCR373_BCLK_DIV,
	.xtal_enabled = QCR373_XTAL_ENABLED,
	.xtal32k_enabled = DT_NODE_HAS_STATUS_OKAY(QCR373_CLOCK(xtal32k)),
	.wifipll_enabled = QCR373_WIFIPLL_ENABLED,
	.cpupll_enabled = QCR373_CPUPLL_ENABLED,
	.cpupll_uses_xtal = QCR373_SOURCE_IS(cpupll_top, crystal),
};

static struct qcr373_clock_data clock_control_qcr373_data;

DEVICE_DT_INST_DEFINE(0, clock_control_qcr373_init, NULL, &clock_control_qcr373_data,
		      &clock_control_qcr373_config, PRE_KERNEL_1,
		      CONFIG_CLOCK_CONTROL_INIT_PRIORITY, &clock_control_qcr373_api);
