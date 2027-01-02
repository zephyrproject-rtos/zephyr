/*
 * Copyright (c) 2026 Texas Instruments Incorporated
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ti_mspm0_i2c

/* Zephyr includes */
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/mspm0_clock_control.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/dt-bindings/i2c/i2c.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/sys_io.h>
#include <soc.h>

#ifdef CONFIG_I2C_MSPM0_DMA
#include <zephyr/drivers/dma.h>
#endif

#include "i2c-priv.h"

/*
 * MSPM0 I2C hardware register offsets
 */

/* GPRCM (Power/Reset/Clock management) */
#define I2C_REG_PWREN  0x0800
#define I2C_REG_RSTCTL 0x0804
#define I2C_REG_CLKCFG 0x0808

/* Top-level clock and debug */
#define I2C_REG_CLKDIV  0x1000
#define I2C_REG_CLKSEL  0x1004
#define I2C_REG_PDBGCTL 0x1018

/* CPU interrupt registers */
#define I2C_REG_CPU_INT_IIDX  0x1020
#define I2C_REG_CPU_INT_IMASK 0x1028
#define I2C_REG_CPU_INT_RIS   0x1030
#define I2C_REG_CPU_INT_MIS   0x1038
#define I2C_REG_CPU_INT_ISET  0x1040
#define I2C_REG_CPU_INT_ICLR  0x1048

/* DMA interrupt registers */
#define I2C_REG_DMA_TRIG1_IMASK 0x1058
#define I2C_REG_DMA_TRIG0_IMASK 0x1088

/* Glitch filter and timeout */
#define I2C_REG_GFCTL       0x1200
#define I2C_REG_TIMEOUT_CTL 0x1204
#define I2C_REG_TIMEOUT_CNT 0x1208

/* Controller registers */
#define I2C_REG_CSA      0x1210
#define I2C_REG_CCTR     0x1214
#define I2C_REG_CSR      0x1218
#define I2C_REG_CRXDATA  0x121C
#define I2C_REG_CTXDATA  0x1220
#define I2C_REG_CTPR     0x1224
#define I2C_REG_CCR      0x1228
#define I2C_REG_CFIFOCTL 0x1238
#define I2C_REG_CFIFOSR  0x123C

/* Target registers */
#define I2C_REG_TOAR     0x1250
#define I2C_REG_TCTR     0x1258
#define I2C_REG_TRXDATA  0x1260
#define I2C_REG_TTXDATA  0x1264
#define I2C_REG_TACKCTL  0x1268
#define I2C_REG_TFIFOCTL 0x126C
#define I2C_REG_TFIFOSR  0x1270

/* GPRCM: Power / Reset */
#define I2C_PWREN_UNLOCK_KEY       ((uint32_t)0x26000000U)
#define I2C_PWREN_ENABLE           BIT(0)
#define I2C_RSTCTL_UNLOCK_KEY      ((uint32_t)0xB1000000U)
#define I2C_RSTCTL_CLEAR_RESETSTKY BIT(1)
#define I2C_RSTCTL_ASSERT_RESET    BIT(0)

/* Clock */
#define I2C_CLKSEL_MFCLK_SELECT_MASK  BIT(2)
#define I2C_CLKSEL_MFCLK_SELECT       BIT(2)
#define I2C_CLKSEL_BUSCLK_SELECT_MASK BIT(3)
#define I2C_CLKSEL_BUSCLK_SELECT      BIT(3)
#define I2C_CLKDIV_DIVIDE_RATIO_MASK  GENMASK(2, 0)
#define I2C_CLKDIV_RATIO_DIVIDE_BY_1  0

#define I2C_CLKCFG_BLOCK_ASYNC_MASK BIT(8)

/* Glitch filter */
#define I2C_GFCTL_ANALOG_GLITCH_FILTER_MASK BIT(8)

/* Timeout */
#define I2C_TIMEOUT_CTL_LOAD_VALUE_MASK     GENMASK(7, 0)
#define I2C_TIMEOUT_CTL_COUNTER_ENABLE_MASK BIT(15)

/* Controller: CSA (Target Address) - aliases for macro construction */
#define I2C_CSA_SADDR_MASK I2C_TSA_SADDR_MASK
#define I2C_CSA_DIR_MASK   I2C_TSA_DIR_MASK
#define I2C_CSA_MMODE_MASK I2C_TSA_MMODE_MASK

/* Controller: CSA (Target Address) */
#define I2C_TSA_SADDR_MASK   GENMASK(10, 1)
#define I2C_TSA_DIR_MASK     BIT(0)
#define I2C_TSA_DIR_TRANSMIT 0
#define I2C_TSA_DIR_RECEIVE  BIT(0)
#define I2C_TSA_MMODE_MASK   BIT(15)
#define I2C_TSA_MMODE_MODE7  0
#define I2C_TSA_MMODE_MODE10 1

/* Controller: CCTR (Control) */
#define I2C_CCTR_BURSTRUN_MASK   BIT(0)
#define I2C_CCTR_BURSTRUN_ENABLE BIT(0)
#define I2C_CCTR_START_MASK      BIT(1)
#define I2C_CCTR_START_DISABLE   0
#define I2C_CCTR_START_ENABLE    BIT(1)
#define I2C_CCTR_STOP_MASK       BIT(2)
#define I2C_CCTR_STOP_DISABLE    0
#define I2C_CCTR_STOP_ENABLE     BIT(2)
#define I2C_CCTR_ACK_MASK        BIT(3)
#define I2C_CCTR_ACK_DISABLE     0
#define I2C_CCTR_ACK_ENABLE      BIT(3)
#define I2C_CCTR_MBLEN_MASK      GENMASK(27, 16)

/* Controller: CSR (Status) */
#define I2C_CSRERR_MASK BIT(1)

/* Controller: RX/TX data */
#define I2C_CRXDATA_VALUE_MASK GENMASK(7, 0)

/* Controller: CCR (Configuration) */
#define I2C_CCR_ACTIVE_MASK            BIT(0)
#define I2C_CCR_CLKSTRETCH_ENABLE_MASK BIT(2)

/* Controller: CFIFOCTL / CFIFOSR */
#define I2C_CFIFOCTL_TXTRIG_MASK      GENMASK(2, 0)
#define I2C_CFIFOCTL_TXTRIG_LEVEL_1   FIELD_PREP(GENMASK(2, 0), 1)
#define I2C_CFIFOCTL_TXFLUSH_MASK     BIT(7)
#define I2C_CFIFOCTL_RXTRIG_MASK      GENMASK(10, 8)
#define I2C_CFIFOCTL_RXTRIG_LEVEL_1   FIELD_PREP(GENMASK(10, 8), 0)
#define I2C_CFIFOSR_TXFIFOCNT_MASK    GENMASK(11, 8)
#define I2C_CFIFOSR_TXFIFOCNT_MINIMUM 0
#define I2C_CFIFOSR_RXFIFOCNT_MASK    GENMASK(3, 0)
#define I2C_CFIFOSR_RXFIFOCNT_MINIMUM 0

/* Target: TOAR (Own Address) */
#define I2C_TOAR_OAR_MASK     GENMASK(9, 0)
#define I2C_TOAR_SMODE_MASK   BIT(15)
#define I2C_TOAR_SMODE_MODE7  0
#define I2C_TOAR_SMODE_MODE10 1

/* Target: TCTR (Control) */
#define I2C_TCTR_ACTIVE_MASK                 BIT(0)
#define I2C_TCTR_SCLKSTRETCH_ENABLE_MASK     BIT(2)
#define I2C_TCTR_TXEMPTY_ON_TREQ_ENABLE_MASK BIT(3)
#define I2C_TCTR_TXTRIG_TXMODE_ENABLE_MASK   BIT(4)
#define I2C_TCTR_SWUEN_MASK                  BIT(10)

/* Target: TACKCTL */
#define I2C_TACKCTL_ACKOVAL_MASK    BIT(1)

