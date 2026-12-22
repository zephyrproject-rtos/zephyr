/*
 * SPDX-FileCopyrightText: Copyright (c) 2023 Linaro Limited
 * SPDX-FileCopyrightText: Copyright (c) 2026 STMicroelectronics
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file  udc_stm32.c
 * @brief STM32 USB device controller (UDC) driver
 */

#include <soc.h>
#include <stm32cube_hal.h>
#include <stm32_ll_bus.h>
#include <stm32_ll_pwr.h>
#include <stm32_ll_rcc.h>
#include <stm32_ll_system.h>
#include <stm32_bitops.h>
#include <string.h>
#include <zephyr/irq.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/clock_control/stm32_clock_control.h>
#include <zephyr/pm/policy.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/bitarray.h>

#include "udc_common.h"
#include <stm32_usb_common.h>
#include <usb_dwc2_hw.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(udc_stm32, CONFIG_UDC_DRIVER_LOG_LEVEL);

/*
 * Note the #ifdef USB_OTG_HS (HAL2) / #ifdef PCD_SPEED_HIGH (HAL1) check.
 * This is necessary because the High-Speed definitions are not provided
 * if the hardware is not HS-capable but we need values for them anyways.
 * Define them as one-plus/two-plus the full-speed value, to ensure they
 * are never equal to the FS value which must remain unique in all cases.
 *
 * For HAL1, we can check for PCD_SPEED_HIGH directly because it's a macro.
 * For HAL2, use "OTG_HS exists" check instead of #ifdef checks because
 * the HAL_PCD_SPEED_* definitions are now enum values instead of macros.
 * This is not the case of HAL_PCD_SNG_BUF which is still a macro in HAL2,
 * so we still check for that one using #ifdef.
 */
#ifdef CONFIG_STM32_HAL2
typedef hal_pcd_handle_t		stm32_pcd_handle_t;

#define STM32_PCD_EP_TYPE_CTRL		HAL_PCD_EP_TYPE_CTRL
#define STM32_PCD_EP_TYPE_ISOC		HAL_PCD_EP_TYPE_ISOC
#define STM32_PCD_EP_TYPE_BULK		HAL_PCD_EP_TYPE_BULK
#define STM32_PCD_EP_TYPE_INTR		HAL_PCD_EP_TYPE_INTR

#ifdef HAL_PCD_SNG_BUF
#define STM32_PCD_SNG_BUF		HAL_PCD_SNG_BUF
#define STM32_PCD_DBL_BUF		HAL_PCD_DBL_BUF
#endif /* HAL_PCD_SNG_BUF */

#define STM32_PCD_SPEED_FS		HAL_PCD_SPEED_FS
#ifdef USB_OTG_HS
#define STM32_PCD_SPEED_HS_IN_FS	HAL_PCD_SPEED_HS_IN_FS
#define STM32_PCD_SPEED_HS		HAL_PCD_SPEED_HS
#else
#define STM32_PCD_SPEED_HS_IN_FS	((int)HAL_PCD_SPEED_FS + 1)
#define STM32_PCD_SPEED_HS		((int)HAL_PCD_SPEED_FS + 2)
#endif /* USB_OTG_HS */

#define STM32_PCD_PHY_EMBEDDED_FS	HAL_PCD_PHY_EMBEDDED_FS
#ifdef USB_OTG_HS
#define STM32_PCD_PHY_EXTERNAL_ULPI	HAL_PCD_PHY_EXTERNAL_ULPI
#define STM32_PCD_PHY_EMBEDDED_HS	HAL_PCD_PHY_EMBEDDED_HS
#else /* USB_OTG_HS */
#define STM32_PCD_PHY_EXTERNAL_ULPI	((int)HAL_PCD_PHY_EMBEDDED_FS + 1)
#define STM32_PCD_PHY_EMBEDDED_HS	((int)HAL_PCD_PHY_EMBEDDED_FS + 2)
#endif /* USB_OTG_HS */
#else /* CONFIG_STM32_HAL2 */
typedef PCD_HandleTypeDef		stm32_pcd_handle_t;

#define STM32_PCD_EP_TYPE_CTRL		EP_TYPE_CTRL
#define STM32_PCD_EP_TYPE_ISOC		EP_TYPE_ISOC
#define STM32_PCD_EP_TYPE_BULK		EP_TYPE_BULK
#define STM32_PCD_EP_TYPE_INTR		EP_TYPE_INTR

#ifdef PCD_SNG_BUF
#define STM32_PCD_SNG_BUF		PCD_SNG_BUF
#define STM32_PCD_DBL_BUF		PCD_DBL_BUF
#endif /* PCD_SNG_BUF */

#define STM32_PCD_SPEED_FS		PCD_SPEED_FULL
#ifdef PCD_SPEED_HIGH
#define STM32_PCD_SPEED_HS_IN_FS	PCD_SPEED_HIGH_IN_FULL
#define STM32_PCD_SPEED_HS		PCD_SPEED_HIGH
#else /* PCD_SPEED_HIGH */
#define STM32_PCD_SPEED_HS_IN_FS	(PCD_SPEED_FULL + 1)
#define STM32_PCD_SPEED_HS		(PCD_SPEED_FULL + 2)
#endif /* PCD_SPEED_HIGH */

#define STM32_PCD_PHY_EXTERNAL_ULPI	PCD_PHY_ULPI
#define STM32_PCD_PHY_EMBEDDED_FS	PCD_PHY_EMBEDDED
#define STM32_PCD_PHY_EMBEDDED_HS	PCD_PHY_UTMI
#endif /* CONFIG_STM32_HAL2 */

#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32_otghs) || DT_HAS_COMPAT_STATUS_OKAY(st_stm32_otgfs)
#define UDC_STM32_TARGET_IP_OTG		1
#endif /* st_stm32_otghs || st_stm32_otgfs */
#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32_usb)
#define UDC_STM32_TARGET_IP_ST		1
#endif

#if defined(UDC_STM32_TARGET_IP_OTG) && defined(UDC_STM32_TARGET_IP_ST)
#error "SoCs with both OTG and ST USB IP are not supported"
#endif /* UDC_STM32_TARGET_IP_OTG && UDC_STM32_TARGET_IP_ST */

/*
 * Returns the 'PCD_PHY_Module' value for 'usb_node', which
 * corresponds to the PHY interface that should be used by
 * the USB controller.
 *
 * This value may be one of:
 *    - STM32_PCD_PHY_EMBEDDED_FS: embedded Full-Speed PHY
 *    - STM32_PCD_PHY_EMBEDDED_HS: embedded High-Speed PHY over UTMI+
 *    - STM32_PCD_PHY_EXTERNAL_ULPI: external High-Speed PHY over ULPI
 *
 * The correct value is always STM32_PCD_PHY_EMBEDDED_FS for nodes
 * that are not HS-capable: these instances are always
 * hardwired to an embedded FS PHY.
 *
 * The correct value for HS-capable nodes is determined from
 * the 'compatible' list on the PHY DT node, which is referenced
 * by the USB controller's 'phys' property:
 *  - External HS PHYs must have 'usb-ulpi-phy' compatible
 *  - Embedded HS PHYs must have one of the ST-specific compatibles
 *  - Others ('usb-nop-xceiv') are assumed to be embedded FS PHYs
 */
#define UDC_STM32_NODE_PHY_ITFACE(usb_node)					\
	COND_CASE_1(								\
		USB_STM32_NODE_PHY_IS_ULPI(usb_node),				\
			(STM32_PCD_PHY_EXTERNAL_ULPI),				\
		USB_STM32_NODE_PHY_IS_EMBEDDED_HS(usb_node),			\
			(STM32_PCD_PHY_EMBEDDED_HS),				\
		(STM32_PCD_PHY_EMBEDDED_FS))

/*
 * Evaluates to 1 if 'usb_node' uses an embedded FS PHY or has
 * the 'maximum-speed' property set to 'full-speed', 0 otherwise.
 */
#define UDC_STM32_NODE_LIMITED_TO_FS(usb_node)						\
	UTIL_OR(IS_EQ(UDC_STM32_NODE_PHY_ITFACE(usb_node), STM32_PCD_PHY_EMBEDDED_FS),	\
		UTIL_AND(DT_NODE_HAS_PROP(usb_node, maximum_speed),			\
			DT_ENUM_HAS_VALUE(usb_node, maximum_speed, full_speed)))

/*
 * Returns the 'PCD_Speed' value for 'usb_node', which indicates
 * the operation mode in which controller should be configured.
 *
 * The 'maximum-speed' property is taken into account but only when
 * present on an HS-capable instance to force 'full-speed' mode; all
 * other uses are invalid and silently ignored.
 */
#define UDC_STM32_NODE_SPEED(usb_node)					\
	COND_CODE_0(USB_STM32_NODE_IS_HS_CAPABLE(usb_node),		\
		(STM32_PCD_SPEED_FS),					\
	(COND_CODE_1(UDC_STM32_NODE_LIMITED_TO_FS(usb_node),		\
		(STM32_PCD_SPEED_HS_IN_FS),				\
		(STM32_PCD_SPEED_HS))))

/*
 * Returns max packet size allowed for endpoints of 'usb_node'
 *
 * Hardware always supports the maximal value allowed
 * by the USB Specification at a given operating speed:
 * 1024 bytes in High-Speed, 1023 bytes in Full-Speed
 */
#define UDC_STM32_NODE_EP_MPS(node_id)					\
	((UDC_STM32_NODE_SPEED(node_id) == STM32_PCD_SPEED_HS) ? 1024U : 1023U)


/*
 * Hardcode EP0 max packet size (bMaxPacketSize0) to 64,
 * which is the maximum allowed by the USB Specification
 * and supported by all STM32 USB controllers.
 */
#define UDC_STM32_EP0_MAX_PACKET_SIZE	64U

enum udc_stm32_msg_type {
	UDC_STM32_MSG_SETUP,
	UDC_STM32_MSG_DATA_OUT,
	UDC_STM32_MSG_DATA_IN,
};

struct udc_stm32_msg {
	uint8_t type;
	uint8_t ep;
	uint16_t rx_count;
};

