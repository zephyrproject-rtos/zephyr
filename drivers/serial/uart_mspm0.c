/*
 * Copyright (c) 2025-2026 Texas Instruments
 * Copyright (c) 2025 Linumiz
 * Copyright (c) 2025 Bang & Olufsen A/S, Denmark
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * AM13E's UNICOMMUART_REGS has no leading GPRCM block; every functional
 * register (CLKDIV, CLKSEL, CTL0, ...) sits 0x1000 lower than the same
 * register on mspm0/mspm33c. ti,unicomm-uart already forces skip_power_on,
 * so the GPRCM fields this shift underflows past are never dereferenced.
 */
#if defined(CONFIG_SOC_SERIES_AM13E)
#define MSPM0_UART_REGS_OFFSET 0x1000U
#else
#define MSPM0_UART_REGS_OFFSET 0U
#endif

/* Zephyr includes */
#include <zephyr/kernel.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/mspm0_clock_control.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/dt-bindings/uart/mspm0_uart.h>
#include <zephyr/irq.h>
#ifdef CONFIG_UART_ASYNC_API
#include <zephyr/drivers/dma.h>
#endif

/*
 * This driver uses its own native register definitions (mspm0_uart_regs and
 * friends) so it does not depend on the SDK's UART_Regs at all.
 */
#ifndef CONFIG_HAS_MSPM0_SDK

/*
 * GPRCM / power and reset
 */
#define UART_PWREN_ENABLE_ENABLE       BIT(0)
#define UART_PWREN_KEY_UNLOCK_W        0x26000000U
#define UART_RSTCTL_RESETASSERT_ASSERT BIT(0)
#define UART_RSTCTL_RESETSTKYCLR_CLR   BIT(1)
#define UART_RSTCTL_KEY_UNLOCK_W       0xB1000000U

/*
 * CTL0 Control Register 0
 */
#define UART_CTL0_ENABLE_MASK   GENMASK(0, 0)
#define UART_CTL0_ENABLE_ENABLE BIT(0)
#define UART_CTL0_HSE_MASK      GENMASK(16, 15)
#define UART_CTL0_HSE_OVS16     FIELD_PREP(UART_CTL0_HSE_MASK, 0)
#define UART_CTL0_HSE_OVS8      FIELD_PREP(UART_CTL0_HSE_MASK, 1)
#define UART_CTL0_HSE_OVS3      FIELD_PREP(UART_CTL0_HSE_MASK, 2)
#define UART_CTL0_RXE_ENABLE    BIT(3)
#define UART_CTL0_TXE_ENABLE    BIT(4)
#define UART_CTL0_RTSEN_MASK    GENMASK(13, 13)
#define UART_CTL0_RTSEN_DISABLE 0U
#define UART_CTL0_RTSEN_ENABLE  BIT(13)
#define UART_CTL0_CTSEN_MASK    GENMASK(14, 14)
#define UART_CTL0_CTSEN_DISABLE 0U
#define UART_CTL0_CTSEN_ENABLE  BIT(14)
#define UART_CTL0_MODE_UART     0U
#define UART_CTL0_FEN_ENABLE    BIT(17)

/*
 * LCRH Line Control Register
 */
#define UART_LCRH_PEN_MASK      GENMASK(1, 1)
#define UART_LCRH_PEN_ENABLE    BIT(1)
#define UART_LCRH_EPS_MASK      GENMASK(2, 2)
#define UART_LCRH_EPS_ODD       0U
#define UART_LCRH_EPS_EVEN      BIT(2)
#define UART_LCRH_STP2_MASK     GENMASK(3, 3)
#define UART_LCRH_STP2_DISABLE  0U
#define UART_LCRH_STP2_ENABLE   BIT(3)
#define UART_LCRH_WLEN_MASK     GENMASK(5, 4)
#define UART_LCRH_WLEN_DATABIT5 FIELD_PREP(UART_LCRH_WLEN_MASK, 0)
#define UART_LCRH_WLEN_DATABIT6 FIELD_PREP(UART_LCRH_WLEN_MASK, 1)
#define UART_LCRH_WLEN_DATABIT7 FIELD_PREP(UART_LCRH_WLEN_MASK, 2)
#define UART_LCRH_WLEN_DATABIT8 FIELD_PREP(UART_LCRH_WLEN_MASK, 3)
#define UART_LCRH_SPS_MASK      GENMASK(6, 6)
#define UART_LCRH_SPS_ENABLE    BIT(6)

/*
 * STAT Status Register
 */
#define UART_STAT_TXFE_MASK GENMASK(6, 6)
#define UART_STAT_TXFF_MASK GENMASK(7, 7)
#define UART_STAT_RXFE_MASK GENMASK(2, 2)

/*
 * IFLS Interrupt FIFO Level Select Register
 */
/* The "one entry" level is encoded differently on UART and UNICOMMUART */
#define UART_IFLS_TXIFLSEL_MASK      GENMASK(2, 0)
#define UART_IFLS_TXIFLSEL_LVL_3_4   FIELD_PREP(UART_IFLS_TXIFLSEL_MASK, 1)
#define UART_IFLS_TXIFLSEL_LVL_1_2   FIELD_PREP(UART_IFLS_TXIFLSEL_MASK, 2)
#define UART_IFLS_TXIFLSEL_LVL_1_4   FIELD_PREP(UART_IFLS_TXIFLSEL_MASK, 3)
#define UART_IFLS_TXIFLSEL_LVL_EMPTY FIELD_PREP(UART_IFLS_TXIFLSEL_MASK, 5)

#define UART_IFLS_RXIFLSEL_MASK     GENMASK(6, 4)
#define UART_IFLS_RXIFLSEL_LVL_1_4  FIELD_PREP(UART_IFLS_RXIFLSEL_MASK, 1)
#define UART_IFLS_RXIFLSEL_LVL_1_2  FIELD_PREP(UART_IFLS_RXIFLSEL_MASK, 2)
#define UART_IFLS_RXIFLSEL_LVL_3_4  FIELD_PREP(UART_IFLS_RXIFLSEL_MASK, 3)
#define UART_IFLS_RXIFLSEL_LVL_FULL FIELD_PREP(UART_IFLS_RXIFLSEL_MASK, 5)

#define UART_IFLS_RXTOSEL_MASK GENMASK(11, 8)

/*
 * CPU_INT Interrupt index (IIDX) values
 */
#define UART_CPU_INT_IIDX_STAT_NO_INTR 0x00000000U
#define UART_CPU_INT_IIDX_STAT_RTFG    0x00000001U
#define UART_CPU_INT_IIDX_STAT_FEFG    0x00000002U
#define UART_CPU_INT_IIDX_STAT_BEFG    0x00000004U
#define UART_CPU_INT_IIDX_STAT_RXIFG   0x0000000BU
#define UART_CPU_INT_IIDX_STAT_TXIFG   0x0000000CU
#define UART_CPU_INT_IIDX_STAT_EOT     0x0000000DU

/*
 * CPU_INT Interrupt mask (IMASK) bits
 */
#define UART_CPU_INT_IMASK_FRMERR_SET BIT(1)
#define UART_CPU_INT_IMASK_BRKERR_SET BIT(3)
#define UART_CPU_INT_IMASK_RXINT_SET  BIT(10)
#define UART_CPU_INT_IMASK_TXINT_SET  BIT(11)
#define UART_CPU_INT_IMASK_EOT_SET    BIT(12)
#define UART_CPU_INT_IMASK_RTOUT_SET  BIT(0)

/*
 * CPU_INT Interrupt set (ISET) bits
 */
#define UART_CPU_INT_ISET_RXINT_SET BIT(10)
#define UART_CPU_INT_ISET_TXINT_SET BIT(11)

#endif /* !CONFIG_HAS_MSPM0_SDK */

/* UNICOMM UART raises a line timeout interrupt when the line has been idle for a period */
#define UART_CPU_INT_IMASK_LTOUT_SET BIT(20)

#define UART_IFLS_TXIFLSEL_LVL_1_ENTRY FIELD_PREP(UART_IFLS_TXIFLSEL_MASK, 7)
#define UART_IFLS_UNICOMM_TXIFLSEL_LVL_1_ENTRY FIELD_PREP(UART_IFLS_TXIFLSEL_MASK, 4)
#define UART_IFLS_RXIFLSEL_LVL_1_ENTRY FIELD_PREP(UART_IFLS_RXIFLSEL_MASK, 7)
#define UART_IFLS_UNICOMM_RXIFLSEL_LVL_1_ENTRY FIELD_PREP(UART_IFLS_RXIFLSEL_MASK, 4)

