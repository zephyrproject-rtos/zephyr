/*
 * Copyright (c) 2026 Renesas Electronics Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT renesas_rx_uart_sci_b

#include <r_sci_b_uart.h>
#include <soc.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>

#ifdef CONFIG_UART_INTERRUPT_DRIVEN
#include <zephyr/drivers/interrupt_controller/intc_renesas_rx_icum_grp_irq.h>
#include <zephyr/irq.h>
#endif

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(renesas_rx_uart_sci_b, CONFIG_UART_LOG_LEVEL);

struct uart_renesas_rx_sci_b_config {
	const struct pinctrl_dev_config *pcfg;
	const struct device *clock_dev;
	struct clock_control_rx_subsys_cfg clock_subsys;
	/* clang-format off */
	R_SCI_B0_Type * const regs;
	/* clang-format on */
#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	/* Group interrupt controller and factor of the transmit end interrupt (TEI) */
	const struct device *tei_ctrl;
	uint8_t tei_num;
	/* Group interrupt controller and factor of the error interrupt (ERI) */
	const struct device *eri_ctrl;
	uint8_t eri_num;
#endif
};

struct uart_renesas_rx_sci_b_data {
	const struct device *dev;
	struct st_sci_b_uart_instance_ctrl sci;
	struct uart_config uart_config;
	struct st_uart_cfg fsp_config;
	struct st_sci_b_uart_extended_cfg fsp_config_extend;
	struct st_sci_b_baud_setting_t fsp_baud_setting;
#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	uart_irq_callback_user_data_t user_cb;
	void *user_data;
	uint32_t sci_status;
#endif
};

static int uart_renesas_rx_sci_b_err_check(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct uart_renesas_rx_sci_b_config *cfg = dev->config;

	const uint32_t status = cfg->regs->SSR;
	int errors = 0;

	if ((status & R_SCI_B0_SSR_ORER_Msk) != 0) {
		errors |= UART_ERROR_OVERRUN;
	}
	if ((status & R_SCI_B0_SSR_APER_Msk) != 0) {
		errors |= UART_ERROR_PARITY;
	}
	if ((status & R_SCI_B0_SSR_AFER_Msk) != 0) {
		errors |= UART_ERROR_FRAMING;
	}

	/* SSCR is write-only, a plain write clears the flags seen above and only those */
	cfg->regs->SSCR = status & (R_SCI_B0_SSCR_ORERC_Msk | R_SCI_B0_SSCR_APERC_Msk |
				    R_SCI_B0_SSCR_AFERC_Msk);

	return errors;
}

static int uart_renesas_rx_sci_b_poll_in(const struct device *dev, unsigned char *c)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct uart_renesas_rx_sci_b_config *cfg = dev->config;
	struct uart_renesas_rx_sci_b_data *data = dev->data;

	/*
	 * An overrun stops the receiver until ORER is cleared, so clear the
	 * receive error flags here or reception never recovers.
	 */
	(void)uart_renesas_rx_sci_b_err_check(dev);

	/* RDRF is only set once the FIFO holds the trigger number of bytes, use the count instead
	 */
	const bool use_fifo = IS_ENABLED(CONFIG_UART_RENESAS_RX_SCI_B_FIFO_ENABLE) &&
			      (data->sci.fifo_depth > 0U);

	if (use_fifo ? (cfg->regs->RFSR_b.R == 0U) : (cfg->regs->SSR_b.RDRF == 0U)) {
		/* There are no characters available to read. */
		return -1;
	}

	/* got a character */
	*c = (unsigned char)cfg->regs->RDR;

	return 0;
}

static void uart_renesas_rx_sci_b_poll_out(const struct device *dev, unsigned char c)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct uart_renesas_rx_sci_b_config *cfg = dev->config;

	while (cfg->regs->SSR_b.TEND == 0U) {
	}

	cfg->regs->TDR_BY = c;

	/* TEND is still set until the frame starts, wait for it to drop before waiting for it */
	while (cfg->regs->SSR_b.TEND != 0U) {
	}

	while (cfg->regs->SSR_b.TEND == 0U) {
	}
}

static int uart_rx_sci_b_apply_config(const struct uart_config *config,
				      struct st_uart_cfg *fsp_config,
				      struct st_sci_b_uart_extended_cfg *fsp_config_extend,
				      struct st_sci_b_baud_setting_t *fsp_baud_setting)
{
	fsp_err_t fsp_err;