struct udc_stm32_data  {
	stm32_pcd_handle_t pcd;
	const struct device *dev;
	uint32_t occupied_mem;
	/* wLength of SETUP packet for s-out-status */
	uint32_t ep0_out_wlength;
	struct k_thread thread_data;
	struct k_msgq msgq_data;
	char msgq_buf[CONFIG_UDC_STM32_MAX_QMESSAGES * sizeof(struct udc_stm32_msg)];
};

struct udc_stm32_config {
	/* Controller MMIO base address */
	void *base;
	/* # of bidirectional endpoints supported */
	uint32_t num_endpoints;
	/* USB SRAM size (in bytes) */
	uint32_t dram_size;
	/* Bitmap tracking which USB SRAM words are allocated, NULL with fixed TxFIFOs */
	sys_bitarray_t *sram_bitmap;
	/* TxFIFO depth of IN endpoint 0 in words, 0 = one max-size packet */
	uint16_t ep0_txfifo_words;
	/* TxFIFO depths of IN endpoints 1..n in words, NULL = allocate on enable */
	const uint16_t *txfifo_words;
	/* IRQ_CONNECT() per-instance wrapper */
	void (*irq_connect)(void);
	/* Global USB interrupt IRQn */
	uint32_t irqn;
	/*
	 * Clock configuration from DTS
	 *
	 * Note that this actually points to a const
	 * struct stm32_pclken but dropping the const
	 * qualifier here allows calling Clock Control
	 * without cast to clock_control_subsys_t.
	 */
	struct stm32_pclken *pclken;
	/* Pinctrl configuration from DTS */
	const struct pinctrl_dev_config *pinctrl;
	/* USB PHY pseudo-device */
	const struct stm32_usb_phy *phy;
	/* Disconnect GPIO information (if applicable) */
	const struct gpio_dt_spec disconnect_gpio;
	/* ULPI reset GPIO information (if applicable) */
	const struct gpio_dt_spec ulpi_reset_gpio;
	/* PHY selected for use by instance */
	uint32_t selected_phy;
	/* Speed selected for use by instance */
	uint32_t selected_speed;
	/* EP configurations */
	struct udc_ep_config *in_eps;
	struct udc_ep_config *out_eps;
	/* Worker thread stack info */
	k_thread_stack_t *thread_stack;
	size_t thread_stack_size;
	/* Maximal packet size allowed for endpoints */
	uint16_t ep_mps;
	/* Number of entries in `pclken` */
	uint8_t num_clocks;
};

#define hpcd2data(hpcd) CONTAINER_OF(hpcd, struct udc_stm32_data, pcd)

#if defined(UDC_STM32_TARGET_IP_OTG)
static struct usb_dwc2_reg *hpcd_get_otg_base(stm32_pcd_handle_t *hpcd)
{
#ifdef CONFIG_STM32_HAL2
	return (void *)hpcd->instance;
#else /* CONFIG_STM32_HAL2 */
	return (void *)hpcd->Instance;
#endif /* CONFIG_STM32_HAL2 */
}
#endif /* UDC_STM32_TARGET_IP_OTG */

static stm32_status_t hal_udc_open_endpoint(stm32_pcd_handle_t *hpcd, uint8_t ep_addr,
					    uint16_t ep_mps, uint8_t ep_type)
{
#ifdef CONFIG_STM32_HAL2
	return HAL_PCD_OpenEndpoint(hpcd, ep_addr, ep_mps, ep_type);
#else /* CONFIG_STM32_HAL2 */
	return HAL_PCD_EP_Open(hpcd, ep_addr, ep_mps, ep_type);
#endif /* CONFIG_STM32_HAL2 */
}

static stm32_status_t hal_udc_close_endpoint(stm32_pcd_handle_t *hpcd, uint8_t ep_addr)
{
#ifdef CONFIG_STM32_HAL2
	return HAL_PCD_CloseEndpoint(hpcd, ep_addr);
#else /* CONFIG_STM32_HAL2 */
	return HAL_PCD_EP_Close(hpcd, ep_addr);
#endif /* CONFIG_STM32_HAL2 */
}

static stm32_status_t hal_udc_set_endpoint_transmit(stm32_pcd_handle_t *hpcd, uint8_t ep_addr,
						    uint8_t *p_buffer, uint32_t size_byte)
{
#ifdef CONFIG_STM32_HAL2
	return HAL_PCD_SetEndpointTransmit(hpcd, ep_addr, p_buffer, size_byte);
#else /* CONFIG_STM32_HAL2 */
	return HAL_PCD_EP_Transmit(hpcd, ep_addr, p_buffer, size_byte);
#endif /* CONFIG_STM32_HAL2 */
}

static stm32_status_t hal_udc_set_endpoint_receive(stm32_pcd_handle_t *hpcd, uint8_t ep_addr,
						   uint8_t *p_buffer, uint32_t size_byte)
{
#ifdef CONFIG_STM32_HAL2
	return HAL_PCD_SetEndpointReceive(hpcd, ep_addr, p_buffer, size_byte);
#else /* CONFIG_STM32_HAL2 */
	return HAL_PCD_EP_Receive(hpcd, ep_addr, p_buffer, size_byte);
#endif /* CONFIG_STM32_HAL2 */
}

#if defined(UDC_STM32_TARGET_IP_ST)
static stm32_status_t hal_udc_pma_config(stm32_pcd_handle_t *hpcd, uint16_t ep_addr,
					 uint16_t ep_kind, uint32_t pma_address)
{
#ifdef CONFIG_STM32_HAL2
	return HAL_PCD_PMAConfig(hpcd, ep_addr, ep_kind, pma_address);
#else /* CONFIG_STM32_HAL2 */
	return HAL_PCDEx_PMAConfig(hpcd, ep_addr, ep_kind, pma_address);
#endif /* CONFIG_STM32_HAL2 */
}
#endif /* UDC_STM32_TARGET_IP_ST */

static stm32_status_t hal_udc_set_device_address(stm32_pcd_handle_t *hpcd, uint8_t address)
{
#ifdef CONFIG_STM32_HAL2
	return HAL_PCD_SetDeviceAddress(hpcd, address);
#else /* CONFIG_STM32_HAL2 */
	return HAL_PCD_SetAddress(hpcd, address);
#endif /* CONFIG_STM32_HAL2 */
}

static stm32_status_t hal_udc_remote_wakeup_start(stm32_pcd_handle_t *hpcd)
{
#ifdef CONFIG_STM32_HAL2
	return HAL_PCD_RemoteWakeup_Start(hpcd);
#else /* CONFIG_STM32_HAL2 */
	return HAL_PCD_ActivateRemoteWakeup(hpcd);
#endif /* CONFIG_STM32_HAL2 */
}

static stm32_status_t hal_udc_remote_wakeup_stop(stm32_pcd_handle_t *hpcd)
{
#ifdef CONFIG_STM32_HAL2
	return HAL_PCD_RemoteWakeup_Stop(hpcd);
#else /* CONFIG_STM32_HAL2 */
	return HAL_PCD_DeActivateRemoteWakeup(hpcd);
#endif /* CONFIG_STM32_HAL2 */
}

static stm32_status_t hal_udc_set_endpoint_stall(stm32_pcd_handle_t *hpcd, uint8_t ep_addr)
{
#ifdef CONFIG_STM32_HAL2
	return HAL_PCD_SetEndpointStall(hpcd, ep_addr);
#else /* CONFIG_STM32_HAL2 */
	return HAL_PCD_EP_SetStall(hpcd, ep_addr);
#endif /* CONFIG_STM32_HAL2 */
}

static stm32_status_t hal_udc_clear_endpoint_stall(stm32_pcd_handle_t *hpcd, uint8_t ep_addr)
{
#ifdef CONFIG_STM32_HAL2
	return HAL_PCD_ClearEndpointStall(hpcd, ep_addr);
#else /* CONFIG_STM32_HAL2 */
	return HAL_PCD_EP_ClrStall(hpcd, ep_addr);
#endif /* CONFIG_STM32_HAL2 */
}

static stm32_status_t hal_udc_flush_endpoint(stm32_pcd_handle_t *hpcd, uint8_t ep_addr)
{
#ifdef CONFIG_STM32_HAL2
	return HAL_PCD_FlushEndpoint(hpcd, ep_addr);
#else /* CONFIG_STM32_HAL2 */
	return HAL_PCD_EP_Flush(hpcd, ep_addr);
#endif /* CONFIG_STM32_HAL2 */
}

static stm32_status_t hal_udc_abort_endpoint_transfer(stm32_pcd_handle_t *hpcd,
					      uint8_t ep_addr)
{
#ifdef CONFIG_STM32_HAL2
	return HAL_PCD_AbortEndpointTransfer(hpcd, ep_addr);
#else
	return HAL_PCD_EP_Abort(hpcd, ep_addr);
#endif
}

/*
 * The callbacks below are invoked by HAL_PCD_IRQHandler() when appropriate.
 * HAL_PCD_IRQHandler() is registered as ISR for this driver because it just
 * so happens to match the Zephyr ISR calling convention, and we don't need
 * to do any additional processing upon interrupt: this saves a few cycles
 * when taking an interrupt and ought to consume less ROM too.
 *
 * (As an exception, the Setup/DataIn/DataOut callback are right above their
 *  ISR lower half/worker thread handler functions rather than grouped here)
 */
void HAL_PCD_ResetCallback(stm32_pcd_handle_t *hpcd)
{
	struct udc_stm32_data *priv = hpcd2data(hpcd);
	const struct device *dev = priv->dev;
	struct udc_ep_config *ep_cfg;
	stm32_status_t __maybe_unused status;

	/* Re-Enable control endpoints */
	ep_cfg = udc_get_ep_cfg(dev, USB_CONTROL_EP_OUT);
	if (ep_cfg != NULL && ep_cfg->stat.enabled) {
		status = hal_udc_open_endpoint(&priv->pcd, USB_CONTROL_EP_OUT,
					       UDC_STM32_EP0_MAX_PACKET_SIZE,
					       STM32_PCD_EP_TYPE_CTRL);
		__ASSERT_NO_MSG(status == HAL_OK);
	}

	ep_cfg = udc_get_ep_cfg(dev, USB_CONTROL_EP_IN);
	if (ep_cfg != NULL && ep_cfg->stat.enabled) {
		status = hal_udc_open_endpoint(&priv->pcd, USB_CONTROL_EP_IN,
					       UDC_STM32_EP0_MAX_PACKET_SIZE,
					       STM32_PCD_EP_TYPE_CTRL);
		__ASSERT_NO_MSG(status == HAL_OK);
	}

#if defined(UDC_STM32_TARGET_IP_OTG)
	/*
	 * HAL unmasks the OUT NAK IRQ on reset but never uses it. The resulting
	 * IRQ storm can starve the threads that reply to host requests.
	 */
	struct usb_dwc2_reg *otg = hpcd_get_otg_base(&priv->pcd);

	stm32_reg_clear_bits(&otg->doepmsk, USB_DWC2_DOEPINT_NAKINTRPT);
#endif /* UDC_STM32_TARGET_IP_OTG */

	udc_set_suspended(dev, false);
	udc_submit_event(priv->dev, UDC_EVT_RESET, 0);
}

