/*
 * SPDX-FileCopyrightText: Copyright 2022, 2025-2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nxp_imx_usdhc

#include <zephyr/kernel.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/logging/log.h>
#include <soc.h>
#include <zephyr/drivers/pinctrl.h>

#include "sdhc_standard_core.h"

#define PINCTRL_STATE_SLOW   PINCTRL_STATE_PRIV_START
#define PINCTRL_STATE_MED    (PINCTRL_STATE_PRIV_START + 1U)
#define PINCTRL_STATE_FAST   (PINCTRL_STATE_PRIV_START + 2U)
#define PINCTRL_STATE_NOPULL (PINCTRL_STATE_PRIV_START + 3U)

LOG_MODULE_REGISTER(usdhc, CONFIG_SDHC_LOG_LEVEL);

#include <fsl_usdhc.h>
#include <zephyr/irq.h>

enum transfer_callback_status {
	TRANSFER_CMD_COMPLETE = BIT(0),
	TRANSFER_CMD_FAILED = BIT(1),
	TRANSFER_DATA_COMPLETE = BIT(2),
	TRANSFER_DATA_FAILED = BIT(3),
};

#define TRANSFER_CMD_FLAGS  (TRANSFER_CMD_COMPLETE | TRANSFER_CMD_FAILED)
#define TRANSFER_DATA_FLAGS (TRANSFER_DATA_COMPLETE | TRANSFER_DATA_FAILED)

/* USDHC tuning constants */
#define IMX_USDHC_STANDARD_TUNING_START   (10U)
#define IMX_USDHC_TUNING_STEP             (2U)
#define IMX_USDHC_STANDARD_TUNING_COUNTER (60U)
/* Default transfer timeout in ms for tuning */
#define IMX_USDHC_DEFAULT_TIMEOUT         (5000U)
/* USDHC DAT3 detect delay */
#define IMX_USDHC_DAT3_DETECT_DELAY_US    (1000U)

/*
 * uSDHC host controller capabilities register
 *
 * Some platforms' header files may not have some bits definition
 * if they don't support. (Bits are reserved with 0.)
 * So, just defined them here.
 */
#define IMX_USDHC_HOST_CTRL_CAP_SDR50			BIT(0)
#define IMX_USDHC_HOST_CTRL_CAP_SDR104			BIT(1)
#define IMX_USDHC_HOST_CTRL_CAP_DDR50			BIT(2)
#define IMX_USDHC_HOST_CTRL_CAP_USE_TUNING_SDR50	BIT(13)
#define IMX_USDHC_HOST_CTRL_CAP_ADMA			BIT(20)

/*
 * uSDHC registers compared to the SD Host Controller Standard Specification, from the
 * device headers of the parts with this controller.
 *
 * At the standard offset with the standard layout:
 *   DS_ADDR (0x00), BLK_ATT (0x04, with a 13-bit block size instead of the SDMA buffer
 *   boundary), CMD_ARG (0x08), the Command register in the upper half of CMD_XFR_TYP
 *   (0x0e), CMD_RSP0-3 (0x10), DATA_BUFF_ACC_PORT (0x20), Block Gap Control and Wakeup
 *   Control in PROT_CTRL (0x2a, 0x2b), Software Reset in SYS_CTRL (0x2f), Auto CMD Error
 *   Status in the lower half of AUTOCMD12_ERR_STATUS (0x3c, the headers of older parts
 *   swap its CRC and end bit errors), ADMA_ERR_STATUS (0x54) and ADMA_SYS_ADDR (0x58).
 *
 * At the standard offset with fields that differ, translated by the accessors below:
 * - PRES_STATE (0x24): the DATA[3:0] and CMD line levels are bits 27-24 and 23 instead
 *   of 23-20 and 24, bit 3 is SD clock stable and there is no Card State Stable.
 * - PROT_CTRL (0x28): the data transfer width is a field in bits 2-1 instead of bits 1
 *   and 5 of Host Control 1. DMA Select is in bits 9-8, there is no High Speed Enable.
 * - INT_STATUS, INT_STATUS_EN, INT_SIGNAL_EN (0x30-0x38): the DMA error is bit 28
 *   instead of the ADMA Error bit 25.
 * - HOST_CTRL_CAP (0x40): one 32-bit register with its own layout.
 *
 * Without a standard equivalent, which leaves these sequences to the MCUX HAL:
 * - Transfer Mode: its bits are in MIX_CTRL (0x48), with DDR enable in the place of
 *   Auto CMD23 Enable and next to the tuning controls. Newer parts define them in the
 *   lower half of CMD_XFR_TYP as well, which the HAL preserves when it issues a command.
 * - Buffer Read Ready and Buffer Write Ready follow the watermarks of WTMK_LVL (0x44),
 *   not the block size.
 * - An ADMA2 descriptor line describes at most 65532 bytes: no 64 KiB zero length.
 * - Power Control: DMA Select is in its place and card power is a GPIO.
 * - Clock Control: SYS_CTRL (0x2c) has a prescaler and a divisor, no Internal Clock
 *   Enable (SD clock stable is in PRES_STATE) and no SD Clock Enable: the clock is
 *   gated automatically and forced on in VEND_SPEC.
 * - Timeout Control: DTOCV counts SD clock cycles, 2^14 of them at zero, and shares its
 *   byte with the hardware reset output of SYS_CTRL.
 * - Host Control 2: only Execute Tuning and Sampling Clock Select exist, at their
 *   standard position in the upper half of AUTOCMD12_ERR_STATUS and under control of
 *   TUNING_CTRL. The signal voltage is selected in VEND_SPEC, DDR and HS400 in MIX_CTRL.
 * - There is no Host Controller Version and no Maximum Current Capabilities register.
 */
BUILD_ASSERT(offsetof(USDHC_Type, PRES_STATE) == SDHC_REG_PRESENT_STATE);
BUILD_ASSERT(offsetof(USDHC_Type, PROT_CTRL) == SDHC_REG_HOST_CTRL1);
BUILD_ASSERT(offsetof(USDHC_Type, SYS_CTRL) + 3U == SDHC_REG_SW_RESET);
BUILD_ASSERT(offsetof(USDHC_Type, INT_STATUS) == SDHC_REG_NORMAL_INT_STAT);
BUILD_ASSERT(offsetof(USDHC_Type, INT_STATUS_EN) == SDHC_REG_NORMAL_INT_STAT_EN);
BUILD_ASSERT(offsetof(USDHC_Type, INT_SIGNAL_EN) == SDHC_REG_NORMAL_INT_SIG_EN);
BUILD_ASSERT(offsetof(USDHC_Type, HOST_CTRL_CAP) == SDHC_REG_CAPABILITIES);
BUILD_ASSERT(offsetof(USDHC_Type, ADMA_ERR_STATUS) == SDHC_REG_ADMA_ERR_STAT);
BUILD_ASSERT((USDHC_SYS_CTRL_RSTA_MASK >> 24) == SDHC_SW_RESET_ALL);
BUILD_ASSERT((USDHC_SYS_CTRL_RSTC_MASK >> 24) == SDHC_SW_RESET_CMD);
BUILD_ASSERT((USDHC_SYS_CTRL_RSTD_MASK >> 24) == SDHC_SW_RESET_DATA);
BUILD_ASSERT(USDHC_PRES_STATE_CIHB_MASK == SDHC_PRESENT_STATE_CMD_INHIBIT);
BUILD_ASSERT(USDHC_PRES_STATE_CDIHB_MASK == SDHC_PRESENT_STATE_DAT_INHIBIT);
BUILD_ASSERT(USDHC_PRES_STATE_CINST_MASK == SDHC_PRESENT_STATE_CARD_INSERTED);
BUILD_ASSERT(USDHC_INT_STATUS_CINS_MASK == SDHC_NORMAL_INT_STAT_CARD_INSERTION);
BUILD_ASSERT(USDHC_INT_STATUS_CRM_MASK == SDHC_NORMAL_INT_STAT_CARD_REMOVAL);
BUILD_ASSERT(USDHC_INT_STATUS_CINT_MASK == SDHC_NORMAL_INT_STAT_CARD);
BUILD_ASSERT((USDHC_AUTOCMD12_ERR_STATUS_EXECUTE_TUNING_MASK >> 16) == SDHC_HOST_CTRL2_EXEC_TUNING);
BUILD_ASSERT((USDHC_AUTOCMD12_ERR_STATUS_SMP_CLK_SEL_MASK >> 16) == SDHC_HOST_CTRL2_TUNED);