	fsp_err = R_SCI_B_UART_BaudCalculate(config->baudrate, false, 5000, fsp_baud_setting);
	if (fsp_err != FSP_SUCCESS) {
		return -EINVAL;
	}

	switch (config->parity) {
	case UART_CFG_PARITY_NONE:
		fsp_config->parity = UART_PARITY_OFF;
		break;
	case UART_CFG_PARITY_ODD:
		fsp_config->parity = UART_PARITY_ODD;
		break;
	case UART_CFG_PARITY_EVEN:
		fsp_config->parity = UART_PARITY_EVEN;
		break;
	case UART_CFG_PARITY_MARK:
		return -ENOTSUP;
	case UART_CFG_PARITY_SPACE:
		return -ENOTSUP;
	default:
		return -EINVAL;
	}

	switch (config->stop_bits) {
	case UART_CFG_STOP_BITS_0_5:
		return -ENOTSUP;
	case UART_CFG_STOP_BITS_1:
		fsp_config->stop_bits = UART_STOP_BITS_1;
		break;
	case UART_CFG_STOP_BITS_1_5:
		return -ENOTSUP;
	case UART_CFG_STOP_BITS_2:
		fsp_config->stop_bits = UART_STOP_BITS_2;
		break;
	default:
		return -EINVAL;
	}

	switch (config->data_bits) {
	case UART_CFG_DATA_BITS_5:
		return -ENOTSUP;
	case UART_CFG_DATA_BITS_6:
		return -ENOTSUP;
	case UART_CFG_DATA_BITS_7:
		fsp_config->data_bits = UART_DATA_BITS_7;
		break;
	case UART_CFG_DATA_BITS_8:
		fsp_config->data_bits = UART_DATA_BITS_8;
		break;
	case UART_CFG_DATA_BITS_9:
		fsp_config->data_bits = UART_DATA_BITS_9;
		break;
	default:
		return -EINVAL;
	}

	fsp_config_extend->clock = SCI_B_UART_CLOCK_INT;
	fsp_config_extend->rx_edge_start = SCI_B_UART_START_BIT_FALLING_EDGE;
	fsp_config_extend->noise_cancel = SCI_B_UART_NOISE_CANCELLATION_DISABLE;
	fsp_config_extend->flow_control_pin = UINT16_MAX;

	switch (config->flow_ctrl) {
	case UART_CFG_FLOW_CTRL_NONE:
		fsp_config_extend->flow_control = 0;
		fsp_config_extend->rs485_setting.enable = false;
		break;
	case UART_CFG_FLOW_CTRL_RTS_CTS:
		fsp_config_extend->flow_control = SCI_B_UART_FLOW_CONTROL_HARDWARE_CTSRTS;
		fsp_config_extend->rs485_setting.enable = false;
		break;
	case UART_CFG_FLOW_CTRL_DTR_DSR:
		return -ENOTSUP;
	case UART_CFG_FLOW_CTRL_RS485:
		/* TODO: implement this config */
		return -ENOTSUP;
	default:
		return -EINVAL;
	}

	return 0;
}

#ifdef CONFIG_UART_USE_RUNTIME_CONFIGURE
static int uart_renesas_rx_sci_b_config_get(const struct device *dev, struct uart_config *cfg)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct uart_renesas_rx_sci_b_data *data = dev->data;

	memcpy(cfg, &data->uart_config, sizeof(*cfg));

	return 0;
}
#endif /* CONFIG_UART_USE_RUNTIME_CONFIGURE */

#ifdef CONFIG_UART_INTERRUPT_DRIVEN
static void uart_renesas_rx_sci_b_isr(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct uart_renesas_rx_sci_b_data *data = dev->data;

	if (data->user_cb != NULL) {
		data->user_cb(dev, data->user_data);
	}
}

/* TEI and ERI group interrupt callback, the device is the registered context */
static void uart_renesas_rx_sci_b_grp_irq_callback(void)
{
	const struct device *dev = R_FSP_IsrContextGet(R_FSP_CurrentIrqGet());
	struct uart_renesas_rx_sci_b_data *data = dev->data;

	if (data->user_cb != NULL) {
		data->user_cb(dev, data->user_data);
		return;
	}

	/* ERI stays requested until the receive error flags are cleared */
	(void)uart_renesas_rx_sci_b_err_check(dev);
}

