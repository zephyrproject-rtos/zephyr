/*
 * Copyright (c) 2025 MASSDRIVER EI (massdriver.space)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifdef CONFIG_DT_HAS_QCOM_QCR373_PSRAM_ENABLED
#define DT_DRV_COMPAT qcom_qcr373_psram

#include <zephyr/drivers/memc.h>
#include <bouffalolab/bl61x/tzc_sec_reg.h>
#include <psram.h>

#define QCR373_GLB_BASE DT_REG_ADDR(DT_NODELABEL(qcr373_clocks))
#define PSRAM_BUS_DISABLE BIT(30)
#define PSRAM_CLOCK_CONTROL (QCR373_GLB_BASE + QCR373_GLB_SYS_CFG2_OFFSET)
#else
#define DT_DRV_COMPAT bflb_bl61x_psram
#endif

#include <zephyr/device.h>
#include <zephyr/drivers/otp.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
LOG_MODULE_REGISTER(memc_bflb_bl61x, CONFIG_MEMC_LOG_LEVEL);

#include <bflb_soc.h>
#include <glb_reg.h>
#include <psram_reg.h>

#define PSRAM_NODE DT_INST_PHANDLE(0, memory_region)
#define PSRAM_SIZE DT_REG_SIZE(PSRAM_NODE)
#define PSRAM_ADDR_MASK ((PSRAM_SIZE / MB(1)) - 1U)
#define PSRAM_CTRL_DIVIDER DT_INST_PROP_OR(0, ctrl_divider, 1U)

#ifdef CONFIG_DT_HAS_QCOM_QCR373_PSRAM_ENABLED
BUILD_ASSERT(DT_REG_SIZE(DT_INST_PHANDLE(0, memory_region_nocache)) == PSRAM_SIZE,
	     "PSRAM aliases must have the same size");
#endif

BUILD_ASSERT(!DT_NODE_HAS_STATUS_OKAY(PSRAM_NODE) ||
	     (PSRAM_SIZE >= MB(4) && PSRAM_SIZE <= MB(32) &&
	      IS_POWER_OF_TWO(PSRAM_SIZE)),
	     "PSRAM size must be 4, 8, 16 or 32 MiB");

#if defined(CONFIG_SOC_SERIES_BL616CL)

#include <zephyr/dt-bindings/clock/bflb_bl616cl_clock.h>

#define EFUSE_DEV_INFOS_OFFSET 0x8
#define EFUSE_FLASH_SIZE_POS 26
#define EFUSE_FLASH_SIZE_MSK 7

#define EFUSE_PSRAM_TRIM_OFFSET 0x7c
#define EFUSE_PSRAM_TRIM_EN_POS 9
#define EFUSE_PSRAM_TRIM_PARITY_POS 8
#define EFUSE_PSRAM_TRIM_POS 0
#define EFUSE_PSRAM_TRIM_MSK 0xff

#else

#include <zephyr/dt-bindings/clock/bflb_bl61x_clock.h>

#define EFUSE_DEV_INFOS_OFFSET 0x18
#define EFUSE_FLASH_SIZE_POS 26
#define EFUSE_FLASH_SIZE_MSK 7

#ifdef CONFIG_DT_HAS_QCOM_QCR373_PSRAM_ENABLED
#define EFUSE_PSRAM_TRIM_OFFSET 0x1f0
#else
#define EFUSE_PSRAM_TRIM_OFFSET 0xE8
#endif
#define EFUSE_PSRAM_TRIM_EN_POS 12
#define EFUSE_PSRAM_TRIM_PARITY_POS 11
#define EFUSE_PSRAM_TRIM_POS 0
#define EFUSE_PSRAM_TRIM_MSK 0x7FF

#endif

#define EFUSE_PSRAM_SIZE_POS 24U
#define EFUSE_PSRAM_SIZE_MSK 3U

#define PSRAM_CONFIG_WAIT 4096

struct memc_bflb_bl61x_data {
	uint32_t psram_size;
	uint32_t flash_size;
};

struct memc_bflb_bl61x_config {
	uint32_t psram_clock_divider;
	uint8_t psram_clock_source;
	uintptr_t base;
};

static void memc_bflb_bl61x_init_psram_clock(const struct device *dev, uint8_t source)
{
	const struct memc_bflb_bl61x_config *cfg = dev->config;
	uint32_t tmp;

#ifdef CONFIG_DT_HAS_QCOM_QCR373_PSRAM_ENABLED
	const uintptr_t clock_reg = PSRAM_CLOCK_CONTROL;
	const uint32_t clock_mask =
		QCR373_GLB_PSRAM_CLK_SEL_MSK | QCR373_GLB_PSRAM_CLK_DIV_MSK;
	const uint32_t clock_bits =
		FIELD_PREP(QCR373_GLB_PSRAM_CLK_SEL_MSK, source) |
		FIELD_PREP(QCR373_GLB_PSRAM_CLK_DIV_MSK, cfg->psram_clock_divider);
	const uint32_t clock_enable = QCR373_GLB_PSRAM_CLK_EN_MSK;

	/* Set the controller divider before enabling its clock. */
	tmp = sys_read32(cfg->base + PSRAM_CONFIGURE_OFFSET) & ~PSRAM_REG_PCK_S_DIV_MSK;
	sys_write32(tmp | FIELD_PREP(PSRAM_REG_PCK_S_DIV_MSK, PSRAM_CTRL_DIVIDER),
		    cfg->base + PSRAM_CONFIGURE_OFFSET);