/* PRES_STATE bits at their standard position */
#define IMX_USDHC_PRES_STATE_STD_MASK                                                              \
	(GENMASK(2, 0) | GENMASK(11, 8) | SDHC_PRESENT_STATE_CARD_INSERTED | GENMASK(19, 18))
/* CMD Line Signal Level of the standard Present State register */
#define IMX_USDHC_PRESENT_STATE_CMD   BIT(24)

/* ADMA Error in the standard layout of the interrupt registers */
#define IMX_USDHC_INT_ADMA_ERROR SDHC_INT_STAT_ERROR(SDHC_ERROR_INT_STAT_ADMA)
/* Interrupts of a command and its data transfer, in the standard layout */
#define IMX_USDHC_INT_TRANSFER                                                                     \
	(SDHC_NORMAL_INT_STAT_CMD_COMPLETE | SDHC_NORMAL_INT_STAT_TRANSFER_COMPLETE |              \
	 SDHC_NORMAL_INT_STAT_BUF_WRITE_READY | SDHC_NORMAL_INT_STAT_BUF_READ_READY |              \
	 SDHC_INT_STAT_ERROR(SDHC_ERROR_INT_STAT_CMD_LINE_MASK |                                   \
			     SDHC_ERROR_INT_STAT_DAT_LINE_MASK | SDHC_ERROR_INT_STAT_AUTO_CMD) |   \
	 IMX_USDHC_INT_ADMA_ERROR)
BUILD_ASSERT(((IMX_USDHC_INT_TRANSFER & ~IMX_USDHC_INT_ADMA_ERROR) | USDHC_INT_STATUS_DMAE_MASK) ==
	     (kUSDHC_CommandFlag | kUSDHC_DataFlag | kUSDHC_DataDMAFlag));

struct usdhc_host_transfer {
#ifdef CONFIG_SDHC_SCATTER_GATHER_TRANSFER
	usdhc_scatter_gather_transfer_t *transfer;
#else
	usdhc_transfer_t *transfer;
#endif
	k_timeout_t command_timeout;
	k_timeout_t data_timeout;
};

struct usdhc_config {
	struct sdhc_standard_host_common_config standard;
	const struct device *clock_dev;
	clock_control_subsys_t clock_subsys;
	clock_control_subsys_t clock_cfg;
	uint8_t nusdhc;
	const struct gpio_dt_spec pwr_gpio;
	const struct gpio_dt_spec detect_gpio;
	bool non_removable;
	bool detect_dat3;
	bool detect_cd;
	bool no_180_vol;
	bool no_330_vol;
	bool no_300_vol;
	uint32_t data_timeout;
	uint32_t read_watermark;
	uint32_t write_watermark;
	const struct pinctrl_dev_config *pincfg;
	struct reset_dt_spec reset;
	void (*irq_config_func)(const struct device *dev);
};

struct usdhc_data {
	struct sdhc_standard_host_common_data standard;

	const struct device *dev;
	bool card_present;
	struct k_sem transfer_sem;
	volatile uint32_t transfer_status;
	usdhc_handle_t transfer_handle;
	struct sdhc_io host_io;
	struct k_mutex access_mutex;
	sdhc_interrupt_cb_t sdhc_cb;
	struct gpio_callback cd_callback;
	void *sdhc_cb_user_data;
	uint8_t usdhc_rx_dummy[128] __aligned(32);
#ifdef CONFIG_IMX_USDHC_DMA_SUPPORT
	uint32_t *usdhc_dma_descriptor; /* ADMA descriptor table (noncachable) */
	uint32_t dma_descriptor_len;    /* DMA descriptor table length in words */
#ifdef CONFIG_SDHC_SCATTER_GATHER_TRANSFER
	usdhc_scatter_gather_data_list_t sg_buf[CONFIG_IMX_USDHC_DMA_SCATTER_GATHER_BUF_COUNT];
#endif
#endif
};

static USDHC_Type *get_base(const struct device *dev)
{
	return (USDHC_Type *)SDHC_STANDARD_DEV_MMIO_GET(dev);
}

/* Enable interrupt statuses and their signals */
static void imx_usdhc_irq_enable(const struct device *dev, uint32_t mask)
{
	sdhc_standard_write32(dev, SDHC_REG_NORMAL_INT_STAT_EN,
			      sdhc_standard_read32(dev, SDHC_REG_NORMAL_INT_STAT_EN) | mask);
	sdhc_standard_write32(dev, SDHC_REG_NORMAL_INT_SIG_EN,
			      sdhc_standard_read32(dev, SDHC_REG_NORMAL_INT_SIG_EN) | mask);
}

/* Disable interrupt statuses and their signals */
static void imx_usdhc_irq_disable(const struct device *dev, uint32_t mask)
{
	sdhc_standard_write32(dev, SDHC_REG_NORMAL_INT_STAT_EN,
			      sdhc_standard_read32(dev, SDHC_REG_NORMAL_INT_STAT_EN) & ~mask);
	sdhc_standard_write32(dev, SDHC_REG_NORMAL_INT_SIG_EN,
			      sdhc_standard_read32(dev, SDHC_REG_NORMAL_INT_SIG_EN) & ~mask);
}

static void transfer_complete_cb(USDHC_Type *usdhc, usdhc_handle_t *handle, status_t status,
				 void *user_data)
{
	const struct device *dev = (const struct device *)user_data;
	struct usdhc_data *data = dev->data;

	if (status == kStatus_USDHC_TransferDataFailed) {
		data->transfer_status |= TRANSFER_DATA_FAILED;
	} else if (status == kStatus_USDHC_TransferDataComplete) {
		data->transfer_status |= TRANSFER_DATA_COMPLETE;
	} else if (status == kStatus_USDHC_SendCommandFailed) {
		data->transfer_status |= TRANSFER_CMD_FAILED;
	} else if (status == kStatus_USDHC_SendCommandSuccess) {
		data->transfer_status |= TRANSFER_CMD_COMPLETE;
	}
	k_sem_give(&data->transfer_sem);
}

static void sdio_interrupt_cb(USDHC_Type *usdhc, void *user_data)
{
	const struct device *dev = user_data;
	struct usdhc_data *data = dev->data;

	if (data->sdhc_cb) {
		data->sdhc_cb(dev, SDHC_INT_SDIO, data->sdhc_cb_user_data);
	}

	/*
	 * Match the behavior of other Zephyr sdhc drivers, which automatically
	 * mask the card interrupt when it arrives and expect an asynchronous
	 * handler to re-enable it once the card's interrupt condition has been
	 * cleared.
	 */
	imx_usdhc_irq_disable(dev, SDHC_NORMAL_INT_STAT_CARD);
}

static void card_inserted_cb(USDHC_Type *usdhc, void *user_data)
{
	const struct device *dev = user_data;
	struct usdhc_data *data = dev->data;

	if (data->sdhc_cb) {
		data->sdhc_cb(dev, SDHC_INT_INSERTED, data->sdhc_cb_user_data);
	}
}

static void card_removed_cb(USDHC_Type *usdhc, void *user_data)
{
	const struct device *dev = user_data;
	struct usdhc_data *data = dev->data;

	if (data->sdhc_cb) {
		data->sdhc_cb(dev, SDHC_INT_REMOVED, data->sdhc_cb_user_data);
	}
}

static void card_detect_gpio_cb(const struct device *port, struct gpio_callback *cb,
				gpio_port_pins_t pins)
{
	struct usdhc_data *data = CONTAINER_OF(cb, struct usdhc_data, cd_callback);
	const struct device *dev = data->dev;
	const struct usdhc_config *cfg = dev->config;

	if (data->sdhc_cb) {
		if (gpio_pin_get_dt(&cfg->detect_gpio)) {
			data->sdhc_cb(dev, SDHC_INT_INSERTED, data->sdhc_cb_user_data);
		} else {
			data->sdhc_cb(dev, SDHC_INT_REMOVED, data->sdhc_cb_user_data);
		}
	}
}