static int uart_renesas_rx_sci_b_fifo_fill(const struct device *dev, const uint8_t *tx_data,
					   int size)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct uart_renesas_rx_sci_b_data *data = dev->data;
	const struct uart_renesas_rx_sci_b_config *cfg = dev->config;
	int num_tx = 0;

	if (IS_ENABLED(CONFIG_UART_RENESAS_RX_SCI_B_FIFO_ENABLE) &&
	    data->sci.fifo_depth > 0U) {
		while ((size - num_tx > 0) && cfg->regs->TFSR != 0x10U) {
			/* TFSR is updated by the byte write to TDR */
			cfg->regs->TDR_BY = tx_data[num_tx++];
		}
	} else if ((size > 0) && (cfg->regs->SSR_b.TDRE != 0U)) {
		/* TDRE is cleared by the byte write to TDR */
		cfg->regs->TDR_BY = tx_data[num_tx++];
	}

	return num_tx;
}

static int uart_renesas_rx_sci_b_fifo_read(const struct device *dev, uint8_t *rx_data,
					   const int size)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct uart_renesas_rx_sci_b_data *data = dev->data;
	const struct uart_renesas_rx_sci_b_config *cfg = dev->config;
	int num_rx = 0;

	if (IS_ENABLED(CONFIG_UART_RENESAS_RX_SCI_B_FIFO_ENABLE) &&
	    data->sci.fifo_depth > 0U) {
		while ((size - num_rx > 0) && (cfg->regs->RFSR_b.R > 0U)) {
			rx_data[num_rx++] = (uint8_t)cfg->regs->RDR;
		}
		if (cfg->regs->RFSR_b.R == 0U) {
			cfg->regs->SSCR = R_SCI_B0_SSCR_RDRFC_Msk;
			cfg->regs->RFSCR_b.DRC = 1U;
		}
	} else if ((size > 0) && (cfg->regs->SSR_b.RDRF != 0U)) {
		rx_data[num_rx++] = (uint8_t)cfg->regs->RDR;
	}

	/* Clear overrun error flag */
	cfg->regs->SSCR = R_SCI_B0_SSCR_ORERC_Msk;

	return num_rx;
}

static void uart_renesas_rx_sci_b_irq_tx_enable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct uart_renesas_rx_sci_b_config *cfg = dev->config;

	cfg->regs->SCR0 |= (R_SCI_B0_SCR0_TIE_Msk | R_SCI_B0_SCR0_TEIE_Msk);
}

static void uart_renesas_rx_sci_b_irq_tx_disable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct uart_renesas_rx_sci_b_config *cfg = dev->config;

	cfg->regs->SCR0 &= ~(R_SCI_B0_SCR0_TIE_Msk | R_SCI_B0_SCR0_TEIE_Msk);
}

static int uart_renesas_rx_sci_b_irq_tx_ready(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct uart_renesas_rx_sci_b_data *data = dev->data;
	const struct uart_renesas_rx_sci_b_config *cfg = dev->config;

	return (cfg->regs->SCR0_b.TIE == 1U) &&
	       ((data->sci_status & (R_SCI_B0_SSR_TDRE_Msk | R_SCI_B0_SSR_TEND_Msk)) != 0U);
}

static int uart_renesas_rx_sci_b_irq_tx_complete(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct uart_renesas_rx_sci_b_data *data = dev->data;
	const struct uart_renesas_rx_sci_b_config *cfg = dev->config;

	return (cfg->regs->SCR0_b.TEIE == 1U) && ((data->sci_status & R_SCI_B0_SSR_TEND_Msk) != 0U);
}

static void uart_renesas_rx_sci_b_irq_rx_enable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct uart_renesas_rx_sci_b_config *cfg = dev->config;

	cfg->regs->SCR0_b.RIE = 1U;
}

static void uart_renesas_rx_sci_b_irq_rx_disable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct uart_renesas_rx_sci_b_config *cfg = dev->config;

	cfg->regs->SCR0_b.RIE = 0U;
}

static int uart_renesas_rx_sci_b_irq_rx_ready(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct uart_renesas_rx_sci_b_data *data = dev->data;
	const struct uart_renesas_rx_sci_b_config *cfg = dev->config;

	return (cfg->regs->SCR0_b.RIE == 1U) &&
	       (((data->sci_status & R_SCI_B0_SSR_RDRF_Msk) != 0U) ||
		(IS_ENABLED(CONFIG_UART_RENESAS_RX_SCI_B_FIFO_ENABLE) &&
		 (cfg->regs->RFSR_b.DR == 1U)));
}