/*
 * UART register-map structs.
 */
typedef struct {
	volatile const uint32_t iidx; /* (@ 0x00001020) Interrupt index		*/
	uint32_t reserved0;
	volatile uint32_t imask; /* (@ 0x00001028) Interrupt mask			*/
	uint32_t reserved1;
	volatile const uint32_t ris; /* (@ 0x00001030) Raw interrupt status	*/
	uint32_t reserved2;
	volatile const uint32_t mis; /* (@ 0x00001038) Masked interrupt status */
	uint32_t reserved3;
	volatile uint32_t iset; /* (@ 0x00001040) Interrupt set			*/
	uint32_t reserved4;
	volatile uint32_t iclr; /* (@ 0x00001048) Interrupt clear		*/
} mspm0_uart_cpu_int_regs;

typedef struct {
	volatile uint32_t pwren;  /* (@ 0x00000800) Power enable			*/
	volatile uint32_t rstctl; /* (@ 0x00000804) Reset Control			*/
	volatile uint32_t clkcfg; /* (@ 0x00000808) Clock Configuration	*/
	uint32_t reserved0[2];
	volatile const uint32_t stat; /* (@ 0x00000814) Status Register		*/
} mspm0_uart_gprcm_regs;

typedef struct {
	uint32_t reserved0[512];
	mspm0_uart_gprcm_regs gprcm; /* (@ 0x00000800) */
	uint32_t reserved1[506];
	volatile uint32_t clkdiv; /* (@ 0x00001000) Clock Divider  */
	uint32_t reserved2;
	volatile uint32_t clksel; /* (@ 0x00001008) Clock Select	 */
	uint32_t reserved3[3];
	volatile uint32_t pdbgctl; /* (@ 0x00001018) Debug Control	*/
	uint32_t reserved4;
	mspm0_uart_cpu_int_regs cpu_int; /* (@ 0x00001020) */
	uint32_t reserved5a[3];
	volatile uint32_t dma_trig_rx_imask; /* (@ 0x00001058) DMA_TRIG_RX */
	uint32_t reserved5b[11];
	volatile uint32_t dma_trig_tx_imask; /* (@ 0x00001088) DMA_TRIG_TX */
	uint32_t reserved5c[21];
	volatile uint32_t evt_mode; /* (@ 0x000010E0) Event Mode	 */
	volatile uint32_t intctl;   /* (@ 0x000010E4) Interrupt ctrl */
	uint32_t reserved6[6];
	volatile uint32_t ctl0;       /* (@ 0x00001100) Control Reg 0  */
	volatile uint32_t lcrh;       /* (@ 0x00001104) Line Control	 */
	volatile const uint32_t stat; /* (@ 0x00001108) Status		 */
	volatile uint32_t ifls;       /* (@ 0x0000110C) FIFO Level Sel */
	volatile uint32_t ibrd;       /* (@ 0x00001110) Int Baud Div	 */
	volatile uint32_t fbrd;       /* (@ 0x00001114) Frac Baud Div  */
	volatile uint32_t gfctl;      /* (@ 0x00001118) Glitch Filter  */
	uint32_t reserved7;
	volatile uint32_t txdata;       /* (@ 0x00001120) TX Data		 */
	volatile const uint32_t rxdata; /* (@ 0x00001124) RX Data		 */
	uint32_t reserved8[2];
	volatile uint32_t lincnt; /* (@ 0x00001130) LIN Counter	 */
	volatile uint32_t linctl; /* (@ 0x00001134) LIN Control	 */
	volatile uint32_t linc0;  /* (@ 0x00001138) LIN Capture 0  */
	volatile uint32_t linc1;  /* (@ 0x0000113C) LIN Capture 1  */
	volatile uint32_t irctl;  /* (@ 0x00001140) IrDA Control	 */
	uint32_t reserved9;
	volatile uint32_t amask; /* (@ 0x00001148) Self Addr Mask */
	volatile uint32_t addr;  /* (@ 0x0000114C) Self Address	 */
	uint32_t reserved10[4];
	volatile uint32_t clkdiv2; /* (@ 0x00001160) Clock Divider2 */
} mspm0_uart_regs;

/*
 * Highest UART Receive Interrupt Timeout
 */
#define UART_IFLS_RXTOSEL_HIGHEST_VAL FIELD_PREP(UART_IFLS_RXTOSEL_MASK, 15)

#ifdef CONFIG_UART_ASYNC_API
struct uart_mspm0_dma {
	const struct device *dev;
	uint32_t channel;
	uint32_t slot;
};

struct uart_mspm0_async {
	const struct device *uart_dev;
	uart_callback_t cb;
	void *cb_data;

	/* tx */
	const uint8_t *tx_buf;              /* tx buffer */
	size_t tx_len;                      /* tx buffer length */
	uint32_t tx_id;                     /* identifies the transfer a timeout belongs to */
	struct k_work_delayable tx_timeout; /* cts timeout work (optional) */

	/* rx */
	uint8_t *rx_buf;                         /* rx buffer */
	size_t rx_len;                           /* rx buffer length */
	size_t rx_reported;                      /* reported bytes for current buffer */
	size_t rx_last_seen;                     /* byte count since last idle check */
	uint32_t rx_last_change;                 /* tick of last seen byte */
	uint8_t *rx_next_buf;                    /* queued rx buffer */
	size_t rx_next_len;                      /* queued rx buffer length */
	int32_t rx_timeout;                      /* rx idle timeout amount */
	bool rx_stopping;                        /* teardown in progress, reject nested calls */
	struct k_work_delayable rx_timeout_work; /* rx idle timeout work */
};
#endif /* CONFIG_UART_ASYNC_API */

/*
 * Driver config and data structs
 */
struct uart_mspm0_config {
	mspm0_uart_regs *regs;
	const struct mspm0_sys_clock *clock_subsys;
	const struct pinctrl_dev_config *pinctrl;
	/* Clock configuration */
	uint32_t clk_sel;
	uint32_t clk_div;
	bool disable_rx;
	/* Values/actions that are handled differently for standalone and UNICOMM UARTs */
	uint32_t stat_txff_mask;
	uint32_t stat_txfe_mask;
	bool skip_power_on;
#ifdef CONFIG_UART_ASYNC_API
	struct uart_mspm0_dma dma_tx;
	struct uart_mspm0_dma dma_rx;
#endif
#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	void (*irq_config_func)(const struct device *dev);
	/* UART FIFO thresholds */
	uint8_t rx_fifo_threshold;
	uint8_t tx_fifo_threshold;
#endif /* CONFIG_UART_INTERRUPT_DRIVEN */
};

/*
 * Raw register field values for the UART line configuration.
 * Grouped here so they can be accessed as data->uart_config.parity, etc.
 */
struct uart_mspm0_line_config {
	uint32_t parity;      /* LCRH parity bits */
	uint32_t word_length;  /* LCRH WLEN field */
	uint32_t stop_bits;    /* LCRH STP2 field */
	uint32_t flow_control; /* CTL0 RTSEN/CTSEN bits */
};

struct uart_mspm0_data {
	/* Baud Rate */
	uint32_t current_speed;
	/* UART line configuration - raw register field values */
	struct uart_mspm0_line_config uart_config;
#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	/* Callback function pointer */
	uart_irq_callback_user_data_t cb;
	/* Callback function arg */
	void *cb_data;
	/* Pending interrupt backup */
	uint32_t pending_interrupt;
#endif /* CONFIG_UART_INTERRUPT_DRIVEN */
#ifdef CONFIG_UART_ASYNC_API
	struct uart_mspm0_async async;
#endif
};

#define UART_MSPM0_ENABLE_POWER(regs)                                                              \
	((regs)->gprcm.pwren = (UART_PWREN_KEY_UNLOCK_W | UART_PWREN_ENABLE_ENABLE))
#define UART_MSPM0_RESET(regs)                                                                     \
	((regs)->gprcm.rstctl = (UART_RSTCTL_KEY_UNLOCK_W | UART_RSTCTL_RESETSTKYCLR_CLR |         \
				 UART_RSTCTL_RESETASSERT_ASSERT))
#define UART_MSPM0_ENABLE(regs)  ((regs)->ctl0 |= UART_CTL0_ENABLE_ENABLE)
#define UART_MSPM0_DISABLE(regs) ((regs)->ctl0 &= ~UART_CTL0_ENABLE_MASK)