static void imx_usdhc_select_1_8v(USDHC_Type *base, bool enable_1_8v)
{
#if !(defined(FSL_FEATURE_USDHC_HAS_NO_VOLTAGE_SELECT) && (FSL_FEATURE_USDHC_HAS_NO_VOLTAGE_SELECT))
	UDSHC_SelectVoltage(base, enable_1_8v);
#endif
}

static int imx_usdhc_dat3_pull(const struct usdhc_config *cfg, bool pullup)
{
	int ret = 0U;

	ret = pinctrl_apply_state(cfg->pincfg, PINCTRL_STATE_NOPULL);
	if (ret) {
		LOG_ERR("No DAT3 floating state defined, but dat3 detect selected");
		return ret;
	}
#ifdef CONFIG_IMX_USDHC_DAT3_PWR_TOGGLE
	if (!pullup) {
		/* Power off the card to clear DAT3 legacy status */
		if (cfg->pwr_gpio.port) {
			ret = gpio_pin_set_dt(&cfg->pwr_gpio, 0);
			if (ret) {
				return ret;
			}
			/* Delay for card power off to complete */
			k_busy_wait(1000);
			ret = gpio_pin_set_dt(&cfg->pwr_gpio, 1);
			/* Delay for power on */
			k_busy_wait(1000);
			if (ret) {
				return ret;
			}
		}
	}
#endif
	return ret;
}

/*
 * Reset SDHC after command error
 */
static void imx_usdhc_error_recovery(const struct device *dev)
{
	uint32_t status = sdhc_standard_read32(dev, SDHC_REG_PRESENT_STATE);

	if ((status & SDHC_PRESENT_STATE_CMD_INHIBIT) != 0U) {
		/* Reset command line */
		(void)sdhc_standard_sw_reset(dev, SDHC_SW_RESET_CMD);
	}
	if (((status & SDHC_PRESENT_STATE_DAT_INHIBIT) != 0U) ||
	    (sdhc_standard_read8(dev, SDHC_REG_ADMA_ERR_STAT) != 0U)) {
		/* Reset data line */
		(void)sdhc_standard_sw_reset(dev, SDHC_SW_RESET_DATA);
	}
}

/*
 * Initialize SDHC host properties for use in get_host_props api call
 */
static void imx_usdhc_init_host_props(const struct device *dev)
{
	struct sdhc_standard_host_common_data *data = DEV_DATA(dev);
	struct sdhc_host_props *props = &data->props;
	const struct usdhc_config *cfg = dev->config;

	props->bus_4_bit_support = true;

	if (cfg->no_180_vol) {
		props->host_caps.vol_180_support = false;
	}
	if (cfg->no_300_vol) {
		props->host_caps.vol_300_support = false;
	}
	if (cfg->no_330_vol) {
		props->host_caps.vol_330_support = false;
	}
}

/*
 * Reset USDHC controller
 */
static int imx_usdhc_reset(const struct device *dev)
{
	const struct usdhc_config *cfg = dev->config;
	struct usdhc_data *data = dev->data;
	USDHC_Type *base = get_base(dev);

	/* Switch to default I/O voltage for this board */
	if (cfg->no_330_vol && cfg->no_300_vol) {
		imx_usdhc_select_1_8v(base, true);
		data->host_io.signal_voltage = SD_VOL_1_8_V;
	} else {
		imx_usdhc_select_1_8v(base, false);
		data->host_io.signal_voltage = SD_VOL_3_3_V;
	}
	USDHC_EnableDDRMode(base, false, 0U);
#if defined(FSL_FEATURE_USDHC_HAS_SDR50_MODE) && (FSL_FEATURE_USDHC_HAS_SDR50_MODE)
	USDHC_EnableStandardTuning(base, 0, 0, false);
	USDHC_EnableAutoTuning(base, false);
#endif

#if FSL_FEATURE_USDHC_HAS_HS400_MODE
	/* Disable HS400 mode */
	USDHC_EnableHS400Mode(base, false);
	/* Disable DLL */
	USDHC_EnableStrobeDLL(base, false);
#endif

	/* Software Reset For All */
	return sdhc_standard_sw_reset(dev, SDHC_SW_RESET_ALL);
}

/*
 * Set SDHC io properties
 */
static int imx_usdhc_set_io(const struct device *dev, struct sdhc_io *ios)
{
	const struct usdhc_config *cfg = dev->config;
	struct usdhc_data *data = dev->data;
	struct sdhc_standard_host_common_data *standard_data = DEV_DATA(dev);
	uint32_t src_clk_hz, bus_clk;
	struct sdhc_io *host_io = &data->host_io;
	USDHC_Type *base = get_base(dev);
	int ret;

	LOG_DBG("SDHC I/O: bus width %d, clock %dHz, card power %s, timing %s, voltage %s",
		ios->bus_width, ios->clock, ios->power_mode == SDHC_POWER_ON ? "ON" : "OFF",
		sdhc_timing_mode_str(ios->timing), sd_voltage_str(ios->signal_voltage));

	if (clock_control_get_rate(cfg->clock_dev, cfg->clock_subsys, &src_clk_hz)) {
		return -EINVAL;
	}

	if (ios->clock && (ios->clock > standard_data->props.f_max ||
			   ios->clock < standard_data->props.f_min)) {
		return -EINVAL;
	}

	/* Set host clock */
	if (host_io->clock != ios->clock) {
		if (ios->clock != 0) {
			/* Enable the clock output */
			bus_clk = USDHC_SetSdClock(base, src_clk_hz, ios->clock);
			LOG_DBG("BUS CLOCK: %d", bus_clk);
			if (bus_clk == 0) {
				return -ENOTSUP;
			}
		}
		host_io->clock = ios->clock;
	}

	/* Set bus width */
	if (host_io->bus_width != ios->bus_width) {
		ret = sdhc_standard_bus_width_set(dev, ios->bus_width);
		if (ret != 0) {
			return ret;
		}
		host_io->bus_width = ios->bus_width;
	}

	/* Set host signal voltage */
	if (ios->signal_voltage != host_io->signal_voltage) {
		switch (ios->signal_voltage) {
		case SD_VOL_3_3_V:
		case SD_VOL_3_0_V:
			imx_usdhc_select_1_8v(base, false);
			break;
		case SD_VOL_1_8_V:
			/**
			 * USDHC peripheral deviates from SD spec here.
			 * The host controller specification claims
			 * the "SD clock enable" bit can be used to gate the SD
			 * clock by clearing it. The USDHC controller does not
			 * provide this bit, only a way to force the SD clock
			 * on. We will instead delay 10 ms to allow the clock
			 * to be gated for enough time, then force it on for
			 * 10 ms, then allow it to be gated again.
			 */
			/* Switch to 1.8V */
			imx_usdhc_select_1_8v(base, true);
			/* Wait 10 ms- clock will be gated during this period */
			k_msleep(10);
			/* Force the clock on */
			USDHC_ForceClockOn(base, true);
			/* Keep the clock on for a moment, so SD will recognize it */
			k_msleep(10);
			/* Stop forcing clock on */
			USDHC_ForceClockOn(base, false);
			break;
		default:
			return -ENOTSUP;
		}
		/* Save new host voltage */
		host_io->signal_voltage = ios->signal_voltage;
	}

	/* Set card power */
	if ((host_io->power_mode != ios->power_mode) && (cfg->pwr_gpio.port)) {
		if (ios->power_mode == SDHC_POWER_OFF) {
			gpio_pin_set_dt(&cfg->pwr_gpio, 0);
		} else if (ios->power_mode == SDHC_POWER_ON) {
			gpio_pin_set_dt(&cfg->pwr_gpio, 1);
		}
		host_io->power_mode = ios->power_mode;
	}

	/* Set I/O timing */
	if (host_io->timing != ios->timing) {
		switch (ios->timing) {
		case SDHC_TIMING_LEGACY:
		case SDHC_TIMING_HS:
			break;
		case SDHC_TIMING_DDR50:
		case SDHC_TIMING_DDR52:
			/* Enable DDR mode */
			USDHC_EnableDDRMode(base, true, 0);
			__fallthrough;
		case SDHC_TIMING_SDR12:
		case SDHC_TIMING_SDR25:
			pinctrl_apply_state(cfg->pincfg, PINCTRL_STATE_SLOW);
			break;
		case SDHC_TIMING_SDR50:
			pinctrl_apply_state(cfg->pincfg, PINCTRL_STATE_MED);
			break;
		case SDHC_TIMING_HS400:
#if FSL_FEATURE_USDHC_HAS_HS400_MODE
			USDHC_EnableHS400Mode(base, true);
			USDHC_EnableDDRMode(base, true, 0U);
			USDHC_ConfigStrobeDLL(base, 7U, 4U);
			USDHC_EnableStrobeDLL(base, true);
#else
			LOG_ERR("HS400 not supported for this device");
			return -ENOTSUP;
#endif
		case SDHC_TIMING_SDR104:
		case SDHC_TIMING_HS200:
			pinctrl_apply_state(cfg->pincfg, PINCTRL_STATE_FAST);
			break;
		default:
			return -ENOTSUP;
		}
		host_io->timing = ios->timing;
	}

	return 0;
}