static void uart_renesas_rx_sci_b_irq_err_enable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct uart_renesas_rx_sci_b_config *cfg = dev->config;
	int err;

	err = rx_icum_grp_irq_enable(cfg->eri_ctrl, cfg->eri_num);
	if (err != 0) {
		LOG_ERR("Failed to enable the ERI interrupt: %d", err);
	}
}

static void uart_renesas_rx_sci_b_irq_err_disable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct uart_renesas_rx_sci_b_config *cfg = dev->config;
	int err;

	err = rx_icum_grp_irq_disable(cfg->eri_ctrl, cfg->eri_num);
	if (err != 0) {
		LOG_ERR("Failed to disable the ERI interrupt: %d", err);
	}
}

static int uart_renesas_rx_sci_b_irq_is_pending(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct uart_renesas_rx_sci_b_config *cfg = dev->config;

	const uint32_t scr0 = cfg->regs->SCR0;
	const uint32_t ssr = cfg->regs->SSR;

	const bool tx_pending = ((scr0 & R_SCI_B0_SCR0_TIE_Msk) != 0U) &&
				((ssr & (R_SCI_B0_SSR_TEND_Msk | R_SCI_B0_SSR_TDRE_Msk)) != 0U);
	const bool rx_pending = ((scr0 & R_SCI_B0_SCR0_RIE_Msk) != 0U) &&
				(((ssr & (R_SCI_B0_SSR_RDRF_Msk | R_SCI_B0_SSR_APER_Msk |
					  R_SCI_B0_SSR_AFER_Msk | R_SCI_B0_SSR_ORER_Msk)) != 0U) ||
				 (IS_ENABLED(CONFIG_UART_RENESAS_RX_SCI_B_FIFO_ENABLE) &&
				  (cfg->regs->RFSR_b.DR == 1U)));

	return tx_pending || rx_pending;
}

static void uart_renesas_rx_sci_b_irq_update(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct uart_renesas_rx_sci_b_data *data = dev->data;
	const struct uart_renesas_rx_sci_b_config *cfg = dev->config;
	uint32_t sscr = 0;

	data->sci_status = cfg->regs->SSR;

	if ((data->sci_status & R_SCI_B0_SSR_APER_Msk) != 0U) {
		sscr |= R_SCI_B0_SSCR_APERC_Msk;
	}
	if ((data->sci_status & R_SCI_B0_SSR_AFER_Msk) != 0U) {
		sscr |= R_SCI_B0_SSCR_AFERC_Msk;
	}
	if ((data->sci_status & R_SCI_B0_SSR_ORER_Msk) != 0U) {
		sscr |= R_SCI_B0_SSCR_ORERC_Msk;
	}

	cfg->regs->SSCR = sscr;
}

static void uart_renesas_rx_sci_b_irq_callback_set(const struct device *dev,
						   uart_irq_callback_user_data_t cb, void *cb_data)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct uart_renesas_rx_sci_b_data *data = dev->data;

	data->user_cb = cb;
	data->user_data = cb_data;
}

static int uart_renesas_rx_sci_b_grp_irq_init(const struct device *dev)
{
	const struct uart_renesas_rx_sci_b_config *cfg = dev->config;
	int err;

	err = rx_icum_grp_irq_callback_set(cfg->eri_ctrl, cfg->eri_num,
					   uart_renesas_rx_sci_b_grp_irq_callback, (void *)dev);
	if (err != 0) {
		LOG_ERR("Failed to set the ERI callback: %d", err);
		return err;
	}

	err = rx_icum_grp_irq_callback_set(cfg->tei_ctrl, cfg->tei_num,
					   uart_renesas_rx_sci_b_grp_irq_callback, (void *)dev);
	if (err != 0) {
		LOG_ERR("Failed to set the TEI callback: %d", err);
		return err;
	}

	err = rx_icum_grp_irq_enable(cfg->tei_ctrl, cfg->tei_num);
	if (err != 0) {
		LOG_ERR("Failed to enable the TEI interrupt: %d", err);
	}

	return err;
}
#endif /* CONFIG_UART_INTERRUPT_DRIVEN */

