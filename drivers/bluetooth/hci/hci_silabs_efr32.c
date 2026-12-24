/*
 * Copyright (c) 2023 Antmicro <www.antmicro.com>
 * Copyright (c) 2026 Silicon Laboratories Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/bluetooth.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>

#include <sl_btctrl_linklayer.h>
#include <sl_hci_common_transport.h>
#include <sl_rail_util_compatible_pa.h>
#include <sl_rail.h>
#include <sl_rail_ble.h>
#include <soc_radio.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(bt_hci_driver_efr32, CONFIG_BT_HCI_DRIVER_LOG_LEVEL);

#define DT_DRV_COMPAT silabs_bt_hci_efr32

struct efr_hci_data {
	/* bt_hci_driver_data must be first */
	struct bt_hci_driver_data common;

	struct k_thread ll_thread;
	struct k_thread rx_thread;

	/* Given when ll_events holds events for the link layer thread */
	struct k_sem ll_sem;

	/* Events mask for Link Layer */
	atomic_t ll_events;

	/* HCI packet from the Controller, valid until sl_btctrl_hci_transmit_complete() */
	struct {
		const uint8_t *data;
		int16_t len;
	} rx_pkt;

	/* Given when rx_pkt holds a packet for the HCI RX thread */
	struct k_sem rx_sem;

	K_KERNEL_STACK_MEMBER(ll_stack, CONFIG_BT_SILABS_EFR32_LINK_LAYER_STACK_SIZE);
	K_KERNEL_STACK_MEMBER(rx_stack, CONFIG_BT_DRV_RX_STACK_SIZE);
};

/* Interface with the Silicon Labs Controller library. The library references or defines the
 * symbols below by name.
 */

/* FIXME: this function should come from the SiSDK headers! */
int16_t BTLE_LL_SetMaxPower(int16_t power);

/* Link layer configuration flag "Enable Advertisement Channel Info" (flag 0x00000008 of the
 * HCI_VS_SiliconLabs_Configure command, set flags key). With it the Controller adds
 * the primary advertising channel index of a received legacy advertising PDU as the last octet
 * of Data, counted in Data_Length, in LE Advertising Report and LE Extended Advertising Report
 * events.
 */
#define EFR_LL_FLAG_ADV_CHAN_INFO 0x00000008U

/* The HCI device lists adv-report-chan-idx in its bt-hci-ext devicetree property */
#define EFR_HCI_ADV_REPORT_CHAN_IDX \
	(DT_INST_ENUM_HAS_VALUE(0, bt_hci_ext, adv_report_chan_idx) != 0)

const struct {
	uint32_t buffer_memory_size;
} sli_bluetooth_common_default_config = {
	.buffer_memory_size = CONFIG_BT_SILABS_EFR32_BUFFER_MEMORY,
};

/* Called by the Controller, in the link layer thread, to pass an HCI packet (H4 packet type
 * first) to the Host. That thread must not wait for Host buffers: the HCI RX thread copies the
 * packet and then calls sl_btctrl_hci_transmit_complete(); until then the Controller keeps data
 * unchanged and holds back its next packet. Returns 0, also for a packet that the HCI RX thread
 * then drops.
 */
uint32_t hci_common_transport_transmit(uint8_t *data, int16_t len)
{
	struct efr_hci_data *hci = DEVICE_DT_INST_GET(0)->data;

	hci->rx_pkt.data = data;
	hci->rx_pkt.len = len;
	k_sem_give(&hci->rx_sem);

	return 0;
}

/* Called by the Controller when it has link layer work pending, such as radio events, scheduler
 * requests or HCI commands. Wakes up the link layer thread, which passes the events to
 * sl_btctrl_process_events().
 */
void sl_btctrl_raise_events(uint32_t events)
{
	struct efr_hci_data *hci = DEVICE_DT_INST_GET(0)->data;

	(void)atomic_or(&hci->ll_events, events);
	k_sem_give(&hci->ll_sem);
}

void sli_btctrl_events_init(void)
{
	struct efr_hci_data *hci = DEVICE_DT_INST_GET(0)->data;

	(void)atomic_clear(&hci->ll_events);
}