#else
	const uintptr_t clock_reg = GLB_BASE + GLB_PSRAM_CFG0_OFFSET;
	const uint32_t clock_mask = GLB_REG_PSRAMB_CLK_SEL_MSK | GLB_REG_PSRAMB_CLK_DIV_MSK;
	/* source:
	 * 0: WIFIPLL div1 (320Mhz)
	 * 1: AUPLL div1
	 */
	const uint32_t clock_bits = (source << GLB_REG_PSRAMB_CLK_SEL_POS) |
				    ((cfg->psram_clock_divider - 1) << GLB_REG_PSRAMB_CLK_DIV_POS);
	const uint32_t clock_enable = GLB_REG_PSRAMB_CLK_EN_MSK;

	sys_clear_bits(clock_reg, clock_enable);
#endif

	tmp = sys_read32(clock_reg);
	tmp &= ~clock_mask;
	sys_write32(tmp | clock_bits, clock_reg);
	sys_set_bits(clock_reg, clock_enable);
}

/* This initializes internal pins that are not exposed via pinctrl */
#if defined(CONFIG_SOC_SERIES_BL616CL)
static void memc_bflb_bl61x_init_gpio(void)
{
	uint32_t tmp;

	for (uint8_t i = 0; i < 12; i++) {
		tmp = GLB_REG_GPIO_46_IE_MSK | GLB_REG_GPIO_46_SMT_MSK;
		sys_write32(tmp, GLB_BASE + GLB_GPIO_CFG46_OFFSET + i * 4);
	}
}
#else
static void memc_bflb_bl61x_init_gpio(void)
{
	uint32_t tmp;

	for (uint8_t i = 0; i < 12; i++) {
#ifdef CONFIG_DT_HAS_QCOM_QCR373_PSRAM_ENABLED
		tmp = GLB_REG_GPIO_0_IE_MSK | GLB_REG_GPIO_0_SMT_MSK;
		sys_write32(tmp, QCR373_GLB_BASE + GLB_GPIO_CFG59_OFFSET + i * sizeof(uint32_t));
#else
		tmp = GLB_REG_GPIO_41_IE_MSK | GLB_REG_GPIO_41_SMT_MSK;
		sys_write32(tmp, GLB_BASE + GLB_GPIO_CFG41_OFFSET + i * 4);
#endif
	}
}
#endif

static int memc_bflb_bl61x_get_psram_ctrl(const struct device *dev)
{
	const struct memc_bflb_bl61x_config *cfg = dev->config;
	uint32_t tmp;
	volatile int wait_ack = PSRAM_CONFIG_WAIT;

	tmp = sys_read32(cfg->base + PSRAM_CONFIGURE_OFFSET);
	tmp &= PSRAM_REG_CONFIG_REQ_UMSK;
	tmp |= 1 << PSRAM_REG_CONFIG_REQ_POS;
	sys_write32(tmp, cfg->base + PSRAM_CONFIGURE_OFFSET);

	do {
		tmp = sys_read32(cfg->base + PSRAM_CONFIGURE_OFFSET);
		wait_ack--;
	} while (!(tmp & PSRAM_REG_CONFIG_GNT_MSK) && wait_ack > 0);

	if (wait_ack <= 0) {
		return -ETIMEDOUT;
	}
	return 0;
}