static DEVICE_API(uart, uart_renesas_rx_sci_b_driver_api) = {
	.poll_in = uart_renesas_rx_sci_b_poll_in,
	.poll_out = uart_renesas_rx_sci_b_poll_out,
	.err_check = uart_renesas_rx_sci_b_err_check,
#ifdef CONFIG_UART_USE_RUNTIME_CONFIGURE
	.config_get = uart_renesas_rx_sci_b_config_get,
#endif
#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	.fifo_fill = uart_renesas_rx_sci_b_fifo_fill,
	.fifo_read = uart_renesas_rx_sci_b_fifo_read,
	.irq_tx_enable = uart_renesas_rx_sci_b_irq_tx_enable,
	.irq_tx_disable = uart_renesas_rx_sci_b_irq_tx_disable,
	.irq_tx_ready = uart_renesas_rx_sci_b_irq_tx_ready,
	.irq_rx_enable = uart_renesas_rx_sci_b_irq_rx_enable,
	.irq_rx_disable = uart_renesas_rx_sci_b_irq_rx_disable,
	.irq_tx_complete = uart_renesas_rx_sci_b_irq_tx_complete,
	.irq_rx_ready = uart_renesas_rx_sci_b_irq_rx_ready,
	.irq_err_enable = uart_renesas_rx_sci_b_irq_err_enable,
	.irq_err_disable = uart_renesas_rx_sci_b_irq_err_disable,
	.irq_is_pending = uart_renesas_rx_sci_b_irq_is_pending,
	.irq_update = uart_renesas_rx_sci_b_irq_update,
	.irq_callback_set = uart_renesas_rx_sci_b_irq_callback_set,
#endif /* CONFIG_UART_INTERRUPT_DRIVEN */
};

static int uart_renesas_rx_sci_b_init(const struct device *dev)
{
	const struct uart_renesas_rx_sci_b_config *config = dev->config;
	struct uart_renesas_rx_sci_b_data *data = dev->data;
	int ret;
	fsp_err_t fsp_err;

	/* Configure dt provided device signals when available */
	ret = pinctrl_apply_state(config->pcfg, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		return ret;
	}

	ret = clock_control_on(config->clock_dev, (clock_control_subsys_t)&config->clock_subsys);
	if (ret < 0) {
		return ret;
	}

	/* Setup fsp sci_uart setting */
	ret = uart_rx_sci_b_apply_config(&data->uart_config, &data->fsp_config,
					 &data->fsp_config_extend, &data->fsp_baud_setting);
	if (ret != 0) {
		return ret;
	}

	data->fsp_config_extend.p_baud_setting = &data->fsp_baud_setting;
	data->fsp_config.p_extend = &data->fsp_config_extend;

	fsp_err = R_SCI_B_UART_Open(&data->sci, &data->fsp_config);
	if (fsp_err != FSP_SUCCESS) {
		LOG_ERR("Failed to open SCI UART: %d", fsp_err);
		return -EINVAL;
	}

#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	return uart_renesas_rx_sci_b_grp_irq_init(dev);
#else
	return 0;
#endif
}

#ifdef CONFIG_UART_INTERRUPT_DRIVEN
#define ICU_EVENT_SCI_RXI(channel) CONCAT(ICU_EVENT_RSCI, channel, _RXI)
#define ICU_EVENT_SCI_TXI(channel) CONCAT(ICU_EVENT_RSCI, channel, _TXI)

/* Route a selectable interrupt event to its ICU vector, SLIXR is 128-143 and SLIR is 144 and up */
static void uart_renesas_rx_sci_b_sli_set(uint32_t irq, icu_event_t event)
{
	if ((irq >= 128U) && (irq < 144U)) {
		R_ICU->SLIXR[irq - 128U].SLIXR = event;
	} else if (irq >= 144U) {
		R_ICU->SLIR[irq - 144U].SLIR = event;
	}
}

#define UART_RX_SCI_B_IRQ_CONFIG_INIT(index)                                                       \
	.tei_ctrl = DEVICE_DT_GET(DT_IRQ_INTC_BY_NAME(DT_INST_PARENT(index), tei)),                \
	.tei_num = DT_IRQ_BY_NAME(DT_INST_PARENT(index), tei, irq),                                \
	.eri_ctrl = DEVICE_DT_GET(DT_IRQ_INTC_BY_NAME(DT_INST_PARENT(index), eri)),                \
	.eri_num = DT_IRQ_BY_NAME(DT_INST_PARENT(index), eri, irq),