/*
 * Definitions for UNICOMM UART
 */
#define UART_STAT_UNICOMM_TXFF_MASK GENMASK(6, 6)
#define UART_STAT_UNICOMM_TXFE_MASK GENMASK(5, 5)

#ifdef CONFIG_UART_INTERRUPT_DRIVEN
static const uint32_t uart_mspm0_rx_fifo_level[] = {
	[MSPM0_UART_RX_FIFO_LEVEL_ONE_ENTRY] = UART_IFLS_RXIFLSEL_LVL_1_ENTRY,
	[MSPM0_UART_RX_FIFO_LEVEL_1_4_FULL] = UART_IFLS_RXIFLSEL_LVL_1_4,
	[MSPM0_UART_RX_FIFO_LEVEL_1_2_FULL] = UART_IFLS_RXIFLSEL_LVL_1_2,
	[MSPM0_UART_RX_FIFO_LEVEL_3_4_FULL] = UART_IFLS_RXIFLSEL_LVL_3_4,
	[MSPM0_UART_RX_FIFO_LEVEL_FULL] = UART_IFLS_RXIFLSEL_LVL_FULL,
};
static const uint32_t uart_mspm0_tx_fifo_level[] = {
	[MSPM0_UART_TX_FIFO_LEVEL_ONE_ENTRY] = UART_IFLS_TXIFLSEL_LVL_1_ENTRY,
	[MSPM0_UART_TX_FIFO_LEVEL_1_4_EMPTY] = UART_IFLS_TXIFLSEL_LVL_1_4,
	[MSPM0_UART_TX_FIFO_LEVEL_1_2_EMPTY] = UART_IFLS_TXIFLSEL_LVL_1_2,
	[MSPM0_UART_TX_FIFO_LEVEL_3_4_EMPTY] = UART_IFLS_TXIFLSEL_LVL_3_4,
	[MSPM0_UART_TX_FIFO_LEVEL_EMPTY] = UART_IFLS_TXIFLSEL_LVL_EMPTY,
};
#endif /* CONFIG_UART_INTERRUPT_DRIVEN */

static inline void uart_mspm0_set_clock(mspm0_uart_regs *regs, uint32_t clk_sel, uint32_t clk_div)
{
	regs->clksel = clk_sel;
	regs->clkdiv = clk_div;
}

/* Configure line control: parity, word length, stop bits */
static void uart_mspm0_configure_line(mspm0_uart_regs *regs, uint32_t parity, uint32_t word_length,
				      uint32_t stop_bits, uint32_t flow_control, bool disable_rx)
{
	uint32_t ctl0 = UART_CTL0_MODE_UART | UART_CTL0_TXE_ENABLE | UART_CTL0_FEN_ENABLE |
			(flow_control & (UART_CTL0_RTSEN_MASK | UART_CTL0_CTSEN_MASK));

	uint32_t lcrh = (parity & (UART_LCRH_PEN_MASK | UART_LCRH_EPS_MASK | UART_LCRH_SPS_MASK)) |
			(word_length & UART_LCRH_WLEN_MASK) | (stop_bits & UART_LCRH_STP2_MASK);

	if (!disable_rx) {
		ctl0 |= UART_CTL0_RXE_ENABLE;
	}

	regs->ctl0 = ctl0;
	regs->lcrh = lcrh;
}

/* Configure baud rate - implements same algorithm as DL_UART_configBaudRate */
static void uart_mspm0_configure_baudrate(mspm0_uart_regs *regs, uint32_t uart_clk,
					  uint32_t baudrate)
{
	uint32_t divisor;
	uint32_t hse_setting;

	/* Determine oversampling rate */
	if ((baudrate * 8U) > uart_clk) {
		/* 3x oversampling */
		hse_setting = UART_CTL0_HSE_OVS3;
		divisor = ((uart_clk * 64U) / (baudrate * 3U)) + (1U / 2U);
	} else if ((baudrate * 16U) > uart_clk) {
		/* 8x oversampling */
		hse_setting = UART_CTL0_HSE_OVS8;

		uint32_t adjusted_baud = baudrate / 2U;

		divisor = (((uart_clk * 8U) / adjusted_baud) + 1U) / 2U;
	} else {
		/* 16x oversampling (default) */
		hse_setting = UART_CTL0_HSE_OVS16;
		divisor = (((uart_clk * 8U) / baudrate) + 1U) / 2U;
	}

	/* Apply oversampling setting */
	regs->ctl0 = (regs->ctl0 & ~UART_CTL0_HSE_MASK) | hse_setting;

	/* Set integer and fractional parts */
	regs->ibrd = divisor >> 6U;   /* Integer part */
	regs->fbrd = divisor & 0x3FU; /* Fractional part */

	/* TRM "UART Operation" section:
	 * When updating the baud-rate divisor (IBRD or IFRD), the
	 * LCRH register must also be written to (any bit in LCRH can
	 * be written to for updating the baud-rate divisor).
	 */
	regs->lcrh = regs->lcrh;
}

static int uart_mspm0_poll_in(const struct device *dev, unsigned char *c)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct uart_mspm0_config *config = dev->config;
	mspm0_uart_regs *regs = config->regs;

	if (config->disable_rx) {
		return -ENOTSUP;
	}

	if ((regs->stat & UART_STAT_RXFE_MASK) != 0U) {
		return -1;
	}

	*c = (unsigned char)(regs->rxdata & 0xFFU);
	return 0;
}

static void uart_mspm0_poll_out(const struct device *dev, unsigned char c)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct uart_mspm0_config *config = dev->config;
	mspm0_uart_regs *regs = config->regs;
	unsigned int key;

	/* Skip the irq_lock()s below when in ISR context. */
	if (k_is_in_isr()) {
		while ((regs->stat & config->stat_txff_mask) != 0U) {
		}
		regs->txdata = (uint32_t)c;
		return;
	}

	/* Wait until TX FIFO has space, then write atomically.
	 *
	 * The check-and-write must be performed under an IRQ lock as without it
	 * a higher-priority context could preempt between the TXFF check and the
	 * TXDATA write, fill the TX FIFO, and cause this write to silently
	 * drop the byte.
	 */
	do {
		key = irq_lock();
		if ((regs->stat & config->stat_txff_mask) == 0U) {
			regs->txdata = (uint32_t)c;
			irq_unlock(key);
			return;
		}
		irq_unlock(key);
	} while (true);
}

static int uart_mspm0_install_configuration(const struct device *dev)
{
	const struct device *clk_dev = DEVICE_DT_GET(DT_NODELABEL(ckm));
	const struct uart_mspm0_config *config = dev->config;
	struct uart_mspm0_data *data = dev->data;
#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	uint32_t rx_thr = config->rx_fifo_threshold;
	uint32_t tx_thr = config->tx_fifo_threshold;
	uint32_t rx_level;
	uint32_t tx_level;
	const bool unicommuart = config->skip_power_on;
#endif
	uint32_t clock_rate;
	uint32_t uart_clk;
	int ret;

	/* Set clock source and divider */
	uart_mspm0_set_clock(config->regs, config->clk_sel, config->clk_div);

	/* Configure line control */
	uart_mspm0_configure_line(config->regs, data->uart_config.parity,
				  data->uart_config.word_length, data->uart_config.stop_bits,
				  data->uart_config.flow_control, config->disable_rx);

	/* Get source clock rate */
	ret = clock_control_get_rate(clk_dev, (struct mspm0_sys_clock *)config->clock_subsys,
				     &clock_rate);
	if (ret < 0) {
		return ret;
	}

	/* Calculate UART source clock */
	/* CLKDIV=0 means divide by 1, CLKDIV=1 means divide by 2, etc */
	uart_clk = clock_rate / (config->clk_div + 1U);

	/* Configure baud rate */
	uart_mspm0_configure_baudrate(config->regs, uart_clk, data->current_speed);

#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	/* Restore FIFO interrupt level select thresholds. These are also wiped
	 * when the peripheral is reset/re-initialised, so restore them here in
	 * addition to the init() path.
	 */
#ifdef CONFIG_UART_ASYNC_API
	/* DMA moves one byte per trigger, so trigger on a single FIFO entry */
	if (config->dma_rx.dev != NULL) {
		rx_thr = MSPM0_UART_RX_FIFO_LEVEL_ONE_ENTRY;
	}
	if (config->dma_tx.dev != NULL) {
		tx_thr = MSPM0_UART_TX_FIFO_LEVEL_ONE_ENTRY;
	}
#endif

	rx_level = uart_mspm0_rx_fifo_level[rx_thr];
	tx_level = uart_mspm0_tx_fifo_level[tx_thr];

	if (unicommuart) {
		if (rx_thr == MSPM0_UART_RX_FIFO_LEVEL_ONE_ENTRY) {
			rx_level = UART_IFLS_UNICOMM_RXIFLSEL_LVL_1_ENTRY;
		}
		if (tx_thr == MSPM0_UART_TX_FIFO_LEVEL_ONE_ENTRY) {
			tx_level = UART_IFLS_UNICOMM_TXIFLSEL_LVL_1_ENTRY;
		}
	}

	config->regs->ifls = (config->regs->ifls & ~UART_IFLS_RXIFLSEL_MASK) | rx_level;
	config->regs->ifls = (config->regs->ifls & ~UART_IFLS_TXIFLSEL_MASK) | tx_level;
	config->regs->ifls = (config->regs->ifls & ~UART_IFLS_RXTOSEL_MASK) |
			     UART_IFLS_RXTOSEL_HIGHEST_VAL; /* Highest possible RX timeout */
#endif /* CONFIG_UART_INTERRUPT_DRIVEN */

	return 0;
}