void HAL_PCD_ConnectCallback(stm32_pcd_handle_t *hpcd)
{
	struct udc_stm32_data *priv = hpcd2data(hpcd);

	udc_submit_event(priv->dev, UDC_EVT_VBUS_READY, 0);
}

void HAL_PCD_DisconnectCallback(stm32_pcd_handle_t *hpcd)
{
	struct udc_stm32_data *priv = hpcd2data(hpcd);

	udc_submit_event(priv->dev, UDC_EVT_VBUS_REMOVED, 0);
}

void HAL_PCD_SuspendCallback(stm32_pcd_handle_t *hpcd)
{
	struct udc_stm32_data *priv = hpcd2data(hpcd);

	udc_set_suspended(priv->dev, true);
	udc_submit_event(priv->dev, UDC_EVT_SUSPEND, 0);
}

void HAL_PCD_ResumeCallback(stm32_pcd_handle_t *hpcd)
{
	struct udc_stm32_data *priv = hpcd2data(hpcd);

	udc_set_suspended(priv->dev, false);
	udc_submit_event(priv->dev, UDC_EVT_RESUME, 0);
}

void HAL_PCD_SOFCallback(stm32_pcd_handle_t *hpcd)
{
	struct udc_stm32_data *priv = hpcd2data(hpcd);

	udc_submit_sof_event(priv->dev);
}

void HAL_PCD_ISOOUTIncompleteCallback(stm32_pcd_handle_t *hpcd, uint8_t epnum)
{
	struct udc_stm32_data *priv = hpcd2data(hpcd);
	uint8_t ep = epnum | USB_EP_DIR_OUT;
	struct udc_ep_config *ep_cfg;
	struct net_buf *buf;
	stm32_status_t status;

	ep_cfg = udc_get_ep_cfg(priv->dev, ep);
	if (ep_cfg == NULL) {
		return;
	}

	buf = udc_buf_peek(ep_cfg);
	if (buf == NULL) {
		return;
	}

	/* When an incomplete ISO OUT transfer occurs, the endpoint is disabled.
	 * Re-enable the endpoint to allow reception in the remaining free space
	 * of the buffer. HAL_PCD_DataOutStageCallback() will be called as usual
	 * when the buffer is eventually filled.
	 */
	status = hal_udc_set_endpoint_receive(&priv->pcd, ep, net_buf_tail(buf),
					      net_buf_tailroom(buf));
	if (status != HAL_OK) {
		LOG_ERR("ISO OUT re-enable failed(0x%02x), %d", ep, (int)status);
	}
}

void HAL_PCD_ISOINIncompleteCallback(stm32_pcd_handle_t *hpcd, uint8_t epnum)
{
	/* The OTG core aborts and disables the endpoint on IISOIXFR, then calls this
	 * instead of HAL_PCD_DataInStageCallback(). Drop the missed frame through the
	 * normal IN completion path so that the next queued buffer gets armed.
	 *
	 * The ST USB IP does not report incomplete isochronous IN transfers, so this
	 * callback is never invoked for it and HAL_PCD_DataInStageCallback() is called
	 * as usual.
	 */
	HAL_PCD_DataInStageCallback(hpcd, epnum);
}

void HAL_PCDEx_SetConnectionState(stm32_pcd_handle_t *hpcd, uint8_t state)
{
	struct udc_stm32_data *priv = hpcd2data(hpcd);
	const struct udc_stm32_config *cfg = priv->dev->config;

#if defined(CONFIG_SOC_SERIES_STM32L1X)
	/* On STM32L1 series, the USB D+ pull-up is controlled by software. */
	if (state) {
		LL_SYSCFG_EnableUSBPullUp();
	} else {
		LL_SYSCFG_DisableUSBPullUp();
	}
#endif /* CONFIG_SOC_SERIES_STM32L1X */

	if (cfg->disconnect_gpio.port != NULL) {
		gpio_pin_configure_dt(&cfg->disconnect_gpio,
				      state ? GPIO_OUTPUT_ACTIVE : GPIO_OUTPUT_INACTIVE);
	}
}

static int udc_stm32_tx(const struct device *dev, struct udc_ep_config *ep_cfg,
			struct net_buf *buf)
{
	struct udc_stm32_data *priv = udc_get_private(dev);
	stm32_status_t status;
	uint8_t *data;
	uint32_t len;

	LOG_DBG("TX ep 0x%02x len %u", ep_cfg->addr, buf->len);

	if (udc_ep_is_busy(ep_cfg)) {
		return 0;
	}

	data = buf->data;
	len = buf->len;

	if (ep_cfg->addr == USB_CONTROL_EP_IN) {
		len = MIN(UDC_STM32_EP0_MAX_PACKET_SIZE, buf->len);
	}

	buf->data += len;
	buf->len -= len;

	status = hal_udc_set_endpoint_transmit(&priv->pcd, ep_cfg->addr, data, len);
	if (status != HAL_OK) {
		LOG_ERR("hal_udc_set_endpoint_transmit failed(0x%02x), %d",
			ep_cfg->addr, (int)status);
		return -EIO;
	}

	udc_ep_set_busy(ep_cfg, true);

	return 0;
}

/* Start accepting packets (OUT transfers) */
static int udc_stm32_initiate_ep_rx(const struct device *dev,
				    struct udc_ep_config *const ep_cfg,
				    struct net_buf *const buf)
{
	struct udc_stm32_data *priv = udc_get_private(dev);
	stm32_status_t status;
	uint32_t rx_size;

	if (ep_cfg->addr == USB_CONTROL_EP_OUT) {
		struct udc_buf_info *bi = udc_get_buf_info(buf);

		if (bi->setup) {
			/* SETUP data will be received without any action */
			return 0;
		}
	}

	/*
	 * NOTE: we don't check udc_ep_is_busy(ep_cfg) here because
	 * this may be called while the endpoint is still *marked*
	 * as busy even though a transaction just ended. In such
	 * situation, the call to `udc_ep_set_busy(true)` at the
	 * end of this function is a no-op.
	 */

	LOG_DBG("RX ep 0x%02x len %u", ep_cfg->addr, buf->size);

	if (ep_cfg->addr == USB_CONTROL_EP_OUT) {
		/*
		 * Keep track of how much data we're expecting from
		 * host so we know when the transfer is complete.
		 * Unlike other endpoints, this bookkeeping isn't
		 * done by the HAL for OUT EP0.
		 */
		priv->ep0_out_wlength = buf->size;

		/* We can receive only up to bMaxPacketSize0 per
		 * call to HAL_PCD_EP_Receive(), regardless of
		 * how much data the host wants to send in total.
		 */
		rx_size = MIN(buf->size, UDC_STM32_EP0_MAX_PACKET_SIZE);
	} else {
		/* One call to HAL_PCD_EP_Receive() is enough,
		 * the HAL will split in multiple receive transfers
		 * and perform all bookkeeping internally.
		 */
		rx_size = buf->size;
	}

	status = hal_udc_set_endpoint_receive(&priv->pcd, ep_cfg->addr, buf->data, rx_size);
	if (status != HAL_OK) {
		LOG_ERR("hal_udc_set_endpoint_receive failed(0x%02x), %d",
			ep_cfg->addr, (int)status);
		return -EIO;
	}

	/* RX started - mark endpoint as busy */
	udc_ep_set_busy(ep_cfg, true);

	return 0;
}


static int udc_stm32_clock_enable(const struct device *dev)
{
	const struct device *const clk = DEVICE_DT_GET(STM32_CLOCK_CONTROL_NODE);
	const struct udc_stm32_config *cfg = dev->config;
	int err;

	if (cfg->num_clocks > 1) {
		if (clock_control_configure(clk, &cfg->pclken[1], NULL) != 0) {
			LOG_ERR("Could not select USB domain clock");
			return -EIO;
		}
	}

	if (clock_control_on(clk, &cfg->pclken[0]) != 0) {
		LOG_ERR("Unable to enable USB clock");
		return -EIO;
	}

	if (IS_ENABLED(CONFIG_UDC_STM32_CLOCK_CHECK) && cfg->num_clocks > 1) {
		uint32_t usb_clock_rate;

		if (clock_control_get_rate(clk, &cfg->pclken[1], &usb_clock_rate) != 0) {
			LOG_ERR("Failed to get USB domain clock rate");
			return -EIO;
		}

		if (usb_clock_rate != MHZ(48)) {
			LOG_ERR("USB Clock is not 48MHz (%d)", usb_clock_rate);
			return -ENOTSUP;
		}
	}

	/* Previous check won't work in case of F1/F3. Add build time check */
#if defined(RCC_CFGR_OTGFSPRE) || defined(RCC_CFGR_USBPRE)

#if (MHZ(48) == CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC) && !defined(STM32_PLL_USBPRE)
	/* PLL output clock is set to 48MHz, it should not be divided */
#warning USBPRE/OTGFSPRE should be set in rcc node
#endif

#endif /* RCC_CFGR_OTGFSPRE / RCC_CFGR_USBPRE */

	/* Configure PHY if applicable (must be after enabling UDC clock) */
	if (cfg->phy != NULL) {
		err = cfg->phy->enable(cfg->phy);
		if (err != 0) {
			LOG_ERR("Failed to enable USB PHY: %d", err);
			return err;
		}
	}

	return 0;
}