/*
 * Internal transfer function, used by tuning and request apis
 */
static int imx_usdhc_transfer(const struct device *dev, struct usdhc_host_transfer *request)
{
	struct usdhc_data *dev_data = dev->data;
	status_t error;
	USDHC_Type *base = get_base(dev);
#ifdef CONFIG_IMX_USDHC_DMA_SUPPORT
	usdhc_adma_config_t dma_config = {0};

	/* Configure DMA */
	dma_config.admaTable = dev_data->usdhc_dma_descriptor;
	dma_config.admaTableWords = dev_data->dma_descriptor_len;
#if !(defined(FSL_FEATURE_USDHC_HAS_NO_RW_BURST_LEN) && FSL_FEATURE_USDHC_HAS_NO_RW_BURST_LEN)
	dma_config.burstLen = kUSDHC_EnBurstLenForINCR;
#endif
	dma_config.dmaMode = kUSDHC_DmaModeAdma2;
#endif /* CONFIG_IMX_USDHC_DMA_SUPPORT */

	/* Reset transfer status */
	dev_data->transfer_status = 0U;
	/* Reset semaphore */
	k_sem_reset(&dev_data->transfer_sem);
#ifdef CONFIG_IMX_USDHC_DMA_SUPPORT
#ifdef CONFIG_SDHC_SCATTER_GATHER_TRANSFER
	error = USDHC_TransferScatterGatherADMANonBlocking(base, &dev_data->transfer_handle,
							   &dma_config, request->transfer);
#else
	error = USDHC_TransferNonBlocking(base, &dev_data->transfer_handle, &dma_config,
					  request->transfer);
#endif
#else
	error = USDHC_TransferNonBlocking(base, &dev_data->transfer_handle, NULL,
					  request->transfer);
#endif
	if (error == kStatus_USDHC_ReTuningRequest) {
		return -EAGAIN;
	} else if (error != kStatus_Success) {
		return -EIO;
	}
	/* Wait for event to occur */
	while ((dev_data->transfer_status & (TRANSFER_CMD_FLAGS | TRANSFER_DATA_FLAGS)) == 0) {
		if (k_sem_take(&dev_data->transfer_sem, request->command_timeout)) {
			return -ETIMEDOUT;
		}
	}
	if (dev_data->transfer_status & TRANSFER_CMD_FAILED) {
		return -EIO;
	}
	/* If data was sent, wait for that to complete */
	if (request->transfer->data) {
		while ((dev_data->transfer_status & TRANSFER_DATA_FLAGS) == 0) {
			if (k_sem_take(&dev_data->transfer_sem, request->data_timeout)) {
				return -ETIMEDOUT;
			}
		}
		if (dev_data->transfer_status & TRANSFER_DATA_FAILED) {
			return -EIO;
		}
	}
	return 0;
}

/* Stops transmission after failed command with CMD12 */
static void imx_usdhc_stop_transmission(const struct device *dev)
{
	usdhc_command_t stop_cmd = {0};
	struct usdhc_host_transfer request;
#ifdef CONFIG_SDHC_SCATTER_GATHER_TRANSFER
	usdhc_scatter_gather_transfer_t transfer;
#else
	usdhc_transfer_t transfer;
#endif

	/* Send CMD12 to stop transmission */
	stop_cmd.index = SD_STOP_TRANSMISSION;
	stop_cmd.argument = 0U;
	stop_cmd.type = kCARD_CommandTypeAbort;
	stop_cmd.responseType = SD_RSP_TYPE_R1b;
	transfer.command = &stop_cmd;
	transfer.data = NULL;

	request.transfer = &transfer;
	request.command_timeout = K_MSEC(IMX_USDHC_DEFAULT_TIMEOUT);
	request.data_timeout = K_MSEC(IMX_USDHC_DEFAULT_TIMEOUT);

	imx_usdhc_transfer(dev, &request);
}

#ifdef CONFIG_SDHC_SCATTER_GATHER_TRANSFER
/* Convert normal usdhc_data_t to usdhc_scatter_gather_data_t */
static void imx_usdhc_to_sg_data(usdhc_scatter_gather_data_t *sg_data, usdhc_data_t *data)
{
	sg_data->enableAutoCommand12 = data->enableAutoCommand12;
	sg_data->enableAutoCommand23 = data->enableAutoCommand23;
	sg_data->enableIgnoreError = data->enableIgnoreError;
	sg_data->dataType = data->dataType;
	sg_data->blockSize = data->blockSize;

	if (data->rxData != NULL) {
		sg_data->dataDirection = kUSDHC_TransferDirectionReceive;
		sg_data->sgData.dataAddr = data->rxData;
	} else {
		sg_data->dataDirection = kUSDHC_TransferDirectionSend;
		sg_data->sgData.dataAddr = (uint32_t *)data->txData;
	}

	sg_data->sgData.dataSize = data->blockSize * data->blockCount;
	sg_data->sgData.dataList = NULL;
}

static int imx_usdhc_fill_sg_list(struct usdhc_data *dev_data,
				  usdhc_scatter_gather_data_t *usdhc_sg_data,
				  struct net_buf *sg_data)
{
	usdhc_scatter_gather_data_list_t *usg = &(usdhc_sg_data->sgData);
	struct net_buf *sg = sg_data;
	int i = 0;

	memset(dev_data->sg_buf, 0, sizeof(dev_data->sg_buf));

	usg->dataAddr = (uint32_t *)sg->data;
	usg->dataSize = sg->len;

	for (i = 0; i < CONFIG_IMX_USDHC_DMA_SCATTER_GATHER_BUF_COUNT; i++) {
		if (sg->frags == NULL) {
			return 0;
		}

		/* Pick the usdhc sg buffer to set up */
		usg->dataList = &dev_data->sg_buf[i];

		/* Move to the fragment */
		sg = sg->frags;
		usg = usg->dataList;

		/* Set up data and length */
		usg->dataAddr = (uint32_t *)sg->data;
		usg->dataSize = sg->len;
	}

	LOG_ERR("scatter gather buffer count is not enough");
	return -ENOMEM;
}

#endif

/*
 * Execute card tuning
 */