#ifdef CONFIG_UART_USE_RUNTIME_CONFIGURE

static const uint32_t uart_parity_to_mspm0[5] = {
	0,                                                               /* NONE */
	UART_LCRH_PEN_ENABLE | UART_LCRH_EPS_ODD,                        /* ODD */
	UART_LCRH_PEN_ENABLE | UART_LCRH_EPS_EVEN,                       /* EVEN */
	UART_LCRH_PEN_ENABLE | UART_LCRH_SPS_ENABLE | UART_LCRH_EPS_ODD, /* STICK_ONE */
	UART_LCRH_PEN_ENABLE | UART_LCRH_SPS_ENABLE | UART_LCRH_EPS_EVEN /* STICK_ZERO */
};

static const uint32_t uart_stop_bits_to_mspm0[4] = {
	UINT32_MAX,             /* 0.5 stop bits - not supported */
	UART_LCRH_STP2_DISABLE, /* 1 stop bit */
	UINT32_MAX,             /* 1.5 stop bits - not supported */
	UART_LCRH_STP2_ENABLE   /* 2 stop bits */
};

static const uint32_t uart_data_bits_to_mspm0[4] = {
	UART_LCRH_WLEN_DATABIT5, /* 5 bits */
	UART_LCRH_WLEN_DATABIT6, /* 6 bits */
	UART_LCRH_WLEN_DATABIT7, /* 7 bits */
	UART_LCRH_WLEN_DATABIT8  /* 8 bits */
};

static const uint32_t uart_flow_control_to_mspm0[2] = {
	UART_CTL0_RTSEN_DISABLE | UART_CTL0_CTSEN_DISABLE, /* NONE */
	UART_CTL0_RTSEN_ENABLE | UART_CTL0_CTSEN_ENABLE    /* RTS_CTS */
};

static int uart_mspm0_translate_in(const uint32_t value_array[], int value_array_length,
				   uint8_t uart_cfg_value, uint32_t *mspm0_cfg_value)
{
	if (uart_cfg_value >= value_array_length) {
		return -EINVAL;
	}

	if (value_array[uart_cfg_value] == UINT32_MAX) {
		return -ENOSYS;
	}

	*mspm0_cfg_value = value_array[uart_cfg_value];

	return 0;
}

static int uart_mspm0_translate_out(const uint32_t value_array[], int value_array_length,
				    uint32_t mspm0_cfg_value, uint8_t *uart_cfg_value)
{
	int idx;

	for (idx = 0; idx < value_array_length; idx++) {
		if (value_array[idx] == mspm0_cfg_value) {
			break;
		}
	}

	if (idx == value_array_length || value_array[idx] == UINT32_MAX) {
		return -EINVAL;
	}

	*uart_cfg_value = (uint8_t)idx;

	return 0;
}

static int uart_mspm0_configure(const struct device *dev, const struct uart_config *cfg)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct uart_mspm0_config *config = dev->config;
	struct uart_mspm0_data *data = dev->data;
	uint32_t value;
	int ret;

	UART_MSPM0_DISABLE(config->regs);

	data->current_speed = cfg->baudrate;

	ret = uart_mspm0_translate_in(uart_parity_to_mspm0, ARRAY_SIZE(uart_parity_to_mspm0),
				      cfg->parity, &value);
	if (ret != 0) {
		return ret;
	}

	data->uart_config.parity = value;

	ret = uart_mspm0_translate_in(uart_stop_bits_to_mspm0, ARRAY_SIZE(uart_stop_bits_to_mspm0),
				      cfg->stop_bits, &value);
	if (ret != 0) {
		return ret;
	}

	data->uart_config.stop_bits = value;

	ret = uart_mspm0_translate_in(uart_data_bits_to_mspm0, ARRAY_SIZE(uart_data_bits_to_mspm0),
				      cfg->data_bits, &value);
	if (ret != 0) {
		return ret;
	}

	data->uart_config.word_length = value;

	ret = uart_mspm0_translate_in(uart_flow_control_to_mspm0,
				      ARRAY_SIZE(uart_flow_control_to_mspm0), cfg->flow_ctrl,
				      &value);
	if (ret != 0) {
		return ret;
	}

	data->uart_config.flow_control = value;

	ret = uart_mspm0_install_configuration(dev);
	if (ret != 0) {
		return ret;
	}

	UART_MSPM0_ENABLE(config->regs);

	return 0;
}

static int uart_mspm0_config_get(const struct device *dev, struct uart_config *cfg)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct uart_mspm0_data *data = dev->data;
	int ret;

	cfg->baudrate = data->current_speed;

	ret = uart_mspm0_translate_out(uart_parity_to_mspm0, ARRAY_SIZE(uart_parity_to_mspm0),
				       data->uart_config.parity, &cfg->parity);
	if (ret != 0) {
		return ret;
	}

	ret = uart_mspm0_translate_out(uart_stop_bits_to_mspm0, ARRAY_SIZE(uart_stop_bits_to_mspm0),
				       data->uart_config.stop_bits, &cfg->stop_bits);
	if (ret != 0) {
		return ret;
	}

	ret = uart_mspm0_translate_out(uart_data_bits_to_mspm0, ARRAY_SIZE(uart_data_bits_to_mspm0),
				       data->uart_config.word_length, &cfg->data_bits);
	if (ret != 0) {
		return ret;
	}

	ret = uart_mspm0_translate_out(uart_flow_control_to_mspm0,
				       ARRAY_SIZE(uart_flow_control_to_mspm0),
				       data->uart_config.flow_control, &cfg->flow_ctrl);
	if (ret != 0) {
		return ret;
	}

	return 0;
}
#endif /* CONFIG_UART_USE_RUNTIME_CONFIGURE */

#ifdef CONFIG_UART_INTERRUPT_DRIVEN
static int uart_mspm0_err_check(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct uart_mspm0_data *data = dev->data;

	switch (data->pending_interrupt) {
	case UART_CPU_INT_IIDX_STAT_BEFG: /* Break error */
		return UART_BREAK;
	case UART_CPU_INT_IIDX_STAT_FEFG: /* Framing error */
		return UART_ERROR_FRAMING;
	default:
		return 0;
	}
}

#define UART_MSPM0_TX_INTERRUPTS (UART_CPU_INT_IMASK_TXINT_SET | UART_CPU_INT_IMASK_EOT_SET)
#define UART_MSPM0_RX_INTERRUPTS (UART_CPU_INT_IMASK_RXINT_SET | UART_CPU_INT_IMASK_RTOUT_SET)

static int uart_mspm0_fifo_fill(const struct device *dev, const uint8_t *tx_data, int size)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct uart_mspm0_config *config = dev->config;
	int count = 0;

	while (count < size && ((config->regs->stat & config->stat_txff_mask) == 0)) {
		config->regs->txdata = tx_data[count];
		count++;
	}

	return count;
}

static int uart_mspm0_fifo_read(const struct device *dev, uint8_t *rx_data, const int size)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct uart_mspm0_config *config = dev->config;
	int count = 0;

	if (config->disable_rx) {
		return -ENOTSUP;
	}

	while (count < size && ((config->regs->stat & UART_STAT_RXFE_MASK) == 0)) {
		rx_data[count] = (uint8_t)(config->regs->rxdata & 0xFF);
		count++;
	}

	return count;
}