static int udc_stm32_clock_disable(const struct device *dev)
{
	const struct device *clk = DEVICE_DT_GET(STM32_CLOCK_CONTROL_NODE);
	const struct udc_stm32_config *cfg = dev->config;
	int err;

	/* Per API contract, disable PHY before USB controller */
	if (cfg->phy != NULL) {
		err = cfg->phy->disable(cfg->phy);
		if (err != 0) {
			LOG_ERR("Failed to disable USB PHY: %d", err);
			return err;
		}
	}

	if (clock_control_off(clk, &cfg->pclken[0]) != 0) {
		LOG_ERR("Unable to disable USB clock");
		return -EIO;
	}

	return 0;
}

void HAL_PCD_DataOutStageCallback(stm32_pcd_handle_t *hpcd, uint8_t epnum)
{
	uint32_t rx_count = HAL_PCD_EP_GetRxCount(hpcd, epnum);
	struct udc_stm32_data *priv = hpcd2data(hpcd);
	struct udc_stm32_msg msg = {
		.type = UDC_STM32_MSG_DATA_OUT,
		.ep = epnum,
		.rx_count = rx_count,
	};
	int err;

	err = k_msgq_put(&priv->msgq_data, &msg, K_NO_WAIT);
	if (err != 0) {
		LOG_ERR("UDC Message queue overrun");
	}
}

static void handle_msg_data_out(struct udc_stm32_data *priv, uint8_t epnum, uint16_t rx_count)
{
	const struct device *dev = priv->dev;
	struct udc_ep_config *ep_cfg;
	uint8_t ep = epnum | USB_EP_DIR_OUT;
	struct net_buf *buf;

	LOG_DBG("DataOut ep 0x%02x",  ep);

	ep_cfg = udc_get_ep_cfg(dev, ep);

	buf = udc_buf_peek(ep_cfg);
	if (unlikely(buf == NULL)) {
		LOG_ERR("ep 0x%02x queue is empty", ep);
		udc_ep_set_busy(ep_cfg, false);
		return;
	}

	/* HAL copies data - we just need to update bookkeeping */
	net_buf_add(buf, rx_count);

	if (ep == USB_CONTROL_EP_OUT) {
		/* Verify that host did not send more data than it promised */
		__ASSERT(buf->len <= priv->ep0_out_wlength,
				"Received more data from Host than expected!");

		/* Check if the data stage is complete */
		if (rx_count == UDC_STM32_EP0_MAX_PACKET_SIZE &&
		    buf->len < priv->ep0_out_wlength) {
			stm32_status_t __maybe_unused status;
			uint32_t rx_size = MIN(net_buf_tailroom(buf),
					       UDC_STM32_EP0_MAX_PACKET_SIZE);

			/* Not yet - prepare to receive more data and wait */
			status = hal_udc_set_endpoint_receive(&priv->pcd, ep_cfg->addr,
							      net_buf_tail(buf), rx_size);
			__ASSERT_NO_MSG(status == HAL_OK);
			return;
		} /* else: buf->len == priv->ep0_out_wlength */
	}

	/* All data received - dequeue packet and submit it to stack */
	buf = udc_buf_get(ep_cfg);
	udc_submit_ep_event(dev, buf, 0);

	/* Prepare next transfer for EP if its queue is not empty */
	buf = udc_buf_peek(ep_cfg);
	if (buf != NULL) {
		udc_stm32_initiate_ep_rx(dev, ep_cfg, buf);
	} else { /* Nothing left to receive: EP is no longer busy */
		udc_ep_set_busy(ep_cfg, false);
	}
}

void HAL_PCD_DataInStageCallback(stm32_pcd_handle_t *hpcd, uint8_t epnum)
{
	struct udc_stm32_data *priv = hpcd2data(hpcd);
	struct udc_stm32_msg msg = {
		.type = UDC_STM32_MSG_DATA_IN,
		.ep = epnum,
	};
	int err;

	err = k_msgq_put(&priv->msgq_data, &msg, K_NO_WAIT);
	if (err != 0) {
		LOG_ERR("UDC Message queue overrun");
	}
}

static void handle_msg_data_in(struct udc_stm32_data *priv, uint8_t epnum)
{
	const struct device *dev = priv->dev;
	struct udc_ep_config *ep_cfg;
	uint8_t ep = epnum | USB_EP_DIR_IN;
	struct net_buf *buf;
	stm32_status_t status;

	LOG_DBG("DataIn ep 0x%02x",  ep);

	ep_cfg = udc_get_ep_cfg(dev, ep);
	udc_ep_set_busy(ep_cfg, false);

	buf = udc_buf_peek(ep_cfg);
	if (unlikely(buf == NULL)) {
		return;
	}

	if (ep == USB_CONTROL_EP_IN && buf->len > 0U) {
		uint32_t len = MIN(UDC_STM32_EP0_MAX_PACKET_SIZE, buf->len);

		status = hal_udc_set_endpoint_transmit(&priv->pcd, ep, buf->data, len);
		if (status != HAL_OK) {
			LOG_ERR("hal_udc_set_endpoint_transmit failed: %d", status);
			__ASSERT_NO_MSG(0);
			return;
		}

		buf->len -= len;
		buf->data += len;

		return;
	}

	if (udc_ep_buf_has_zlp(buf)) {
		udc_ep_buf_clear_zlp(buf);
		status = hal_udc_set_endpoint_transmit(&priv->pcd, ep, buf->data, 0);
		if (status != HAL_OK) {
			LOG_ERR("hal_udc_set_endpoint_transmit failed: %d", status);
			__ASSERT_NO_MSG(0);
		}

		return;
	}

	/* drop reference to packet and submit to stack */
	buf = udc_buf_get(ep_cfg);
	udc_submit_ep_event(dev, buf, 0);

	/* enqueue */
	buf = udc_buf_peek(ep_cfg);
	if (buf != NULL) {
		udc_stm32_tx(dev, ep_cfg, buf);
	}
}

void HAL_PCD_SetupStageCallback(stm32_pcd_handle_t *hpcd)
{
	struct udc_stm32_data *priv = hpcd2data(hpcd);
	struct udc_stm32_msg msg = {.type = UDC_STM32_MSG_SETUP};
	int err;

	err = k_msgq_put(&priv->msgq_data, &msg, K_NO_WAIT);

	if (err < 0) {
		LOG_ERR("UDC Message queue overrun");
	}
}

static void udc_stm32_thread_handler(void *arg1, void *arg2, void *arg3)
{
	const struct device *dev = arg1;
	struct udc_stm32_data *priv = udc_get_private(dev);
	struct udc_stm32_msg msg;

	while (true) {
		k_msgq_get(&priv->msgq_data, &msg, K_FOREVER);

		/*
		 * Ensure we hold the device lock during processing
		 * to avoid race conditions with API entrypoints.
		 */
		udc_lock_internal(dev, K_FOREVER);

		switch (msg.type) {
		case UDC_STM32_MSG_SETUP:
			/* HAL copies SETUP packet contents to pcd.Setup */
#ifdef CONFIG_STM32_HAL2
			const void *setup = priv->pcd.setup;
#else /* CONFIG_STM32_HAL2 */
			const void *setup = priv->pcd.Setup;
#endif /* CONFIG_STM32_HAL2 */

			udc_setup_received(dev, setup);
			break;
		case UDC_STM32_MSG_DATA_IN:
			handle_msg_data_in(priv, msg.ep);
			break;
		case UDC_STM32_MSG_DATA_OUT:
			handle_msg_data_out(priv, msg.ep, msg.rx_count);
			break;
		}

		udc_unlock_internal(dev);
	}
}

#if defined(UDC_STM32_TARGET_IP_ST)
static inline void udc_stm32_mem_init(const struct device *dev)
{
	struct udc_stm32_data *priv = udc_get_private(dev);
	const struct udc_stm32_config *cfg = dev->config;

	/**
	 * Endpoint configuration table is placed at the
	 * beginning of Private Memory Area and consumes
	 * 8 bytes for each endpoint.
	 */
	priv->occupied_mem = 8 * cfg->num_endpoints;
}

static int udc_stm32_ep_mem_config(const struct device *dev,
				   struct udc_ep_config *ep_cfg,
				   bool enable)
{
	struct udc_stm32_data *priv = udc_get_private(dev);
	const struct udc_stm32_config *cfg = dev->config;
	const bool isochronous = ep_cfg->caps.iso;
	uint32_t size;

	/*
	 * Round up request size because the PMA must be accessed
	 * using only word-aligned addresses.
	 */
	size = ROUND_UP(MIN(udc_mps_ep_size(ep_cfg), cfg->ep_mps), 4U);

	if (isochronous) {
		/*
		 * Isochronous EP must be double-buffered.
		 * Allocate two buffers of requested size.
		 */
		size *= 2;
	}

	if (!enable) {
		priv->occupied_mem -= size;
		return 0;
	}

	if (priv->occupied_mem + size >= cfg->dram_size) {
		LOG_ERR("Unable to allocate FIFO for 0x%02x", ep_cfg->addr);
		return -ENOMEM;
	}

	/* Configure PMA offset for the endpoint */
	uint32_t buftype, bufs;

	if (isochronous) {
		/*
		 * hal_udc_pma_config() `pmaaddress` parameter takes two 16-bit
		 * PMA addresses in the high/low 16 bits of fourth u32 parameter
		 */
		const uint16_t buf1_pma_addr = priv->occupied_mem;
		const uint16_t buf2_pma_addr = priv->occupied_mem + (size / 2);

		buftype = STM32_PCD_DBL_BUF;
		bufs = ((uint32_t)buf2_pma_addr << 16) | buf1_pma_addr;
	} else {
		buftype = STM32_PCD_SNG_BUF;
		bufs = priv->occupied_mem;
	}

	if (hal_udc_pma_config(&priv->pcd, ep_cfg->addr, buftype, bufs) != HAL_OK) {
		return -EIO;
	}

	priv->occupied_mem += size;

	return 0;
}

static void st_usb_reset_data_toggle(stm32_pcd_handle_t *hpcd, uint8_t ep_addr)
{
	const uint8_t ep_idx = USB_EP_GET_IDX(ep_addr);
	const bool in_ep = USB_EP_DIR_IS_IN(ep_addr);

#ifdef CONFIG_STM32_HAL2
	if (in_ep) {
		USB_DRD_PCD_CLEAR_TX_DTOG((uint32_t)hpcd->instance, (usb_core_phy_chep_t)ep_idx);
	} else {
		USB_DRD_PCD_CLEAR_RX_DTOG((uint32_t)hpcd->instance, (usb_core_phy_chep_t)ep_idx);
	}
#else /* CONFIG_STM32_HAL2 */
	if (in_ep) {
		PCD_CLEAR_TX_DTOG(hpcd->Instance, ep_idx);
	} else {
		PCD_CLEAR_RX_DTOG(hpcd->Instance, ep_idx);
	}
#endif /* CONFIG_STM32_HAL2 */
}
#else /* UDC_STM32_TARGET_IP_ST */
/*
 * Replacement for HAL_PCDEx_SetTxFiFo() which allows configuring
 * each endpoint's TxFIFO at an arbitrary location in USB SRAM.
 * (the HAL function allocates them consecutively)
 */