static void memc_bflb_bl61x_release_psram_ctrl(const struct device *dev)
{
	const struct memc_bflb_bl61x_config *cfg = dev->config;
	uint32_t tmp;

	tmp = sys_read32(cfg->base + PSRAM_CONFIGURE_OFFSET);
	tmp &= PSRAM_REG_CONFIG_REQ_UMSK;
	sys_write32(tmp, cfg->base + PSRAM_CONFIGURE_OFFSET);
}

/* reg possible values for winbond:
 * ID0: 0
 * ID1: 1
 * CR0: 2
 * CR1: 3
 * CR2: 4
 * CR3: 5
 * CR4: 6
 */
static int memc_bflb_bl61x_get_psram_reg(const struct device *dev, uint8_t reg, uint16_t *out)
{
	const struct memc_bflb_bl61x_config *cfg = dev->config;
	uint32_t tmp;
	volatile int wait_ack = PSRAM_CONFIG_WAIT;
	int err;

	err = memc_bflb_bl61x_get_psram_ctrl(dev);
	if (err < 0) {
		LOG_ERR("Get PSRAM control timed out");
		return err;
	}

	tmp = sys_read32(cfg->base + PSRAM_CONFIGURE_OFFSET);
	tmp &= PSRAM_REG_WB_REG_SEL_UMSK;
	tmp |= reg << PSRAM_REG_WB_REG_SEL_POS;
	sys_write32(tmp, cfg->base + PSRAM_CONFIGURE_OFFSET);

	/* Start read from PSRAM */
	tmp = sys_read32(cfg->base + PSRAM_CONFIGURE_OFFSET);
	tmp &= PSRAM_REG_CONFIG_R_PUSLE_UMSK;
	tmp |= 1 << PSRAM_REG_CONFIG_R_PUSLE_POS;
	sys_write32(tmp, cfg->base + PSRAM_CONFIGURE_OFFSET);

	do {
		tmp = sys_read32(cfg->base + PSRAM_CONFIGURE_OFFSET);
		wait_ack--;
	} while (!(tmp & PSRAM_STS_CONFIG_R_DONE_MSK) && wait_ack > 0);

	if (wait_ack <= 0) {
		return -ETIMEDOUT;
	}

	tmp = sys_read32(cfg->base + PSRAM_MANUAL_CONTROL_OFFSET);
	*out = (uint16_t)(tmp >> 16);

	memc_bflb_bl61x_release_psram_ctrl(dev);

	return 0;
}

static const uint16_t dqs_delay_trims[16] = {
	0x8000,
	0xC000,
	0xE000,
	0xF000,
	0xF800,
	0xFC00,
	0xFE00,
	0xFF00,
	0xFF80,
	0xFFC0,
	0xFFE0,
	0xFFF0,
	0xFFF8,
	0xFFFC,
	0xFFFE,
	0xFFFF,
};