static void uart_mspm0_irq_tx_enable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct uart_mspm0_config *config = dev->config;

	config->regs->cpu_int.imask |= UART_MSPM0_TX_INTERRUPTS;

	/* If the TX FIFO is already empty (below the LVL_EMPTY threshold) the
	 * TXIFG flag may have been cleared by a prior IIDX read without a new
	 * FIFO-drain edge occurring. Force the interrupt pending via ISET so
	 * that the ISR fires immediately rather than waiting for the next byte
	 * to drain through the shift register.
	 */
	if ((config->regs->stat & config->stat_txfe_mask) != 0U) {
		config->regs->cpu_int.iset = UART_CPU_INT_ISET_TXINT_SET;
	}
}

static void uart_mspm0_irq_tx_disable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct uart_mspm0_config *config = dev->config;

	config->regs->cpu_int.imask &= ~UART_MSPM0_TX_INTERRUPTS;
}

static int uart_mspm0_irq_tx_ready(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct uart_mspm0_config *config = dev->config;
	uint32_t imask = config->regs->cpu_int.imask;

	return ((imask & UART_MSPM0_TX_INTERRUPTS) != 0U) &&
	       ((config->regs->stat & config->stat_txff_mask) == 0U);
}

static void uart_mspm0_irq_rx_enable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct uart_mspm0_config *config = dev->config;

	config->regs->cpu_int.imask |= UART_MSPM0_RX_INTERRUPTS;

	/* If the RX FIFO already contains data the RXIFG flag may have been
	 * cleared by a prior IIDX read while the interrupt was masked, without
	 * a new FIFO-fill edge occurring to re-assert it.  Force the interrupt
	 * pending via ISET so the ISR fires immediately to drain any bytes that
	 * accumulated while RX interrupts were disabled.
	 */
	if ((config->regs->stat & UART_STAT_RXFE_MASK) == 0U) {
		config->regs->cpu_int.iset = UART_CPU_INT_ISET_RXINT_SET;
	}
}

static void uart_mspm0_irq_rx_disable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct uart_mspm0_config *config = dev->config;

	config->regs->cpu_int.imask &= ~UART_MSPM0_RX_INTERRUPTS;
}

static int uart_mspm0_irq_tx_complete(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct uart_mspm0_config *config = dev->config;

	return ((config->regs->stat & config->stat_txfe_mask) != 0) ? 1 : 0;
}

static int uart_mspm0_irq_rx_ready(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct uart_mspm0_config *config = dev->config;
	uint32_t imask = config->regs->cpu_int.imask;

	/* Level triggered on the live RX FIFO state, see uart_mspm0_irq_tx_ready(). */
	return ((imask & UART_MSPM0_RX_INTERRUPTS) != 0U) &&
	       ((config->regs->stat & UART_STAT_RXFE_MASK) == 0U);
}

static int uart_mspm0_irq_is_pending(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	return uart_mspm0_irq_rx_ready(dev) || uart_mspm0_irq_tx_ready(dev);
}

static void uart_mspm0_irq_update(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct uart_mspm0_data *data = dev->data;
	const struct uart_mspm0_config *config = dev->config;

	data->pending_interrupt = config->regs->cpu_int.iidx;
}

static void uart_mspm0_irq_callback_set(const struct device *dev, uart_irq_callback_user_data_t cb,
					void *cb_data)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct uart_mspm0_data *const dev_data = dev->data;
	unsigned int key = irq_lock();

	/* Set callback function and data */
	dev_data->cb = cb;
	dev_data->cb_data = cb_data;

#if defined(CONFIG_UART_ASYNC_API) && defined(CONFIG_UART_EXCLUSIVE_API_CALLBACKS)
	dev_data->async.cb = NULL;
	dev_data->async.cb_data = NULL;
#endif
	irq_unlock(key);
}

#define UART_MSPM0_ERROR_INTERRUPTS (UART_CPU_INT_IMASK_BRKERR_SET | UART_CPU_INT_IMASK_FRMERR_SET)

static void uart_mspm0_irq_error_enable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct uart_mspm0_config *config = dev->config;

	config->regs->cpu_int.imask |= UART_MSPM0_ERROR_INTERRUPTS;
}

static void uart_mspm0_irq_error_disable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct uart_mspm0_config *config = dev->config;

	config->regs->cpu_int.imask &= ~UART_MSPM0_ERROR_INTERRUPTS;
}

#ifdef CONFIG_UART_ASYNC_API
static void uart_mspm0_async_isr(const struct device *dev);
#endif

static void uart_mspm0_isr(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct uart_mspm0_data *const dev_data = dev->data;

#ifdef CONFIG_UART_ASYNC_API
	uart_mspm0_async_isr(dev);
#endif

	/* Perform callback if defined */
	if (dev_data->cb) {
		dev_data->cb(dev, dev_data->cb_data);
	}
}
#endif /* CONFIG_UART_INTERRUPT_DRIVEN */

#ifdef CONFIG_UART_ASYNC_API
/* see uart_mspm0_async_rx_timeout() */
#define UART_MSPM0_RX_POLLS_PER_TIMEOUT 16
#define UART_MSPM0_RX_MIN_POLL_US       500

static inline uint32_t uart_mspm0_rx_poll_ticks(int32_t timeout)
{
	return MAX(k_us_to_ticks_ceil32(timeout) / UART_MSPM0_RX_POLLS_PER_TIMEOUT,
		   k_us_to_ticks_ceil32(UART_MSPM0_RX_MIN_POLL_US));
}

static void uart_mspm0_async_notify(const struct device *dev, struct uart_event *evt)
{
	struct uart_mspm0_data *data = dev->data;

	if (data->async.cb != NULL) {
		data->async.cb(dev, evt, data->async.cb_data);
	}
}

static int uart_mspm0_dma_pending(const struct uart_mspm0_dma *dma, size_t *pending)
{
	struct dma_status stat = {0};
	int ret;

	ret = dma_get_status(dma->dev, dma->channel, &stat);
	if (ret < 0) {
		return ret;
	}

	*pending = stat.pending_length;

	return 0;
}

/* Bytes the RX DMA has moved into the current buffer, nothing new if the status is unavailable */
static size_t uart_mspm0_rx_received(const struct device *dev)
{
	const struct uart_mspm0_config *config = dev->config;
	struct uart_mspm0_data *data = dev->data;
	size_t len = data->async.rx_len;
	size_t pending;

	if (uart_mspm0_dma_pending(&config->dma_rx, &pending) < 0) {
		return data->async.rx_reported;
	}

	return len - MIN(pending, len);
}

static int uart_mspm0_dma_start(const struct device *dev, const struct uart_mspm0_dma *dma,
				enum dma_channel_direction dir, uint32_t src, uint32_t dst,
				size_t len, dma_callback_t cb)
{
	struct dma_block_config blk = {
		.source_address = src,
		.dest_address = dst,
		.block_size = len,
		.source_addr_adj = dir == MEMORY_TO_PERIPHERAL ? DMA_ADDR_ADJ_INCREMENT
							       : DMA_ADDR_ADJ_NO_CHANGE,
		.dest_addr_adj = dir == MEMORY_TO_PERIPHERAL ? DMA_ADDR_ADJ_NO_CHANGE
							     : DMA_ADDR_ADJ_INCREMENT,
	};
	struct dma_config cfg = {
		.channel_direction = dir,
		.source_data_size = 1,
		.dest_data_size = 1,
		.block_count = 1,
		.head_block = &blk,
		.dma_slot = dma->slot,
		.dma_callback = cb,
		.user_data = (void *)dev,
	};
	int ret;

	ret = dma_config(dma->dev, dma->channel, &cfg);
	if (ret < 0) {
		return ret;
	}

	return dma_start(dma->dev, dma->channel);
}

static void uart_mspm0_async_tx_finish(const struct device *dev, enum uart_event_type type,
				       size_t sent)
{
	struct uart_mspm0_data *data = dev->data;
	const struct uart_mspm0_config *config = dev->config;
	struct uart_event evt = {
		.type = type,
		.data.tx.buf = data->async.tx_buf,
		.data.tx.len = sent,
	};

	if (data->async.tx_buf == NULL) {
		return;
	}

	config->regs->dma_trig_tx_imask = 0U;
	config->regs->cpu_int.imask &= ~UART_CPU_INT_IMASK_EOT_SET;
	k_work_cancel_delayable(&data->async.tx_timeout);
	data->async.tx_buf = NULL;
	uart_mspm0_async_notify(dev, &evt);
}