static int imx_usdhc_execute_tuning(const struct device *dev)
{
	struct usdhc_data *dev_data = dev->data;
	usdhc_command_t cmd = {0};
	usdhc_data_t data = {0};
	struct usdhc_host_transfer request;
#ifdef CONFIG_SDHC_SCATTER_GATHER_TRANSFER
	usdhc_scatter_gather_data_t sg_data = {0};
	usdhc_scatter_gather_transfer_t transfer;
#else
	usdhc_transfer_t transfer;
#endif
	int ret;
	bool retry_tuning = true;
	USDHC_Type *base = get_base(dev);

	if ((dev_data->host_io.timing == SDHC_TIMING_HS200) ||
	    (dev_data->host_io.timing == SDHC_TIMING_HS400)) {
		/*Currently only reaches here when MMC */
		cmd.index = MMC_SEND_TUNING_BLOCK;
	} else {
		cmd.index = SD_SEND_TUNING_BLOCK;
	}
	cmd.argument = 0;
	cmd.responseType = SD_RSP_TYPE_R1;

	if (dev_data->host_io.bus_width == SDHC_BUS_WIDTH8BIT) {
		data.blockSize = sizeof(dev_data->usdhc_rx_dummy);
	} else {
		data.blockSize = sizeof(dev_data->usdhc_rx_dummy) / 2;
	}
	data.blockCount = 1;
	data.rxData = (uint32_t *)dev_data->usdhc_rx_dummy;
	data.dataType = kUSDHC_TransferDataTuning;

	transfer.command = &cmd;
#ifdef CONFIG_SDHC_SCATTER_GATHER_TRANSFER
	imx_usdhc_to_sg_data(&sg_data, &data);
	transfer.data = &sg_data;
#else
	transfer.data = &data;
#endif

	/* Reset tuning circuit */
	USDHC_Reset(base, kUSDHC_ResetTuning, 1000U);
	/* Disable standard tuning */
	USDHC_EnableStandardTuning(base, IMX_USDHC_STANDARD_TUNING_START, IMX_USDHC_TUNING_STEP,
				   false);
	USDHC_ForceClockOn(base, true);
	/*
	 * Tuning fail found on some SOCs is caused by the different of delay
	 * cell, so we need to increase the tuning counter to cover the
	 * adjustable tuning window
	 */
	USDHC_SetStandardTuningCounter(base, IMX_USDHC_STANDARD_TUNING_COUNTER);
	/* Reenable standard tuning */
	USDHC_EnableStandardTuning(base, IMX_USDHC_STANDARD_TUNING_START, IMX_USDHC_TUNING_STEP,
				   true);

	request.command_timeout = K_MSEC(IMX_USDHC_DEFAULT_TIMEOUT);
	request.data_timeout = K_MSEC(IMX_USDHC_DEFAULT_TIMEOUT);
	request.transfer = &transfer;

	while (true) {
		ret = imx_usdhc_transfer(dev, &request);
		if (ret) {
			return ret;
		}
		/* Delay 1ms */
		k_busy_wait(1000);

		/* Wait for execute tuning bit to clear */
		if ((sdhc_standard_read16(dev, SDHC_REG_HOST_CTRL2) &
		     SDHC_HOST_CTRL2_EXEC_TUNING) != 0U) {
			continue;
		}
		/* If tuning had error, retry tuning */
		if ((USDHC_CheckTuningError(base) != 0U) && retry_tuning) {
			retry_tuning = false;
			/* Enable standard tuning */
			USDHC_EnableStandardTuning(base, IMX_USDHC_STANDARD_TUNING_START,
						   IMX_USDHC_TUNING_STEP, true);
			USDHC_SetTuningDelay(base, IMX_USDHC_STANDARD_TUNING_START, 0U, 0U);
		} else {
			break;
		}
	}

	/* Check tuning result */
	if ((sdhc_standard_read16(dev, SDHC_REG_HOST_CTRL2) & SDHC_HOST_CTRL2_TUNED) == 0U) {
		return -EIO;
	}
	USDHC_ForceClockOn(base, false);

	/* Enable auto tuning */
	USDHC_EnableAutoTuning(base, true);
	return 0;
}

/*
 * Send CMD or CMD/DATA via SDHC
 */
static int imx_usdhc_request(const struct device *dev, struct sdhc_command *cmd,
			     struct sdhc_data *data)
{
	struct usdhc_data *dev_data = dev->data;
	usdhc_command_t host_cmd = {0};
	usdhc_data_t host_data = {0};
	struct usdhc_host_transfer request;
#ifdef CONFIG_SDHC_SCATTER_GATHER_TRANSFER
	usdhc_scatter_gather_data_t sg_data = {0};
	usdhc_scatter_gather_transfer_t transfer;
#else
	usdhc_transfer_t transfer;
#endif
	int busy_timeout = IMX_USDHC_DEFAULT_TIMEOUT;
	int ret = 0;
	int retries = (int)cmd->retries;
	USDHC_Type *base = get_base(dev);

	if (cmd->opcode == SD_GO_IDLE_STATE) {
		USDHC_SetCardActive(base, 0xFFFF);
	}

	host_cmd.index = cmd->opcode;
	host_cmd.argument = cmd->arg;
	/* Mask out part of response type field used for SPI commands */
	host_cmd.responseType = (cmd->response_type & SDHC_NATIVE_RESPONSE_MASK);
	transfer.command = &host_cmd;
	if (cmd->timeout_ms == SDHC_TIMEOUT_FOREVER) {
		request.command_timeout = K_FOREVER;
	} else {
		request.command_timeout = K_MSEC(cmd->timeout_ms);
	}

	if (data) {
		host_data.blockSize = data->block_size;
		host_data.blockCount = data->blocks;
		/*
		 * Determine type of command. Note that driver is expected to
		 * handle CMD12 and CMD23 for reading and writing blocks
		 */
		switch (cmd->opcode) {
		case SD_WRITE_SINGLE_BLOCK:
			host_data.enableAutoCommand12 = true;
			host_data.txData = data->data;
			break;
		case SD_WRITE_MULTIPLE_BLOCK:
			if (dev_data->host_io.timing == SDHC_TIMING_SDR104) {
				/* Card uses UHS104, so it must support CMD23 */
				host_data.enableAutoCommand23 = true;
			} else {
				/* No CMD23 support */
				host_data.enableAutoCommand12 = true;
			}
			host_data.txData = data->data;
			break;
		case SD_READ_SINGLE_BLOCK:
			host_data.enableAutoCommand12 = true;
			host_data.rxData = data->data;
			break;
		case SD_READ_MULTIPLE_BLOCK:
			if (dev_data->host_io.timing == SDHC_TIMING_SDR104) {
				/* Card uses UHS104, so it must support CMD23 */
				host_data.enableAutoCommand23 = true;
			} else {
				/* No CMD23 support */
				host_data.enableAutoCommand12 = true;
			}
			host_data.rxData = data->data;
			break;
		case MMC_CHECK_BUS_TEST:
		case MMC_SEND_EXT_CSD:
		case SD_APP_SEND_SCR:
		case SD_SWITCH:
		case SD_APP_SEND_NUM_WRITTEN_BLK:
			host_data.rxData = data->data;
			break;
		case SDIO_RW_EXTENDED:
			/* Use R/W bit to determine data direction */
			if (host_cmd.argument & BIT(SDIO_CMD_ARG_RW_SHIFT)) {
				host_data.txData = data->data;
			} else {
				host_data.rxData = data->data;
			}
			break;
		default:
			return -ENOTSUP;
		}
#ifdef CONFIG_SDHC_SCATTER_GATHER_TRANSFER
		imx_usdhc_to_sg_data(&sg_data, &host_data);
		/* sdhc is requesting scatter gather data transfer */
		if (data->is_sg_data) {
			ret = imx_usdhc_fill_sg_list(dev_data, &sg_data, data->data);
			if (ret != 0) {
				return ret;
			}
		}

		transfer.data = &sg_data;
#else
		transfer.data = &host_data;
#endif
		if (data->timeout_ms == SDHC_TIMEOUT_FOREVER) {
			request.data_timeout = K_FOREVER;
		} else {
			request.data_timeout = K_MSEC(data->timeout_ms);
		}
	} else {
		transfer.data = NULL;
		request.data_timeout = K_NO_WAIT;
	}
	request.transfer = &transfer;