static int memc_bflb_bl61x_init_psram(const struct device *dev)
{
	/* Winbond ID0 for 4, 8, 16 and 32 MiB parts, respectively. */
	static const uint16_t ids[] = {0x005fU, 0x0c86U, 0x0c96U, 0x0e86U};
	const struct memc_bflb_bl61x_config *cfg = dev->config;
	uint32_t psram_trim, psram_parity, a, b;
	uint16_t dqs_d_t;
	uint16_t check_dat;
	int err;
	uint32_t tmp;
	volatile int wait_ack = PSRAM_CONFIG_WAIT;

#ifdef CONFIG_DT_HAS_QCOM_QCR373_PSRAM_ENABLED
	const struct device *efuse = DEVICE_DT_GET(DT_INST_PHANDLE(0, qcom_efuse));
#else
	const struct device *efuse = DEVICE_DT_GET_ONE(bflb_efuse);
#endif

	err = otp_read(efuse, EFUSE_PSRAM_TRIM_OFFSET, &psram_trim, sizeof(uint32_t));
	if (err < 0) {
		LOG_ERR("Error: Couldn't read efuses: err: %d.\n", err);
		return err;
	}
	if (!((psram_trim >> EFUSE_PSRAM_TRIM_EN_POS) & 1)) {
		LOG_WRN("No PSRAM trim");
		return -ENOTSUP;
	}
	psram_parity = (psram_trim >> EFUSE_PSRAM_TRIM_PARITY_POS) & 1;
	psram_trim = (psram_trim >> EFUSE_PSRAM_TRIM_POS) & EFUSE_PSRAM_TRIM_MSK;
	if (psram_parity != (POPCOUNT(psram_trim) & 1)) {
		LOG_ERR("Bad trim Parity");
		return -EINVAL;
	}
	a = psram_trim & 0xf;
	b = (psram_trim & 0xf0) >> 4;
	dqs_d_t = (a + b) >> 1;
	dqs_d_t = dqs_d_t > ARRAY_SIZE(dqs_delay_trims) - 1 ?
		ARRAY_SIZE(dqs_delay_trims) - 1 : dqs_d_t;
	dqs_d_t = dqs_delay_trims[dqs_d_t];

	/* Allow tPU to elapse before accessing the PSRAM. */
	k_busy_wait(150U);

	err = memc_bflb_bl61x_get_psram_ctrl(dev);
	if (err < 0) {
		LOG_ERR("Get PSRAM control timed out");
		return err;
	}

	tmp = sys_read32(cfg->base + PSRAM_ROUGH_DELAY_CTRL5_OFFSET);
	tmp &= PSRAM_REG_ROUGH_SEL_I_DQS0_UMSK;
	tmp |= dqs_d_t << PSRAM_REG_ROUGH_SEL_I_DQS0_POS;
	sys_write32(tmp, cfg->base + PSRAM_ROUGH_DELAY_CTRL5_OFFSET);

	tmp = sys_read32(cfg->base + PSRAM_CONFIGURE_OFFSET);
	tmp &= PSRAM_REG_PCK_S_DIV_UMSK;
	tmp |= FIELD_PREP(PSRAM_REG_PCK_S_DIV_MSK, PSRAM_CTRL_DIVIDER);
	tmp &= PSRAM_REG_VENDOR_SEL_UMSK;
	/* Winbond */
	tmp |= 1 << PSRAM_REG_VENDOR_SEL_POS;
	/* X8 I/O */
	tmp &= PSRAM_REG_X16_MODE_UMSK;
	sys_write32(tmp, cfg->base + PSRAM_CONFIGURE_OFFSET);

	tmp = sys_read32(cfg->base + PSRAM_MANUAL_CONTROL2_OFFSET);
	tmp &= PSRAM_REG_ADDR_MASK_UMSK;
	tmp |= FIELD_PREP(PSRAM_REG_ADDR_MASK_MSK, PSRAM_ADDR_MASK);
	tmp &= PSRAM_REG_DQS_REL_VAL_UMSK;
	tmp |= 0x1f << PSRAM_REG_DQS_REL_VAL_POS;
	sys_write32(tmp, cfg->base + PSRAM_MANUAL_CONTROL2_OFFSET);

	/* Prepare Winbond setup to send to PSRAM */
	/* 6 CLK 166MHz Latency */
	tmp = 1 << PSRAM_REG_WB_LATENCY_POS;
	/* Winbond defaults are 35 ohms (4 MiB), 25 ohms (8/16 MiB), and 34 ohms (32 MiB). */
	tmp |= FIELD_PREP(PSRAM_REG_WB_DRIVE_ST_MSK, PSRAM_SIZE == MB(4) ? 1U : 0U);
	/* Wrapped burst */
	tmp |= 1 << PSRAM_REG_WB_HYBRID_EN_POS;
	/* 64 bytes */
	tmp |= 5 << PSRAM_REG_WB_BURST_LENGTH_POS;
	tmp |= 0 << PSRAM_REG_WB_FIX_LATENCY_POS;
	/* Disable power down mode? */
	tmp |= 1 << PSRAM_REG_WB_DPD_DIS_POS;
	/* Partial refresh is no, full */
	tmp |= 0 << PSRAM_REG_WB_PASR_POS;
	/* Hybrid sleep off */
	tmp |= 0 << PSRAM_REG_WB_HYBRID_SLP_POS;
	/* Input power down off */
	tmp |= 0 << PSRAM_REG_WB_IPD_POS;
	/* Differential input clock */
	tmp |= 0 << PSRAM_REG_WB_MCLK_TYPE_POS;
	/* Linear mode disabled */
	tmp |= 1 << PSRAM_REG_WB_LINEAR_DIS_POS;
	/* Software reset Disabled */
	tmp |= 0 << PSRAM_REG_WB_SW_RST_POS;
	sys_write32(tmp, cfg->base + PSRAM_WINBOND_PSRAM_CONFIGURE_OFFSET);

	/* Select CR0 reg */
	tmp = sys_read32(cfg->base + PSRAM_CONFIGURE_OFFSET);
	tmp &= PSRAM_REG_WB_REG_SEL_UMSK;
	tmp |= 2 << PSRAM_REG_WB_REG_SEL_POS;
	sys_write32(tmp, cfg->base + PSRAM_CONFIGURE_OFFSET);

	/* Send configuration to PSRAM */
	tmp = sys_read32(cfg->base + PSRAM_CONFIGURE_OFFSET);
	tmp &= PSRAM_REG_CONFIG_W_PUSLE_UMSK;
	tmp |= 1 << PSRAM_REG_CONFIG_W_PUSLE_POS;
	sys_write32(tmp, cfg->base + PSRAM_CONFIGURE_OFFSET);

	/* Wait for ack */
	do {
		tmp = sys_read32(cfg->base + PSRAM_CONFIGURE_OFFSET);
		wait_ack--;
	} while (!(tmp & PSRAM_STS_CONFIG_W_DONE_MSK) && wait_ack > 0);

	memc_bflb_bl61x_release_psram_ctrl(dev);

	/* Check it worked by reading PSRAM ID */
	err = memc_bflb_bl61x_get_psram_reg(dev, 0, &check_dat);
	if (err < 0) {
		LOG_ERR("PSRAM check failed");
		return err;
	}
	for (size_t i = 0; i < ARRAY_SIZE(ids); i++) {
		uint32_t size_mib = 4U << i;

		if (check_dat != ids[i]) {
			continue;
		}
		if (MB(size_mib) != PSRAM_SIZE) {
			LOG_ERR("PSRAM size mismatch: expected %u MiB, detected %u MiB",
				(uint32_t)(PSRAM_SIZE / MB(1)), size_mib);
			return -EINVAL;
		}

		LOG_INF("PSRAM ID: %x", check_dat);
		return 0;
	}

	LOG_ERR("Unsupported PSRAM ID: 0x%04x", check_dat);
	return -ENODEV;
}