static int uart_mspm0_tx_abort(const struct device *dev)
{
	const struct uart_mspm0_config *config = dev->config;
	struct uart_mspm0_data *data = dev->data;
	unsigned int key = irq_lock();
	size_t len = data->async.tx_len;
	size_t pending = len;

	if (data->async.tx_buf == NULL) {
		irq_unlock(key);
		return -EFAULT;
	}

	(void)dma_stop(config->dma_tx.dev, config->dma_tx.channel);
	/* if the progress is unknown, report that nothing was sent */
	(void)uart_mspm0_dma_pending(&config->dma_tx, &pending);

	uart_mspm0_async_tx_finish(dev, UART_TX_ABORTED, len - MIN(pending, len));
	irq_unlock(key);

	return 0;
}

static void uart_mspm0_dma_tx_cb(const struct device *dma_dev, void *user_data, uint32_t channel,
				 int status)
{
	const struct device *dev = user_data;
	const struct uart_mspm0_config *config = dev->config;
	struct uart_mspm0_data *data = dev->data;

	ARG_UNUSED(dma_dev);
	ARG_UNUSED(channel);

	if (data->async.tx_buf == NULL) {
		return;
	}

	if (status < 0) {
		(void)uart_mspm0_tx_abort(dev);
		return;
	}

	/* enable end of transmission */
	config->regs->cpu_int.imask |= UART_CPU_INT_IMASK_EOT_SET;
}

static void uart_mspm0_async_rx_ltout(const struct device *dev);

static void uart_mspm0_async_isr(const struct device *dev)
{
	const struct uart_mspm0_config *config = dev->config;
	struct uart_mspm0_data *data = dev->data;

	if (config->skip_power_on &&
	    (config->regs->cpu_int.mis & UART_CPU_INT_IMASK_LTOUT_SET) != 0U) {
		uart_mspm0_async_rx_ltout(dev);
	}

	/* check for end of transmission */
	if (data->async.tx_buf != NULL &&
	    (config->regs->cpu_int.mis & UART_CPU_INT_IMASK_EOT_SET) != 0U) {
		uart_mspm0_async_tx_finish(dev, UART_TX_DONE, data->async.tx_len);
	}
}

static void uart_mspm0_async_tx_timeout(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct uart_mspm0_async *async = CONTAINER_OF(dwork, struct uart_mspm0_async, tx_timeout);
	const struct device *dev = async->uart_dev;
	unsigned int key = irq_lock();
	uint32_t id = async->tx_id;

	/*
	 * tx_finish() cancels this work non-synchronously: if the EOT ISR
	 * preempts this worker just before the abort, the UART_TX_DONE
	 * callback can start a new transfer, and when this worker resumes it
	 * must not abort that new transfer. Only abort if the transfer the
	 * timeout was armed for is still the active one.
	 */
	if (async->tx_buf != NULL && id == async->tx_id) {
		irq_unlock(key);
		(void)uart_mspm0_tx_abort(dev);
		return;
	}

	irq_unlock(key);
}

static int uart_mspm0_callback_set(const struct device *dev, uart_callback_t callback,
				   void *user_data)
{
	const struct uart_mspm0_config *config = dev->config;
	struct uart_mspm0_data *data = dev->data;
	unsigned int key;

	if (config->dma_tx.dev == NULL && config->dma_rx.dev == NULL) {
		return -ENOSYS;
	}

	key = irq_lock();
	data->async.cb = callback;
	data->async.cb_data = user_data;

#if defined(CONFIG_UART_INTERRUPT_DRIVEN) && defined(CONFIG_UART_EXCLUSIVE_API_CALLBACKS)
	data->cb = NULL;
	data->cb_data = NULL;
#endif
	irq_unlock(key);

	return 0;
}

static int uart_mspm0_tx(const struct device *dev, const uint8_t *buf, size_t len, int32_t timeout)
{
	const struct uart_mspm0_config *config = dev->config;
	struct uart_mspm0_data *data = dev->data;
	unsigned int key;
	int ret;

	if (config->dma_tx.dev == NULL) {
		return -ENOTSUP;
	}

	if (len == 0U || len > UINT16_MAX) {
		return -EINVAL;
	}

	key = irq_lock();
	if (data->async.tx_buf != NULL) {
		irq_unlock(key);
		return -EBUSY;
	}
	data->async.tx_buf = buf;
	data->async.tx_len = len;
	data->async.tx_id++;

	/* clear stale end of transmission */
	config->regs->cpu_int.iclr = UART_CPU_INT_IMASK_EOT_SET;

	ret = uart_mspm0_dma_start(dev, &config->dma_tx, MEMORY_TO_PERIPHERAL, (uintptr_t)buf,
				   (uintptr_t)&config->regs->txdata, len, uart_mspm0_dma_tx_cb);
	if (ret < 0) {
		data->async.tx_buf = NULL;
		irq_unlock(key);
		return ret;
	}

	/* set dma trigger */
	config->regs->dma_trig_tx_imask = UART_CPU_INT_IMASK_TXINT_SET;

	/* the timeout only applies when waiting on CTS */
	if (timeout != SYS_FOREVER_US && (data->uart_config.flow_control & UART_CTL0_CTSEN_MASK)) {
		k_work_reschedule(&data->async.tx_timeout, K_USEC(timeout));
	}

	/*
	 * Keep the lock until DMA setup, trigger enablement and timeout
	 * scheduling are done: otherwise an ISR could call tx_abort() and
	 * release the buffer before DMA is started from it, and a short
	 * transfer could complete before its timeout was armed, leaving a
	 * stale timeout that aborts a later transfer.
	 */
	irq_unlock(key);

	return 0;
}

/* report new bytes received */
static void uart_mspm0_async_rx_report(const struct device *dev, size_t received)
{
	struct uart_mspm0_data *data = dev->data;
	struct uart_mspm0_async *async = &data->async;
	struct uart_event evt;

	if (received <= async->rx_reported) {
		return;
	}

	evt.type = UART_RX_RDY;
	evt.data.rx.buf = async->rx_buf;
	evt.data.rx.offset = async->rx_reported;
	evt.data.rx.len = received - async->rx_reported;
	async->rx_reported = received;
	uart_mspm0_async_notify(dev, &evt);
}

static void uart_mspm0_async_rx_event(const struct device *dev, enum uart_event_type type,
				      uint8_t *buf)
{
	struct uart_event evt = {
		.type = type,
		.data.rx_buf.buf = buf,
	};

	uart_mspm0_async_notify(dev, &evt);
}

/*
 * stop rx, report arrived bytes, notify UART_RX_STOPPED if reason is not 0,
 * release buffers, and notify UART_RX_DISABLED
 */
static void uart_mspm0_async_rx_stop(const struct device *dev, bool query,
				     enum uart_rx_stop_reason reason)
{
	const struct uart_mspm0_config *config = dev->config;
	struct uart_mspm0_data *data = dev->data;
	struct uart_mspm0_async *async = &data->async;
	uint8_t *next = async->rx_next_buf;
	uint8_t *done = async->rx_buf;
	size_t received = 0U;

	/* reject nested teardown */
	if (async->rx_stopping) {
		return;
	}
	async->rx_stopping = true;

	config->regs->dma_trig_rx_imask = 0U;
	config->regs->cpu_int.imask &= ~UART_CPU_INT_IMASK_LTOUT_SET;
	k_work_cancel_delayable(&async->rx_timeout_work);
	(void)dma_stop(config->dma_rx.dev, config->dma_rx.channel);

	if (query) {
		received = uart_mspm0_rx_received(dev);
	}

	uart_mspm0_async_rx_report(dev, received);

	if (reason != 0) {
		struct uart_event evt = {
			.type = UART_RX_STOPPED,
			.data.rx_stop = {
				.reason = reason,
				.data = {
					.buf = done,
					.offset = async->rx_reported,
					.len = 0U,
				},
			},
		};

		uart_mspm0_async_notify(dev, &evt);
	}

	async->rx_next_buf = NULL;
	uart_mspm0_async_rx_event(dev, UART_RX_BUF_RELEASED, done);

	if (next != NULL) {
		uart_mspm0_async_rx_event(dev, UART_RX_BUF_RELEASED, next);
	}