static bool efr_hci_is_evt_discardable(const struct bt_hci_evt_hdr *hdr, const uint8_t *params,
				       int16_t params_len)
{
	switch (hdr->evt) {
	case BT_HCI_EVT_LE_META_EVENT: {
		struct bt_hci_evt_le_meta_event *meta_evt = (void *)params;

		if (params_len < sizeof(*meta_evt)) {
			return false;
		}
		params += sizeof(*meta_evt);
		params_len -= sizeof(*meta_evt);

		switch (meta_evt->subevent) {
		case BT_HCI_EVT_LE_ADVERTISING_REPORT:
			return true;
		case BT_HCI_EVT_LE_EXT_ADVERTISING_REPORT: {
			struct bt_hci_evt_le_ext_advertising_report *evt = (void *)params;

			if (!IS_ENABLED(CONFIG_BT_EXT_ADV)) {
				return false;
			}

			if (params_len < sizeof(*evt) + sizeof(*evt->adv_info)) {
				return false;
			}

			uint16_t adv_evt_type = sys_le16_to_cpu(evt->adv_info[0].evt_type);

			/* Never discard if the event could be part of a multi-part report event,
			 * because the missing part could confuse the BT host.
			 */
			return (evt->num_reports == 1) &&
			       ((adv_evt_type & BT_HCI_LE_ADV_EVT_TYPE_LEGACY) != 0);
		}
		default:
			return false;
		}
	}
	default:
		return false;
	}
}

/* Move the channel index that the Controller adds to the reports of legacy advertising PDUs
 * (EFR_LL_FLAG_ADV_CHAN_INFO) to where the adv-report-chan-idx HCI extension puts it: after
 * RSSI in LE Advertising Report, after Data and not counted in Data_Length in LE Extended
 * Advertising Report. The event length does not change.
 */
static void efr_hci_adv_report_chan_idx(uint8_t *params, size_t params_len)
{
	const struct bt_hci_evt_le_meta_event *meta_evt = (void *)params;
	size_t off = sizeof(*meta_evt) + 1U;
	uint8_t num_reports;

	if (params_len < off) {
		return;
	}

	num_reports = params[sizeof(*meta_evt)];

	switch (meta_evt->subevent) {
	case BT_HCI_EVT_LE_ADVERTISING_REPORT:
		for (uint8_t i = 0U; i < num_reports; i++) {
			struct bt_hci_evt_le_advertising_info *info = (void *)&params[off];
			uint8_t chan_idx;

			/* Data, channel index, RSSI */
			if ((params_len - off) < sizeof(*info) ||
			    info->length == 0U ||
			    (params_len - off) < (sizeof(*info) + (size_t)info->length + 1U)) {
				LOG_WRN("Advertising report without channel index");
				return;
			}

			/* Data, RSSI, channel index */
			chan_idx = info->data[info->length - 1U];
			info->data[info->length - 1U] = info->data[info->length];
			info->data[info->length] = chan_idx;
			info->length--;

			off += sizeof(*info) + (size_t)info->length + 2U;
		}
		break;
	case BT_HCI_EVT_LE_EXT_ADVERTISING_REPORT:
		for (uint8_t i = 0U; i < num_reports; i++) {
			struct bt_hci_evt_le_ext_advertising_info *info = (void *)&params[off];
			uint16_t evt_type;

			if ((params_len - off) < sizeof(*info) ||
			    (params_len - off) < (sizeof(*info) + (size_t)info->length)) {
				return;
			}

			evt_type = sys_le16_to_cpu(info->evt_type);
			if ((evt_type & BT_HCI_LE_ADV_EVT_TYPE_LEGACY) != 0U) {
				if (info->length == 0U) {
					LOG_WRN("Advertising report without channel index");
					return;
				}

				/* The channel index stays in place, after Data */
				info->length--;
				off += 1U;
			}

			off += sizeof(*info) + (size_t)info->length;
		}
		break;
	default:
		break;
	}
}

static struct net_buf *efr_hci_recv_evt(const uint8_t *data, const uint16_t len)
{
	struct net_buf *buf;
	uint8_t *evt;
	bool discardable;
	size_t buf_tailroom;
	const struct bt_hci_evt_hdr *hdr = (void *)data;
	const uint8_t *params = &data[sizeof(*hdr)];
	const int16_t params_len = len - sizeof(*hdr);

	if (len < sizeof(*hdr)) {
		LOG_ERR("Event header is missing");
		return NULL;
	}

	discardable = efr_hci_is_evt_discardable(hdr, params, params_len);
	buf = bt_buf_get_evt(hdr->evt, discardable, discardable ? K_NO_WAIT : K_FOREVER);
	if (!buf) {
		LOG_DBG("Discardable buffer pool full, ignoring event");
		return buf;
	}

	buf_tailroom = net_buf_tailroom(buf);
	if (len > buf_tailroom) {
		LOG_ERR("Event too long for buffer: %u > %zu", len, buf_tailroom);
		net_buf_unref(buf);
		return NULL;
	}

	evt = net_buf_add_mem(buf, data, len);

	if (EFR_HCI_ADV_REPORT_CHAN_IDX &&
	    hdr->evt == BT_HCI_EVT_LE_META_EVENT) {
		efr_hci_adv_report_chan_idx(&evt[sizeof(*hdr)], (size_t)len - sizeof(*hdr));
	}

	return buf;
}