	/* Ensure we have exclusive access to SD card before sending request */
	if (k_mutex_lock(&dev_data->access_mutex, request.command_timeout) != 0) {
		return -EBUSY;
	}
	while (retries >= 0) {
		ret = imx_usdhc_transfer(dev, &request);
		if (ret && data) {
			uint32_t signals;

			/*
			 * Disable and clear interrupts. If the data transmission
			 * completes later, we will encounter issues because
			 * the USDHC driver expects data to be present in the
			 * current transmission, but CMD12 does not contain data
			 */
			signals = sdhc_standard_read32(dev, SDHC_REG_NORMAL_INT_SIG_EN);
			sdhc_standard_write32(dev, SDHC_REG_NORMAL_INT_SIG_EN,
					      signals & ~IMX_USDHC_INT_TRANSFER);
			sdhc_standard_write32(dev, SDHC_REG_NORMAL_INT_STAT,
					      IMX_USDHC_INT_TRANSFER);
			/* Stop transmission with CMD12 in case of data error */
			imx_usdhc_stop_transmission(dev);
			/* Wait for card to go idle */
			while (busy_timeout > 0) {
				if (sdhc_standard_card_busy(dev) == 0) {
					break;
				}
				/* Wait 125us before polling again */
				k_busy_wait(125);
				busy_timeout -= 125;
			}
			if (busy_timeout <= 0) {
				LOG_DBG("Card did not idle after CMD12");
				k_mutex_unlock(&dev_data->access_mutex);
				return -ETIMEDOUT;
			}
		}
		if (ret == -EAGAIN) {
			/* Retry, card made a tuning request */
			if (dev_data->host_io.timing == SDHC_TIMING_SDR50 ||
			    dev_data->host_io.timing == SDHC_TIMING_SDR104 ||
			    dev_data->host_io.timing == SDHC_TIMING_HS200 ||
			    dev_data->host_io.timing == SDHC_TIMING_HS400) {
				/* Retune card */
				LOG_DBG("Card made tuning request, retune");
				ret = imx_usdhc_execute_tuning(dev);
				if (ret) {
					LOG_DBG("Card failed to tune");
					k_mutex_unlock(&dev_data->access_mutex);
					return ret;
				}
			}
		}
		if (ret) {
			imx_usdhc_error_recovery(dev);
			retries--;
		} else {
			break;
		}
	}

	/* Release access on card */
	k_mutex_unlock(&dev_data->access_mutex);
	/* Record command response */
	memcpy(cmd->response, host_cmd.response, sizeof(cmd->response));
	if (data) {
		/* Record number of bytes xfered */
		data->bytes_xfered = dev_data->transfer_handle.transferredWords;
	}
	return ret;
}

/*
 * Get card presence
 */
static int imx_usdhc_get_card_present(const struct device *dev)
{
	const struct usdhc_config *cfg = dev->config;
	struct usdhc_data *data = dev->data;
	USDHC_Type *base = get_base(dev);

	if (cfg->detect_dat3) {
		/*
		 * If card is already present, do not retry detection.
		 * Power line toggling would reset SD card
		 */
		if (!data->card_present) {
			int attempts;
			/* Detect card presence with DAT3 line pull */
			imx_usdhc_dat3_pull(cfg, false);
			USDHC_CardDetectByData3(base, true);
			/* Add retry loop for DAT3 card detection to avoid false negatives
			 * caused by transient states during initialization.
			 */
			for (attempts = 0; attempts < CONFIG_IMX_USDHC_DAT3_DETECT_RETRY;
			     attempts++) {
				/* Delay to ensure host has time to detect card */
				k_busy_wait(IMX_USDHC_DAT3_DETECT_DELAY_US);
				data->card_present = sdhc_standard_get_card_present(dev) != 0;
				if (data->card_present) {
					break;
				}
			}
			/* Clear card detection and pull */
			imx_usdhc_dat3_pull(cfg, true);
			USDHC_CardDetectByData3(base, false);
		}
	} else if (cfg->detect_cd) {
		/*
		 * Detect the card via the USDHC_CD signal internal to
		 * the peripheral
		 */
		data->card_present = sdhc_standard_get_card_present(dev) != 0;
	} else if (cfg->detect_gpio.port) {
		data->card_present = gpio_pin_get_dt(&cfg->detect_gpio) > 0;
	} else if (cfg->non_removable) {
		data->card_present = true;
	} else {
		LOG_WRN("No card detection method configured, assuming card "
			"is present");
		data->card_present = true;
	}
	return ((int)data->card_present);
}

/*
 * Enable SDHC card interrupt
 */
static int imx_usdhc_enable_interrupt(const struct device *dev, sdhc_interrupt_cb_t callback,
				      int sources, void *user_data)
{
	const struct usdhc_config *cfg = dev->config;
	struct usdhc_data *data = dev->data;
	int ret;

	/* Record SDIO callback parameters */
	data->sdhc_cb = callback;
	data->sdhc_cb_user_data = user_data;

	/* Disable interrupts, then enable what the user requested */
	imx_usdhc_irq_disable(dev, SDHC_NORMAL_INT_STAT_CARD);
	if (cfg->detect_gpio.port) {
		ret = gpio_pin_interrupt_configure_dt(&cfg->detect_gpio, GPIO_INT_DISABLE);
		if (ret) {
			return ret;
		}
	} else {
		imx_usdhc_irq_disable(dev, SDHC_NORMAL_INT_STAT_CARD_INSERTION |
						   SDHC_NORMAL_INT_STAT_CARD_REMOVAL);
	}

	if (sources & SDHC_INT_SDIO) {
		/* Enable SDIO card interrupt */
		imx_usdhc_irq_enable(dev, SDHC_NORMAL_INT_STAT_CARD);
	}
	if (sources & SDHC_INT_INSERTED) {
		if (cfg->detect_gpio.port) {
			/* Use GPIO interrupt */
			ret = gpio_pin_interrupt_configure_dt(&cfg->detect_gpio,
							      GPIO_INT_EDGE_TO_ACTIVE);
			if (ret) {
				return ret;
			}
		} else {
			/* Enable card insertion interrupt */
			imx_usdhc_irq_enable(dev, SDHC_NORMAL_INT_STAT_CARD_INSERTION);
		}
	}
	if (sources & SDHC_INT_REMOVED) {
		if (cfg->detect_gpio.port) {
			/* Use GPIO interrupt */
			ret = gpio_pin_interrupt_configure_dt(&cfg->detect_gpio,
							      GPIO_INT_EDGE_TO_INACTIVE);
			if (ret) {
				return ret;
			}
		} else {
			/* Enable card removal interrupt */
			imx_usdhc_irq_enable(dev, SDHC_NORMAL_INT_STAT_CARD_REMOVAL);
		}
	}

	return 0;
}

static int imx_usdhc_disable_interrupt(const struct device *dev, int sources)
{
	const struct usdhc_config *cfg = dev->config;
	struct usdhc_data *data = dev->data;
	int ret;

	if (sources & SDHC_INT_SDIO) {
		/* Disable SDIO card interrupt */
		imx_usdhc_irq_disable(dev, SDHC_NORMAL_INT_STAT_CARD);
	}
	if (sources & SDHC_INT_INSERTED) {
		if (cfg->detect_gpio.port) {
			ret = gpio_pin_interrupt_configure_dt(&cfg->detect_gpio, GPIO_INT_DISABLE);
			if (ret) {
				return ret;
			}
		} else {
			/* Disable card insertion interrupt */
			imx_usdhc_irq_disable(dev, SDHC_NORMAL_INT_STAT_CARD_INSERTION);
		}
	}
	if (sources & SDHC_INT_REMOVED) {
		if (cfg->detect_gpio.port) {
			ret = gpio_pin_interrupt_configure_dt(&cfg->detect_gpio, GPIO_INT_DISABLE);
			if (ret) {
				return ret;
			}
		} else {
			/* Disable card removal interrupt */
			imx_usdhc_irq_disable(dev, SDHC_NORMAL_INT_STAT_CARD_REMOVAL);
		}
	}

	/* If all interrupt flags are disabled, remove callback */
	if ((sdhc_standard_read32(dev, SDHC_REG_NORMAL_INT_STAT) &
	     sdhc_standard_read32(dev, SDHC_REG_NORMAL_INT_SIG_EN) &
	     (SDHC_NORMAL_INT_STAT_CARD | SDHC_NORMAL_INT_STAT_CARD_INSERTION |
	      SDHC_NORMAL_INT_STAT_CARD_REMOVAL)) == 0U) {
		data->sdhc_cb = NULL;
		data->sdhc_cb_user_data = NULL;
	}

	return 0;
}

static int imx_usdhc_isr(const struct device *dev)
{
	USDHC_Type *base = get_base(dev);
	struct usdhc_data *data = dev->data;

	USDHC_TransferHandleIRQ(base, &data->transfer_handle);
	return 0;
}

/*
 * Standard register access APIs
 *
 * Some fix-up is needed because the USDHC registers are
 * only partially compatible with the Specification.
 * Registers without a standard equivalent are not translated:
 * the standard core functions that program them cannot be used.
 */