static inline void otg_set_ep_txfifo_cfg(stm32_pcd_handle_t *hpcd, uint8_t ep, uint16_t addr,
					 uint16_t size)
{
	/* DIEPTXF0_HNPTXFSIZ and DIEPTXFn have the same layout */
	const uint32_t dieptxf = usb_dwc2_set_dieptxf_inepntxfstaddr(addr)
		| usb_dwc2_set_dieptxf_inepntxfdep(size);
	struct usb_dwc2_reg *otg = hpcd_get_otg_base(hpcd);

	if (ep == 0U) {
		stm32_reg_write(&otg->gnptxfsiz, dieptxf);
	} else {
		stm32_reg_write(&otg->dieptxf[ep - 1U], dieptxf);
	}
}

/* Read back IN endpoint ep's TxFIFO start address and depth. See above. */
static inline void otg_get_ep_txfifo_cfg(stm32_pcd_handle_t *hpcd, uint8_t ep, uint16_t *addr,
					 uint16_t *size)
{
	__ASSERT(ep != 0, "Control endpoint not supported");

	const struct usb_dwc2_reg *otg = hpcd_get_otg_base(hpcd);
	const uint32_t dieptxf = stm32_reg_read(&otg->dieptxf[ep - 1U]);

	*addr = usb_dwc2_get_dieptxf_inepntxfstaddr(dieptxf);
	*size = usb_dwc2_get_dieptxf_inepntxfdep(dieptxf);
}

/* Replacement for HAL_PCDEx_SetRxFiFo() */
static inline void otg_set_rxfifo_size(stm32_pcd_handle_t *hpcd, uint16_t size)
{
	struct usb_dwc2_reg *otg = hpcd_get_otg_base(hpcd);

	stm32_reg_write(&otg->grxfsiz, usb_dwc2_set_grxfsiz(size));
}

/*
 * RxFIFO size in words. In addition to the user-provided baseline, RxFIFO
 * should fit:
 *	- Global OUT NAK (1 word)
 *	- Received packet information (1 word)
 *	- Transfer complete status information (2 words per OUT endpoint)
 *
 * Align user-provided baseline up to 32-bit word size then
 * add this "fixed" overhead to obtain the final RxFIFO size.
 */
#define UDC_STM32_OTG_RXFIFO_WORDS(num_eps)							\
	(DIV_ROUND_UP(CONFIG_UDC_STM32_OTG_RXFIFO_BASELINE_SIZE, 4U) + 2U + 2U * (num_eps))

static void udc_stm32_mem_init(const struct device *dev)
{
	struct udc_stm32_data *priv = udc_get_private(dev);
	const struct udc_stm32_config *cfg = dev->config;
	uint32_t rxfifo_size; /* in words */
	uint32_t ep0_words;
	stm32_status_t __maybe_unused status;

	LOG_DBG("DRAM size: %uB", cfg->dram_size);

	rxfifo_size = UDC_STM32_OTG_RXFIFO_WORDS(cfg->num_endpoints);

	LOG_DBG("RxFIFO size: %uB", rxfifo_size * 4U);

	/*
	 * Configure the RxFIFO.
	 * The RxFIFO is located at the start of the USB SRAM.
	 */
	otg_set_rxfifo_size(&priv->pcd, rxfifo_size);

	/*
	 * Configure the EP0 TxFIFO.
	 * The EP0 TxFIFO is located right after the RxFIFO and holds
	 * g-np-tx-fifo-size words, or one bMaxPacketSize0-sized packet.
	 */
	ep0_words = cfg->ep0_txfifo_words;
	if (ep0_words == 0U) {
		ep0_words = DIV_ROUND_UP(UDC_STM32_EP0_MAX_PACKET_SIZE, 4U);
	}
	otg_set_ep_txfifo_cfg(&priv->pcd, 0, rxfifo_size, ep0_words);

	if (cfg->txfifo_words != NULL) {
		/*
		 * Fixed TxFIFO sizes were provided in DTS: apply static configuration
		 * once here during initialization. The first non-control TxFIFO comes
		 * after the RxFIFO and EP0 TxFIFO; others follow back to back.
		 */
		uint16_t txfifo_addr = rxfifo_size + ep0_words, txfifo_size;

		for (unsigned int i = 1U; i < cfg->num_endpoints; i++) {
			txfifo_size = cfg->txfifo_words[i - 1U];
			otg_set_ep_txfifo_cfg(&priv->pcd, i, txfifo_addr, txfifo_size);
			txfifo_addr += txfifo_size;
		}
	} else {
		/*
		 * Start from a clean allocator: the controller can be re-enabled during
		 * its lifetime, so nothing must survive from a previous init. The RxFIFO
		 * is at the start of the USB SRAM and the EP0 TxFIFO sits immediately
		 * above it, so the per-IN-endpoint TxFIFOs are only ever placed above them.
		 */
		(void)sys_bitarray_clear_region(cfg->sram_bitmap, cfg->sram_bitmap->num_bits, 0);
		(void)sys_bitarray_set_region(cfg->sram_bitmap, rxfifo_size + ep0_words, 0);

		/* Release every IN-endpoint TxFIFO; they are allocated on enable. */
		for (unsigned int i = 1U; i < cfg->num_endpoints; i++) {
			otg_set_ep_txfifo_cfg(&priv->pcd, i, 0U, 0U);
		}
	}
}

static int udc_stm32_ep_mem_config(const struct device *dev,
				   struct udc_ep_config *ep_cfg,
				   bool enable)
{
	struct udc_stm32_data *priv = udc_get_private(dev);
	const struct udc_stm32_config *cfg = dev->config;
	const uint8_t idx = USB_EP_GET_IDX(ep_cfg->addr);
	uint16_t cur_addr, cur_size;
	unsigned int words;
	size_t offset;
	int ret;

	if (!USB_EP_DIR_IS_IN(ep_cfg->addr) || idx == 0U) {
		return 0;
	}

	if (cfg->txfifo_words != NULL) {
		/* TxFIFOs are fixed at init; the endpoint caps keep packets within them */
		return 0;
	}

	/* Release the current reservation, if any, before (re-)allocating. */
	otg_get_ep_txfifo_cfg(&priv->pcd, idx, &cur_addr, &cur_size);
	if (cur_size != 0U) {
		(void)sys_bitarray_free(cfg->sram_bitmap, cur_size, cur_addr);
		otg_set_ep_txfifo_cfg(&priv->pcd, idx, 0U, 0U);
	}

	if (!enable) {
		return 0;
	}

	words = DIV_ROUND_UP(MIN(udc_mps_ep_size(ep_cfg), cfg->ep_mps), 4U);
	words = (words <= 64) ? words * 2 : words;

	ret = sys_bitarray_alloc(cfg->sram_bitmap, words, &offset);
	if (ret != 0) {
		__ASSERT(ret == -ENOSPC, "Unexpected bitarray error %d", ret);
		LOG_ERR("Unable to allocate FIFO for 0x%02x: %d", ep_cfg->addr, ret);
		return -ENOMEM;
	}

	otg_set_ep_txfifo_cfg(&priv->pcd, idx, (uint16_t)offset, (uint16_t)words);

	return 0;
}
#endif /* UDC_STM32_TARGET_IP_ST */

/* Initializes ep_cfg->addr and ep_cfg->caps (except caps.mps) */
static void udc_stm32_init_ep_addr_caps(struct udc_ep_config *ep_cfg, uint8_t ep_addr)
{
	const uint8_t ep_idx = USB_EP_GET_IDX(ep_addr);
	const uint8_t dir = USB_EP_GET_DIR(ep_addr);

	ep_cfg->addr = ep_addr;

	if (dir == USB_EP_DIR_OUT) {
		ep_cfg->caps.out = 1;
	} else {
		ep_cfg->caps.in = 1;
	}

	if (ep_idx == 0u) {
		ep_cfg->caps.control = 1;
	} else {
#if defined(UDC_STM32_TARGET_IP_OTG)
		/* OTG IP: non-control endpoints can be used in any mode */
		ep_cfg->caps.bulk = 1;
		ep_cfg->caps.interrupt = 1;
		ep_cfg->caps.iso = 1;
#else /* UDC_STM32_TARGET_IP_OTG */
		/*
		 * ST USB IP non-control endpoints allocation:
		 *  - first ISO_OUT_EP_NUM accept isochronous OUT only
		 *  - next ISO_IN_EP_NUM accept isochronous IN
		 *  - all others accept bulk/interrupt in any direction
		 */
		const uint32_t num_iso_out = CONFIG_UDC_STM32_STUSB_ISO_OUT_EP_NUM;
		const uint32_t num_iso_in = CONFIG_UDC_STM32_STUSB_ISO_IN_EP_NUM;

		if (ep_idx <= num_iso_out) {
			/* First M endpoints: ISO OUT only */
			ep_cfg->caps.iso = (dir == USB_EP_DIR_OUT) ? 1 : 0;
		} else if (ep_idx <= (num_iso_out + num_iso_in)) {
			/* Next N endpoints: ISO IN only */
			ep_cfg->caps.iso = (dir == USB_EP_DIR_IN) ? 1 : 0;
		} else {
			/* Remaining endpoints: bulk/interrupt mode */
			ep_cfg->caps.bulk = 1;
			ep_cfg->caps.interrupt = 1;
		}
#endif /* UDC_STM32_TARGET_IP_OTG */
	}
}

static void udc_stm32_lock(const struct device *dev)
{
	udc_lock_internal(dev, K_FOREVER);
}

static void udc_stm32_unlock(const struct device *dev)
{
	udc_unlock_internal(dev);
}