static struct net_buf *efr_hci_recv_acl(const uint8_t *data, const uint16_t len)
{
	struct net_buf *buf = bt_buf_get_rx(BT_BUF_ACL_IN, K_FOREVER);
	size_t buf_tailroom = net_buf_tailroom(buf);

	if (len > buf_tailroom) {
		LOG_ERR("ACL data too long for buffer: %u > %zu", len, buf_tailroom);
		net_buf_unref(buf);
		return NULL;
	}

	net_buf_add_mem(buf, data, len);

	return buf;
}

static struct net_buf *efr_hci_recv_pkt(const uint8_t *data, int16_t len)
{
	uint8_t packet_type;

	LOG_HEXDUMP_DBG(data, len, "host packet data:");

	if (len < 1) {
		LOG_ERR("HCI packet type is missing");
		return NULL;
	}

	packet_type = data[0];
	/* drop packet type from the frame buffer - it is no longer needed */
	data += 1;
	len -= 1;

	switch (packet_type) {
	case BT_HCI_H4_EVT:
		return efr_hci_recv_evt(data, len);
	case BT_HCI_H4_ACL:
		return efr_hci_recv_acl(data, len);
	default:
		LOG_ERR("Unknown HCI type: %d", packet_type);
		return NULL;
	}
}

static int efr_hci_send(const struct device *dev, struct net_buf *buf)
{
	int rv;

	ARG_UNUSED(dev);

	rv = hci_common_transport_receive(buf->data, buf->len, true);

	if (rv != 0) {
		return rv;
	}

	net_buf_unref(buf);
	return 0;
}

/**
 * The HCI driver thread simply waits for the LL semaphore to signal that
 * it has an event to handle, whether it's from the radio, its own scheduler,
 * or an HCI event to pass upstairs. The sl_btctrl_process_events function call will
 * take care of all of them, and add HCI events to the HCI queue when applicable.
 */
static void efr_hci_ll_thread_func(void *p1, void *p2, void *p3)
{
	const struct device *dev = p1;
	struct efr_hci_data *hci = dev->data;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (true) {
		uint32_t events;

		(void)k_sem_take(&hci->ll_sem, K_FOREVER);
		events = atomic_clear(&hci->ll_events);
		sl_btctrl_process_events(events);
	}
}

static void efr_hci_rx_thread_func(void *p1, void *p2, void *p3)
{
	const struct device *dev = p1;
	struct efr_hci_data *hci = dev->data;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (true) {
		struct net_buf *buf;

		(void)k_sem_take(&hci->rx_sem, K_FOREVER);
		buf = efr_hci_recv_pkt(hci->rx_pkt.data, hci->rx_pkt.len);
		/* From here on the Controller may hand over its next packet in rx_pkt */
		sl_btctrl_hci_transmit_complete(0);

		if (buf != NULL) {
			bt_hci_recv(dev, buf);
		}
	}
}

static void efr_hci_set_tx_power(int16_t max_power_dbm)
{
	const int16_t max_power_cbm = max_power_dbm * 10;
	const int16_t actual_max_power_cbm = BTLE_LL_SetMaxPower(max_power_cbm);
	const int16_t actual_max_power_dbm = DIV_ROUND_CLOSEST(actual_max_power_cbm, 10);

	if (actual_max_power_dbm != max_power_dbm) {
		LOG_WRN("Unable to set max TX power to %d dBm, actual max is %d dBm", max_power_dbm,
			actual_max_power_dbm);
	}
}