#define UART_RX_SCI_B_RXI_TXI_INIT(index)                                                          \
	do {                                                                                       \
		const uint32_t rxi_irq = DT_IRQ_BY_NAME(DT_INST_PARENT(index), rxi, irq);          \
		const uint32_t txi_irq = DT_IRQ_BY_NAME(DT_INST_PARENT(index), txi, irq);          \
                                                                                                   \
		uart_renesas_rx_sci_b_sli_set(                                                     \
			rxi_irq, ICU_EVENT_SCI_RXI(DT_PROP(DT_INST_PARENT(index), channel)));      \
		uart_renesas_rx_sci_b_sli_set(                                                     \
			txi_irq, ICU_EVENT_SCI_TXI(DT_PROP(DT_INST_PARENT(index), channel)));      \
                                                                                                   \
		IRQ_CONNECT(rxi_irq, DT_IRQ_BY_NAME(DT_INST_PARENT(index), rxi, priority),         \
			    uart_renesas_rx_sci_b_isr, DEVICE_DT_INST_GET(index), 0);              \
		IRQ_CONNECT(txi_irq, DT_IRQ_BY_NAME(DT_INST_PARENT(index), txi, priority),         \
			    uart_renesas_rx_sci_b_isr, DEVICE_DT_INST_GET(index), 0);              \
		irq_enable(rxi_irq);                                                               \
		irq_enable(txi_irq);                                                               \
	} while (0)
#else
#define UART_RX_SCI_B_IRQ_CONFIG_INIT(index)
#define UART_RX_SCI_B_RXI_TXI_INIT(index)
#endif /* CONFIG_UART_INTERRUPT_DRIVEN */

#define UART_RX_SCI_B_INIT(index)                                                                  \
	PINCTRL_DT_DEFINE(DT_INST_PARENT(index));                                                  \
	static const struct uart_renesas_rx_sci_b_config uart_renesas_rx_sci_b_config_##index = {  \
		.pcfg = PINCTRL_DT_DEV_CONFIG_GET(DT_INST_PARENT(index)),                          \
		.clock_dev = DEVICE_DT_GET(DT_CLOCKS_CTLR(DT_INST_PARENT(index))),                 \
		.clock_subsys =                                                                    \
			{                                                                          \
				.mstp = DT_CLOCKS_CELL(DT_INST_PARENT(index), mstp),               \
				.stop_bit = DT_CLOCKS_CELL(DT_INST_PARENT(index), stop_bit),       \
			},                                                                         \
		.regs = (R_SCI_B0_Type *)DT_REG_ADDR(DT_INST_PARENT(index)),                       \
		UART_RX_SCI_B_IRQ_CONFIG_INIT(index)};                                             \
	static struct uart_renesas_rx_sci_b_data uart_renesas_rx_sci_b_data_##index = {            \
		.dev = DEVICE_DT_GET(DT_DRV_INST(index)),                                          \
		.uart_config =                                                                     \
			{                                                                          \
				.baudrate = DT_INST_PROP(index, current_speed),                    \
				.parity = UART_CFG_PARITY_NONE,                                    \
				.stop_bits = UART_CFG_STOP_BITS_1,                                 \
				.data_bits = UART_CFG_DATA_BITS_8,                                 \
				.flow_ctrl = UART_CFG_FLOW_CTRL_NONE,                              \
			},                                                                         \
		.fsp_config =                                                                      \
			{                                                                          \
				.channel = DT_PROP(DT_INST_PARENT(index), channel),                \
			},                                                                         \
		.fsp_config_extend = {},                                                           \
		.fsp_baud_setting = {},                                                            \
	};                                                                                         \
	static int uart_renesas_rx_sci_b_init_##index(const struct device *dev)                    \
	{                                                                                          \
		UART_RX_SCI_B_RXI_TXI_INIT(index);                                                 \
		return uart_renesas_rx_sci_b_init(dev);                                            \
	}                                                                                          \
	DEVICE_DT_INST_DEFINE(index, uart_renesas_rx_sci_b_init_##index, NULL,                     \
			      &uart_renesas_rx_sci_b_data_##index,                                 \
			      &uart_renesas_rx_sci_b_config_##index, PRE_KERNEL_1,                 \
			      CONFIG_SERIAL_INIT_PRIORITY, &uart_renesas_rx_sci_b_driver_api);

DT_INST_FOREACH_STATUS_OKAY(UART_RX_SCI_B_INIT)