#ifdef CONFIG_DT_HAS_QCOM_QCR373_PSRAM_ENABLED
static int memc_qcr373_get_size(const struct device *dev, uint64_t *size)
{
	const struct memc_bflb_bl61x_data *data = dev->data;

	*size = data->psram_size;
	return 0;
}

static DEVICE_API(memc, memc_qcr373_api) = {
	.get_size = memc_qcr373_get_size,
};
#endif

static int memc_bflb_bl61x_init(const struct device *dev)
{
	struct memc_bflb_bl61x_data *data = dev->data;
	uint8_t clock_source;
	int err;
#ifdef CONFIG_DT_HAS_QCOM_QCR373_PSRAM_ENABLED
	const struct memc_bflb_bl61x_config *cfg = dev->config;
#else
	const struct device *efuse = DEVICE_DT_GET_ONE(bflb_efuse);
	const struct device *clock_dev =  DEVICE_DT_GET_ANY(bflb_clock_controller);
	uint32_t dev_infos;
	uint32_t psram_size_code;
	uint32_t flash_size;

	err = otp_read(efuse, EFUSE_DEV_INFOS_OFFSET, &dev_infos, sizeof(uint32_t));
	if (err < 0) {
		LOG_ERR("Error: Couldn't read efuses: err: %d.\n", err);
		return err;
	}
	psram_size_code = (dev_infos >> EFUSE_PSRAM_SIZE_POS) & EFUSE_PSRAM_SIZE_MSK;
	if (psram_size_code != 0U) {
		const uint32_t psram_size = MB(4) << (psram_size_code - 1U);

		LOG_INF("Built-in PSRAM Present, size: 0x%x bytes", psram_size);
	} else {
		LOG_INF("No Built-in PSRAM");
	}

	flash_size = (dev_infos >> EFUSE_FLASH_SIZE_POS) & EFUSE_FLASH_SIZE_MSK;
	if (flash_size) {
		switch (flash_size) {
#if defined(CONFIG_SOC_SERIES_BL616CL)
		case 1:
			data->flash_size = KB(512);
		break;
		case 2:
			data->flash_size = MB(1);
		break;
		case 3:
			data->flash_size = MB(2);
		break;
		case 4:
			data->flash_size = MB(4);
		break;
		case 5:
			data->flash_size = MB(8);
		break;
		case 6:
			data->flash_size = MB(16);
		break;
		case 7:
			data->flash_size = MB(32);
		break;
#else
		case 1:
			data->flash_size = MB(2);
		break;
		case 2:
			data->flash_size = MB(4);
		break;
		case 3:
			data->flash_size = MB(6);
		break;
		case 4:
			data->flash_size = MB(8);
		break;
#endif
		default:
			data->flash_size = 0;
			LOG_WRN("Unknown Flash size");
		break;
		}
		LOG_INF("Built-in Flash Present, size: 0x%x bytes", data->flash_size);
	} else {
		LOG_INF("No Built-in Flash");
	}
#endif

	if (!DT_NODE_HAS_STATUS_OKAY(PSRAM_NODE)) {
		return 0;
	}

#if defined(CONFIG_DT_HAS_QCOM_QCR373_PSRAM_ENABLED)
	sys_clear_bits(QCR373_GLB_BASE + GLB_BMX_CFG6_OFFSET, PSRAM_BUS_DISABLE);
	sys_set_bits(HBN_BASE + QCR373_AON_PSW_OFFSET, QCR373_AON_PU_PSW18_PERI_AON_MSK);
	clock_source = cfg->psram_clock_source;
#elif defined(CONFIG_SOC_SERIES_BL616CL)
	if (clock_control_get_status(clock_dev, (clock_control_subsys_t)BL616CL_CLKID_CLK_PLL)
		== CLOCK_CONTROL_STATUS_ON) {
		clock_source = 0;
	} else {
		LOG_ERR("PLL must be enabled to use PSRAM");
		return -ENOTSUP;
	}
#else
	if (clock_control_get_status(clock_dev, (clock_control_subsys_t)BL61X_CLKID_CLK_WIFIPLL)
		== CLOCK_CONTROL_STATUS_ON) {
		clock_source = 0;
	} else if (clock_control_get_status(clock_dev,
		(clock_control_subsys_t)BL61X_CLKID_CLK_AUPLL) == CLOCK_CONTROL_STATUS_ON) {
		clock_source = 1;
	} else {
		LOG_ERR("WIFIPLL or AUPLL must be enabled to use PSRAM");
		return -ENOTSUP;
	}
#endif

	memc_bflb_bl61x_init_psram_clock(dev, clock_source);
	memc_bflb_bl61x_init_gpio();
#ifdef CONFIG_DT_HAS_QCOM_QCR373_PSRAM_ENABLED
	sys_clear_bits(QCR373_TZC_SEC_BASE + TZC_SEC_TZC_PSRAMB_TZSRG_CTRL_OFFSET,
		       TZC_SEC_TZC_PSRAMB_TZSRG_R0_EN_MSK);
#endif

	err = memc_bflb_bl61x_init_psram(dev);
	if (err < 0) {
		return err;
	}

	data->psram_size = PSRAM_SIZE;
	return 0;
}

static struct memc_bflb_bl61x_data data = {
};

static const struct memc_bflb_bl61x_config config = {
	.psram_clock_divider = DT_INST_PROP(0, clock_divider),
#ifdef CONFIG_DT_HAS_QCOM_QCR373_PSRAM_ENABLED
	.psram_clock_source = DT_INST_PROP(0, clock_source),
#endif
	.base = DT_INST_REG_ADDR(0),
};

#ifdef CONFIG_DT_HAS_QCOM_QCR373_PSRAM_ENABLED
DEVICE_DT_INST_DEFINE(0, memc_bflb_bl61x_init, NULL, &data,
		      &config, POST_KERNEL, CONFIG_MEMC_INIT_PRIORITY, &memc_qcr373_api);
#else
DEVICE_DT_INST_DEFINE(0, memc_bflb_bl61x_init, NULL, &data,
	      &config, POST_KERNEL, CONFIG_MEMC_INIT_PRIORITY, NULL);
#endif