static int efr_hci_open(const struct device *dev)
{
	struct efr_hci_data *hci = dev->data;
	int ret;
	sl_status_t sl_status;

	BUILD_ASSERT(CONFIG_NUM_METAIRQ_PRIORITIES > 0,
		     "Config NUM_METAIRQ_PRIORITIES must be greater than 0");
	BUILD_ASSERT(CONFIG_BT_SILABS_EFR32_LL_THREAD_PRIO < CONFIG_NUM_METAIRQ_PRIORITIES,
		     "Config BT_SILABS_EFR32_LL_THREAD_PRIO must be a meta-IRQ priority");

	/* efr_hci_close() and a failed open stop the threads before sl_btctrl_deinit(), so events
	 * raised in between by sl_btctrl_raise_events() and a packet handed over in rx_pkt can
	 * be left over. Drop them: the LL thread starts before sl_btctrl_init() and would pass
	 * stale events to sl_btctrl_process_events() on a deinitialized Controller, and the HCI RX
	 * thread would complete a packet that the new Controller never sent.
	 */
	k_sem_reset(&hci->ll_sem);
	(void)atomic_clear(&hci->ll_events);
	k_sem_reset(&hci->rx_sem);

	(void)k_thread_create(&hci->ll_thread, hci->ll_stack, K_KERNEL_STACK_SIZEOF(hci->ll_stack),
			      efr_hci_ll_thread_func, (void *)dev, NULL, NULL,
			      K_PRIO_COOP(CONFIG_BT_SILABS_EFR32_LL_THREAD_PRIO), 0, K_NO_WAIT);
	(void)k_thread_name_set(&hci->ll_thread, "EFR32 LL");

	(void)k_thread_create(&hci->rx_thread, hci->rx_stack, K_KERNEL_STACK_SIZEOF(hci->rx_stack),
			      efr_hci_rx_thread_func, (void *)dev, NULL, NULL,
			      K_PRIO_COOP(CONFIG_BT_DRIVER_RX_HIGH_PRIO), 0, K_NO_WAIT);
	(void)k_thread_name_set(&hci->rx_thread, "EFR32 HCI RX");

	sl_rail_util_pa_init();

	/* Initialize Controller features based on Kconfig values */
	sl_status = sl_btctrl_init();
	if (sl_status != SL_STATUS_OK) {
		LOG_ERR("sl_bt_controller_init failed, status=%d", sl_status);
		ret = -EIO;
		goto deinit;
	}

	efr_hci_set_tx_power(CONFIG_BT_CTLR_TX_PWR_ANTENNA);

	if (EFR_HCI_ADV_REPORT_CHAN_IDX) {
		sl_btctrl_set_config_flags(EFR_LL_FLAG_ADV_CHAN_INFO);
	}

	if (IS_ENABLED(CONFIG_BT_CHANNEL_SOUNDING)) {
		/* The Controller takes the number of Channel Sounding antennas from RAIL, which
		 * has none until they are configured: the Controller then reports zero antennas
		 * in its capabilities and disallows the LE CS Test command. Configure a single
		 * antenna with no offset.
		 */
		static const int16_t antenna_offset_cm[SL_RAIL_BLE_CS_MAX_ANTENNAS];
		const sl_rail_ble_cs_antenna_config_t antenna_config = {
			.antenna_count = 1U,
			.p_antenna_offset_cm = antenna_offset_cm,
		};
		sl_rail_status_t status;

		status = sl_rail_ble_config_cs_antenna(sli_btctrl_get_radio_context_handle(),
						       &antenna_config);
		if (status != SL_RAIL_STATUS_NO_ERROR) {
			LOG_ERR("RAIL: failed to configure CS antenna, status=%d", status);
			ret = -EIO;
			goto deinit;
		}
	}

	if (IS_ENABLED(CONFIG_PM)) {
		sl_rail_timer_sync_config_t timer_sync_config = SL_RAIL_TIMER_SYNC_DEFAULT;
		sl_rail_status_t status;

		status = sl_rail_config_sleep(sli_btctrl_get_radio_context_handle(),
					      &timer_sync_config);
		if (status != SL_RAIL_STATUS_NO_ERROR) {
			LOG_ERR("RAIL: failed to configure sleep, status=%d", status);
			ret = -EIO;
			goto deinit;
		}

		status = sl_rail_init_power_manager();
		if (status != SL_RAIL_STATUS_NO_ERROR) {
			LOG_ERR("RAIL: failed to initialize power management, status=%d",
					status);
			ret = -EIO;
			goto deinit;
		}
	}

	/* Set up interrupts after Controller init, because it will overwrite them. */
	rail_isr_installer();

	LOG_DBG("SiLabs BT HCI started");

	return 0;
deinit:
	k_thread_abort(&hci->ll_thread);
	k_thread_abort(&hci->rx_thread);

	sl_btctrl_deinit(); /* No-op if controller initialization failed */
	return ret;
}

static int efr_hci_close(const struct device *dev)
{
	struct efr_hci_data *hci = dev->data;

	k_thread_abort(&hci->ll_thread);
	k_thread_abort(&hci->rx_thread);

	sl_btctrl_deinit();

	LOG_DBG("SiLabs BT HCI stopped");

	return 0;
}

static int efr_hci_init(const struct device *dev)
{
	struct efr_hci_data *hci = dev->data;

	(void)k_sem_init(&hci->ll_sem, 0, 1);
	(void)k_sem_init(&hci->rx_sem, 0, 1);

	return 0;
}

static DEVICE_API(bt_hci, drv) = {
	.open           = efr_hci_open,
	.close          = efr_hci_close,
	.send           = efr_hci_send,
};

#define HCI_DEVICE_INIT(inst) \
	static struct efr_hci_data hci_data_##inst;                                                \
	static const struct bt_hci_driver_config hci_config_##inst =                               \
		BT_DT_HCI_DRIVER_CONFIG_INST_GET(inst);                                            \
	DEVICE_DT_INST_DEFINE(inst, efr_hci_init, NULL, &hci_data_##inst, &hci_config_##inst,      \
			      POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &drv)

/* Only one instance supported right now */
HCI_DEVICE_INIT(0)