	async->rx_buf = NULL;
	async->rx_stopping = false;
	uart_mspm0_async_rx_event(dev, UART_RX_DISABLED, NULL);
}

static int uart_mspm0_rx_disable(const struct device *dev)
{
	struct uart_mspm0_data *data = dev->data;
	unsigned int key = irq_lock();

	if (data->async.rx_buf == NULL) {
		irq_unlock(key);
		return -EFAULT;
	}

	uart_mspm0_async_rx_stop(dev, true, 0);
	irq_unlock(key);

	return 0;
}

static void uart_mspm0_dma_rx_cb(const struct device *dma_dev, void *user_data, uint32_t channel,
				 int status)
{
	const struct device *dev = user_data;
	const struct uart_mspm0_config *config = dev->config;
	struct uart_mspm0_data *data = dev->data;
	struct uart_mspm0_async *async = &data->async;
	uint8_t *done = async->rx_buf;
	int ret = 0;

	ARG_UNUSED(dma_dev);
	ARG_UNUSED(channel);

	if (done == NULL) {
		return;
	}

	/* a DMA error is reported as lost data since there is no dedicated reason */
	if (status < 0) {
		uart_mspm0_async_rx_stop(dev, true, UART_ERROR_OVERRUN);
		return;
	}

	/* this buffer was the last one so return */
	if (async->rx_next_buf == NULL) {
		uart_mspm0_async_rx_stop(dev, true, 0);
		return;
	}

  /* report current received buffer */
	uart_mspm0_async_rx_report(dev, async->rx_len);

	async->rx_buf = async->rx_next_buf;
	async->rx_len = async->rx_next_len;
	async->rx_next_buf = NULL;
	async->rx_reported = 0U;
	async->rx_last_seen = 0U;

	ret = uart_mspm0_dma_start(dev, &config->dma_rx, PERIPHERAL_TO_MEMORY,
				   (uintptr_t)&config->regs->rxdata, (uintptr_t)async->rx_buf,
				   async->rx_len, uart_mspm0_dma_rx_cb);
	if (ret < 0) {
		uart_mspm0_async_rx_event(dev, UART_RX_BUF_RELEASED, done);
		uart_mspm0_async_rx_stop(dev, false, 0);
		return;
	}

	uart_mspm0_async_rx_event(dev, UART_RX_BUF_RELEASED, done);
	uart_mspm0_async_rx_event(dev, UART_RX_BUF_REQUEST, NULL);
}

static int uart_mspm0_rx_enable(const struct device *dev, uint8_t *buf, size_t len,
				int32_t timeout)
{
	const struct uart_mspm0_config *config = dev->config;
	struct uart_mspm0_data *data = dev->data;
	struct uart_mspm0_async *async = &data->async;
	int ret;

	if (config->dma_rx.dev == NULL) {
		return -ENOTSUP;
	}

	if (len == 0U || len > UINT16_MAX) {
		return -EINVAL;
	}

	if (async->rx_buf != NULL) {
		return -EBUSY;
	}

	async->rx_buf = buf;
	async->rx_len = len;
	async->rx_reported = 0U;
	async->rx_last_seen = 0U;
	async->rx_next_buf = NULL;
	async->rx_timeout = timeout;

	/* drain FIFO */
	while ((config->regs->stat & UART_STAT_RXFE_MASK) == 0U) {
		(void)config->regs->rxdata;
	}

	ret = uart_mspm0_dma_start(dev, &config->dma_rx, PERIPHERAL_TO_MEMORY,
				   (uintptr_t)&config->regs->rxdata, (uintptr_t)buf, len,
				   uart_mspm0_dma_rx_cb);
	if (ret < 0) {
		async->rx_buf = NULL;
		return ret;
	}

	config->regs->dma_trig_rx_imask = UART_CPU_INT_IMASK_RXINT_SET;

	if (timeout != SYS_FOREVER_US) {
		if (config->skip_power_on) {
			/* The line timeout does not depend on the FIFO, so it works with the DMA */
			config->regs->cpu_int.iclr = UART_CPU_INT_IMASK_LTOUT_SET;
			config->regs->cpu_int.imask |= UART_CPU_INT_IMASK_LTOUT_SET;
		} else {
			k_work_reschedule(&async->rx_timeout_work,
					  K_TICKS(uart_mspm0_rx_poll_ticks(timeout)));
		}
	}

	uart_mspm0_async_rx_event(dev, UART_RX_BUF_REQUEST, NULL);

	return 0;
}

static int uart_mspm0_rx_buf_rsp(const struct device *dev, uint8_t *buf, size_t len)
{
	struct uart_mspm0_data *data = dev->data;
	unsigned int key;
	int ret = 0;

	if (len == 0U || len > UINT16_MAX) {
		return -EINVAL;
	}

	key = irq_lock();
	if (data->async.rx_buf == NULL || data->async.rx_stopping) {
		ret = -EACCES;
	} else if (data->async.rx_next_buf != NULL) {
		ret = -EBUSY;
	} else {
		data->async.rx_next_buf = buf;
		data->async.rx_next_len = len;
	}
	irq_unlock(key);

	return ret;
}

/*
 * DMA drains RX FIFO, so the receive timeout is never fired because FIFO is always empty. UNICOMM
 * UARTs however, raise a line timeout after a certain period, no matter what the FIFO holds. This
 * is a CPU interrupt.
 */
static void uart_mspm0_async_rx_ltout(const struct device *dev)
{
	const struct uart_mspm0_config *config = dev->config;
	struct uart_mspm0_data *data = dev->data;
	struct uart_mspm0_async *async = &data->async;
	unsigned int key = irq_lock();
	size_t received = uart_mspm0_rx_received(dev);

	config->regs->cpu_int.iclr = UART_CPU_INT_IMASK_LTOUT_SET;

	if (async->rx_buf != NULL && received > async->rx_reported) {
		if (async->rx_timeout == 0) {
			uart_mspm0_async_rx_report(dev, received);
		} else {
			async->rx_last_seen = received;
			k_work_reschedule(&async->rx_timeout_work, K_USEC(async->rx_timeout));
		}
	}

	irq_unlock(key);
}

/*
 * UNICOMM UART has an idle interrupt for RX, so use that for such UARTs to report received bytes.
 * However for non-UNICOMM, we need to poll DMA N times per timeout period. Once no new bytes are
 * received for an entire timeout period, report the received bytes so far.
 */
static void uart_mspm0_async_rx_timeout(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct uart_mspm0_async *async = CONTAINER_OF(dwork, struct uart_mspm0_async,
						      rx_timeout_work);
	const struct device *dev = async->uart_dev;
	const struct uart_mspm0_config *config = dev->config;
	unsigned int key = irq_lock();
	size_t received = uart_mspm0_rx_received(dev);

	if (async->rx_buf != NULL && config->skip_power_on) {
		/* UNICOMM only - line is idle */
		if (received == async->rx_last_seen) {
			uart_mspm0_async_rx_report(dev, received);
		}
	} else if (async->rx_buf != NULL) {
		/* Non-UNICOMM polling */
		uint32_t poll = uart_mspm0_rx_poll_ticks(async->rx_timeout);
		uint32_t now = (uint32_t)k_uptime_ticks();

		if (received != async->rx_last_seen) {
			async->rx_last_seen = received;
			async->rx_last_change = now;
		} else if (received > async->rx_reported &&
			   now - async->rx_last_change + poll >=
				   k_us_to_ticks_ceil32(async->rx_timeout)) {
			uart_mspm0_async_rx_report(dev, received);
		}

		k_work_reschedule(&async->rx_timeout_work, K_TICKS(poll));
	}

	irq_unlock(key);
}

static int uart_mspm0_async_init(const struct device *dev)
{
	const struct uart_mspm0_config *config = dev->config;
	struct uart_mspm0_data *data = dev->data;
	const struct uart_mspm0_dma *dmas[] = {&config->dma_tx, &config->dma_rx};
	uint32_t channel;
	int rv = 0;

	data->async.uart_dev = dev;
	k_work_init_delayable(&data->async.tx_timeout, uart_mspm0_async_tx_timeout);
	k_work_init_delayable(&data->async.rx_timeout_work, uart_mspm0_async_rx_timeout);

	for (size_t i = 0; i < ARRAY_SIZE(dmas); i++) {
		if (dmas[i]->dev == NULL) {
			continue;
		}

		if (!device_is_ready(dmas[i]->dev)) {
			return -ENODEV;
		}

		channel = dmas[i]->channel;
		rv = dma_request_channel(dmas[i]->dev, &channel);
		if (rv < 0) {
			return rv;
		}
	}

	return 0;
}
#endif /* CONFIG_UART_ASYNC_API */