/* Target: TFIFOCTL / TFIFOSR */
#define I2C_TFIFOCTL_TXTRIG_MASK      GENMASK(2, 0)
#define I2C_TFIFOCTL_TXFLUSH_MASK     BIT(7)
#define I2C_TFIFOCTL_RXTRIG_MASK      GENMASK(10, 8)
#define I2C_TFIFOSR_TXFIFOCNT_MASK    GENMASK(11, 8)
#define I2C_TFIFOSR_TXFIFOCNT_MINIMUM 0
#define I2C_TFIFOSR_RXFIFOCNT_MASK    GENMASK(3, 0)
#define I2C_TFIFOSR_RXFIFOCNT_MINIMUM 0

/* Target: RX/TX data */
#define I2C_TRXDATA_VALUE_MASK GENMASK(7, 0)

/* CPU_INT: IIDX values (pending interrupt index) */
#define I2C_CPU_INT_IIDX_STAT_CRXDONEFG    0x00000001U
#define I2C_CPU_INT_IIDX_STAT_CTXDONEFG    0x00000002U
#define I2C_CPU_INT_IIDX_STAT_CRXFIFOTRG   0x00000003U
#define I2C_CPU_INT_IIDX_STAT_CTXFIFOTRG   0x00000004U
#define I2C_CPU_INT_IIDX_STAT_CNACKFG      0x00000008U
#define I2C_CPU_INT_IIDX_STAT_CSTOPFG      0x0000000AU
#define I2C_CPU_INT_IIDX_STAT_CARBLOSTFG   0x0000000BU
#define I2C_CPU_INT_IIDX_STAT_TIMEOUTA_EVT 0x0000000FU
#define I2C_CPU_INT_IIDX_STAT_TRXDONEFG    0x00000011U
#define I2C_CPU_INT_IIDX_STAT_TTXEMPTY     0x00000016U
#define I2C_CPU_INT_IIDX_STAT_TSTARTFG     0x00000017U
#define I2C_CPU_INT_IIDX_STAT_TSTOPFG      0x00000018U

/* CPU_INT: IMASK bit positions (interrupt enable/mask) */
#define I2C_CPU_INT_IMASK_CRXDONE_SET    BIT(0)
#define I2C_CPU_INT_IMASK_CTXDONE_SET    BIT(1)
#define I2C_CPU_INT_IMASK_CRXFIFOTRG_SET BIT(2)
#define I2C_CPU_INT_IMASK_CTXFIFOTRG_SET BIT(3)
#define I2C_CPU_INT_IMASK_CNACK_SET      BIT(7)
#define I2C_CPU_INT_IMASK_CSTOP_SET      BIT(9)
#define I2C_CPU_INT_IMASK_CARBLOST_SET   BIT(10)
#define I2C_CPU_INT_IMASK_TIMEOUT_A_SET  BIT(14)
#define I2C_CPU_INT_IMASK_TRXDONE_SET    BIT(16)
#define I2C_CPU_INT_IMASK_TTXEMPTY_SET   BIT(21)
#define I2C_CPU_INT_IMASK_TSTART_SET     BIT(22)
#define I2C_CPU_INT_IMASK_TSTOP_SET      BIT(23)

/* DMA_TRIG0 / DMA_TRIG1 fields */
#define I2C_DMA_TRIG_IMASK_CRXFIFOTRG_SET BIT(0)
#define I2C_DMA_TRIG_IMASK_CTXFIFOTRG_SET BIT(1)

LOG_MODULE_REGISTER(i2c_mspm0, CONFIG_I2C_LOG_LEVEL);

/* FIFO depth (device-specific via Kconfig) */
#define I2C_FIFO_DEPTH CONFIG_MSPM0_I2C_FIFO_DEPTH

/* CLKCFG config values */
#define I2C_CLKCFG_BLOCK_ASYNC BIT(8)

/* Startup delay in cycles */
#define POWER_STARTUP_DELAY 16