int udc_stm32_init(const struct device *dev)
{
	struct udc_stm32_data *priv = udc_get_private(dev);
	const struct udc_stm32_config *cfg = dev->config;
	stm32_status_t status;
	int err;

	err = stm32_usb_pwr_enable();
	if (err != 0) {
		LOG_ERR("Error enabling USB power: %d", err);
		return err;
	}

	if (udc_stm32_clock_enable(dev) < 0) {
		LOG_ERR("Error enabling clock(s)");
		return -EIO;
	}

	/* Wipe and (re)initialize HAL context */
	memset(&priv->pcd, 0, sizeof(priv->pcd));

#ifdef CONFIG_STM32_HAL2
	hal_pcd_config_t pcd_cfg;

	priv->pcd.instance = (hal_pcd_t)cfg->base;
	priv->pcd.endpoints_nbr = cfg->num_endpoints;
	status = HAL_PCD_Init(&priv->pcd, priv->pcd.instance);
	if (status != HAL_OK) {
		LOG_ERR("PCD_Init failed, %d", (int)status);
		return -EIO;
	}

	pcd_cfg.pcd_speed = cfg->selected_speed;
	pcd_cfg.phy_interface = cfg->selected_phy;
	pcd_cfg.sof_enable = IS_ENABLED(CONFIG_UDC_ENABLE_SOF);
	status = HAL_PCD_SetConfig(&priv->pcd, &pcd_cfg);
	if (status != HAL_OK) {
		LOG_ERR("PCD Config failed, %d", (int)status);
		return -EIO;
	}
#else /* CONFIG_STM32_HAL2 */
	priv->pcd.Instance = cfg->base;
	priv->pcd.Init.dev_endpoints = cfg->num_endpoints;
	priv->pcd.Init.ep0_mps = UDC_STM32_EP0_MAX_PACKET_SIZE;
	priv->pcd.Init.phy_itface = cfg->selected_phy;
	priv->pcd.Init.speed = cfg->selected_speed;
	priv->pcd.Init.Sof_enable = IS_ENABLED(CONFIG_UDC_ENABLE_SOF);

	status = HAL_PCD_Init(&priv->pcd);
	if (status != HAL_OK) {
		LOG_ERR("PCD_Init failed, %d", (int)status);
		return -EIO;
	}
#endif /* CONFIG_STM32_HAL2 */

	if (IS_ENABLED(CONFIG_UDC_STM32_OTG_ENABLE_ULPI_DELAY) &&
	    cfg->selected_phy == STM32_PCD_PHY_EXTERNAL_ULPI) {
		struct usb_dwc2_reg *const base = cfg->base;

		stm32_reg_set_bits(&base->dcfg, USB_DWC2_DCFG_XCVRDLY);
	}

	if (HAL_PCD_Stop(&priv->pcd) != HAL_OK) {
		return -EIO;
	}

	return 0;
}

/*
 * Stop and Standby stop the controller's clocks, so keep the SoC out of
 * them while the controller is enabled.
 */
static void udc_stm32_pm_policy_state_lock_get(void)
{
	pm_policy_state_lock_get(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);
	if (IS_ENABLED(CONFIG_PM_S2RAM)) {
		pm_policy_state_lock_get(PM_STATE_SUSPEND_TO_RAM, PM_ALL_SUBSTATES);
	}
}

static void udc_stm32_pm_policy_state_lock_put(void)
{
	pm_policy_state_lock_put(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);
	if (IS_ENABLED(CONFIG_PM_S2RAM)) {
		pm_policy_state_lock_put(PM_STATE_SUSPEND_TO_RAM, PM_ALL_SUBSTATES);
	}
}

static int udc_stm32_enable(const struct device *dev)
{
	struct udc_stm32_data *priv = udc_get_private(dev);
	const struct udc_stm32_config *cfg = dev->config;
	stm32_status_t status;
	int ret;

	LOG_DBG("Enable UDC");

	udc_stm32_mem_init(dev);

	status = HAL_PCD_Start(&priv->pcd);
	if (status != HAL_OK) {
		LOG_ERR("PCD_Start failed, %d", (int)status);
		return -EIO;
	}

	ret = udc_ep_enable_internal(dev, USB_CONTROL_EP_OUT,
				     USB_EP_TYPE_CONTROL,
				     UDC_STM32_EP0_MAX_PACKET_SIZE, 0);
	if (ret != 0) {
		LOG_ERR("Failed enabling ep 0x%02x", USB_CONTROL_EP_OUT);
		return ret;
	}

	ret = udc_ep_enable_internal(dev, USB_CONTROL_EP_IN,
				     USB_EP_TYPE_CONTROL,
				     UDC_STM32_EP0_MAX_PACKET_SIZE, 0);
	if (ret != 0) {
		LOG_ERR("Failed enabling ep 0x%02x", USB_CONTROL_EP_IN);
		return ret;
	}

	irq_enable(cfg->irqn);

	udc_stm32_pm_policy_state_lock_get();

	return 0;
}

static int udc_stm32_disable(const struct device *dev)
{
	struct udc_stm32_data *priv = udc_get_private(dev);
	const struct udc_stm32_config *cfg = dev->config;
	stm32_status_t status;
	int ret = 0;

	irq_disable(cfg->irqn);

	if (udc_ep_disable_internal(dev, USB_CONTROL_EP_OUT) != 0) {
		LOG_ERR("Failed to disable control endpoint");
		ret = -EIO;
		goto out;
	}

	if (udc_ep_disable_internal(dev, USB_CONTROL_EP_IN) != 0) {
		LOG_ERR("Failed to disable control endpoint");
		ret = -EIO;
		goto out;
	}

	status = HAL_PCD_Stop(&priv->pcd);
	if (status != HAL_OK) {
		LOG_ERR("PCD_Stop failed, %d", (int)status);
		ret = -EIO;
	}

out:
	/* udc_disable() marks the controller disabled even when this fails */
	udc_stm32_pm_policy_state_lock_put();

	return ret;
}

static int udc_stm32_shutdown(const struct device *dev)
{
	struct udc_stm32_data *priv = udc_get_private(dev);
	const struct udc_stm32_config *cfg = dev->config;
	int err;

#ifdef CONFIG_STM32_HAL2
	HAL_PCD_DeInit(&priv->pcd);
#else /* CONFIG_STM32_HAL2 */
	stm32_status_t status = HAL_PCD_DeInit(&priv->pcd);
	if (status != HAL_OK) {
		LOG_ERR("PCD_DeInit failed, %d", (int)status);
		/* continue anyway */
	}
#endif /* CONFIG_STM32_HAL2 */

	if (udc_stm32_clock_disable(dev) < 0) {
		LOG_ERR("Error disabling clock(s)");
		/* continue anyway */
	}

	err = stm32_usb_pwr_disable();
	if (err != 0) {
		LOG_ERR("Error disabling USB power: %d", err);
		/* continue anyway */
	}

	if (irq_is_enabled(cfg->irqn)) {
		irq_disable(cfg->irqn);
	}

	return 0;
}

static int udc_stm32_set_address(const struct device *dev, const uint8_t addr)
{
	struct udc_stm32_data *priv = udc_get_private(dev);
	stm32_status_t status;

	LOG_DBG("Set Address %u", addr);

	status = hal_udc_set_device_address(&priv->pcd, addr);
	if (status != HAL_OK) {
		LOG_ERR("hal_udc_set_device_address failed(0x%02x), %d",
			addr, (int)status);
		return -EIO;
	}

	return 0;
}

static int udc_stm32_host_wakeup(const struct device *dev)
{
	struct udc_stm32_data *priv = udc_get_private(dev);
	stm32_status_t status;

	status = hal_udc_remote_wakeup_start(&priv->pcd);
	if (status != HAL_OK) {
		LOG_ERR("hal_udc_remote_wakeup_start, %d", (int)status);
		return -EIO;
	}

	/* Must be active from 1ms to 15ms as per reference manual. */
	k_msleep(2);

	status = hal_udc_remote_wakeup_stop(&priv->pcd);
	if (status != HAL_OK) {
		return -EIO;
	}

	udc_set_suspended(dev, false);
	udc_submit_event(dev, UDC_EVT_RESUME, 0);

	return 0;
}

static int udc_stm32_ep_enable(const struct device *dev,
			       struct udc_ep_config *ep_cfg)
{
	struct udc_stm32_data *priv = udc_get_private(dev);
	stm32_status_t status;
	uint8_t ep_type;
	int ret;

	LOG_DBG("Enable ep 0x%02x", ep_cfg->addr);

	switch (ep_cfg->attributes & USB_EP_TRANSFER_TYPE_MASK) {
	case USB_EP_TYPE_CONTROL:
		ep_type = STM32_PCD_EP_TYPE_CTRL;
		break;
	case USB_EP_TYPE_BULK:
		ep_type = STM32_PCD_EP_TYPE_BULK;
		break;
	case USB_EP_TYPE_INTERRUPT:
		ep_type = STM32_PCD_EP_TYPE_INTR;
		break;
	case USB_EP_TYPE_ISO:
		ep_type = STM32_PCD_EP_TYPE_ISOC;
		break;
	default:
		return -EINVAL;
	}

	ret = udc_stm32_ep_mem_config(dev, ep_cfg, true);
	if (ret != 0) {
		return ret;
	}

	status = hal_udc_open_endpoint(&priv->pcd, ep_cfg->addr,
				       udc_mps_ep_size(ep_cfg), ep_type);
	if (status != HAL_OK) {
		LOG_ERR("hal_udc_open_endpoint failed(0x%02x), %d",
			ep_cfg->addr, (int)status);
		return -EIO;
	}

	return 0;
}

static int udc_stm32_ep_disable(const struct device *dev,
			      struct udc_ep_config *ep_cfg)
{
	struct udc_stm32_data *priv = udc_get_private(dev);
	stm32_status_t status;

	LOG_DBG("Disable ep 0x%02x", ep_cfg->addr);

	status = hal_udc_close_endpoint(&priv->pcd, ep_cfg->addr);
	if (status != HAL_OK) {
		LOG_ERR("hal_udc_close_endpoint failed(0x%02x), %d",
			ep_cfg->addr, (int)status);
		return -EIO;
	}

	return udc_stm32_ep_mem_config(dev, ep_cfg, false);
}

static int udc_stm32_ep_set_halt(const struct device *dev,
				 struct udc_ep_config *ep_cfg)
{
	struct udc_stm32_data *priv = udc_get_private(dev);
	stm32_status_t status;