static uint8_t imx_usdhc_read8(const struct device *dev, uint32_t reg)
{
	mem_addr_t base = SDHC_STANDARD_DEV_MMIO_GET(dev);
	uint32_t offset = reg % sizeof(uint32_t);

	if (reg == SDHC_REG_HOST_CTRL1) {
		/* Only the data transfer width, the HAL selects the DMA mode */
		switch (FIELD_GET(USDHC_PROT_CTRL_DTW_MASK, sys_read32(base + reg))) {
		case kUSDHC_DataBusWidth4Bit:
			return SDHC_HOST_CTRL1_WIDTH4;
		case kUSDHC_DataBusWidth8Bit:
			return SDHC_HOST_CTRL1_WIDTH8;
		default:
			return 0U;
		}
	}

	return (uint8_t)(sys_read32(base + reg - offset) >> (8U * offset));
}

static void imx_usdhc_write8(const struct device *dev, uint32_t reg, uint8_t value)
{
	mem_addr_t base = SDHC_STANDARD_DEV_MMIO_GET(dev);
	uint32_t offset = reg % sizeof(uint32_t);
	uint32_t val;

	if (reg == SDHC_REG_HOST_CTRL1) {
		/* Only the data transfer width, the HAL selects the DMA mode */
		val = sys_read32(base + reg) & ~USDHC_PROT_CTRL_DTW_MASK;
		if ((value & SDHC_HOST_CTRL1_WIDTH8) != 0U) {
			val |= USDHC_PROT_CTRL_DTW(kUSDHC_DataBusWidth8Bit);
		} else if ((value & SDHC_HOST_CTRL1_WIDTH4) != 0U) {
			val |= USDHC_PROT_CTRL_DTW(kUSDHC_DataBusWidth4Bit);
		} else {
			val |= USDHC_PROT_CTRL_DTW(kUSDHC_DataBusWidth1Bit);
		}
		sys_write32(val, base + reg);
		return;
	}

	val = sys_read32(base + reg - offset) & ~(0xffU << (8U * offset));
	val |= (uint32_t)value << (8U * offset);
	sys_write32(val, base + reg - offset);
}

static uint32_t imx_usdhc_read32(const struct device *dev, uint32_t reg)
{
	uint32_t val = sys_read32(SDHC_STANDARD_DEV_MMIO_GET(dev) + reg);
	uint32_t std;

	switch (reg) {
	case SDHC_REG_PRESENT_STATE:
		std = val & IMX_USDHC_PRES_STATE_STD_MASK;
		std |= FIELD_PREP(SDHC_PRESENT_STATE_DAT_MASK,
				  FIELD_GET(USDHC_PRES_STATE_DLSL_MASK, val));
		if ((val & USDHC_PRES_STATE_CLSL_MASK) != 0U) {
			std |= IMX_USDHC_PRESENT_STATE_CMD;
		}
		return std;
	case SDHC_REG_NORMAL_INT_STAT:
	case SDHC_REG_NORMAL_INT_STAT_EN:
	case SDHC_REG_NORMAL_INT_SIG_EN:
		std = val & ~(USDHC_INT_STATUS_DMAE_MASK | IMX_USDHC_INT_ADMA_ERROR);
		if ((val & USDHC_INT_STATUS_DMAE_MASK) != 0U) {
			std |= IMX_USDHC_INT_ADMA_ERROR;
		}
		return std;
	default:
		return val;
	}
}

static void imx_usdhc_write32(const struct device *dev, uint32_t reg, uint32_t value)
{
	uint32_t val = value;

	switch (reg) {
	case SDHC_REG_NORMAL_INT_STAT:
	case SDHC_REG_NORMAL_INT_STAT_EN:
	case SDHC_REG_NORMAL_INT_SIG_EN:
		val &= ~(USDHC_INT_STATUS_DMAE_MASK | IMX_USDHC_INT_ADMA_ERROR);
		if ((value & IMX_USDHC_INT_ADMA_ERROR) != 0U) {
			val |= USDHC_INT_STATUS_DMAE_MASK;
		}
		break;
	default:
		break;
	}

	sys_write32(val, SDHC_STANDARD_DEV_MMIO_GET(dev) + reg);
}

static uint64_t imx_usdhc_read64(const struct device *dev, uint32_t reg)
{
	mem_addr_t base = SDHC_STANDARD_DEV_MMIO_GET(dev);
	uint32_t lo;
	uint32_t hi;

	if (reg == SDHC_REG_CAPABILITIES) {
		uint64_t usdhc_caps;
		uint64_t std_caps;

		/* There is only lower 32-bit capabilities register on usdhc */
		usdhc_caps = sys_read32(base + reg);

		/* Keep compatible fields */
		std_caps = usdhc_caps &
			(SDHC_REG_CAPABILITIES_MBL_MASK | SDHC_REG_CAPABILITIES_HSS_MASK |
			 SDHC_REG_CAPABILITIES_SDMA_MASK | SDHC_REG_CAPABILITIES_SRS_MASK |
			 SDHC_REG_CAPABILITIES_VS33_MASK | SDHC_REG_CAPABILITIES_VS30_MASK |
			 SDHC_REG_CAPABILITIES_VS18_MASK);
		/*
		 * Fill other fields if knows
		 * - SDR50/SDR104/DDR50_SUPPORT/USE_TUNING_SDR50
		 *   - have 32 bit offset between uSDHC and standard host
		 * - ADMA2_SUPPORT
		 *   - have 1 bit offset between uSDHC and standard host
		 * - 8_BIT_SUPPORT
		 *   - always support. No bit defined on uSDHC.
		 */
		std_caps |= ((usdhc_caps & (IMX_USDHC_HOST_CTRL_CAP_SDR50 |
					    IMX_USDHC_HOST_CTRL_CAP_SDR104 |
					    IMX_USDHC_HOST_CTRL_CAP_DDR50 |
					    IMX_USDHC_HOST_CTRL_CAP_USE_TUNING_SDR50)) << 32);
		std_caps |= ((usdhc_caps & IMX_USDHC_HOST_CTRL_CAP_ADMA) >> 1);
		std_caps |= SDHC_REG_CAPABILITIES_8B_MASK;

		return std_caps;
	}

	lo = sys_read32(base + reg);
	hi = sys_read32(base + reg + 4);
	return (((uint64_t)hi << 32) | lo);
}

static struct sdhc_standard_host_ops imx_usdhc_standard_ops = {
	.read8   = imx_usdhc_read8,
	.write8  = imx_usdhc_write8,
	.read32  = imx_usdhc_read32,
	.write32 = imx_usdhc_write32,
	.read64  = imx_usdhc_read64,
};

/*
 * Perform early system init for SDHC
 */