static int uart_mspm0_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct uart_mspm0_config *config = dev->config;
	int ret;

	if (config->skip_power_on == false) {
		/* Reset power */
		UART_MSPM0_RESET(config->regs);
		UART_MSPM0_ENABLE_POWER(config->regs);
		msp_delay_peripheral_startup();
	}

	/* Init UART pins */
	ret = pinctrl_apply_state(config->pinctrl, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		return ret;
	}

	/* install_configuration() sets FEN and IFLS; just register the IRQ handler */
	ret = uart_mspm0_install_configuration(dev);
	if (ret != 0) {
		return ret;
	}

#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	config->irq_config_func(dev);
#endif /* CONFIG_UART_INTERRUPT_DRIVEN */

#ifdef CONFIG_UART_ASYNC_API
	ret = uart_mspm0_async_init(dev);
	if (ret != 0) {
		return ret;
	}
#endif

	/* Enable UART */
	UART_MSPM0_ENABLE(config->regs);

	return 0;
}

static DEVICE_API(uart, uart_mspm0_driver_api) = {
	.poll_in = uart_mspm0_poll_in,
	.poll_out = uart_mspm0_poll_out,
#ifdef CONFIG_UART_USE_RUNTIME_CONFIGURE
	.configure = uart_mspm0_configure,
	.config_get = uart_mspm0_config_get,
#endif /* CONFIG_UART_USE_RUNTIME_CONFIGURE */
#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	.err_check = uart_mspm0_err_check,
	.fifo_fill = uart_mspm0_fifo_fill,
	.fifo_read = uart_mspm0_fifo_read,
	.irq_tx_enable = uart_mspm0_irq_tx_enable,
	.irq_tx_disable = uart_mspm0_irq_tx_disable,
	.irq_tx_ready = uart_mspm0_irq_tx_ready,
	.irq_rx_enable = uart_mspm0_irq_rx_enable,
	.irq_rx_disable = uart_mspm0_irq_rx_disable,
	.irq_tx_complete = uart_mspm0_irq_tx_complete,
	.irq_rx_ready = uart_mspm0_irq_rx_ready,
	.irq_is_pending = uart_mspm0_irq_is_pending,
	.irq_update = uart_mspm0_irq_update,
	.irq_callback_set = uart_mspm0_irq_callback_set,
	.irq_err_enable = uart_mspm0_irq_error_enable,
	.irq_err_disable = uart_mspm0_irq_error_disable,
#endif /* CONFIG_UART_INTERRUPT_DRIVEN */
#ifdef CONFIG_UART_ASYNC_API
	.callback_set = uart_mspm0_callback_set,
	.tx = uart_mspm0_tx,
	.tx_abort = uart_mspm0_tx_abort,
	.rx_enable = uart_mspm0_rx_enable,
	.rx_buf_rsp = uart_mspm0_rx_buf_rsp,
	.rx_disable = uart_mspm0_rx_disable,
#endif /* CONFIG_UART_ASYNC_API */
};

#ifdef CONFIG_UART_INTERRUPT_DRIVEN
#define MSP_UART_IRQ_DEFINE(node_id)                                                               \
	static void uart_mspm0_##node_id##_irq_register(const struct device *dev)                  \
	{                                                                                          \
		IRQ_CONNECT(DT_IRQN(node_id), DT_IRQ(node_id, priority), uart_mspm0_isr,           \
			    DEVICE_DT_GET(node_id), 0);                                            \
		irq_enable(DT_IRQN(node_id));                                                      \
	}
#else
#define MSP_UART_IRQ_DEFINE(node_id)
#endif /* CONFIG_UART_INTERRUPT_DRIVEN */

#define MSPM0_UART_DMA_INIT(node_id, dir)                                                       \
	COND_CODE_1(DT_DMAS_HAS_NAME(node_id, dir),                                             \
		({                                                                              \
			.dev = DEVICE_DT_GET(DT_DMAS_CTLR_BY_NAME(node_id, dir)),               \
			.channel = DT_DMAS_CELL_BY_NAME(node_id, dir, channel),                 \
			.slot = DT_DMAS_CELL_BY_NAME(node_id, dir, trigger),                    \
		}),                                                                             \
		({ 0 }))

#define MSPM0_CLK_DIV_REG(node_id) (DT_PROP(node_id, clk_div) - 1)

/* Instantiated per node (not per instance) so that both compatibles share one macro */
#define MSPM0_UART_INIT_FN(node_id, is_unicomm)                                                 \
                                                                                                \
	PINCTRL_DT_DEFINE(node_id);                                                             \
                                                                                                \
	static const struct mspm0_sys_clock mspm0_uart_sys_clock_##node_id = {                  \
		.clk = DT_CLOCKS_CELL(node_id, clk)};                                           \
                                                                                                \
	MSP_UART_IRQ_DEFINE(node_id);                                                           \
                                                                                                \
	static const struct uart_mspm0_config uart_mspm0_cfg_##node_id = {                      \
		.regs = (mspm0_uart_regs *)(DT_REG_ADDR(node_id) - MSPM0_UART_REGS_OFFSET),     \
		.pinctrl = PINCTRL_DT_DEV_CONFIG_GET(node_id),                                  \
		.clock_subsys = &mspm0_uart_sys_clock_##node_id,                                \
		.clk_sel = MSPM0_CLOCK_PERIPH_REG_MASK(DT_CLOCKS_CELL(node_id, clk)),           \
		.clk_div = MSPM0_CLK_DIV_REG(node_id),                                          \
		.disable_rx = DT_PROP(node_id, disable_rx),                                     \
		.stat_txff_mask = (is_unicomm) ? UART_STAT_UNICOMM_TXFF_MASK                    \
					       : UART_STAT_TXFF_MASK,                           \
		.stat_txfe_mask = (is_unicomm) ? UART_STAT_UNICOMM_TXFE_MASK                    \
					       : UART_STAT_TXFE_MASK,                           \
		.skip_power_on = (is_unicomm),                                                  \
		IF_ENABLED(CONFIG_UART_ASYNC_API,                                               \
			   (.dma_tx = MSPM0_UART_DMA_INIT(node_id, tx),                         \
			    .dma_rx = MSPM0_UART_DMA_INIT(node_id, rx),))                       \
		IF_ENABLED(CONFIG_UART_INTERRUPT_DRIVEN,                                        \
			   (.irq_config_func = uart_mspm0_##node_id##_irq_register,))           \
		IF_ENABLED(CONFIG_UART_INTERRUPT_DRIVEN,                                        \
			   (.rx_fifo_threshold = DT_PROP(node_id, rx_fifo_threshold),))         \
		IF_ENABLED(CONFIG_UART_INTERRUPT_DRIVEN,                                        \
			   (.tx_fifo_threshold = DT_PROP(node_id, tx_fifo_threshold),))         \
		};                                                                              \
                                                                                                \
	static struct uart_mspm0_data uart_mspm0_data_##node_id = {                             \
		.current_speed = DT_PROP(node_id, current_speed),                               \
		.uart_config = {                                                                \
				.parity = 0,                                                    \
				.word_length = UART_LCRH_WLEN_DATABIT8,                         \
				.stop_bits = UART_LCRH_STP2_DISABLE,                            \
				.flow_control = (DT_PROP(node_id, hw_flow_control)              \
							? (UART_CTL0_RTSEN_ENABLE |             \
							   UART_CTL0_CTSEN_ENABLE)              \
							: (UART_CTL0_RTSEN_DISABLE |            \
							   UART_CTL0_CTSEN_DISABLE)),           \
			},                                                                      \
	};                                                                                      \
                                                                                                \
	DEVICE_DT_DEFINE(node_id, uart_mspm0_init, NULL, &uart_mspm0_data_##node_id,            \
			 &uart_mspm0_cfg_##node_id, PRE_KERNEL_1,                               \
			 CONFIG_SERIAL_INIT_PRIORITY, &uart_mspm0_driver_api);

DT_FOREACH_STATUS_OKAY_VARGS(ti_mspm0_uart, MSPM0_UART_INIT_FN, false)
DT_FOREACH_STATUS_OKAY_VARGS(ti_unicomm_uart, MSPM0_UART_INIT_FN, true)