	LOG_DBG("Halt ep 0x%02x", ep_cfg->addr);

	status = hal_udc_set_endpoint_stall(&priv->pcd, ep_cfg->addr);
	if (status != HAL_OK) {
		LOG_ERR("hal_udc_set_endpoint_stall failed(0x%02x), %d",
			ep_cfg->addr, (int)status);
		return -EIO;
	}

	/* Mark endpoint as halted if not control EP */
	if (USB_EP_GET_IDX(ep_cfg->addr) != 0U) {
		ep_cfg->stat.halted = true;
	}

	return 0;
}

static int udc_stm32_ep_clear_halt(const struct device *dev,
				   struct udc_ep_config *ep_cfg)
{
	struct udc_stm32_data *priv = udc_get_private(dev);
	stm32_status_t status;
	struct net_buf *buf;
	int ret = 0;

	LOG_DBG("Clear halt for ep 0x%02x", ep_cfg->addr);

#if defined(UDC_STM32_TARGET_IP_ST)
	/*
	 * A host may send ClearFeature(ENDPOINT_HALT) to an endpoint that is
	 * not halted, e.g. when it resets a pipe. The HAL implementation of
	 * ClearEndpointStall() for the ST USB IP will always set IN endpoints
	 * to NAK status, but this will prevent any further transfer if the
	 * endpoint is already armed. It will also set OUT endpoints to VALID
	 * status even though we may have no buffer ready to receive data.
	 * Perform the data toggle reset required by the USB Specification
	 * manually in this case to work around the HAL issue.
	 */
	if (!ep_cfg->stat.halted) {
		st_usb_reset_data_toggle(&priv->pcd, ep_cfg->addr);
		return 0;
	}
#endif /* UDC_STM32_TARGET_IP_ST */

	status = hal_udc_clear_endpoint_stall(&priv->pcd, ep_cfg->addr);
	if (status != HAL_OK) {
		LOG_ERR("hal_udc_clear_endpoint_stall failed(0x%02x), %d",
			ep_cfg->addr, (int)status);
		return -EIO;
	}

	/* Clear halt bit from endpoint status */
	ep_cfg->stat.halted = false;

	/* Check if there are transfers queued for EP */
	buf = udc_buf_peek(ep_cfg);
	if (buf != NULL) {
		/*
		 * There is at least one transfer pending.
		 * IN EP transfer can be started only if not busy;
		 * OUT EP transfer should be prepared only if busy.
		 */
		const bool busy = udc_ep_is_busy(ep_cfg);

		if (USB_EP_DIR_IS_IN(ep_cfg->addr) && !busy) {
			udc_stm32_tx(dev, ep_cfg, buf);
		} else if (USB_EP_DIR_IS_OUT(ep_cfg->addr) && !busy) {
			ret = udc_stm32_initiate_ep_rx(dev, ep_cfg, buf);
		}
	}

	return ret;
}

static int udc_stm32_ep_enqueue(const struct device *dev,
				struct udc_ep_config *ep_cfg,
				struct net_buf *buf)
{
	unsigned int lock_key;
	int ret = 0;

	lock_key = irq_lock();

	udc_buf_put(ep_cfg, buf);

	if (USB_EP_DIR_IS_IN(ep_cfg->addr)) {
		if (ep_cfg->stat.halted) {
			LOG_DBG("skip enqueue for halted ep 0x%02x", ep_cfg->addr);
		} else {
			ret = udc_stm32_tx(dev, ep_cfg, buf);
		}
	} else {
		if (!udc_ep_is_busy(ep_cfg)) {
			ret = udc_stm32_initiate_ep_rx(dev, ep_cfg, buf);
		}
	}

	irq_unlock(lock_key);

	return ret;
}

static int udc_stm32_ep_dequeue(const struct device *dev,
				struct udc_ep_config *ep_cfg)
{
	struct udc_stm32_data *priv = udc_get_private(dev);
	__maybe_unused stm32_status_t status;

	LOG_DBG("Dequeue ep 0x%02x", ep_cfg->addr);

	/* TODO: abort OUT endpoints on OTG IP (needs HAL fix?) */
	if (IS_ENABLED(UDC_STM32_TARGET_IP_ST) || USB_EP_DIR_IS_IN(ep_cfg->addr)) {
		status = hal_udc_abort_endpoint_transfer(&priv->pcd, ep_cfg->addr);
		if (status != HAL_OK) {
			LOG_ERR("Failed to abort endpoint 0x%02x: %u", ep_cfg->addr, status);
		}
	}

	if (IS_ENABLED(UDC_STM32_TARGET_IP_ST) || USB_EP_DIR_IS_IN(ep_cfg->addr)) {
		/*
		 * On ST USB IP, there is no restriction on flush.
		 * On ST OTG_FS/OTG_HS, the TxFIFOs are per-endpoint
		 * and can be flushed safely, but the RxFIFO is shared
		 * by all endpoints and should not be flushed to avoid
		 * data loss. Once hal_udc_abort_endpoint_transfer()
		 * returns, all data in the RxFIFO that would have been
		 * delivered to that endpoint should already be flushed.
		 */
		status = hal_udc_flush_endpoint(&priv->pcd, ep_cfg->addr);
		__ASSERT_NO_MSG(status == HAL_OK);
	}

	udc_ep_cancel_queued(dev, ep_cfg);

	udc_ep_set_busy(ep_cfg, false);

	return 0;
}

static enum udc_bus_speed udc_stm32_device_speed(const struct device *dev)
{
	struct udc_stm32_data *priv = udc_get_private(dev);

#ifdef CONFIG_STM32_HAL2
	/*
	 * Note use of hal_pcd_device_spped_t here with values
	 * named HAL_PCD_DEVICE_SPEED_xxx, differing from the
	 * hal_pcd_speed_t part of the configuration consumed
	 * by HAL_PCD_SetConfig() and which has values named
	 * HAL_PCD_SPEED_xxx (no device!).
	 *
	 * For simplicity, use the raw HAL_PCD_DEVICE_SPEED_xxx
	 * with a gate here instead of definition compatibility
	 * aliases that would be useless on HAL1.
	 */
	hal_pcd_device_speed_t speed = HAL_PCD_GetDeviceSpeed(&priv->pcd);

#ifdef USB_OTG_HS
	if (speed == HAL_PCD_DEVICE_SPEED_HS) {
		return UDC_BUS_SPEED_HS;
	}
#endif /* USB_OTG_HS */

	if (speed == HAL_PCD_DEVICE_SPEED_FS) {
		return UDC_BUS_SPEED_FS;
	}
#else /* CONFIG_STM32_HAL2 */
	/*
	 * N.B.: pcd.Init.speed is used here on purpose instead
	 * of udc_stm32_config::selected_speed because HAL updates
	 * this field after USB enumeration to reflect actual bus speed.
	 *
	 * N.B. 2: we use the STM32_PCD_SPEED_xxx aliases here because
	 * they smooth out the inconsistent presence of the underlying
	 * PCD_SPEED_xxx macros across series. On HAL1, the same macros
	 * are used for values that ought to be hal_pcd_device_t and
	 * hal_pcd_device_speed_t in HAL2.
	 */

	if (priv->pcd.Init.speed == STM32_PCD_SPEED_HS) {
		return UDC_BUS_SPEED_HS;
	}

	if (priv->pcd.Init.speed == STM32_PCD_SPEED_HS_IN_FS ||
	    priv->pcd.Init.speed == STM32_PCD_SPEED_FS) {
		return UDC_BUS_SPEED_FS;
	}
#endif /* CONFIG_STM32_HAL2 */

	return UDC_BUS_UNKNOWN;
}

static const struct udc_api udc_stm32_api = {
	.lock = udc_stm32_lock,
	.unlock = udc_stm32_unlock,
	.init = udc_stm32_init,
	.enable = udc_stm32_enable,
	.disable = udc_stm32_disable,
	.shutdown = udc_stm32_shutdown,
	.set_address = udc_stm32_set_address,
	.host_wakeup = udc_stm32_host_wakeup,
	.ep_try_config = NULL,
	.ep_enable = udc_stm32_ep_enable,
	.ep_disable = udc_stm32_ep_disable,
	.ep_set_halt = udc_stm32_ep_set_halt,
	.ep_clear_halt = udc_stm32_ep_clear_halt,
	.ep_enqueue = udc_stm32_ep_enqueue,
	.ep_dequeue = udc_stm32_ep_dequeue,
	.device_speed = udc_stm32_device_speed,
};