/* Helper macro for register field update */
#define I2C_UPDATE_REG(base, reg, bit, value)                                                      \
	sys_write32((sys_read32((base) + I2C_REG_##reg) & ~(I2C_##reg##_##bit##_MASK)) |           \
			    FIELD_PREP(I2C_##reg##_##bit##_MASK, (value)),                         \
		    (base) + I2C_REG_##reg)

/* Local clock configuration struct to replace DL_I2C_ClockConfig */
typedef struct {
	uint32_t clock_sel;
	uint32_t divide_ratio;
} i2c_clock_config_t;

#define TI_MSPM0_CONTROLLER_INTERRUPTS_BASE                                                        \
	(I2C_CPU_INT_IMASK_CARBLOST_SET | I2C_CPU_INT_IMASK_CNACK_SET |                            \
	 I2C_CPU_INT_IMASK_CRXDONE_SET | I2C_CPU_INT_IMASK_CTXDONE_SET |                           \
	 I2C_CPU_INT_IMASK_TIMEOUT_A_SET | I2C_CPU_INT_IMASK_CSTOP_SET)

/*
 * Mask covering all possible controller interrupt sources, including
 * I2C_CPU_INT_IMASK_CRXFIFOTRG_SET (not enabled when RX is DMA-driven) and
 * I2C_CPU_INT_IMASK_CTXFIFOTRG_SET which is dynamically enabled/disabled
 * during multi-byte transmits. Used in the dual-role ISR dispatcher to
 * distinguish controller from target interrupts via MIS.
 */
#define TI_MSPM0_CONTROLLER_INTERRUPTS_ALL                                                         \
	(TI_MSPM0_CONTROLLER_INTERRUPTS_BASE | I2C_CPU_INT_IMASK_CRXFIFOTRG_SET |                  \
	 I2C_CPU_INT_IMASK_CTXFIFOTRG_SET)

#define TI_MSPM0_TARGET_INTERRUPTS                                                                 \
	(I2C_CPU_INT_IMASK_TRXDONE_SET | I2C_CPU_INT_IMASK_TTXEMPTY_SET |                          \
	 I2C_CPU_INT_IMASK_TSTART_SET | I2C_CPU_INT_IMASK_TSTOP_SET |                              \
	 I2C_CPU_INT_IMASK_TIMEOUT_A_SET)

enum i2c_mspm0_state {
	I2C_MSPM0_IDLE,
	I2C_MSPM0_CONTROLLER_ACTIVE,
	I2C_MSPM0_TARGET_STARTED,
	I2C_MSPM0_TARGET_ACTIVE,
	I2C_MSPM0_TIMEOUT,
	I2C_MSPM0_ERROR,
};

#ifdef CONFIG_I2C_MSPM0_DMA
struct i2c_mspm0_dma {
	const struct device *dev;
	uint32_t channel;
	uint32_t slot;
};
#endif /* CONFIG_I2C_MSPM0_DMA */

struct i2c_mspm0_config {
	mm_reg_t base;
	uint32_t bitrate;
	i2c_clock_config_t clock_config;
	struct mspm0_sys_clock *clock_subsys;
	const struct pinctrl_dev_config *pinctrl;
	void (*irq_config_func)(const struct device *dev);
	uint32_t controller_tx_fifo_threshold; /* pre-encoded TXTRIG field value */
	uint32_t controller_rx_fifo_threshold; /* pre-encoded RXTRIG field value */
#ifdef CONFIG_I2C_MSPM0_DMA
	struct i2c_mspm0_dma dma_tx;
	struct i2c_mspm0_dma dma_rx;
#endif
};

struct i2c_mspm0_data {
	uint32_t dev_config;
	volatile enum i2c_mspm0_state state;
	struct k_sem i2c_lock;
	struct k_sem device_sync_sem;
	uint32_t transfer_count;
	uint32_t transfer_len;
	uint8_t *msg_buf;

	/* Direct user messages, consumed by ISR */
	struct i2c_msg *msgs;
	uint8_t num_msgs;
	uint8_t msg_idx;

	uint16_t addr;
	int transfer_ret;

#ifdef CONFIG_I2C_TARGET
	struct i2c_target_config *target_config;
	const struct i2c_target_callbacks *target_callbacks;
#endif /* CONFIG_I2C_TARGET */
	bool is_target;
};

/* Power management helpers */
static inline void i2c_enable_power(mm_reg_t base)
{
	sys_write32(I2C_PWREN_UNLOCK_KEY | I2C_PWREN_ENABLE, base + I2C_REG_PWREN);

	/* Wait for peripheral power to stabilize (POST_KERNEL, so k_busy_wait is available) */
	k_busy_wait(k_cyc_to_us_ceil32(POWER_STARTUP_DELAY));
}

static inline void i2c_reset(mm_reg_t base)
{
	sys_write32(I2C_RSTCTL_UNLOCK_KEY | I2C_RSTCTL_CLEAR_RESETSTKY | I2C_RSTCTL_ASSERT_RESET,
		    base + I2C_REG_RSTCTL);
}

static inline void i2c_disable_async_clk_req(mm_reg_t base)
{
	I2C_UPDATE_REG(base, CLKCFG, BLOCK_ASYNC, 1);
}

/* Clock configuration helper */
static inline void i2c_set_clock_config(mm_reg_t base, const i2c_clock_config_t *config)
{
	I2C_UPDATE_REG(base, CLKSEL, BUSCLK_SELECT,
		       !!(config->clock_sel & I2C_CLKSEL_BUSCLK_SELECT_MASK));
	I2C_UPDATE_REG(base, CLKSEL, MFCLK_SELECT,
		       !!(config->clock_sel & I2C_CLKSEL_MFCLK_SELECT_MASK));

	I2C_UPDATE_REG(base, CLKDIV, DIVIDE_RATIO, config->divide_ratio);
}

/* Glitch filter helpers */
static inline void i2c_disable_analog_glitch_filter(mm_reg_t base)
{
	I2C_UPDATE_REG(base, GFCTL, ANALOG_GLITCH_FILTER, 0);
}

/* Controller control helpers */
static inline void i2c_reset_controller_transfer(mm_reg_t base)
{
	sys_write32(0x00, base + I2C_REG_CCTR);
}

static inline void i2c_enable_controller(mm_reg_t base)
{
	I2C_UPDATE_REG(base, CCR, ACTIVE, 1);
}

static inline void i2c_disable_controller(mm_reg_t base)
{
	I2C_UPDATE_REG(base, CCR, ACTIVE, 0);
}

static inline void i2c_enable_controller_clock_stretching(mm_reg_t base)
{
	I2C_UPDATE_REG(base, CCR, CLKSTRETCH_ENABLE, 1);
}

static inline void i2c_set_timer_period(mm_reg_t base, uint8_t period)
{
	sys_write32(period, base + I2C_REG_CTPR);
}

static inline uint32_t i2c_get_controller_status(mm_reg_t base)
{
	return sys_read32(base + I2C_REG_CSR);
}

/* FIFO control helpers */
static inline void i2c_set_controller_tx_fifo_threshold(mm_reg_t base, uint32_t level)
{
	I2C_UPDATE_REG(base, CFIFOCTL, TXTRIG, level);
}

static inline void i2c_set_controller_rx_fifo_threshold(mm_reg_t base, uint32_t level)
{
	I2C_UPDATE_REG(base, CFIFOCTL, RXTRIG, level);
}

static inline bool i2c_is_controller_tx_fifo_full(mm_reg_t base)
{
	return ((sys_read32(base + I2C_REG_CFIFOSR) & I2C_CFIFOSR_TXFIFOCNT_MASK) ==
		I2C_CFIFOSR_TXFIFOCNT_MINIMUM);
}

static inline bool i2c_is_controller_rx_fifo_empty(mm_reg_t base)
{
	return ((sys_read32(base + I2C_REG_CFIFOSR) & I2C_CFIFOSR_RXFIFOCNT_MASK) ==
		I2C_CFIFOSR_RXFIFOCNT_MINIMUM);
}

static inline void i2c_transmit_controller_data(mm_reg_t base, uint8_t data)
{
	sys_write32(data, base + I2C_REG_CTXDATA);
}

static inline uint8_t i2c_receive_controller_data(mm_reg_t base)
{
	return (uint8_t)(sys_read32(base + I2C_REG_CRXDATA) & I2C_CRXDATA_VALUE_MASK);
}

/* Multi-byte FIFO operations */
static uint16_t i2c_fill_controller_tx_fifo(mm_reg_t base, const uint8_t *buffer, uint16_t count)
{
	uint16_t i;

	for (i = 0; i < count; i++) {
		if (!i2c_is_controller_tx_fifo_full(base)) {
			i2c_transmit_controller_data(base, buffer[i]);
		} else {
			break;
		}
	}
	return i;
}

static int i2c_flush_controller_tx_fifo(mm_reg_t base)
{
	int ret = 0;

	I2C_UPDATE_REG(base, CFIFOCTL, TXFLUSH, 1);

	if (!WAIT_FOR((sys_read32(base + I2C_REG_CFIFOSR) & I2C_CFIFOSR_TXFIFOCNT_MASK) ==
			      FIELD_PREP(I2C_CFIFOSR_TXFIFOCNT_MASK, I2C_FIFO_DEPTH),
		      CONFIG_MSPM0_I2C_FIFO_FLUSH_TIMEOUT_US, NULL)) {
		LOG_ERR("Controller TX FIFO flush timed out");
		ret = -ETIMEDOUT;
	}

	I2C_UPDATE_REG(base, CFIFOCTL, TXFLUSH, 0);

	return ret;
}

/* Controller transfer control */
static inline void i2c_start_controller_transfer_advanced(mm_reg_t base, uint32_t targetAddr,
							  uint32_t direction, uint16_t length,
							  uint32_t start, uint32_t stop,
							  uint32_t ack, uint32_t addr_mode)
{
	/* Set target address, direction, and addressing mode (7 or 10-bit) */
	I2C_UPDATE_REG(base, CSA, SADDR, targetAddr);
	I2C_UPDATE_REG(base, CSA, DIR, direction);
	I2C_UPDATE_REG(base, CSA, MMODE, addr_mode);

	/*
	 * Set control register:
	 * I2C_UPDATE_REG can't be used here as the bits of this register directly
	 * control the transfer and have to be updated all at once.
	 */
	uint32_t cctr = 0;

	cctr |= FIELD_PREP(I2C_CCTR_MBLEN_MASK, length);
	cctr |= I2C_CCTR_BURSTRUN_ENABLE;
	cctr |= start;
	cctr |= stop;
	cctr |= ack;

	sys_write32(cctr, base + I2C_REG_CCTR);
}

/* Timeout helpers (if CONFIG_MSPM0_I2C_SCL_LOW_TIMEOUT_MS != 0) */
static inline void i2c_enable_timeout_a(mm_reg_t base)
{
	I2C_UPDATE_REG(base, TIMEOUT_CTL, COUNTER_ENABLE, 1);
}

static inline void i2c_set_timeout_a_count(mm_reg_t base, uint32_t count)
{
	I2C_UPDATE_REG(base, TIMEOUT_CTL, LOAD_VALUE, count);
}

/* Interrupt helpers */
static inline void i2c_enable_interrupt(mm_reg_t base, uint32_t interruptMask)
{
	sys_write32(sys_read32(base + I2C_REG_CPU_INT_IMASK) | interruptMask,
		    base + I2C_REG_CPU_INT_IMASK);
}

static inline void i2c_disable_interrupt(mm_reg_t base, uint32_t interruptMask)
{
	sys_write32(sys_read32(base + I2C_REG_CPU_INT_IMASK) & ~interruptMask,
		    base + I2C_REG_CPU_INT_IMASK);
}

static inline void i2c_clear_interrupt_status(mm_reg_t base, uint32_t interruptMask)
{
	sys_write32(interruptMask, base + I2C_REG_CPU_INT_ICLR);
}

static inline uint32_t i2c_get_enabled_interrupt_status(mm_reg_t base, uint32_t interruptMask)
{
	return (sys_read32(base + I2C_REG_CPU_INT_MIS) & interruptMask);
}

static inline uint32_t i2c_get_pending_interrupt(mm_reg_t base)
{
	return sys_read32(base + I2C_REG_CPU_INT_IIDX);
}

#ifdef CONFIG_I2C_MSPM0_DMA
static inline void i2c_enable_controller_tx_dma_trigger(mm_reg_t base)
{
	sys_write32(I2C_DMA_TRIG_IMASK_CTXFIFOTRG_SET, base + I2C_REG_DMA_TRIG1_IMASK);
}

static inline void i2c_enable_controller_rx_dma_trigger(mm_reg_t base)
{
	sys_write32(I2C_DMA_TRIG_IMASK_CRXFIFOTRG_SET, base + I2C_REG_DMA_TRIG0_IMASK);
}
#endif /* CONFIG_I2C_MSPM0_DMA */

static inline uint32_t i2c_mspm0_controller_interrupts(const struct i2c_mspm0_config *config)
{
	uint32_t mask = TI_MSPM0_CONTROLLER_INTERRUPTS_BASE;

#ifdef CONFIG_I2C_MSPM0_DMA
	if (config->dma_rx.dev != NULL) {
		return mask;
	}
#endif

	return mask | I2C_CPU_INT_IMASK_CRXFIFOTRG_SET;
}

/* Workaround for errata I2C_ERR_04: always disable target wakeup on init */
static inline void i2c_disable_target_wakeup(mm_reg_t base)
{
	I2C_UPDATE_REG(base, TCTR, SWUEN, 0);
}

/* Target mode helpers (CONFIG_I2C_TARGET) */
#ifdef CONFIG_I2C_TARGET
static inline void i2c_enable_target(mm_reg_t base)
{
	I2C_UPDATE_REG(base, TCTR, ACTIVE, 1);
}

static inline void i2c_disable_target(mm_reg_t base)
{
	I2C_UPDATE_REG(base, TCTR, ACTIVE, 0);
}

static inline void i2c_set_target_own_address(mm_reg_t base, uint32_t addr, uint32_t addr_mode)
{
	I2C_UPDATE_REG(base, TOAR, OAR, addr);
	I2C_UPDATE_REG(base, TOAR, SMODE, addr_mode);
}

static inline void i2c_enable_target_clock_stretching(mm_reg_t base)
{
	I2C_UPDATE_REG(base, TCTR, SCLKSTRETCH_ENABLE, 1);
}

static inline void i2c_enable_target_tx_trigger_in_tx_mode(mm_reg_t base)
{
	I2C_UPDATE_REG(base, TCTR, TXTRIG_TXMODE_ENABLE, 1);
}

static inline void i2c_enable_target_tx_empty_on_tx_request(mm_reg_t base)
{
	I2C_UPDATE_REG(base, TCTR, TXEMPTY_ON_TREQ_ENABLE, 1);
}

static inline void i2c_set_target_tx_fifo_threshold(mm_reg_t base, uint32_t level)
{
	I2C_UPDATE_REG(base, TFIFOCTL, TXTRIG, level);
}

static inline void i2c_set_target_rx_fifo_threshold(mm_reg_t base, uint32_t level)
{
	I2C_UPDATE_REG(base, TFIFOCTL, RXTRIG, level);
}

static inline int i2c_flush_target_tx_fifo(mm_reg_t base)
{
	int ret = 0;

	I2C_UPDATE_REG(base, TFIFOCTL, TXFLUSH, 1);

	if (!WAIT_FOR((sys_read32(base + I2C_REG_TFIFOSR) & I2C_TFIFOSR_TXFIFOCNT_MASK) ==
			      FIELD_PREP(I2C_TFIFOSR_TXFIFOCNT_MASK, I2C_FIFO_DEPTH),
		      CONFIG_MSPM0_I2C_FIFO_FLUSH_TIMEOUT_US, NULL)) {
		LOG_ERR("Target TX FIFO flush timed out");
		ret = -ETIMEDOUT;
	}

	I2C_UPDATE_REG(base, TFIFOCTL, TXFLUSH, 0);

	return ret;
}

static inline bool i2c_is_target_rx_fifo_empty(mm_reg_t base)
{
	return ((sys_read32(base + I2C_REG_TFIFOSR) & I2C_TFIFOSR_RXFIFOCNT_MASK) ==
		I2C_TFIFOSR_RXFIFOCNT_MINIMUM);
}

static inline uint8_t i2c_receive_target_data(mm_reg_t base)
{
	return (uint8_t)(sys_read32(base + I2C_REG_TRXDATA) & I2C_TRXDATA_VALUE_MASK);
}

static inline void i2c_transmit_target_data(mm_reg_t base, uint8_t data)
{
	sys_write32(data, base + I2C_REG_TTXDATA);
}

static inline bool i2c_transmit_target_data_check(mm_reg_t base, uint8_t data)
{
	if ((sys_read32(base + I2C_REG_TFIFOSR) & I2C_TFIFOSR_TXFIFOCNT_MASK) ==
	    I2C_TFIFOSR_TXFIFOCNT_MINIMUM) {
		return false;
	}

	i2c_transmit_target_data(base, data);
	return true;
}

static inline void i2c_set_target_ack_override_enable(mm_reg_t base)
{
	I2C_UPDATE_REG(base, TACKCTL, ACKOVAL, 1);
}

static inline void i2c_set_target_ack_override_disable(mm_reg_t base)
{
	I2C_UPDATE_REG(base, TACKCTL, ACKOVAL, 0);
}
#endif /* CONFIG_I2C_TARGET */

#if CONFIG_MSPM0_I2C_SCL_LOW_TIMEOUT_MS != 0
static int i2c_mspm0_configure_timeout(const struct device *dev, uint32_t period,
				       uint32_t timeout_ms)
{
	const struct i2c_mspm0_config *config = dev->config;
	const mm_reg_t base = config->base;
	const struct device *clk_dev = DEVICE_DT_GET(DT_NODELABEL(ckm));
	uint32_t clock_rate;
	uint32_t tick_cycles;
	uint64_t timeout_cycles;
	uint32_t ticks_needed;
	uint16_t counter_value;
	int ret;

	ret = clock_control_get_rate(clk_dev, config->clock_subsys, &clock_rate);
	if (ret < 0) {
		return ret;
	}

	/* Each count is equal to (1 + TPR) * 12 functional clocks */
	tick_cycles = (period + 1) * 12;
	timeout_cycles = (uint64_t)timeout_ms * (clock_rate / 1000);
	ticks_needed = (timeout_cycles + tick_cycles - 1) / tick_cycles;
	/* Lower 4-bits of counter are automatically set to 0x0 */
	counter_value = ticks_needed >> 4;

	if (counter_value > 0xFF) {
		LOG_WRN("SCL low timeout (%u ms) too large for clock rate; "
			"clamping to maximum hardware value",
			timeout_ms);
		counter_value = 0xFF;
	}

	i2c_enable_timeout_a(base);
	i2c_set_timeout_a_count(base, counter_value);
	return 0;
}
#endif /* CONFIG_MSPM0_I2C_SCL_LOW_TIMEOUT_MS != 0 */

static int i2c_mspm0_configure(const struct device *dev, uint32_t dev_config)
{
	const struct i2c_mspm0_config *config = dev->config;
	struct i2c_mspm0_data *data = dev->data;
	const mm_reg_t base = config->base;
	const struct device *const clk_dev = DEVICE_DT_GET(DT_NODELABEL(ckm));
	uint32_t clock_rate;
	uint32_t desired_speed;
	int32_t tpr_val;
	int ret;

	ret = clock_control_get_rate(clk_dev, config->clock_subsys, &clock_rate);
	if (ret < 0) {
		return -ENODEV;
	}

	k_sem_take(&data->i2c_lock, K_FOREVER);

	/* Config I2C speed */
	switch (I2C_SPEED_GET(dev_config)) {
	case I2C_SPEED_STANDARD:
		desired_speed = 100000;
		break;
	case I2C_SPEED_FAST:
		desired_speed = 400000;
		break;
	case I2C_SPEED_FAST_PLUS:
		desired_speed = 1000000;
		break;
	case I2C_SPEED_DT:
		desired_speed = config->bitrate;
		break;
	default:
		ret = -EINVAL;
		goto sem_give;
	}

	/* Calculate the timer period based on the desired period and clock rate.
	 *
	 * Per TRM, the value stored in the Timer Period (TPR_Val) creates a
	 * period from the following equation:
	 * Desired Period = (1 + TPR_Val) X (10) X clock_rate
	 *
	 * Solving the above equation for TPR_VAL given a desired period yields
	 * the following:
	 *
	 * TPR_val = ceiling(clock_rate/(desired_speed * 10)) - 1
	 *
	 * The ceiling is chosen such that a non-clean divide gives a period
	 * greater than the desired rather than lower. This means that the
	 * frequency will thus be lower, and the frequency bounds are considered
	 * preferred.
	 */
	tpr_val = DIV_ROUND_UP(clock_rate, (desired_speed * 10)) - 1;

	/* Set the I2C speed */
	if (tpr_val <= 0) {
		ret = -EINVAL;
		goto sem_give;
	}

	i2c_set_timer_period(base, tpr_val);

#if CONFIG_MSPM0_I2C_SCL_LOW_TIMEOUT_MS != 0
	ret = i2c_mspm0_configure_timeout(dev, tpr_val, CONFIG_MSPM0_I2C_SCL_LOW_TIMEOUT_MS);
	if (ret < 0) {
		goto sem_give;
	}
#endif /* CONFIG_MSPM0_I2C_SCL_LOW_TIMEOUT_MS */

	/* Config other settings */
	i2c_set_controller_tx_fifo_threshold(base, config->controller_tx_fifo_threshold);
	i2c_set_controller_rx_fifo_threshold(base, config->controller_rx_fifo_threshold);
	i2c_enable_controller_clock_stretching(base);

	/* Disable Async clock request */
	i2c_disable_async_clk_req(base);

	/* Configure Interrupts */
	i2c_enable_interrupt(base, i2c_mspm0_controller_interrupts(config));

	/* Enable module */
	i2c_enable_controller(base);
	data->dev_config = dev_config;

sem_give:
	k_sem_give(&data->i2c_lock);
	return ret;
}

#ifdef CONFIG_I2C_MSPM0_DMA
static int i2c_mspm0_dma_init(const struct i2c_mspm0_config *config)
{
	const mm_reg_t base = config->base;
	uint32_t channel;
	int ret;

	if (config->dma_tx.dev != NULL) {
		if (!device_is_ready(config->dma_tx.dev)) {
			LOG_ERR_DEVICE_NOT_READY(config->dma_tx.dev);
			return -ENODEV;
		}

		channel = config->dma_tx.channel;
		ret = dma_request_channel(config->dma_tx.dev, &channel);
		if (ret < 0) {
			LOG_ERR("Failed to request DMA TX channel: %d", ret);
			return ret;
		}

		i2c_enable_controller_tx_dma_trigger(base);
	}

	if (config->dma_rx.dev != NULL) {
		if (!device_is_ready(config->dma_rx.dev)) {
			LOG_ERR_DEVICE_NOT_READY(config->dma_rx.dev);
			return -ENODEV;
		}

		channel = config->dma_rx.channel;
		ret = dma_request_channel(config->dma_rx.dev, &channel);
		if (ret < 0) {
			LOG_ERR("Failed to request DMA RX channel: %d", ret);
			return ret;
		}

		i2c_enable_controller_rx_dma_trigger(base);
	}

	return 0;
}
#endif /* CONFIG_I2C_MSPM0_DMA */

static int i2c_mspm0_init(const struct device *dev)
{
	const struct i2c_mspm0_config *config = dev->config;
	struct i2c_mspm0_data *data = dev->data;
	const mm_reg_t base = config->base;
	int ret;
	uint32_t speed_config;

	/* initialize semaphores */
	k_sem_init(&data->i2c_lock, 1, 1);
	k_sem_init(&data->device_sync_sem, 0, 1);

	/* Init power */
	i2c_reset(base);
	i2c_enable_power(base);

	i2c_reset_controller_transfer(base);
#ifdef CONFIG_I2C_TARGET
	/* Workaround for errata I2C_ERR_04 */
	i2c_disable_target_wakeup(base);
#endif
	/* Init GPIO */
	ret = pinctrl_apply_state(config->pinctrl, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		return ret;
	}

	/* Config clocks and analog filter */
	i2c_set_clock_config(base, &config->clock_config);
	i2c_disable_analog_glitch_filter(base);

#ifdef CONFIG_I2C_MSPM0_DMA
	ret = i2c_mspm0_dma_init(config);
	if (ret < 0) {
		return ret;
	}
#endif

	/* Set frequency */
	speed_config = i2c_map_dt_bitrate(config->bitrate);
	ret = i2c_mspm0_configure(dev, speed_config);
	if (ret < 0) {
		return ret;
	}

	/* Enable interrupts */
	config->irq_config_func(dev);

	return 0;
}

static int i2c_mspm0_get_config(const struct device *dev, uint32_t *dev_config)
{
	struct i2c_mspm0_data *data = dev->data;
	*dev_config = data->dev_config;

	return 0;
}

static int i2c_mspm0_reset_controller(const struct device *dev)
{
	const struct i2c_mspm0_config *config = dev->config;
	const mm_reg_t base = config->base;

	i2c_reset(base);

#ifdef CONFIG_I2C_TARGET
	/* Workaround for errata I2C_ERR_04 */
	i2c_disable_target_wakeup(base);
#endif

	/* Config clocks and analog filter */
	i2c_set_clock_config(base, &config->clock_config);
	i2c_disable_analog_glitch_filter(base);

	/* Configure Controller Mode */
	i2c_reset_controller_transfer(base);

	/* Config other settings */
	i2c_set_controller_tx_fifo_threshold(base, config->controller_tx_fifo_threshold);
	i2c_set_controller_rx_fifo_threshold(base, config->controller_rx_fifo_threshold);
	i2c_enable_controller_clock_stretching(base);

	/* Configure Interrupts */
	i2c_clear_interrupt_status(base, TI_MSPM0_CONTROLLER_INTERRUPTS_ALL);
	i2c_enable_interrupt(base, i2c_mspm0_controller_interrupts(config));

	/* Enable module */
	i2c_enable_controller(base);

	return 0;
}

#ifdef CONFIG_I2C_MSPM0_DMA
static void i2c_mspm0_dma_callback(const struct device *dma_dev, void *user_data, uint32_t channel,
				   int status)
{
	const struct device *i2c_dev = user_data;
	struct i2c_mspm0_data *data = i2c_dev->data;

	ARG_UNUSED(dma_dev);
	ARG_UNUSED(channel);

	if (status < 0) {
		data->state = I2C_MSPM0_ERROR;
		data->transfer_ret = -EIO;
		k_sem_give(&data->device_sync_sem);
		k_sem_give(&data->i2c_lock);
	}
}

static int i2c_mspm0_dma_start(const struct device *i2c_dev, const struct i2c_mspm0_dma *dma,
			       uint32_t src, uint32_t dst, uint32_t len,
			       enum dma_channel_direction direction)
{
	struct dma_block_config block = {
		.source_address = src,
		.dest_address = dst,
		.block_size = len,
		.source_addr_adj = (direction == MEMORY_TO_PERIPHERAL) ? DMA_ADDR_ADJ_INCREMENT
								       : DMA_ADDR_ADJ_NO_CHANGE,
		.dest_addr_adj = (direction == MEMORY_TO_PERIPHERAL) ? DMA_ADDR_ADJ_NO_CHANGE
								     : DMA_ADDR_ADJ_INCREMENT,
	};
	struct dma_config cfg = {
		.channel_direction = direction,
		.source_data_size = 1,
		.dest_data_size = 1,
		.block_count = 1,
		.head_block = &block,
		.dma_slot = dma->slot,
		.dma_callback = i2c_mspm0_dma_callback,
		.user_data = (void *)i2c_dev,
	};
	int ret;

	ret = dma_config(dma->dev, dma->channel, &cfg);
	if (ret < 0) {
		return ret;
	}

	return dma_start(dma->dev, dma->channel);
}
#endif /* CONFIG_I2C_MSPM0_DMA */

/* Prime the TX FIFO from the current message and arm the refill interrupt if needed */
static void i2c_mspm0_fill_tx_fifo(const struct device *dev)
{
	const struct i2c_mspm0_config *config = dev->config;
	struct i2c_mspm0_data *data = dev->data;
	const mm_reg_t base = config->base;

	data->transfer_count = i2c_fill_controller_tx_fifo(base, data->msg_buf, data->transfer_len);

	if (data->transfer_count < data->transfer_len) {
		i2c_enable_interrupt(base, I2C_CPU_INT_IMASK_CTXFIFOTRG_SET);
	} else {
		i2c_disable_interrupt(base, I2C_CPU_INT_IMASK_CTXFIFOTRG_SET);
	}
}

/* Start transfer for msgs[msg_idx] */
static int i2c_mspm0_start_dispatch(const struct device *dev)
{
	const struct i2c_mspm0_config *config = dev->config;
	struct i2c_mspm0_data *data = dev->data;
	const mm_reg_t base = config->base;
	const struct i2c_msg *msg = &data->msgs[data->msg_idx];
	uint32_t addr_mode =
		(msg->flags & I2C_MSG_ADDR_10_BITS) ? I2C_TSA_MMODE_MODE10 : I2C_TSA_MMODE_MODE7;
	uint32_t stop = (msg->flags & I2C_MSG_STOP) ? I2C_CCTR_STOP_ENABLE : I2C_CCTR_STOP_DISABLE;
	int ret;

	data->msg_buf = msg->buf;
	data->transfer_count = 0;
	data->transfer_len = msg->len;

	if ((msg->flags & I2C_MSG_RW_MASK) == I2C_MSG_READ) {
		data->state = I2C_MSPM0_CONTROLLER_ACTIVE;
#ifdef CONFIG_I2C_MSPM0_DMA
		if (config->dma_rx.dev != NULL) {
			ret = i2c_mspm0_dma_start(dev, &config->dma_rx, base + I2C_REG_CRXDATA,
						  (uint32_t)(uintptr_t)msg->buf, msg->len,
						  PERIPHERAL_TO_MEMORY);
			if (ret != 0) {
				data->state = I2C_MSPM0_ERROR;
				return ret;
			}
		}
#endif
		i2c_start_controller_transfer_advanced(base, data->addr, I2C_TSA_DIR_RECEIVE,
						       msg->len, I2C_CCTR_START_ENABLE, stop,
						       I2C_CCTR_ACK_DISABLE, addr_mode);
	} else {
		data->state = I2C_MSPM0_IDLE;
		ret = i2c_flush_controller_tx_fifo(base);
		if (ret != 0) {
			data->state = I2C_MSPM0_ERROR;
			return ret;
		}

#ifdef CONFIG_I2C_MSPM0_DMA
		if (config->dma_tx.dev != NULL) {
			data->transfer_count = msg->len;
			ret = i2c_mspm0_dma_start(dev, &config->dma_tx,
						  (uint32_t)(uintptr_t)msg->buf,
						  base + I2C_REG_CTXDATA, msg->len,
						  MEMORY_TO_PERIPHERAL);
			if (ret != 0) {
				data->state = I2C_MSPM0_ERROR;
				return ret;
			}
		} else {
			i2c_mspm0_fill_tx_fifo(dev);
		}
#else
		i2c_mspm0_fill_tx_fifo(dev);
#endif

		data->state = I2C_MSPM0_CONTROLLER_ACTIVE;
		i2c_start_controller_transfer_advanced(base, data->addr, I2C_TSA_DIR_TRANSMIT,
						       msg->len, I2C_CCTR_START_ENABLE, stop,
						       I2C_CCTR_ACK_ENABLE, addr_mode);
	}

	return 0;
}

static int i2c_mspm0_transfer(const struct device *dev, struct i2c_msg *msgs, uint8_t num_msgs,
			      uint16_t addr)
{
	struct i2c_mspm0_data *data = dev->data;
	uint32_t dev_config;
	int ret;

	k_sem_take(&data->i2c_lock, K_FOREVER);

	data->msgs = msgs;
	data->num_msgs = num_msgs;
	data->msg_idx = 0;
	data->addr = addr;
	data->transfer_ret = 0;

	/* Send the first message */
	ret = i2c_mspm0_start_dispatch(dev);
	if (ret != 0) {
		data->transfer_ret = ret;
	} else if (k_sem_take(&data->device_sync_sem, K_MSEC(CONFIG_I2C_TRANSFER_TIMEOUT_MS))) {
		/*
		 * Block once for the entire multi-message transfer. The ISR transmits
		 * all dispatch[..] messages and gives device_sync_sem.
		 */
		data->transfer_ret = -ETIMEDOUT;
	}

	ret = data->transfer_ret;

	/* Timeout recovery */
	if (ret == -ETIMEDOUT) {
		/*
		 * The ISR may or may not have already released i2c_lock via the
		 * TIMEOUTA/MSTOPFG path. Give it unconditionally here before
		 * calling reset_controller() and configure(), both of which take
		 * i2c_lock themselves. The semaphore is initialised with max=1
		 * so an extra give is harmless if the ISR already released it.
		 */
		k_sem_give(&data->i2c_lock);
		i2c_mspm0_get_config(dev, &dev_config);
		i2c_mspm0_reset_controller(dev);
		i2c_mspm0_configure(dev, dev_config);
	}

	k_sem_give(&data->i2c_lock);
	return ret;
}

#ifdef CONFIG_I2C_TARGET
static int i2c_mspm0_target_register(const struct device *dev, struct i2c_target_config *cfg)
{
	const struct i2c_mspm0_config *config = dev->config;
	struct i2c_mspm0_data *data = dev->data;
	const mm_reg_t base = config->base;

	/* Device is already registered as target */
	if (data->is_target || data->target_config == cfg) {
		return -EBUSY;
	}

	k_sem_take(&data->i2c_lock, K_FOREVER);

	data->target_config = cfg;
	data->target_callbacks = cfg->callbacks;

	/*
	 * The controller can remain enabled for dual-role operation
	 * (simultaneous controller and target on the same bus). We keep the
	 * controller and its interrupts active so that controller transfers
	 * can still be initiated while the target is registered.
	 */
	i2c_set_target_tx_fifo_threshold(base, I2C_CFIFOCTL_TXTRIG_LEVEL_1);
	i2c_set_target_rx_fifo_threshold(base, I2C_CFIFOCTL_RXTRIG_LEVEL_1);
	i2c_enable_target_tx_trigger_in_tx_mode(base);
	i2c_enable_target_tx_empty_on_tx_request(base);
	i2c_enable_target_clock_stretching(base);
	i2c_set_target_own_address(base, data->target_config->address,
				   (data->target_config->flags & I2C_TARGET_FLAGS_ADDR_10_BITS)
					   ? I2C_TOAR_SMODE_MODE10
					   : I2C_TOAR_SMODE_MODE7);

	i2c_clear_interrupt_status(base, I2C_CPU_INT_IMASK_TTXEMPTY_SET);
	i2c_enable_interrupt(base, TI_MSPM0_TARGET_INTERRUPTS);
	i2c_enable_target(base);

	data->is_target = true;
	data->state = I2C_MSPM0_IDLE;

	k_sem_give(&data->i2c_lock);
	return 0;
}

static int i2c_mspm0_target_unregister(const struct device *dev, struct i2c_target_config *cfg)
{
	const struct i2c_mspm0_config *config = dev->config;
	struct i2c_mspm0_data *data = dev->data;
	const mm_reg_t base = config->base;

	if (data->is_target == false) {
		return 0;
	}

	k_sem_take(&data->i2c_lock, K_FOREVER);

	data->target_config = NULL;
	data->is_target = false;

	i2c_disable_target(base);
	i2c_disable_interrupt(base, TI_MSPM0_TARGET_INTERRUPTS);

	k_sem_give(&data->i2c_lock);
	return 0;
}

static int i2c_mspm0_reset_target(const struct device *dev)
{
	const struct i2c_mspm0_config *config = dev->config;
	struct i2c_mspm0_data *data = dev->data;
	const mm_reg_t base = config->base;

	i2c_reset(base);

	i2c_disable_target_wakeup(base);

	/* Config clocks and analog filter */
	i2c_set_clock_config(base, &config->clock_config);
	i2c_disable_analog_glitch_filter(base);

	i2c_set_target_own_address(base, data->target_config->address,
				   (data->target_config->flags & I2C_TARGET_FLAGS_ADDR_10_BITS)
					   ? I2C_TOAR_SMODE_MODE10
					   : I2C_TOAR_SMODE_MODE7);
	i2c_set_target_tx_fifo_threshold(base, I2C_CFIFOCTL_TXTRIG_LEVEL_1);
	i2c_set_target_rx_fifo_threshold(base, I2C_CFIFOCTL_RXTRIG_LEVEL_1);
	i2c_enable_target_tx_trigger_in_tx_mode(base);
	i2c_enable_target_tx_empty_on_tx_request(base);

	i2c_clear_interrupt_status(base, I2C_CPU_INT_IMASK_TTXEMPTY_SET);

	i2c_enable_interrupt(base, TI_MSPM0_TARGET_INTERRUPTS);

	data->state = I2C_MSPM0_IDLE;

	/* Enable module */
	i2c_enable_target(base);

	return 0;
}

static void i2c_mspm0_isr_target(const struct device *dev)
{
	const struct i2c_mspm0_config *config = dev->config;
	struct i2c_mspm0_data *data = dev->data;
	const mm_reg_t base = config->base;
	int ret;
	uint8_t tx_byte;
	uint8_t rx_byte;

	switch (i2c_get_pending_interrupt(base)) {
	case I2C_CPU_INT_IIDX_STAT_TSTARTFG:
		data->state = I2C_MSPM0_TARGET_STARTED;
		/* Flush TX FIFO to clear out any stale data */
		(void)i2c_flush_target_tx_fifo(base);
		break;
	case I2C_CPU_INT_IIDX_STAT_TRXDONEFG:
		if (data->state == I2C_MSPM0_TARGET_STARTED) {
			data->state = I2C_MSPM0_TARGET_ACTIVE;
			if (data->target_callbacks->write_requested != NULL) {
				ret = data->target_callbacks->write_requested(data->target_config);
				if (ret == 0) {
					i2c_set_target_ack_override_disable(base);
				} else {
					i2c_set_target_ack_override_enable(base);
				}
			}
		}
		/* Store received data in buffer */
		if (data->target_callbacks->write_received != NULL) {
			while (i2c_is_target_rx_fifo_empty(base) != true) {
				rx_byte = i2c_receive_target_data(base);
				ret = data->target_callbacks->write_received(data->target_config,
									     rx_byte);
				if (ret == 0) {
					i2c_set_target_ack_override_disable(base);
				} else {
					i2c_set_target_ack_override_enable(base);
				}
			}
		} else {
			i2c_receive_target_data(base);
			i2c_set_target_ack_override_enable(base);
		}
		break;
	case I2C_CPU_INT_IIDX_STAT_TTXEMPTY:
		if (data->state == I2C_MSPM0_TARGET_STARTED) {
			/* First byte detected from a read request */
			data->state = I2C_MSPM0_TARGET_ACTIVE;
			if (data->target_callbacks->read_requested != NULL) {
				ret = data->target_callbacks->read_requested(data->target_config,
									     &tx_byte);
				if (ret == 0) {
					i2c_transmit_target_data(base, tx_byte);
				} else {
					/* In this case, no new data is desired to be filled, thus
					 * 0's are transmitted
					 */
					i2c_transmit_target_data(base, 0x00);
				}
			} else {
				/* read_requested function is not found. The target data will
				 * continue to transmit to fulfill the error and not hang
				 * the controller by stretching indefinitely
				 */
				i2c_transmit_target_data_check(base, 0xFF);
			}
		} else {
			/* still using the FIFO, we call read_processed in order to add
			 * additional data rather than from a buffer. If the write-received
			 * function chooses to return 0 (no more data present), then 0's will
			 * be filled in
			 */
			if (data->target_callbacks->read_processed != NULL) {
				ret = data->target_callbacks->read_processed(data->target_config,
									     &tx_byte);

				if (ret == 0) {
					i2c_transmit_target_data(base, tx_byte);
				} else {
					/* In this case, no new data is desired to be filled, thus
					 * 0's are transmitted
					 */
					i2c_transmit_target_data(base, 0x00);
				}
			} else {
				/* Read_processed function is not found. The target data will
				 * continue to transmit to fulfill the error and not hang
				 * the controller by stretching indefinitely
				 */
				i2c_transmit_target_data_check(base, 0xFF);
			}
		}
		break;
	case I2C_CPU_INT_IIDX_STAT_TSTOPFG:
		data->state = I2C_MSPM0_IDLE;
		if (data->target_callbacks->stop) {
			data->target_callbacks->stop(data->target_config);
		}
		break;
	case I2C_CPU_INT_IIDX_STAT_TIMEOUTA_EVT:
		i2c_disable_interrupt(base, TI_MSPM0_TARGET_INTERRUPTS);
		i2c_clear_interrupt_status(base, TI_MSPM0_TARGET_INTERRUPTS);
		if (data->target_callbacks->error) {
			data->target_callbacks->error(data->target_config, I2C_ERROR_TIMEOUT);
		}
		if (data->target_callbacks->stop) {
			data->target_callbacks->stop(data->target_config);
		}
		i2c_mspm0_reset_target(dev);
		k_sem_give(&data->i2c_lock);
		break;
	default:
		break;
	}
}
#endif /* CONFIG_I2C_TARGET */

static inline void i2c_mspm0_isr_controller(const struct device *dev)
{
	const struct i2c_mspm0_config *config = dev->config;
	struct i2c_mspm0_data *data = dev->data;
	const mm_reg_t base = config->base;
	int ret;

	switch (i2c_get_pending_interrupt(base)) {
	case I2C_CPU_INT_IIDX_STAT_CRXDONEFG:
#ifdef CONFIG_I2C_MSPM0_DMA
		if (config->dma_rx.dev == NULL) {
#endif
			/*
			 * Transfer complete. Drain any bytes remaining in the RX FIFO.
			 * With a threshold > 1, MRXFIFOTRG only fires when >= threshold
			 * bytes are present; bytes that arrived after the last trigger
			 * (or transfers shorter than the threshold) sit in the FIFO
			 * and must be drained here.
			 */
			while (i2c_is_controller_rx_fifo_empty(base) != true) {
				if (data->transfer_count < data->transfer_len) {
					data->msg_buf[data->transfer_count++] =
						i2c_receive_controller_data(base);
				} else {
					i2c_receive_controller_data(base);
				}
			}
#ifdef CONFIG_I2C_MSPM0_DMA
		}
		/* DMA already drained the RX FIFO so do nothing */
#endif

		/* Advance the state machine to the next message */
		data->msg_idx++;
		if (data->msg_idx < data->num_msgs) {
			ret = i2c_mspm0_start_dispatch(dev);
			if (ret != 0) {
				data->transfer_ret = ret;
				k_sem_give(&data->device_sync_sem);
				k_sem_give(&data->i2c_lock);
			}
		} else {
			/* All messages complete: wake the transfer thread */
			data->state = I2C_MSPM0_IDLE;
			k_sem_give(&data->device_sync_sem);
		}
		break;
	case I2C_CPU_INT_IIDX_STAT_CTXDONEFG:
		i2c_disable_interrupt(base, I2C_CPU_INT_IMASK_CTXFIFOTRG_SET);

		data->msg_idx++;
		if (data->msg_idx < data->num_msgs) {
			ret = i2c_mspm0_start_dispatch(dev);
			if (ret != 0) {
				data->transfer_ret = ret;
				k_sem_give(&data->device_sync_sem);
				k_sem_give(&data->i2c_lock);
			}
		} else {
			data->state = I2C_MSPM0_IDLE;
			k_sem_give(&data->device_sync_sem);
		}
		break;
	case I2C_CPU_INT_IIDX_STAT_CRXFIFOTRG:
		/* Receive all bytes from target */
		if (data->state != I2C_MSPM0_IDLE) {
			data->state = I2C_MSPM0_CONTROLLER_ACTIVE;
		}
		while (i2c_is_controller_rx_fifo_empty(base) != true) {
			if (data->transfer_count < data->transfer_len) {
				data->msg_buf[data->transfer_count++] =
					i2c_receive_controller_data(base);
			} else {
				/* Ignore if transaction length exceeded */
				i2c_receive_controller_data(base);
			}
		}
		break;
	case I2C_CPU_INT_IIDX_STAT_CTXFIFOTRG:
		/* Fill TX FIFO with next bytes to send */
		if (data->transfer_count < data->transfer_len) {
			data->transfer_count += i2c_fill_controller_tx_fifo(
				base, &data->msg_buf[data->transfer_count],
				data->transfer_len - data->transfer_count);
		}
		break;
	case I2C_CPU_INT_IIDX_STAT_CNACKFG:
		if (data->state == I2C_MSPM0_CONTROLLER_ACTIVE) {
			/* NACK interrupt if I2C Target is disconnected */
			data->state = I2C_MSPM0_ERROR;
			data->transfer_ret = -EIO;
			k_sem_give(&data->device_sync_sem);
			/*
			 * Release the bus lock now. The hardware may still
			 * generate a STOP after a NACK, but the subsequent
			 * MSTOPFG give is harmless (semaphore max=1, clamped).
			 */
			k_sem_give(&data->i2c_lock);
		}
		break;
	case I2C_CPU_INT_IIDX_STAT_CARBLOSTFG:
		/*
		 * Arbitration lost: another controller won the bus. Signal the
		 * error to the waiting transfer so it returns -EIO promptly
		 * rather than blocking until the software timeout expires.
		 * Release i2c_lock immediately; a subsequent STOP give is safe
		 * since the semaphore is capped at max=1.
		 */
		data->state = I2C_MSPM0_ERROR;
		data->transfer_ret = -EIO;
		k_sem_give(&data->device_sync_sem);
		k_sem_give(&data->i2c_lock);
		break;
	case I2C_CPU_INT_IIDX_STAT_TIMEOUTA_EVT:
		data->state = I2C_MSPM0_TIMEOUT;
		data->transfer_ret = -ETIMEDOUT;
		k_sem_give(&data->device_sync_sem);
		i2c_disable_interrupt(base, i2c_mspm0_controller_interrupts(config));
		i2c_clear_interrupt_status(base, TI_MSPM0_CONTROLLER_INTERRUPTS_ALL);
		/* Ignore the result: the transfer has already timed out. */
		(void)i2c_flush_controller_tx_fifo(base);
		k_sem_give(&data->i2c_lock);
		break;
	case I2C_CPU_INT_IIDX_STAT_CSTOPFG:
		k_sem_give(&data->i2c_lock);
		break;
	default:
		break;
	}
}

static inline void i2c_mspm0_isr(const struct device *dev)
{
#ifdef CONFIG_I2C_TARGET
	struct i2c_mspm0_data *data = dev->data;

	if (data->is_target) {
		const struct i2c_mspm0_config *config = dev->config;
		const mm_reg_t base = config->base;

		/*
		 * In dual-role mode the controller and target hardware are
		 * independent, so both controller and target interrupts can fire.
		 * Use the MIS register (non-destructive read) to classify the
		 * pending interrupt before dispatching to the appropriate handler.
		 * TIMEOUT_A is shared; when a controller transfer is active
		 * treat it as a controller interrupt.
		 */
		uint32_t mis =
			i2c_get_enabled_interrupt_status(base, TI_MSPM0_CONTROLLER_INTERRUPTS_ALL);

		if (mis != 0) {
			i2c_mspm0_isr_controller(dev);
		} else {
			i2c_mspm0_isr_target(dev);
		}
		return;
	}
#endif
	i2c_mspm0_isr_controller(dev);
}

static DEVICE_API(i2c, i2c_mspm0_driver_api) = {
	.configure = i2c_mspm0_configure,
	.get_config = i2c_mspm0_get_config,
	.transfer = i2c_mspm0_transfer,
#ifdef CONFIG_I2C_RTIO
	.iodev_submit = i2c_iodev_submit_fallback,
#endif
#ifdef CONFIG_I2C_TARGET
	.target_register = i2c_mspm0_target_register,
	.target_unregister = i2c_mspm0_target_unregister,
#endif
};

/*
 * Convert the DT byte-count property to the raw FIFO register field
 * values written into MFIFOCTL/SFIFOCTL at init time.
 *
 * TX: TXTRIG field = raw byte count, stored in bits [2:0].
 * RX: RXTRIG field = (byte count - 1), stored in bits [10:8].
 *
 * When a direction is DMA-driven, the DMA channel is triggered per FIFO event
 * (Single Transfer Mode) so that direction's threshold is forced to one byte.
 */
#ifdef CONFIG_I2C_MSPM0_DMA
#define TX_FIFO_THRESHOLD(index)                                                                   \
	COND_CODE_1(DT_INST_DMAS_HAS_NAME(index, tx), (1),                                         \
		    (DT_INST_PROP(index, controller_tx_fifo_threshold)))

#define RX_FIFO_THRESHOLD(index)                                                                   \
	COND_CODE_1(DT_INST_DMAS_HAS_NAME(index, rx), (0),                                         \
		    (DT_INST_PROP(index, controller_rx_fifo_threshold) - 1))

#define I2C_MSPM0_DMA(index, dir)                                                                  \
	{                                                                                          \
		.dev = DEVICE_DT_GET(DT_INST_DMAS_CTLR_BY_NAME(index, dir)),                       \
		.channel = DT_INST_DMAS_CELL_BY_NAME(index, dir, channel),                         \
		.slot = DT_INST_DMAS_CELL_BY_NAME(index, dir, trigger),                            \
	}

#define I2C_MSPM0_DMA_TX(index)                                                                    \
	COND_CODE_1(DT_INST_DMAS_HAS_NAME(index, tx), (I2C_MSPM0_DMA(index, tx)), ({0}))

#define I2C_MSPM0_DMA_RX(index)                                                                    \
	COND_CODE_1(DT_INST_DMAS_HAS_NAME(index, rx), (I2C_MSPM0_DMA(index, rx)), ({0}))
#else
#define TX_FIFO_THRESHOLD(index) DT_INST_PROP(index, controller_tx_fifo_threshold)

#define RX_FIFO_THRESHOLD(index) (DT_INST_PROP(index, controller_rx_fifo_threshold) - 1)
#endif /* CONFIG_I2C_MSPM0_DMA */

#define I2C_MSPM0_CONFIG_IRQ_FUNC(index)                                                           \
	static void i2c_mspm0_irq_config_func_##index(const struct device *dev)                    \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(index), DT_INST_IRQ(index, priority), i2c_mspm0_isr,      \
			    DEVICE_DT_INST_GET(index), 0);                                         \
		irq_enable(DT_INST_IRQN(index));                                                   \
	}

#define MSP_I2C_INIT_FN(index)                                                                     \
	PINCTRL_DT_INST_DEFINE(index);                                                             \
	static struct mspm0_sys_clock mspm0_i2c_clockSys##index = MSPM0_CLOCK_SUBSYS_FN(index);    \
	I2C_MSPM0_CONFIG_IRQ_FUNC(index)                                                           \
	static const struct i2c_mspm0_config i2c_mspm0_cfg_##index = {                             \
		.base = DT_INST_REG_ADDR(index),                                                   \
		.clock_subsys = &mspm0_i2c_clockSys##index,                                        \
		.bitrate = DT_INST_PROP(index, clock_frequency),                                   \
		.pinctrl = PINCTRL_DT_INST_DEV_CONFIG_GET(index),                                  \
		.irq_config_func = i2c_mspm0_irq_config_func_##index,                              \
		.controller_tx_fifo_threshold = TX_FIFO_THRESHOLD(index),                          \
		.controller_rx_fifo_threshold = RX_FIFO_THRESHOLD(index),                          \
		IF_ENABLED(CONFIG_I2C_MSPM0_DMA, (                                                 \
		.dma_tx = I2C_MSPM0_DMA_TX(index),                                                 \
		.dma_rx = I2C_MSPM0_DMA_RX(index),                                                 \
		))                                                                                 \
		.clock_config = {                                                                  \
			.clock_sel = MSPM0_CLOCK_PERIPH_REG_MASK(DT_INST_CLOCKS_CELL(index, clk)), \
			.divide_ratio = I2C_CLKDIV_RATIO_DIVIDE_BY_1,                              \
		}};                                                                                \
	static struct i2c_mspm0_data i2c_mspm0_data_##index;                                       \
	I2C_DEVICE_DT_INST_DEFINE(index, i2c_mspm0_init, NULL, &i2c_mspm0_data_##index,            \
				  &i2c_mspm0_cfg_##index, POST_KERNEL, CONFIG_I2C_INIT_PRIORITY,   \
				  &i2c_mspm0_driver_api);

DT_INST_FOREACH_STATUS_OKAY(MSP_I2C_INIT_FN)