static int imx_usdhc_init(const struct device *dev)
{
	const struct sdhc_standard_host_common_config *std_cfg = DEV_CFG(dev);
	struct sdhc_standard_host_common_data *std_data = DEV_DATA(dev);
	const struct usdhc_config *cfg = dev->config;
	struct usdhc_data *data = dev->data;
	usdhc_config_t host_config = {0};
	USDHC_Type *base;
	int ret;
	const usdhc_transfer_callback_t callbacks = {
		.TransferComplete = transfer_complete_cb,
		.SdioInterrupt = sdio_interrupt_cb,
		.CardInserted = card_inserted_cb,
		.CardRemoved = card_removed_cb,
	};

	DEVICE_MMIO_NAMED_MAP(dev, sdhc_base, K_MEM_CACHE_NONE | K_MEM_DIRECT_MAP);

	if (!device_is_ready(cfg->clock_dev)) {
		LOG_ERR("clock control device not ready");
		return -ENODEV;
	}

	if (cfg->clock_cfg != NULL) {
		ret = clock_control_configure(cfg->clock_dev, cfg->clock_cfg, NULL);
		if (ret != 0) {
			LOG_ERR("Failed to configure clock source: %d", ret);
			return ret;
		}
	}

	ret = clock_control_on(cfg->clock_dev, cfg->clock_subsys);
	if (ret != 0) {
		LOG_ERR("Failed to enable clock: %d", ret);
		return ret;
	}

	if (cfg->reset.dev != NULL) {
		if (!device_is_ready(cfg->reset.dev)) {
			LOG_ERR("reset controller not ready");
			return -ENODEV;
		}

		ret = reset_line_deassert_dt(&cfg->reset);
		if (ret != 0) {
			LOG_ERR("Failed to deassert reset line (%d)", ret);
			return ret;
		}
	}

	ret = pinctrl_apply_state(cfg->pincfg, PINCTRL_STATE_DEFAULT);
	if (ret) {
		return ret;
	}

	/* Device tree properties init */
	sdhc_common_dt_props_init(&std_data->props, &std_cfg->common);

	base = get_base(dev);
	USDHC_TransferCreateHandle(base, &data->transfer_handle, &callbacks, (void *)dev);
	cfg->irq_config_func(dev);

	host_config.dataTimeout = cfg->data_timeout;
	host_config.endianMode = kUSDHC_EndianModeLittle;
	host_config.readWatermarkLevel = cfg->read_watermark;
	host_config.writeWatermarkLevel = cfg->write_watermark;
	USDHC_Init(base, &host_config);

	/*
	 * Some platforms like MCXN947 haven't enabled USDHC clock in SoC driver.
	 * It's done in USDHC_Init.
	 * So, for now putting sdhc_standard_capabilities_init after USDHC_Init.
	 * When clock configuration/enabling per dts can be supported properly
	 * for USDHC platforms in native Zephyr, we can convert to sdhc_standard_host_init.
	 */
	sdhc_standard_capabilities_init(dev);

	/* Read host controller properties */
	imx_usdhc_init_host_props(dev);
	/* Set power GPIO low, so card starts powered off */
	if (cfg->pwr_gpio.port) {
		ret = gpio_pin_configure_dt(&cfg->pwr_gpio, GPIO_OUTPUT_INACTIVE);
		if (ret) {
			return ret;
		}
	} else if (cfg->non_removable) {
		LOG_INF("No power control GPIO defined for non-removable SDIO device");
	} else {
		LOG_WRN("No power control GPIO defined. Without power control,\n"
			"the SD card may fail to communicate with the host");
	}
	if (cfg->detect_gpio.port) {
		ret = gpio_pin_configure_dt(&cfg->detect_gpio, GPIO_INPUT);
		if (ret) {
			return ret;
		}
		gpio_init_callback(&data->cd_callback, card_detect_gpio_cb,
				   BIT(cfg->detect_gpio.pin));
		ret = gpio_add_callback_dt(&cfg->detect_gpio, &data->cd_callback);
		if (ret) {
			return ret;
		}
	}
	data->dev = dev;
	k_mutex_init(&data->access_mutex);
	/* Setup initial host IO values */
	data->host_io.clock = 0;
	data->host_io.bus_mode = SDHC_BUSMODE_PUSHPULL;
	data->host_io.power_mode = SDHC_POWER_OFF;
	data->host_io.bus_width = SDHC_BUS_WIDTH1BIT;
	data->host_io.timing = SDHC_TIMING_LEGACY;
	data->host_io.driver_type = SD_DRIVER_TYPE_B;
	data->host_io.signal_voltage = SD_VOL_3_3_V;

	/*
	 * If the board only supports 1.8V I/O (no 3.3V and no 3.0V), set
	 * USDHC VSELECT bit immediately so that the data line sampling
	 * threshold matches the actual I/O voltage. Without this, the USDHC
	 * in 3.3V mode cannot sample 1.8V signals on the DAT lines.
	 * This is done here (not via set_io) to avoid the clock gating
	 * sequence that the voltage switch procedure would trigger.
	 */
	if (cfg->no_330_vol && cfg->no_300_vol) {
		imx_usdhc_select_1_8v(base, true);
		data->host_io.signal_voltage = SD_VOL_1_8_V;
	}

	return k_sem_init(&data->transfer_sem, 0, 1);
}

static DEVICE_API(sdhc, usdhc_api) = {
	.reset = imx_usdhc_reset,
	.request = imx_usdhc_request,
	.set_io = imx_usdhc_set_io,
	.get_card_present = imx_usdhc_get_card_present,
	.execute_tuning = imx_usdhc_execute_tuning,
	.card_busy = sdhc_standard_card_busy,
	.get_host_props = sdhc_standard_get_host_props,
	.enable_interrupt = imx_usdhc_enable_interrupt,
	.disable_interrupt = imx_usdhc_disable_interrupt,
};

#ifdef CONFIG_IMX_USDHC_DMA_SUPPORT
#define IMX_USDHC_DMA_BUFFER_DEFINE(n)                                                             \
	static uint32_t __aligned(32)                                                              \
	usdhc_##n##_dma_descriptor[CONFIG_IMX_USDHC_DMA_BUFFER_SIZE / 4] __nocache;
#define IMX_USDHC_DMA_BUFFER_INIT(n)                                                               \
	.usdhc_dma_descriptor = usdhc_##n##_dma_descriptor,                                        \
	.dma_descriptor_len = CONFIG_IMX_USDHC_DMA_BUFFER_SIZE / 4,
#else
#define IMX_USDHC_DMA_BUFFER_DEFINE(n)
#define IMX_USDHC_DMA_BUFFER_INIT(n)
#endif /* CONFIG_IMX_USDHC_DMA_SUPPORT */

#define IMX_USDHC_INIT(n)                                                                          \
	static void usdhc_##n##_irq_config_func(const struct device *dev)                          \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), imx_usdhc_isr,              \
			    DEVICE_DT_INST_GET(n), 0);                                             \
		irq_enable(DT_INST_IRQN(n));                                                       \
	}                                                                                          \
                                                                                                   \
	PINCTRL_DT_INST_DEFINE(n);                                                                 \
                                                                                                   \
	static const struct usdhc_config usdhc_##n##_config = {                                    \
		.standard = SDHC_STANDARD_COMMON_CONFIG_DT_INST_INIT(n, &imx_usdhc_standard_ops),  \
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),                                \
		.clock_subsys = (clock_control_subsys_t)COND_CODE_1(               \
			DT_PHA_HAS_CELL(DT_DRV_INST(n), clocks, name),             \
			(DT_INST_CLOCKS_CELL(n, name)), (0U)),                      \
		.clock_cfg = (clock_control_subsys_t)COND_CODE_1(                  \
			DT_INST_CLOCKS_HAS_NAME(n, source),                         \
			(DT_INST_CLOCKS_CELL_BY_NAME(n, source, name)), (0U)),      \
		.nusdhc = n,                                                                       \
		.pwr_gpio = GPIO_DT_SPEC_INST_GET_OR(n, pwr_gpios, {0}),                           \
		.detect_gpio = GPIO_DT_SPEC_INST_GET_OR(n, cd_gpios, {0}),                         \
		.non_removable = DT_INST_PROP_OR(n, non_removable, false),                         \
		.data_timeout = DT_INST_PROP(n, data_timeout),                                     \
		.detect_dat3 = DT_INST_PROP(n, detect_dat3),                                       \
		.detect_cd = DT_INST_PROP(n, detect_cd),                                           \
		.no_180_vol = DT_INST_PROP(n, no_1_8_v),                                           \
		.no_330_vol = DT_INST_PROP(n, no_3_3_v),                                           \
		.no_300_vol = DT_INST_PROP(n, no_3_0_v),                                           \
		.read_watermark = DT_INST_PROP(n, read_watermark),                                 \
		.write_watermark = DT_INST_PROP(n, write_watermark),                               \
		.reset = RESET_DT_SPEC_INST_GET_OR(n, {0}),                                        \
		.irq_config_func = usdhc_##n##_irq_config_func,                                    \
		.pincfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),                                       \
	};                                                                                         \
                                                                                                   \
	IMX_USDHC_DMA_BUFFER_DEFINE(n)                                                             \
                                                                                                   \
	static struct usdhc_data usdhc_##n##_data = {.card_present = false,                        \
						     IMX_USDHC_DMA_BUFFER_INIT(n)};                \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, &imx_usdhc_init, NULL, &usdhc_##n##_data, &usdhc_##n##_config,    \
			      POST_KERNEL, CONFIG_SDHC_INIT_PRIORITY, &usdhc_api);

DT_INST_FOREACH_STATUS_OKAY(IMX_USDHC_INIT)