static int udc_stm32_driver_preinit(const struct device *dev)
{
	struct udc_stm32_data *priv = udc_get_private(dev);
	const struct udc_stm32_config *cfg = dev->config;
	struct udc_data *data = dev->data;
	const uint32_t bulk_mps = (cfg->selected_speed == STM32_PCD_SPEED_HS) ? 512U : 8U;
	int err;

	for (unsigned int i = 0; i < cfg->num_endpoints; i++) {
		udc_stm32_init_ep_addr_caps(cfg->out_eps + i, USB_EP_DIR_OUT | i);
		if (i == 0) {
			cfg->out_eps[i].caps.mps = UDC_STM32_EP0_MAX_PACKET_SIZE;
		} else {
			cfg->out_eps[i].caps.mps = cfg->ep_mps;
		}

		err = udc_register_ep(dev, cfg->out_eps + i);
		if (err != 0) {
			LOG_ERR("Failed to register endpoint");
			return err;
		}
	}

	for (unsigned int i = 0; i < cfg->num_endpoints; i++) {
		udc_stm32_init_ep_addr_caps(cfg->in_eps + i, USB_EP_DIR_IN | i);
		if (i == 0) {
			cfg->in_eps[i].caps.mps = UDC_STM32_EP0_MAX_PACKET_SIZE;
		} else if (cfg->txfifo_words != NULL) {
			/* Fixed TxFIFO: offer only packets that fit, as udc_dwc2 does */
			const uint32_t fifo_bytes = cfg->txfifo_words[i - 1U] * 4U;

			cfg->in_eps[i].caps.mps = MIN(fifo_bytes, cfg->ep_mps);

			/*
			 * Advertise bulk capability only if endpoint can fit
			 * the minimum bulk size allowed by the Specification.
			 * udc_dwc2 does the same; the stack does not check it.
			 */
			cfg->in_eps[i].caps.bulk = (fifo_bytes >= bulk_mps);
		} else {
			cfg->in_eps[i].caps.mps = cfg->ep_mps;
		}

		err = udc_register_ep(dev, cfg->in_eps + i);
		if (err != 0) {
			LOG_ERR("Failed to register endpoint");
			return err;
		}
	}

	data->caps.rwup = true;
	data->caps.addr_before_status = true;
	data->caps.mps0 = UDC_MPS0_64;
	if (cfg->selected_speed == STM32_PCD_SPEED_HS) {
		data->caps.hs = true;
	}

	priv->dev = dev;

	k_msgq_init(&priv->msgq_data, priv->msgq_buf, sizeof(struct udc_stm32_msg),
		    CONFIG_UDC_STM32_MAX_QMESSAGES);

	k_thread_create(&priv->thread_data, cfg->thread_stack,
			cfg->thread_stack_size, udc_stm32_thread_handler,
			(void *)dev, NULL, NULL, K_PRIO_COOP(CONFIG_UDC_STM32_THREAD_PRIORITY),
			K_ESSENTIAL, K_NO_WAIT);
	k_thread_name_set(&priv->thread_data, dev->name);

	/*
	 * Note that this really only configures the interrupt priority;
	 * IRQn-to-ISR mapping is done at build time by IRQ_CONNECT().
	 */
	cfg->irq_connect();

	err = pinctrl_apply_state(cfg->pinctrl, PINCTRL_STATE_DEFAULT);

	/* Ignore -ENOENT returned on series without pinctrl */
	if (err < 0 && err != -ENOENT) {
		LOG_ERR("USB pinctrl setup failed (%d)", err);
		return err;
	}

#ifdef SYSCFG_CFGR1_USB_IT_RMP
	/*
	 * STM32F302/F303: USB IRQ collides with CAN_1 IRQ (§14.1.3, RM0316)
	 * Remap IRQ by default to enable use of both IPs simultaneoulsy
	 * This should be done before calling any HAL function
	 */
	if (LL_APB2_GRP1_IsEnabledClock(LL_APB2_GRP1_PERIPH_SYSCFG)) {
		LL_SYSCFG_EnableRemapIT_USB();
	} else {
		LOG_ERR("System Configuration Controller clock is "
			"disabled. Unable to enable IRQ remapping.");
	}
#endif

	if (cfg->ulpi_reset_gpio.port != NULL) {
		if (!gpio_is_ready_dt(&cfg->ulpi_reset_gpio)) {
			LOG_ERR("Reset GPIO device not ready");
			return -EINVAL;
		}
		if (gpio_pin_configure_dt(&cfg->ulpi_reset_gpio, GPIO_OUTPUT_INACTIVE) != 0) {
			LOG_ERR("Couldn't configure reset pin");
			return -EIO;
		}
	}

	return 0;
}

/* RxFIFO + EP0 TxFIFO + IN-endpoint TxFIFOs from devicetree, in words */
#define UDC_STM32_OTG_FIFO_WORDS(node_id)							\
	(UDC_STM32_OTG_RXFIFO_WORDS(DT_PROP(node_id, num_bidir_endpoints)) +			\
	 DT_PROP(node_id, g_np_tx_fifo_size) +							\
	 (DT_FOREACH_PROP_ELEM_SEP(node_id, g_tx_fifo_size, DT_PROP_BY_IDX, (+))))

/* TxFIFO depths of IN endpoints 1..n, if set in devicetree */
#define UDC_STM32_TXFIFO_DEFINE(node_id, ord)							\
	BUILD_ASSERT(DT_NODE_HAS_PROP(node_id, g_np_tx_fifo_size) ==				\
		     DT_NODE_HAS_PROP(node_id, g_tx_fifo_size),					\
		     "g-np-tx-fifo-size and g-tx-fifo-size must be set together");		\
	IF_ENABLED(DT_NODE_HAS_PROP(node_id, g_tx_fifo_size), (				\
	BUILD_ASSERT(UDC_STM32_OTG_FIFO_WORDS(node_id) <= DT_PROP(node_id, ram_size) / 4U,	\
		     "RxFIFO, g-np-tx-fifo-size and g-tx-fifo-size exceed ram-size");		\
	BUILD_ASSERT(DT_PROP_LEN(node_id, g_tx_fifo_size) ==					\
		     DT_PROP(node_id, num_bidir_endpoints) - 1,					\
		     "g-tx-fifo-size needs one entry per IN endpoint (num-bidir-endpoints - 1)");\
	static const uint16_t CONCAT(udc, ord, _txfifo_words)[] =				\
		DT_PROP(node_id, g_tx_fifo_size);))

#define UDC_STM32_TXFIFO_GET(node_id, ord)							\
	COND_CODE_1(DT_NODE_HAS_PROP(node_id, g_tx_fifo_size),				\
		    (CONCAT(udc, ord, _txfifo_words)), (NULL))

/*
 * Note the usage of device ordinals to create per-instance symbol
 * names, whereas most other STM32 drivers use the "instance number"
 * for this purpose instead. Unlike most drivers, we can instantiate
 * devices with different compatibles *in a single build* such as on
 * SoCs with one OTGHS + one OTGFS. The instance number is unique only
 * for *one* given compatible so it cannot be used here because there
 * are multiple compatibles. Device ordinals are globally unique and
 * look similar to instance numbers so they fit nice as replacement.
 */
#define UDC_STM32_DEFINE(node_id, phy_node, ord, _irq_name)					\
	K_KERNEL_STACK_DEFINE(CONCAT(udc, ord, _thr_stk), CONFIG_UDC_STM32_STACK_SIZE);		\
												\
	static struct udc_ep_config CONCAT(udc, ord, _in_ep_cfg)				\
		[DT_PROP(node_id, num_bidir_endpoints)];					\
	static struct udc_ep_config CONCAT(udc, ord, _out_ep_cfg)				\
		[DT_PROP(node_id, num_bidir_endpoints)];					\
												\
	static struct udc_stm32_data CONCAT(udc, ord, _priv);					\
												\
	IF_DISABLED(DT_NODE_HAS_PROP(node_id, g_tx_fifo_size), (				\
	SYS_BITARRAY_DEFINE_STATIC(CONCAT(udc, ord, _sram_ba),					\
				   DT_PROP(node_id, ram_size) / 4U);))				\
												\
	UDC_STM32_TXFIFO_DEFINE(node_id, ord)							\
												\
	static struct udc_data CONCAT(udc, ord, _data) = {					\
		.mutex = Z_MUTEX_INITIALIZER(CONCAT(udc, ord, _data).mutex),			\
		.priv = &CONCAT(udc, ord, _priv),						\
	};											\
												\
	static void CONCAT(udc, ord, _irq_connect)(void) {					\
		IRQ_CONNECT(									\
			DT_IRQ_BY_NAME(node_id, _irq_name, irq),				\
			DT_IRQ_BY_NAME(node_id, _irq_name, priority),				\
			HAL_PCD_IRQHandler, &CONCAT(udc, ord, _priv).pcd, 0);			\
	}											\
												\
	PINCTRL_DT_DEFINE(node_id);								\
												\
	static const struct stm32_pclken CONCAT(udc, ord, _pclken)[] =				\
		STM32_DT_CLOCKS(node_id);							\
												\
	static const struct udc_stm32_config CONCAT(udc, ord, _cfg) = {				\
		.base = (void *)DT_REG_ADDR(node_id),						\
		.num_endpoints = DT_PROP(node_id, num_bidir_endpoints),				\
		.dram_size = DT_PROP(node_id, ram_size),					\
		.sram_bitmap = COND_CODE_1(DT_NODE_HAS_PROP(node_id, g_tx_fifo_size),		\
					   (NULL), (&CONCAT(udc, ord, _sram_ba))),		\
		.ep0_txfifo_words = DT_PROP_OR(node_id, g_np_tx_fifo_size, 0),			\
		.txfifo_words = UDC_STM32_TXFIFO_GET(node_id, ord),				\
		.irq_connect = &CONCAT(udc, ord, _irq_connect),					\
		.irqn = DT_IRQ_BY_NAME(node_id, _irq_name, irq),				\
		.pclken = (struct stm32_pclken *)&CONCAT(udc, ord, _pclken),			\
		.num_clocks = DT_NUM_CLOCKS(node_id),						\
		.pinctrl = PINCTRL_DT_DEV_CONFIG_GET(node_id),					\
		.phy = USB_STM32_PHY_PSEUDODEV_GET_OR_NULL(node_id),				\
		.in_eps = CONCAT(udc, ord, _in_ep_cfg),						\
		.out_eps = CONCAT(udc, ord, _out_ep_cfg),					\
		.ep_mps = UDC_STM32_NODE_EP_MPS(node_id),					\
		.selected_phy = UDC_STM32_NODE_PHY_ITFACE(node_id),				\
		.selected_speed = UDC_STM32_NODE_SPEED(node_id),				\
		.thread_stack = CONCAT(udc, ord, _thr_stk),					\
		.thread_stack_size = K_KERNEL_STACK_SIZEOF(CONCAT(udc, ord, _thr_stk)),		\
		.disconnect_gpio = GPIO_DT_SPEC_GET_OR(node_id, disconnect_gpios, {0}),		\
		.ulpi_reset_gpio = GPIO_DT_SPEC_GET_OR(phy_node, reset_gpios, {0}),		\
	};											\
												\
	DEVICE_DT_DEFINE(node_id, udc_stm32_driver_preinit, NULL, &CONCAT(udc, ord, _data),	\
		&CONCAT(udc, ord, _cfg), POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEVICE,	\
		&udc_stm32_api);

#define UDC_STM32_FOREACH_DEFINE(node_id, _irq_name)						\
	UDC_STM32_DEFINE(node_id, USB_STM32_PHY(node_id), DT_DEP_ORD(node_id), _irq_name)

/* Third argument = name of global IRQ */
DT_FOREACH_STATUS_OKAY_VARGS(st_stm32_otghs, UDC_STM32_FOREACH_DEFINE, otghs)
DT_FOREACH_STATUS_OKAY_VARGS(st_stm32_otgfs, UDC_STM32_FOREACH_DEFINE, otgfs)
DT_FOREACH_STATUS_OKAY_VARGS(st_stm32_usb, UDC_STM32_FOREACH_DEFINE, usb)
