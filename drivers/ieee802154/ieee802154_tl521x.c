/*
 * Copyright (c) 2024-2026 Telink Semiconductor
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT telink_tl521x_zb

#define LOG_MODULE_NAME ieee802154_tl521x
#if defined(CONFIG_IEEE802154_DRIVER_LOG_LEVEL)
#define LOG_LEVEL CONFIG_IEEE802154_DRIVER_LOG_LEVEL
#else
#define LOG_LEVEL LOG_LEVEL_NONE
#endif

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(LOG_MODULE_NAME);

#include <zephyr/random/random.h>
#include <zephyr/net/ieee802154_radio.h>
#include <zephyr/irq.h>
#include <zephyr/drivers/interrupt_controller/riscv_plic.h>
#if defined(CONFIG_NET_L2_OPENTHREAD)
#include <zephyr/net/openthread.h>
#endif

#include <zephyr/pm/device.h>
#include <zephyr/pm/policy.h>

#include "ieee802154_tl521x.h"

#include "ieee802154_tl521x_frame.c"

#include "rf_common.h"
#include "stimer.h"
#include "tl_rf_power.h"
#include "gpio.h"
#include "plic.h"
#include "clock.h"
#include "tlx_bt.h"
#include "drivers.h"

#if CONFIG_SOC_SERIES_RISCV_TELINK_TL521X_RETENTION
#define RAM_CODE_SECTION_IEEE802154 __GENERIC_SECTION(.ram_code)
#else
#define RAM_CODE_SECTION_IEEE802154
#endif

/*
 * The BLE coexistence scheduler owns IRQ_SYSTIMER. Reconnecting it to
 * stimer_rf_handler and entering WFI stalls the slot timing, which stops
 * BLE advertising once Thread starts transmitting, so the WFI shortcut is
 * only available when the radio is not shared with BLE.
 */
#if defined CONFIG_IEEE802154_TLX_OPTIMIZATION && CONFIG_IEEE802154_TLX_OPTIMIZATION &&            \
	!defined(CONFIG_IEEE802154_TLX_BLE_COEXIST) && defined(CONFIG_DYNAMIC_INTERRUPTS)
#define TLX_STIMER_WFI_OPTIMIZATION 1
#endif

#define RADIO_TICK_1US       SYSTEM_TIMER_TICK_1US
#define RADIO_CURRENT_TICK() stimer_get_tick()

#if defined(CONFIG_IEEE802154_TL521X_MAC_FLASH)
#include <zephyr/drivers/flash.h>
#include <zephyr/storage/flash_map.h>

static const struct device *flash_device = DEVICE_DT_GET(DT_CHOSEN(zephyr_flash_controller));
#endif /* CONFIG_IEEE802154_TL521X_MAC_FLASH */

#ifdef CONFIG_IEEE802154_TLX_BLE_COEXIST
#include "debug_gpio.h"
K_SEM_DEFINE(ieee802154_task_ready_sem, 0, 1);
/* define 802.15.4 TX sending status type */
#define TL521X_RF_ZIGBEE_TX_IS_IDLE    0
#define TL521X_RF_ZIGBEE_TX_IS_SENDING 1
#define TL521X_RF_ZIGBEE_TX_IS_STOPPED 2
/* FIX 802.15.4 TX sending issue */
static volatile uint8_t tl521x_rf_zigbee_tx_is_sending;
extern bool tlksdk_thd_checkIsInsertTask1(void); /* todo: need to be changed */
extern uint32_t tlksdk_thd_getInsertTask1PostTick(void);
/* defined in tlx_bt_init.c: true = RF is in 802.15.4 mode */
extern volatile bool tlx_rf_802154_mode;
#endif /*CONFIG_IEEE802154_TLX_BLE_COEXIST*/

#ifdef CONFIG_OPENTHREAD_FTD
/* TLX radio source match table structure */
static struct tl521x_src_match_table src_match_table;
#endif /* CONFIG_OPENTHREAD_FTD */

/* TLX radio ACK table structure */
static struct tl521x_enh_ack_table enh_ack_table;
/* mac keys data */
static struct tl521x_mac_keys mac_keys;

#if CONFIG_SOC_SERIES_RISCV_TELINK_TL521X_RETENTION
__attribute__((section(".bss")))
#endif
__aligned(4) uint8_t rxpkt_buffer[TL521X_TRX_LENGTH] = {0};

#if CONFIG_SOC_SERIES_RISCV_TELINK_TL521X_RETENTION
__attribute__((section(".bss")))
#endif
__aligned(4) uint8_t txpkt_buffer[TL521X_TRX_LENGTH] = {0};

/* TLX data structure */
static struct tl521x_data data = {
	.rx_buffer = rxpkt_buffer,
	.tx_buffer = txpkt_buffer,
#ifdef CONFIG_OPENTHREAD_FTD
	.src_match_table = &src_match_table,
#endif /* CONFIG_OPENTHREAD_FTD */
	.enh_ack_table = &enh_ack_table,
	/* mac keys data */
	.mac_keys = &mac_keys,
};

#if CONFIG_PM_DEVICE && CONFIG_IEEE802154_TLX_OPTIMIZATION
extern bool isThreadCommissioned;
volatile bool isFirstCcaBeforeTx = true;
volatile bool shouldPowerDownRFEarly;
#endif

#ifdef CONFIG_OPENTHREAD_FTD
/* clean radio search match table */
ALWAYS_INLINE static void tl521x_src_match_table_clean(struct tl521x_src_match_table *table)
{
	memset(table, 0, sizeof(struct tl521x_src_match_table));
}

/* Search in radio search match table */
ALWAYS_INLINE static bool tl521x_src_match_table_search(const struct tl521x_src_match_table *table,
							const uint8_t *addr, bool ext)
{
	bool result = false;

	for (size_t i = 0; i < 2 * CONFIG_OPENTHREAD_MAX_CHILDREN; i++) {
		if (table->item[i].valid && table->item[i].ext == ext &&
		    !memcmp(table->item[i].addr, addr,
			    ext ? IEEE802154_FRAME_LENGTH_ADDR_EXT
				: IEEE802154_FRAME_LENGTH_ADDR_SHORT)) {
			result = true;
			break;
		}
	}

	return result;
}

/* Add to radio search match table */
ALWAYS_INLINE static void tl521x_src_match_table_add(struct tl521x_src_match_table *table,
						     const uint8_t *addr, bool ext)
{
	if (!tl521x_src_match_table_search(table, addr, ext)) {
		for (size_t i = 0; i < 2 * CONFIG_OPENTHREAD_MAX_CHILDREN; i++) {
			if (!table->item[i].valid) {
				table->item[i].ext = ext;
				memcpy(table->item[i].addr, addr,
				       ext ? IEEE802154_FRAME_LENGTH_ADDR_EXT
					   : IEEE802154_FRAME_LENGTH_ADDR_SHORT);
				table->item[i].valid = true;
				break;
			}
		}
	}
}

/* Remove from radio search match table */
ALWAYS_INLINE static void tl521x_src_match_table_remove(struct tl521x_src_match_table *table,
							const uint8_t *addr, bool ext)
{
	for (size_t i = 0; i < 2 * CONFIG_OPENTHREAD_MAX_CHILDREN; i++) {
		if (table->item[i].valid && table->item[i].ext == ext &&
		    !memcmp(table->item[i].addr, addr,
			    ext ? IEEE802154_FRAME_LENGTH_ADDR_EXT
				: IEEE802154_FRAME_LENGTH_ADDR_SHORT)) {
			table->item[i].valid = false;
			table->item[i].ext = false;
			memset(table->item[i].addr, 0,
			       ext ? IEEE802154_FRAME_LENGTH_ADDR_EXT
				   : IEEE802154_FRAME_LENGTH_ADDR_SHORT);
			break;
		}
	}
}

/* Remove all entries from radio search match table */
ALWAYS_INLINE static void tl521x_src_match_table_remove_group(struct tl521x_src_match_table *table,
							      bool ext)
{
	for (size_t i = 0; i < 2 * CONFIG_OPENTHREAD_MAX_CHILDREN; i++) {
		if (table->item[i].valid && table->item[i].ext == ext) {
			table->item[i].valid = false;
			table->item[i].ext = false;
			memset(table->item[i].addr, 0,
			       ext ? IEEE802154_FRAME_LENGTH_ADDR_EXT
				   : IEEE802154_FRAME_LENGTH_ADDR_SHORT);
		}
	}
}

/*
 * Check frame possible require to set pending bit
 * data request command or data
 * frame should be valid
 */
ALWAYS_INLINE static bool tl521x_require_pending_bit(const struct ieee802154_frame *frame)
{
	bool result = false;

	if (frame->general.valid) {
		if (frame->general.type == IEEE802154_FRAME_FCF_TYPE_DATA) {
			result = true;
		} else if (frame->general.type == IEEE802154_FRAME_FCF_TYPE_CMD) {
			if (!frame->sec_header ||
			    frame->general.ver < IEEE802154_FRAME_FCF_VER_2015 ||
			    (frame->sec_header[0] & IEEE802154_FRAME_SECCTRL_SEC_LEVEL_MASK) <
				    IEEE802154_FRAME_SECCTRL_SEC_LEVEL_4) {
				const uint8_t *cmd_id =
					frame->payload_ie
						? tl521x_ieee802154_get_data(frame->payload,
									     frame->payload_len)
						: frame->payload;
				if (cmd_id && *cmd_id == TL521X_CMD_ID_DATA_REQ) {
					result = true;
				}
			} else {
				/* TODO: temporary solution. need to decrypt payload */
				result = true;
			}
		}
	}
	return result;
}
#endif /* CONFIG_OPENTHREAD_FTD */

/* clean radio search match table */
ALWAYS_INLINE static void tl521x_enh_ack_table_clean(struct tl521x_enh_ack_table *table)
{
	memset(table, 0, sizeof(struct tl521x_enh_ack_table));
}

/* Search in enhanced ack table */
ALWAYS_INLINE static int tl521x_enh_ack_table_search(const struct tl521x_enh_ack_table *table,
						     const uint8_t *addr_short,
						     const uint8_t *addr_ext)
{
	int result = -1;

	for (size_t i = 0; i < CONFIG_OPENTHREAD_MAX_CHILDREN; i++) {
		if (table->item[i].valid && (!memcmp(table->item[i].addr_short, addr_short,
						     IEEE802154_FRAME_LENGTH_ADDR_SHORT) ||
					     !memcmp(table->item[i].addr_ext, addr_ext,
						     IEEE802154_FRAME_LENGTH_ADDR_EXT))) {
			result = i;
			break;
		}
	}

	return result;
}

/* Add to enhanced ack table */
ALWAYS_INLINE static void tl521x_enh_ack_table_add(struct tl521x_enh_ack_table *table,
						   const uint8_t *addr_short,
						   const uint8_t *addr_ext,
						   const struct ieee802154_header_ie *ie_header)
{
	int idx = tl521x_enh_ack_table_search(table, addr_short, addr_ext);

	if (idx == -1) {
		for (size_t i = 0; i < CONFIG_OPENTHREAD_MAX_CHILDREN; i++) {
			if (!table->item[i].valid) {
				idx = i;
				memcpy(table->item[idx].addr_short, addr_short,
				       IEEE802154_FRAME_LENGTH_ADDR_SHORT);
				memcpy(table->item[idx].addr_ext, addr_ext,
				       IEEE802154_FRAME_LENGTH_ADDR_EXT);
				table->item[idx].valid = true;
				break;
			}
		}
	}
	if (idx != -1) {
		memcpy(&table->item[idx].ie_header, ie_header, sizeof(struct ieee802154_header_ie));
	}
}

/* Remove from enhanced ack table */
ALWAYS_INLINE static void tl521x_enh_ack_table_remove(struct tl521x_enh_ack_table *table,
						      const uint8_t *addr_short,
						      const uint8_t *addr_ext)
{
	for (size_t i = 0; i < CONFIG_OPENTHREAD_MAX_CHILDREN; i++) {
		if (table->item[i].valid &&
		    !memcmp(table->item[i].addr_short, addr_short,
			    IEEE802154_FRAME_LENGTH_ADDR_SHORT) &&
		    !memcmp(table->item[i].addr_ext, addr_ext, IEEE802154_FRAME_LENGTH_ADDR_EXT)) {
			table->item[i].valid = false;
			memset(table->item[i].addr_short, 0, IEEE802154_FRAME_LENGTH_ADDR_SHORT);
			memset(table->item[i].addr_ext, 0, IEEE802154_FRAME_LENGTH_ADDR_EXT);
			memset(&table->item[i].ie_header, 0, sizeof(struct ieee802154_header_ie));
			break;
		}
	}
}

/* Clean mac keys data */
ALWAYS_INLINE static void tl521x_mac_keys_data_clean(struct tl521x_mac_keys *mac_keys_data)
{
	memset(mac_keys_data, 0, sizeof(struct tl521x_mac_keys));
}

ALWAYS_INLINE static const uint8_t *tl521x_mac_keys_get(const struct tl521x_mac_keys *mac_keys_data,
							uint8_t key_id)
{
	const uint8_t *result = NULL;

	if (key_id) {
		for (size_t i = 0; i < TL521X_MAC_KEYS_ITEMS; i++) {
			if (mac_keys_data->item[i].key_id == key_id) {
				result = mac_keys_data->item[i].key;
				break;
			}
		}
	}
	return result;
}

ALWAYS_INLINE
static uint32_t tl521x_mac_keys_frame_cnt_get(const struct tl521x_mac_keys *mac_keys_data,
					      uint8_t key_id)
{
	uint32_t result = 0;

	if (key_id) {
		for (size_t i = 0; i < TL521X_MAC_KEYS_ITEMS; i++) {
			if (mac_keys_data->item[i].key_id == key_id) {
				if (mac_keys_data->item[i].frame_cnt_local) {
					result = mac_keys_data->item[i].frame_cnt;
				} else {
					result = mac_keys_data->frame_cnt;
				}
				break;
			}
		}
	}
	return result;
}

ALWAYS_INLINE static void tl521x_mac_keys_frame_cnt_inc(struct tl521x_mac_keys *mac_keys_data,
							uint8_t key_id)
{
	if (key_id) {
		for (size_t i = 0; i < TL521X_MAC_KEYS_ITEMS; i++) {
			if (mac_keys_data->item[i].key_id == key_id) {
				if (mac_keys_data->item[i].frame_cnt_local) {
					mac_keys_data->item[i].frame_cnt++;
				} else {
					mac_keys_data->frame_cnt++;
				}
				break;
			}
		}
	}
}

#ifdef CONFIG_OPENTHREAD_CSL_RECEIVER
ALWAYS_INLINE static uint16_t tl521x_get_csl_phase(struct tl521x_data *tlx)
{
	uint32_t csl_period_us = tlx->csl_period * 160;
	int64_t cur_time_us = k_ticks_to_us_floor64(k_uptime_ticks());
	int64_t diff_us = tlx->csl_sample_time_us - cur_time_us;

	diff_us = diff_us < 0 ? diff_us % csl_period_us + csl_period_us : diff_us % csl_period_us;

	return (uint16_t)(diff_us / 160 + 1);
}
#endif /* CONFIG_OPENTHREAD_CSL_RECEIVER */

/* Disable power management by device */
ALWAYS_INLINE static void tl521x_disable_pm(struct tl521x_data *tlx)
{
#ifdef CONFIG_PM_DEVICE
	if (atomic_test_and_set_bit(&tlx->current_pm_lock, 0) == 0) {
		pm_policy_state_lock_get(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);
	}
	if (atomic_test_and_set_bit(&tlx->current_pm_lock, 1) == 0) {
		pm_policy_state_lock_get(PM_STATE_STANDBY, PM_ALL_SUBSTATES);
	}
#else
	ARG_UNUSED(tlx);
#endif /* CONFIG_PM_DEVICE */
}

/* Enable power management by device */
ALWAYS_INLINE static void tl521x_enable_pm(struct tl521x_data *tlx)
{
#ifdef CONFIG_PM_DEVICE
	if (atomic_test_and_clear_bit(&tlx->current_pm_lock, 0) == 1) {
		pm_policy_state_lock_put(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);
	}
	if (atomic_test_and_clear_bit(&tlx->current_pm_lock, 1) == 1) {
		pm_policy_state_lock_put(PM_STATE_STANDBY, PM_ALL_SUBSTATES);
	}
#else
	ARG_UNUSED(tlx);
#endif /* CONFIG_PM_DEVICE */
}

/* Set filter PAN ID */
ALWAYS_INLINE static int tl521x_set_pan_id(const struct device *dev, uint16_t pan_id)
{
	struct tl521x_data *tlx = dev->data;
	uint8_t pan_id_le[IEEE802154_FRAME_LENGTH_PANID];

	sys_put_le16(pan_id, pan_id_le);
	memcpy(tlx->filter_pan_id, pan_id_le, IEEE802154_FRAME_LENGTH_PANID);

	return 0;
}

/* Set filter short address */
ALWAYS_INLINE static int tl521x_set_short_addr(const struct device *dev, uint16_t short_addr)
{
	struct tl521x_data *tlx = dev->data;
	uint8_t short_addr_le[IEEE802154_FRAME_LENGTH_ADDR_SHORT];

	sys_put_le16(short_addr, short_addr_le);
	memcpy(tlx->filter_short_addr, short_addr_le, IEEE802154_FRAME_LENGTH_ADDR_SHORT);

	return 0;
}

/* Set filter IEEE address */
ALWAYS_INLINE static int tl521x_set_ieee_addr(const struct device *dev, const uint8_t *ieee_addr)
{
	struct tl521x_data *tlx = dev->data;

	memcpy(tlx->filter_ieee_addr, ieee_addr, IEEE802154_FRAME_LENGTH_ADDR_EXT);

	return 0;
}

/* Filter PAN ID, short address and IEEE address */
ALWAYS_INLINE static bool tl521x_run_filter(const struct device *dev,
					    const struct ieee802154_frame *frame)
{
	struct tl521x_data *tlx = dev->data;
	bool result = false;

	do {
		if (frame->dst_panid != NULL) {
			if (memcmp(frame->dst_panid, tlx->filter_pan_id,
				   IEEE802154_FRAME_LENGTH_PANID) != 0 &&
			    memcmp(frame->dst_panid, TL521X_BROADCAST_ADDRESS,
				   IEEE802154_FRAME_LENGTH_PANID) != 0) {
				break;
			}
		}
		if (frame->dst_addr != NULL) {
			if (frame->dst_addr_ext) {
				if ((net_if_get_link_addr(tlx->iface)->len !=
				     IEEE802154_FRAME_LENGTH_ADDR_EXT) ||
				    memcmp(frame->dst_addr, tlx->filter_ieee_addr,
					   IEEE802154_FRAME_LENGTH_ADDR_EXT) != 0) {
					break;
				}
			} else {
				if (memcmp(frame->dst_addr, TL521X_BROADCAST_ADDRESS,
					   IEEE802154_FRAME_LENGTH_ADDR_SHORT) != 0 &&
				    memcmp(frame->dst_addr, tlx->filter_short_addr,
					   IEEE802154_FRAME_LENGTH_ADDR_SHORT) != 0) {
					break;
				}
			}
		}
		result = true;
	} while (0);

	return result;
}

/* Get MAC address */
ALWAYS_INLINE static uint8_t *tl521x_get_mac(const struct device *dev)
{
	struct tl521x_data *tlx = dev->data;

#if defined(CONFIG_IEEE802154_TL521X_MAC_RANDOM)
	sys_rand_get(tlx->mac_addr, sizeof(tlx->mac_addr));

	/*
	 * Clear bit 0 to ensure it isn't a multicast address and set
	 * bit 1 to indicate address is locally administered and may
	 * not be globally unique.
	 */
	tlx->mac_addr[0] = (tlx->mac_addr[0] & ~0x01) | 0x02;
#elif defined(CONFIG_IEEE802154_TL521X_MAC_FLASH)
	(void)flash_read(flash_device,
			 FIXED_PARTITION_OFFSET(vendor_partition) +
				 IEEE802154_TL521X_FLASH_MAC_OFFSET,
			 tlx->mac_addr, IEEE802154_FRAME_LENGTH_ADDR_EXT);
#else  /* CONFIG_IEEE802154_TL521X_MAC_STATIC */
	/* Vendor Unique Identifier */
	tlx->mac_addr[0] = 0xC4;
	tlx->mac_addr[1] = 0x19;
	tlx->mac_addr[2] = 0xD1;
	tlx->mac_addr[3] = 0x00;

	/* Extended Unique Identifier */
	tlx->mac_addr[4] = CONFIG_IEEE802154_TL521X_MAC4;
	tlx->mac_addr[5] = CONFIG_IEEE802154_TL521X_MAC5;
	tlx->mac_addr[6] = CONFIG_IEEE802154_TL521X_MAC6;
	tlx->mac_addr[7] = CONFIG_IEEE802154_TL521X_MAC7;
#endif /* IEEE802154_TL521X_MAC_TYPE */

	return tlx->mac_addr;
}

/* Convert RSSI to LQI */
ALWAYS_INLINE static uint8_t tl521x_convert_rssi_to_lqi(int8_t rssi)
{
	uint32_t lqi32 = 0;

	/* check for MIN value */
	if (rssi < TL521X_RSSI_TO_LQI_MIN) {
		return 0;
	}

	/* convert RSSI to LQI */
	lqi32 = TL521X_RSSI_TO_LQI_SCALE * (rssi - TL521X_RSSI_TO_LQI_MIN);

	/* check for MAX value */
	if (lqi32 > 0xFF) {
		lqi32 = 0xFF;
	}

	return (uint8_t)lqi32;
}

/* Update RSSI and LQI parameters */
ALWAYS_INLINE static void tl521x_update_rssi_and_lqi(const struct device *dev, struct net_pkt *pkt)
{
	struct tl521x_data *tlx = dev->data;
	int8_t rssi;
	uint8_t lqi;

	rssi = ZB_RADIO_PKT_RSSI_GET(tlx->rx_buffer) - 110;
	lqi = tl521x_convert_rssi_to_lqi(rssi);

	net_pkt_set_ieee802154_lqi(pkt, lqi);
	net_pkt_set_ieee802154_rssi_dbm(pkt, rssi);
}

/* Prepare TX buffer */
ALWAYS_INLINE static void tl521x_set_tx_payload(const struct device *dev, uint8_t *payload,
						uint8_t payload_len)
{
	struct tl521x_data *tlx = dev->data;
	unsigned char rf_data_len;
	unsigned int rf_tx_dma_len;

	rf_data_len = payload_len + 1;
	rf_tx_dma_len = rf_tx_packet_dma_len(rf_data_len);
	tlx->tx_buffer[0] = rf_tx_dma_len & 0xff;
	tlx->tx_buffer[1] = (rf_tx_dma_len >> 8) & 0xff;
	tlx->tx_buffer[2] = (rf_tx_dma_len >> 16) & 0xff;
	tlx->tx_buffer[3] = (rf_tx_dma_len >> 24) & 0xff;
	tlx->tx_buffer[4] = payload_len + IEEE802154_FCS_LENGTH;
	memcpy(tlx->tx_buffer + TL521X_PAYLOAD_OFFSET, payload, payload_len);
}

/* Handle acknowledge packet */
ALWAYS_INLINE static void tl521x_handle_ack(const struct device *dev, const void *buf,
					    size_t buf_len, uint64_t rx_time)
{
	struct tl521x_data *tlx = dev->data;
	struct net_pkt *ack_pkt =
		net_pkt_rx_alloc_with_buffer(tlx->iface, buf_len, AF_UNSPEC, 0, K_NO_WAIT);

	do {
		if (!ack_pkt) {
			LOG_ERR("No free packet available.");
			break;
		}
		if (net_pkt_write(ack_pkt, buf, buf_len) < 0) {
			LOG_ERR("Failed to write to a packet.");
			break;
		}
		tl521x_update_rssi_and_lqi(dev, ack_pkt);
#if defined(CONFIG_NET_PKT_TIMESTAMP)
		net_pkt_set_timestamp_ns(ack_pkt, rx_time * NSEC_PER_USEC);
#endif /* CONFIG_NET_PKT_TIMESTAMP */
		net_pkt_cursor_init(ack_pkt);
		if (ieee802154_handle_ack(tlx->iface, ack_pkt) != NET_OK) {
			LOG_INF("ACK packet not handled - releasing.");
		}
		k_sem_give(&tlx->ack_wait);
	} while (0);

	if (ack_pkt) {
		net_pkt_unref(ack_pkt);
	}
}

ALWAYS_INLINE static void tl521x_build_ack(const struct device *dev, struct ieee802154_frame *frame)
{
	struct tl521x_data *tlx = dev->data;

	bool enh_ack = (frame->general.ver == IEEE802154_FRAME_FCF_VER_2015);
	const uint8_t *sn = frame->sn;
	const uint8_t *dst_panid = frame->dst_panid;
	const uint8_t *src_panid = frame->src_panid;
	const uint8_t *src_addr = frame->src_addr;
	bool src_addr_ext = frame->src_addr_ext;
	uint8_t *ack_ie_header = NULL;
	size_t ack_ie_header_len = 0;
	bool ack_se_bit = false;
	bool frame_pending = false;

#ifdef CONFIG_OPENTHREAD_FTD
	if (tl521x_require_pending_bit(frame)) {
		if (frame->src_addr) {
			if (tl521x_src_match_table_search(tlx->src_match_table, frame->src_addr,
							  frame->src_addr_ext)) {
				frame_pending = true;
			}
		}
	}
#endif /* CONFIG_OPENTHREAD_FTD */

	if (enh_ack) {
		ack_se_bit = frame->general.se_bit ? true : false;
		int idx = tl521x_enh_ack_table_search(tlx->enh_ack_table,
						      frame->src_addr_ext ? NULL : frame->src_addr,
						      frame->src_addr_ext ? frame->src_addr : NULL);
		if (idx >= 0) {
			ack_ie_header = (uint8_t *)&tlx->enh_ack_table->item[idx].ie_header;
			ack_ie_header_len = tlx->enh_ack_table->item[idx].ie_header.length +
					    IEEE802154_FRAME_IE_HEADER_LENGTH;
		}
	}

	memset(frame, 0, sizeof(struct ieee802154_frame));
	frame->general.valid = true;
	frame->general.ver =
		enh_ack ? IEEE802154_FRAME_FCF_VER_2015 : IEEE802154_FRAME_FCF_VER_2003;
	frame->general.type = IEEE802154_FRAME_FCF_TYPE_ACK;
	frame->general.fp_bit = frame_pending;
	frame->general.se_bit = ack_se_bit;
	frame->sn = sn;
	frame->dst_panid = enh_ack ? (src_panid ? src_panid : dst_panid) : NULL;
	frame->dst_addr = enh_ack ? src_addr : NULL;
	frame->dst_addr_ext = enh_ack ? src_addr_ext : false;
	frame->payload = ack_ie_header;
	frame->payload_len = ack_ie_header_len;
	frame->payload_ie = true;
}

/* Send acknowledge packet */
ALWAYS_INLINE static bool tl521x_send_ack(const struct device *dev, struct ieee802154_frame *frame)
{
	struct tl521x_data *tlx = dev->data;
	uint8_t ack_buf[64] = {0};
	size_t ack_len;

	rf_set_txmode();
	rf_clr_irq_mask(FLD_RF_IRQ_TX); /* clear TX interrupt mask bit */
	uint32_t t0 = stimer_get_tick();

	const uint8_t *key = NULL;
	uint32_t frame_cnt = 0;
	uint8_t sec_header[] = {
		IEEE802154_FRAME_SECCTRL_SEC_LEVEL_5 | IEEE802154_FRAME_SECCTRL_KEY_ID_MODE_1,
		0,
		0,
		0,
		0,
		1};

	if (frame->general.ver == IEEE802154_FRAME_FCF_VER_2015) {
		if (frame->general.se_bit) {
			key = tl521x_mac_keys_get(tlx->mac_keys, 1);
			if (key) {
				tl521x_mac_keys_frame_cnt_inc(tlx->mac_keys, 1);
				frame_cnt = tl521x_mac_keys_frame_cnt_get(tlx->mac_keys, 1);
				sec_header[1] = frame_cnt;
				sec_header[2] = frame_cnt >> 8;
				sec_header[3] = frame_cnt >> 16;
				sec_header[4] = frame_cnt >> 24;
				frame->sec_header = sec_header;
				frame->sec_header_len = sizeof(sec_header);
			} else {
				frame->general.se_bit = false;
			}
		}

		if (frame->payload) {
#ifdef CONFIG_OPENTHREAD_CSL_RECEIVER
			if (tlx->csl_period > 0) {
				(void)tl521x_ieee802154_ie_csl_commit(
					(uint8_t *)frame->payload, frame->payload_len,
					tlx->csl_period, tl521x_get_csl_phase(tlx));
			}
#endif /* CONFIG_OPENTHREAD_CSL_RECEIVER */
		}
	}

	if (tl521x_ieee802154_frame_build(frame, ack_buf, sizeof(ack_buf), &ack_len)) {
		if (frame->general.se_bit) {
			if (!ieee802154_tl521x_crypto_encrypt(
				    key, tlx->filter_ieee_addr, frame_cnt,
				    IEEE802154_FRAME_SECCTRL_SEC_LEVEL_5, ack_buf,
				    ack_len - THREAD_FRAME_SECCTRL_MIC_LENGTH, NULL, 0, NULL,
				    &ack_buf[ack_len - THREAD_FRAME_SECCTRL_MIC_LENGTH],
				    THREAD_FRAME_SECCTRL_MIC_LENGTH)) {
				LOG_WRN("encrypt ack failed");
				return false;
			}
		}

		tl521x_set_tx_payload(dev, ack_buf, ack_len);
		uint32_t t1 = (stimer_get_tick() - t0) / SYSTEM_TIMER_TICK_1US;

		if (t1 < CONFIG_IEEE802154_TL521X_SET_TXRX_DELAY_US) {
			delay_us(CONFIG_IEEE802154_TL521X_SET_TXRX_DELAY_US - t1);
		}
		rf_tx_pkt(tlx->tx_buffer);
		while (!rf_get_irq_status(FLD_RF_IRQ_TX) &&
		       !clock_time_exceed(stimer_get_tick(), 1000)) {
		}
		rf_clr_irq_status(FLD_RF_IRQ_TX);
		rf_set_irq_mask(FLD_RF_IRQ_TX);
	} else {
		LOG_ERR("Failed to create ACK.");
		return false;
	}

	return true;
}

/* RX IRQ handler */
__GENERIC_SECTION(.ram_code) static void tl521x_rf_rx_isr(void)
{
	const struct device *dev = DEVICE_DT_INST_GET(0);
	struct tl521x_data *tlx = dev->data;
	struct net_pkt *pkt = NULL;
	struct ieee802154_frame frame = {};
	uint64_t rx_time = 0;
	enum ieee802154_rx_fail_reason reason = IEEE802154_RX_FAIL_NOT_RECEIVED;

#if CONFIG_PM_DEVICE && CONFIG_IEEE802154_TLX_OPTIMIZATION
	shouldPowerDownRFEarly = false;
#endif

	dma_chn_dis(DMA1);

	if (!rf_zigbee_packet_crc_ok(tlx->rx_buffer)) {
		reason = IEEE802154_RX_FAIL_NOT_RECEIVED;
		goto error_exit;
	}

	uint8_t *payload = (tlx->rx_buffer + TL521X_PAYLOAD_OFFSET);
	uint8_t length = rf_zigbee_get_payload_len(tlx->rx_buffer);

	if ((length < TL521X_PAYLOAD_MIN) || (length > TL521X_PAYLOAD_MAX)) {
		reason = IEEE802154_RX_FAIL_NOT_RECEIVED;
		goto error_exit;
	}

#if defined(CONFIG_NET_PKT_TIMESTAMP)
	uint32_t rx_time_radio = RADIO_CURRENT_TICK();

	rx_time = k_ticks_to_us_near64(k_uptime_ticks());
	rx_time_radio -= ZB_RADIO_TIMESTAMP_GET(tlx->rx_buffer);
	rx_time_radio /= RADIO_TICK_1US;
	rx_time -= rx_time_radio;
#endif /* CONFIG_NET_PKT_TIMESTAMP */

	if (IS_ENABLED(CONFIG_IEEE802154_L2_PKT_INCL_FCS)) {
		/* keep FCS */
	} else {
		length -= TL521X_FCS_LENGTH;
	}

	tl521x_ieee802154_frame_parse(payload, length, &frame);
	if ((frame.general.valid == false) || (frame.sn == NULL) ||
	    (frame.general.ver > IEEE802154_FRAME_FCF_VER_2015)) {
		LOG_ERR("Invalid frame\n");
		reason = IEEE802154_RX_FAIL_NOT_RECEIVED;
		goto error_exit;
	}

	if (frame.general.type == IEEE802154_FRAME_FCF_TYPE_ACK) {
		if (tlx->ack_handler_en && (tlx->ack_sn == *frame.sn)) {
#if CONFIG_PM_DEVICE && CONFIG_IEEE802154_TLX_OPTIMIZATION
			if (isThreadCommissioned) {
				if (frame.general.fp_bit == false) {
					shouldPowerDownRFEarly = true;
					rf_set_tx_rx_off();
				}
			}
#endif
			tl521x_handle_ack(dev, payload, length, rx_time);
			tlx->ack_handler_en = false;
		}
		/* In promiscuous mode the ACK frame is reported as a normal frame. */
		if (!tlx->promiscuous) {
			goto exit;
		}
	}

	bool for_me = tl521x_run_filter(dev, &frame);

	if (!for_me && !tlx->promiscuous) {
		LOG_DBG("Packet received is not addressed to me.");
		reason = IEEE802154_RX_FAIL_ADDR_FILTERED;
		goto error_exit;
	}

	/* A promiscuous receiver must not acknowledge frames of other devices. */
	if (frame.general.ack_req && for_me) {
		tl521x_build_ack(dev, &frame);
		if (tl521x_send_ack(dev, &frame) == false) {
			LOG_DBG("ACK send failed.");
			reason = IEEE802154_RX_FAIL_OTHER;
			goto error_exit;
		}
	}

	pkt = net_pkt_rx_alloc_with_buffer(tlx->iface, length, AF_UNSPEC, 0, K_NO_WAIT);
	if (!pkt) {
		LOG_ERR("No pkt available.");
		reason = IEEE802154_RX_FAIL_OTHER;
		goto error_exit;
	}

	if (net_pkt_write(pkt, payload, length)) {
		LOG_ERR("Failed to write to a packet.");
		reason = IEEE802154_RX_FAIL_OTHER;
		goto error_exit;
	}

	tl521x_update_rssi_and_lqi(dev, pkt);
	net_pkt_set_ieee802154_ack_fpb(pkt, frame.general.fp_bit);
#if defined(CONFIG_NET_PKT_TIMESTAMP)
	net_pkt_set_timestamp_ns(pkt, rx_time * NSEC_PER_USEC);
#endif /* CONFIG_NET_PKT_TIMESTAMP */

	if (net_recv_data(tlx->iface, pkt) < 0) {
		LOG_ERR("RCV Packet dropped by NET stack.");
		reason = IEEE802154_RX_FAIL_OTHER;
		goto error_exit;
	} else {
		goto exit;
	}

error_exit:
	if (tlx->event_handler) {
		tlx->event_handler(dev, IEEE802154_EVENT_RX_FAILED, (void *)&reason);
	}
	if (pkt) {
		net_pkt_unref(pkt);
	}
exit:
#if CONFIG_PM_DEVICE && CONFIG_IEEE802154_TLX_OPTIMIZATION
	if (!shouldPowerDownRFEarly)
#endif
	{
		rf_set_rxmode();
		dma_chn_en(DMA1);
	}
}

/* TX IRQ handler */
__GENERIC_SECTION(.ram_code) static void tl521x_rf_tx_isr(void)
{
	const struct device *dev = DEVICE_DT_INST_GET(0);
	struct tl521x_data *tlx = dev->data;

#ifdef TLX_STIMER_WFI_OPTIMIZATION
#ifndef CONFIG_IEEE802154_TLX_BLE_COEXIST
	plic_interrupt_disable(IRQ_SYSTIMER);
#endif
#endif

#ifdef CONFIG_IEEE802154_TLX_BLE_COEXIST
	/* clear 802.15.4 tx sending flag */
	tl521x_rf_zigbee_tx_is_sending = TL521X_RF_ZIGBEE_TX_IS_IDLE;
#endif /* CONFIG_IEEE802154_TLX_BLE_COEXIST */

	/* set to rx mode */
	rf_set_rxmode();

	/* release tx semaphore */
	k_sem_give(&tlx->tx_wait);

#if CONFIG_PM_DEVICE && CONFIG_IEEE802154_TLX_OPTIMIZATION
	isFirstCcaBeforeTx = true;
#endif
}

/* IRQ handler */
__GENERIC_SECTION(.ram_code) void tlx_rf_isr(const void *arg)
{
	ARG_UNUSED(arg);

	if (rf_get_irq_status(FLD_RF_IRQ_RX)) {
		tl521x_rf_rx_isr();
		/* clear rx irq status */
		rf_clr_irq_status(FLD_RF_IRQ_RX);
	} else if (rf_get_irq_status(FLD_RF_IRQ_TX)) {
		tl521x_rf_tx_isr();
		/* clear tx irq status */
		rf_clr_irq_status(FLD_RF_IRQ_TX);
	} else {
		/* clear all irq status */
		rf_clr_irq_status(FLD_RF_IRQ_ALL);
	}
}

volatile bool tlx_rf_zigbee_250K_mode;

#ifdef CONFIG_IEEE802154_TLX_BLE_COEXIST
__attribute__((noinline)) void tlx_init_802154_rf_hw(void)
{
	/* Disable 802.15.4 RF interrupt (IRQ_ZB_RT) */
	riscv_plic_irq_disable(DT_INST_IRQN(0));

	const struct device *dev = DEVICE_DT_INST_GET(0);
	struct tl521x_data *tlx = dev->data;

	rf_baseband_reset();
	rf_reset_dma();

	rf_mode_init();
	rf_set_zigbee_250K_mode();
	rf_set_rx_maxlen(144);
	rf_set_tx_dma(1, TL521X_TRX_LENGTH);
	rf_set_rx_dma(tlx->rx_buffer, 0, TL521X_TRX_LENGTH);
	if (tlx->current_channel != TL521X_TX_CH_NOT_SET) {
		rf_set_chn(TL521X_LOGIC_CHANNEL_TO_PHYSICAL(tlx->current_channel));
	}
	if (tlx->current_dbm != TL521X_TX_PWR_NOT_SET) {
		rf_set_power_level(tl_tx_pwr_lt[tlx->current_dbm - TL_TX_POWER_MIN]);
	}
	rf_clr_irq_mask(FLD_RF_IRQ_ALL);
	rf_set_irq_mask(FLD_RF_IRQ_RX | FLD_RF_IRQ_TX);
	riscv_plic_set_priority(DT_INST_IRQN(0), DT_INST_IRQ(0, priority));
	riscv_plic_irq_enable(DT_INST_IRQN(0));
#if CONFIG_PM_DEVICE && CONFIG_IEEE802154_TLX_OPTIMIZATION
	if (!isThreadCommissioned) {
#else
	{
#endif
		rf_set_rxmode();
	}
}

ALWAYS_INLINE static int tl521x_start_radio(struct tl521x_data *tlx)
{
	tl521x_disable_pm(tlx);
	/* check if RF is already started */
	if (!tlx->is_started) {
		/* whether the Bluetooth stack task is IDLE:  0:  idle,  1:  busy */
		/* Only wait for the insert time slot to release RF when RF is not already in
		 * 802.15.4 mode (i.e. held by BLE). In post-join permanent mode (insert task
		 * stopped) tlx_rf_802154_mode is always true, so skip this to avoid k_sem_take
		 * blocking forever
		 */
		if (!tlksdk_thd_checkIsInsertTask1() && !tlx_rf_802154_mode) {
			/* LOG_ERR("tlx ble busy"); */
			k_sem_take(&ieee802154_task_ready_sem, K_FOREVER);
			/* LOG_ERR("tlx ieee802154 task ready sem"); */
		} else {
			/* LOG_ERR("tlx ble idle"); */
		}
		tlx_init_802154_rf_hw();
		tlx->is_started = true;
	}
	return 0;
}
#else
ALWAYS_INLINE static int tl521x_start_radio(struct tl521x_data *tlx)
{
	tl521x_disable_pm(tlx);
	/* check if RF is already started */
	if (!tlx->is_started) {
#ifdef CONFIG_DYNAMIC_INTERRUPTS
		irq_connect_dynamic(DT_INST_IRQN(0), DT_INST_IRQ(0, priority), tlx_rf_isr, NULL,
				    0);
#endif /* CONFIG_DYNAMIC_INTERRUPTS */
		if (!tlx_rf_zigbee_250K_mode) {
			if (tlx->rf_mode_154 == false) {
				if (tl_rf_is_inited()) {
					rf_baseband_reset();
					rf_reset_dma();
				} else {
					tl_rf_change_to_inited();
				}

				tlx->rf_mode_154 = true;
			}
			rf_mode_init();
			rf_set_zigbee_250K_mode();
			tlx_rf_zigbee_250K_mode = true;
		}
		rf_set_rx_maxlen(144);
		rf_set_tx_dma(1, TL521X_TRX_LENGTH);
		rf_set_rx_dma(tlx->rx_buffer, 0, TL521X_TRX_LENGTH);
		if (tlx->current_channel != TL521X_TX_CH_NOT_SET) {
			rf_set_chn(TL521X_LOGIC_CHANNEL_TO_PHYSICAL(tlx->current_channel));
		}
		if (tlx->current_dbm != TL521X_TX_PWR_NOT_SET) {
			rf_set_power_level(tl_tx_pwr_lt[tlx->current_dbm - TL_TX_POWER_MIN]);
		}
		rf_set_irq_mask(FLD_RF_IRQ_RX | FLD_RF_IRQ_TX);
		riscv_plic_set_priority(DT_INST_IRQN(0), DT_INST_IRQ(0, priority));
		riscv_plic_irq_enable(DT_INST_IRQN(0));
#if CONFIG_PM_DEVICE && CONFIG_IEEE802154_TLX_OPTIMIZATION
		if (!isThreadCommissioned) {
#else
		{
#endif
			rf_set_rxmode();
		}

		tlx->is_started = true;
	}
	return 0;
}
#endif

ALWAYS_INLINE static int tl521x_stop_radio(struct tl521x_data *tlx)
{
	/* check if RF is already stopped */
	if (tlx->is_started) {
#ifdef CONFIG_IEEE802154_TLX_BLE_COEXIST
		if (!tlksdk_thd_checkIsInsertTask1() && !tlx_rf_802154_mode) {
			/* LOG_ERR("tlx ble busy"); */
			k_sem_take(&ieee802154_task_ready_sem, K_FOREVER);
			/* LOG_ERR("tlx ieee802154 task ready sem"); */
		} else {
			/* LOG_ERR("tlx ble idle"); */
		}
#endif
#ifdef CONFIG_IEEE802154_TLX_BLE_COEXIST
		/* keep RF ISR enable for BLE coexist */
#else
		riscv_plic_irq_disable(DT_INST_IRQN(0));
#endif
		rf_set_tx_rx_off();
#ifdef CONFIG_PM_DEVICE
#ifdef CONFIG_IEEE802154_TLX_BLE_COEXIST
		/*
		 * Do not reset the radio in coexist mode: resetting the RF registers
		 * restores the IRQ mask/status to their default values while IRQ_ZB_RT
		 * must stay enabled for the BLE controller, which causes spurious RF
		 * interrupt storms. The radio is fully re-initialized later by
		 * tlx_init_802154_rf_hw()/tlksdk_init_ble_rf_hw().
		 */
#else
		/* Reset Radio */
		rf_radio_reset();
		rf_reset_dma();
		rf_baseband_reset();
		tlx_rf_zigbee_250K_mode = false;
#endif
#endif /* CONFIG_PM_DEVICE */
		tlx->is_started = false;
	}
	tl521x_enable_pm(tlx);

	return 0;
}

ALWAYS_INLINE static int tl521x_set_channel_radio(struct tl521x_data *tlx, uint16_t channel)
{
	if (channel < 11 || channel > 26) {
		return -EINVAL;
	}
	if (tlx->current_channel != channel) {
		tlx->current_channel = channel;
		if (tlx->is_started) {
			rf_set_chn(TL521X_LOGIC_CHANNEL_TO_PHYSICAL(channel));
			rf_set_rxmode();
		}
	}
	return 0;
}

#ifdef CONFIG_OPENTHREAD_CSL_RECEIVER
static void tl521x_csl_rx_work(struct k_work *item)
{
	struct tl521x_data *tlx =
		CONTAINER_OF(k_work_delayable_from_work(item), struct tl521x_data, csl_rx_work);

	if (tlx->csl_rx_duration_us) {
		uint16_t current_channel = tlx->current_channel;

		(void)tl521x_set_channel_radio(tlx, tlx->csl_rx_channel);
		(void)tl521x_start_radio(tlx);
		(void)k_work_reschedule(&tlx->csl_rx_work, K_USEC(tlx->csl_rx_duration_us));
		tlx->csl_rx_duration_us = 0;
		tlx->csl_rx_channel = current_channel;
	} else {
		(void)tl521x_stop_radio(tlx);
		(void)tl521x_set_channel_radio(tlx, tlx->csl_rx_channel);
	}
}
#endif /* CONFIG_OPENTHREAD_CSL_RECEIVER */

/* Work handler for deferred energy scan done callback */
static void tl521x_ed_work_handler(struct k_work *work)
{
	struct tl521x_data *tlx = CONTAINER_OF(work, struct tl521x_data, ed_work);

	tlx->ed_done_cb(tlx->ed_dev, tlx->ed_rssi);
}

/* Driver initialization */
static int tl521x_init(const struct device *dev)
{
	struct tl521x_data *tlx = dev->data;

	/* init semaphores */
	k_sem_init(&tlx->tx_wait, 0, 1);
	k_sem_init(&tlx->ack_wait, 0, 1);

#ifndef CONFIG_IEEE802154_TLX_BLE_COEXIST
	/* init IRQs */
#ifndef CONFIG_DYNAMIC_INTERRUPTS
	IRQ_CONNECT(DT_INST_IRQN(0), DT_INST_IRQ(0, priority), tlx_rf_isr, NULL, 0);
#endif /* not CONFIG_DYNAMIC_INTERRUPTS */
#endif /* CONFIG_IEEE802154_TLX_BLE_COEXIST */

	/* init data variables */
	tlx->is_started = false;
	tlx->ack_handler_en = false;
	tlx->ack_sending = false;
	tlx->rf_mode_154 = false;
	tlx->current_channel = TL521X_TX_CH_NOT_SET;
	tlx->current_dbm = TL521X_TX_PWR_NOT_SET;
#ifdef CONFIG_OPENTHREAD_FTD
	tl521x_src_match_table_clean(tlx->src_match_table);
	tlx->src_match_table->enabled = true;
#endif /* CONFIG_OPENTHREAD_FTD */
	tlx->event_handler = NULL;

	tl521x_enh_ack_table_clean(tlx->enh_ack_table);
	tl521x_mac_keys_data_clean(tlx->mac_keys);

#ifdef CONFIG_OPENTHREAD_CSL_RECEIVER
	k_work_init_delayable(&tlx->csl_rx_work, tl521x_csl_rx_work);
	tlx->csl_rx_duration_us = 0;
	tlx->csl_rx_channel = TL521X_TX_CH_NOT_SET;
#endif /* CONFIG_OPENTHREAD_CSL_RECEIVER */
	k_work_init(&tlx->ed_work, tl521x_ed_work_handler);
	tlx->ed_done_cb = NULL;
	return 0;
}

/* API implementation: iface_init */
static void tl521x_iface_init(struct net_if *iface)
{
	const struct device *dev = net_if_get_device(iface);
	struct tl521x_data *tlx = dev->data;
	uint8_t *mac = tl521x_get_mac(dev);

	net_if_set_link_addr(iface, mac, IEEE802154_FRAME_LENGTH_ADDR_EXT, NET_LINK_IEEE802154);
	tlx->iface = iface;

	ieee802154_init(iface);
}

/* API implementation: get_capabilities */
static enum ieee802154_hw_caps tl521x_get_capabilities(const struct device *dev)
{
	ARG_UNUSED(dev);
	enum ieee802154_hw_caps caps = IEEE802154_HW_FCS | IEEE802154_HW_PROMISC |
				       IEEE802154_HW_FILTER | IEEE802154_HW_TX_RX_ACK |
				       IEEE802154_HW_ENERGY_SCAN | IEEE802154_HW_TX_SEC;

#if defined(CONFIG_NET_PKT_TXTIME)
	caps |= IEEE802154_HW_TXTIME;
#endif /* CONFIG_NET_PKT_TXTIME */
#ifdef CONFIG_OPENTHREAD_CSL_RECEIVER
	caps |= IEEE802154_HW_RXTIME;
#endif /* CONFIG_OPENTHREAD_CSL_RECEIVER */

	return caps;
}

/* API implementation: cca */
RAM_CODE_SECTION_IEEE802154
static int tl521x_cca(const struct device *dev)
{
	ARG_UNUSED(dev);

#if CONFIG_PM_DEVICE && CONFIG_IEEE802154_TLX_OPTIMIZATION
	if (isFirstCcaBeforeTx && isThreadCommissioned) {
		isFirstCcaBeforeTx = false;
		return 0;
	}
#endif

	signed int rssi = 0, cnt = 0;
	unsigned int t1 = stimer_get_tick();

	rf_set_rxmode();
	delay_us(85);

	do {
		rssi += rf_get_rssi();
		cnt++;
	} while (!clock_time_exceed(t1, TL521X_CCA_TIME_MAX_US));
	rssi /= cnt;
	if (rssi > CONFIG_IEEE802154_TL521X_CCA_RSSI_THRESHOLD) {
		return -EBUSY;
	} else {
		return 0;
	}
}

/* API implementation: set_channel */
RAM_CODE_SECTION_IEEE802154
static int tl521x_set_channel(const struct device *dev, uint16_t channel)
{
	return tl521x_set_channel_radio(dev->data, channel);
}

/* API implementation: filter */
RAM_CODE_SECTION_IEEE802154
static int tl521x_filter(const struct device *dev, bool set, enum ieee802154_filter_type type,
			 const struct ieee802154_filter *filter)
{
	if (!set) {
		return -ENOTSUP;
	}

	if (type == IEEE802154_FILTER_TYPE_IEEE_ADDR) {
		return tl521x_set_ieee_addr(dev, filter->ieee_addr);
	} else if (type == IEEE802154_FILTER_TYPE_SHORT_ADDR) {
		return tl521x_set_short_addr(dev, filter->short_addr);
	} else if (type == IEEE802154_FILTER_TYPE_PAN_ID) {
		return tl521x_set_pan_id(dev, filter->pan_id);
	}

	return -ENOTSUP;
}

/* API implementation: set_txpower */
RAM_CODE_SECTION_IEEE802154
static int tl521x_set_txpower(const struct device *dev, int16_t dbm)
{
	struct tl521x_data *tlx = dev->data;

	/* check for supported Min/Max range */
	if (dbm < TL_TX_POWER_MIN) {
		dbm = TL_TX_POWER_MIN;
	} else if (dbm > TL_TX_POWER_MAX) {
		dbm = TL_TX_POWER_MAX;
	}

	if (tlx->current_dbm != dbm) {
		tlx->current_dbm = dbm;
		/* set TX power */
		if (tlx->is_started) {
			rf_set_power_level(tl_tx_pwr_lt[dbm - TL_TX_POWER_MIN]);
		}
	}

	return 0;
}

#ifdef TLX_STIMER_WFI_OPTIMIZATION
__GENERIC_SECTION(.ram_code) void stimer_rf_handler(const void *param)
{
	(void)param;
	if (stimer_get_irq_status(FLD_SYSTEM_IRQ)) {
		stimer_clr_irq_status(FLD_SYSTEM_IRQ);
	}
}
#endif /* TLX_STIMER_WFI_OPTIMIZATION */

#ifdef CONFIG_IEEE802154_TLX_BLE_COEXIST
_attribute_ram_code_ void tlx_rf_tx_is_sending(void)
{
	const struct device *dev = DEVICE_DT_INST_GET(0);
	struct tl521x_data *tlx = dev->data;

	if (tl521x_rf_zigbee_tx_is_sending == TL521X_RF_ZIGBEE_TX_IS_SENDING) {
		tl521x_rf_zigbee_tx_is_sending = TL521X_RF_ZIGBEE_TX_IS_STOPPED;
		/* release tx semaphore */
		k_sem_give(&tlx->tx_wait);
		/* release ack semaphore */
		k_sem_give(&tlx->ack_wait);
	}
}
#endif /* CONFIG_IEEE802154_TLX_BLE_COEXIST */

/* API implementation: start */
RAM_CODE_SECTION_IEEE802154
static int tl521x_start(const struct device *dev)
{
	return tl521x_start_radio(dev->data);
}

/* API implementation: stop */
RAM_CODE_SECTION_IEEE802154
static int tl521x_stop(const struct device *dev)
{
	return tl521x_stop_radio(dev->data);
}

#ifdef TLX_STIMER_WFI_OPTIMIZATION
RAM_CODE_SECTION_IEEE802154
static void tl521x_wfi_direct(uint32_t time_ms)
{
	irq_connect_dynamic(IRQ_SYSTIMER + CONFIG_2ND_LVL_ISR_TBL_OFFSET, 2, stimer_rf_handler, 0,
			    0);
	plic_set_priority(IRQ_SYSTIMER, 2);
	plic_interrupt_disable(IRQ_SYSTIMER);
	stimer_set_irq_capture(stimer_get_tick() + time_ms * SYSTEM_TIMER_TICK_1US);
	stimer_clr_irq_status(FLD_SYSTEM_IRQ);
	stimer_set_irq_mask(FLD_SYSTEM_IRQ_MASK);
	plic_interrupt_enable(IRQ_SYSTIMER);
	core_entry_wfi_mode();
}
#endif /* TLX_STIMER_WFI_OPTIMIZATION */

/* API implementation: tx */
RAM_CODE_SECTION_IEEE802154
static int tl521x_tx(const struct device *dev, enum ieee802154_tx_mode mode, struct net_pkt *pkt,
		     struct net_buf *frag)
{
	ARG_UNUSED(pkt);

	int status = 0;
	struct tl521x_data *tlx = dev->data;

	/* check for supported mode */
#if defined(CONFIG_NET_PKT_TXTIME)
	if (mode != IEEE802154_TX_MODE_DIRECT && mode != IEEE802154_TX_MODE_TXTIME_CCA) {
#else
	if (mode != IEEE802154_TX_MODE_DIRECT) {
#endif /* CONFIG_NET_PKT_TXTIME */
		LOG_WRN("TX mode %d not supported", mode);
		return -ENOTSUP;
	}

#ifdef CONFIG_IEEE802154_TLX_BLE_COEXIST
	/* lock interrupts */
	unsigned int r = irq_lock();

	tl521x_rf_zigbee_tx_is_sending = TL521X_RF_ZIGBEE_TX_IS_SENDING;
	/* unlock interrupts */
	irq_unlock(r);
#endif /* CONFIG_IEEE802154_TLX_BLE_COEXIST */

	struct ieee802154_frame frame;
	uint8_t key_id = 0;

	tl521x_ieee802154_frame_parse(frag->data, frag->len, &frame);

	do {
		uint8_t enc_rounds = 1;
#ifdef CONFIG_OPENTHREAD_CSL_RECEIVER
		uint8_t *ie_csl_pos = NULL;
#endif /* CONFIG_OPENTHREAD_CSL_RECEIVER */
		if (net_pkt_ieee802154_frame_secured(pkt)) {
			if (frame.payload_ie &&
			    tl521x_ieee802154_ie_csl_search(frame.payload, frame.payload_len)) {
				enc_rounds = 2;
			} else {
				LOG_WRN("frame already secured, send directly");
				break;
			}
		}

		if (!frame.general.valid) {
			LOG_WRN("invalid frame\n");
			status = -EINVAL;
			break;
		}

		if (!frame.sec_header) {
			break;
		}

		const uint8_t sec_level =
			frame.sec_header[0] & IEEE802154_FRAME_SECCTRL_SEC_LEVEL_MASK;

		if (sec_level == IEEE802154_FRAME_SECCTRL_SEC_LEVEL_0) {
			break;
		}

		const uint8_t *src_addr =
			frame.src_addr_ext ? frame.src_addr : tlx->filter_ieee_addr;

		if (!src_addr) {
			LOG_WRN("no extended source address");
			status = -EINVAL;
			break;
		}

		switch (frame.sec_header[0] & IEEE802154_FRAME_SECCTRL_KEY_ID_MODE_MASK) {
		case IEEE802154_FRAME_SECCTRL_KEY_ID_MODE_1:
			key_id = frame.sec_header[IEEE802154_FRAME_LENGTH_SEC_HEADER_MODE_1];
			break;
		case IEEE802154_FRAME_SECCTRL_KEY_ID_MODE_2:
			key_id = frame.sec_header[IEEE802154_FRAME_LENGTH_SEC_HEADER_MODE_2];
			break;
		case IEEE802154_FRAME_SECCTRL_KEY_ID_MODE_3:
			key_id = frame.sec_header[IEEE802154_FRAME_LENGTH_SEC_HEADER_MODE_3];
			break;
		default:
			break;
		}

		if (key_id == THREAD_DEFAULT_KEY_ID_MODE_2_KEY_INDEX) {
			key_id = 0;
			break;
		}

		const uint8_t *key = tl521x_mac_keys_get(tlx->mac_keys, key_id);

		if (!key) {
			key_id = 0;
			LOG_WRN("security key not found");
			status = -EINVAL;
			break;
		}

		if (enc_rounds == 1) {
			tl521x_mac_keys_frame_cnt_inc(tlx->mac_keys, key_id);
		}

		uint8_t *frame_cnt =
			(uint8_t *)&frame.sec_header[IEEE802154_FRAME_LENGTH_SEC_HEADER];
		uint32_t fc = tl521x_mac_keys_frame_cnt_get(tlx->mac_keys, key_id);

		frame_cnt[0] = fc;
		frame_cnt[1] = fc >> 8;
		frame_cnt[2] = fc >> 16;
		frame_cnt[3] = fc >> 24;

		net_pkt_set_ieee802154_mac_hdr_rdy(pkt, true);

		const uint8_t tag_size[] = {4, 8, 16};

		switch (sec_level) {
		case IEEE802154_FRAME_SECCTRL_SEC_LEVEL_5:
		case IEEE802154_FRAME_SECCTRL_SEC_LEVEL_6:
		case IEEE802154_FRAME_SECCTRL_SEC_LEVEL_7:
			do {
				size_t tag_len =
					tag_size[sec_level - IEEE802154_FRAME_SECCTRL_SEC_LEVEL_5];
				const uint8_t *open_data = frame.header;
				uint8_t *private_data = (uint8_t *)frame.payload;
				uint8_t *tag_data =
					frame.payload ? (uint8_t *)&frame.payload[frame.payload_len]
						      : NULL;

				if (private_data && tag_data &&
				    tag_data - private_data >= tag_len) {
					/* Adjust tag */
					tag_data -= tag_len;
					private_data =
						(tag_data > private_data) ? private_data : NULL;
				} else {
					key_id = 0;
					LOG_WRN("invalid payload length MIC");
					status = -EINVAL;
					break;
				}
#ifdef CONFIG_OPENTHREAD_CSL_RECEIVER
				if (tlx->csl_period > 0 && frame.payload_ie) {
					if (private_data) {
						ie_csl_pos = tl521x_ieee802154_ie_csl_search(
							private_data, tag_data - private_data);
					} else {
						key_id = 0;
						LOG_WRN("failed to insert CSL IE");
						status = -EINVAL;
						break;
					}
				}
#endif /* CONFIG_OPENTHREAD_CSL_RECEIVER */
				if (frame.payload_ie) {
					/* IE header should be open */
					if (private_data) {
						private_data =
							(uint8_t *)tl521x_ieee802154_get_data(
								private_data,
								tag_data - private_data);
						private_data =
							(private_data && tag_data > private_data)
								? private_data
								: NULL;
					} else {
						key_id = 0;
						LOG_WRN("invalid payload length IE");
						status = -EINVAL;
						break;
					}
				}

				if (frame.general.ver < IEEE802154_FRAME_FCF_VER_2015 &&
				    frame.general.type == IEEE802154_FRAME_FCF_TYPE_CMD) {
					/* command id should be open
					 * if frame version less than 2015
					 */
					if (private_data) {
						private_data++;
						private_data =
							(private_data && tag_data > private_data)
								? private_data
								: NULL;
					} else {
						key_id = 0;
						LOG_WRN("invalid payload length CID");
						status = -EINVAL;
						break;
					}
				}

				/* here open_data && tag_data - valid, private_data possible NULL */
				for (uint8_t i = 0; i < enc_rounds; i++) {
#ifdef CONFIG_OPENTHREAD_CSL_RECEIVER
					if (i == enc_rounds - 1) {
						tl521x_ieee802154_ie_csl_commit_at(
							ie_csl_pos, tlx->csl_period,
							tl521x_get_csl_phase(tlx));
					}
#endif /* CONFIG_OPENTHREAD_CSL_RECEIVER */
					if (!ieee802154_tl521x_crypto_encrypt(
						    key, src_addr,
						    tl521x_mac_keys_frame_cnt_get(tlx->mac_keys,
										  key_id),
						    sec_level, open_data,
						    private_data ? private_data - open_data
								 : tag_data - open_data,
						    private_data,
						    private_data ? tag_data - private_data : 0,
						    private_data, tag_data, tag_len)) {
						key_id = 0;
						LOG_WRN("encrypt failed %u", sec_level);
						status = -EINVAL;
						break;
					}
				}
			} while (0);
			break;
		default:
			key_id = 0;
			LOG_WRN("unsupported security level %u", sec_level);
			status = -EINVAL;
			break;
		}

		if (status == 0) {
			net_pkt_set_ieee802154_frame_secured(pkt, true);
		}
	} while (0);

#ifdef CONFIG_IEEE802154_TLX_BLE_COEXIST
	/* lock interrupts */
	r = irq_lock();
	bool rf_zigbee_tx_is_stopped =
		tl521x_rf_zigbee_tx_is_sending == TL521X_RF_ZIGBEE_TX_IS_STOPPED;
	uint32_t ScanPostTick = tlksdk_thd_checkIsInsertTask1()
					? tlksdk_thd_getInsertTask1PostTick() | 1
					: 0; /* todo: api should be updated */
	/* unlock interrupts */
	irq_unlock(r);

	/* whether the Bluetooth stack task is IDLE:  0:  idle,  1:  busy */
	if (ScanPostTick &&
	    (unsigned int)(ScanPostTick - stimer_get_tick()) < 5 * SYSTEM_TIMER_TICK_1MS) {
		k_sleep(K_MSEC(1 + (unsigned int)(ScanPostTick - stimer_get_tick()) /
					   SYSTEM_TIMER_TICK_1MS));
	}
#endif /* CONFIG_IEEE802154_TLX_BLE_COEXIST */

	if (
#ifdef CONFIG_IEEE802154_TLX_BLE_COEXIST
		status || rf_zigbee_tx_is_stopped
#else
		status
#endif /* CONFIG_IEEE802154_TLX_BLE_COEXIST */
	) {
		/* skip 802.15.4 RF TX operation */
		status = -EIO;
	} else {
		/* prepare tx buffer */
		tl521x_set_tx_payload(dev, frag->data, frag->len);

		/* reset semaphores */
		k_sem_reset(&tlx->tx_wait);
		k_sem_reset(&tlx->ack_wait);

		/* start transmission */
		rf_set_txmode();

#if defined(CONFIG_NET_PKT_TXTIME)
		if (mode == IEEE802154_TX_MODE_TXTIME_CCA) {
			k_sleep(K_TIMEOUT_ABS_TICKS(
				k_ns_to_ticks_near64(net_pkt_timestamp_ns(pkt))));
		} else {
			delay_us(CONFIG_IEEE802154_TL521X_SET_TXRX_DELAY_US);
		}
#else
		delay_us(CONFIG_IEEE802154_TL521X_SET_TXRX_DELAY_US);
#endif /* CONFIG_NET_PKT_TXTIME */
		rf_tx_pkt(tlx->tx_buffer);
	}

	if (tlx->event_handler) {
		tlx->event_handler(dev, IEEE802154_EVENT_TX_STARTED, (void *)frag);
	}
#ifdef TLX_STIMER_WFI_OPTIMIZATION
	if (isThreadCommissioned == true) {
		tl521x_wfi_direct(1200);
	}
#endif /* TLX_STIMER_WFI_OPTIMIZATION */
	if (k_sem_take(&tlx->tx_wait, K_MSEC(TL521X_TX_WAIT_TIME_MS)) != 0) {
		rf_set_rxmode();
		status = -EIO;
	} else {
		if ((frag->data[0] & IEEE802154_FRAME_FCF_ACK_REQ_MASK) ==
		    IEEE802154_FRAME_FCF_ACK_REQ_ON) {
			tlx->ack_sn = frag->data[IEEE802154_FRAME_LENGTH_FCF];
			tlx->ack_handler_en = true;
		}
#ifdef CONFIG_IEEE802154_TLX_BLE_COEXIST
		/* lock interrupts */
		r = irq_lock();
		rf_zigbee_tx_is_stopped =
			tl521x_rf_zigbee_tx_is_sending == TL521X_RF_ZIGBEE_TX_IS_STOPPED;
		/* unlock interrupts */
		irq_unlock(r);

		if (rf_zigbee_tx_is_stopped) {
			rf_set_rxmode();
			status = -EIO;
		}

		/* lock interrupts */
		r = irq_lock();
		tl521x_rf_zigbee_tx_is_sending = TL521X_RF_ZIGBEE_TX_IS_IDLE;
		/* unlock interrupts */
		irq_unlock(r);
#endif
	}

	/* wait for ACK if requested */
	if (!status && tlx->ack_handler_en) {
		if (k_sem_take(&tlx->ack_wait, K_MSEC(TL521X_ACK_WAIT_TIME_MS)) != 0) {
			tlx->ack_handler_en = false;
			status = -ENOMSG;
		}
	}

	return status;
}

/* API implementation: ed_scan */
static int tl521x_ed_scan(const struct device *dev, uint16_t duration,
			  energy_scan_done_cb_t done_cb)
{
	if (!done_cb) {
		return -EINVAL;
	}
	/* duration is in ms (from OpenThread).
	 * Clamp to a reasonable range: at least ~1 ms, at most 1 second.
	 */
	uint32_t scan_time_us = CLAMP((uint32_t)duration * 1000, 1000, 1000000);
	int16_t rssi_max = INT16_MIN;

	rf_set_rxmode();
	delay_us(85);

	uint32_t t_start = stimer_get_tick();

	do {
		int16_t rssi = (int16_t)rf_get_rssi();

		if (rssi > rssi_max) {
			rssi_max = rssi;
		}
	} while (!clock_time_exceed(t_start, scan_time_us));

	struct tl521x_data *tlx = dev->data;

	tlx->ed_rssi = rssi_max;
	tlx->ed_dev = dev;
	tlx->ed_done_cb = done_cb;
	/* Defer callback to system workqueue to avoid reentrancy deadlock
	 * with radio.c's platformRadioProcess event loop.
	 */
	k_work_submit(&tlx->ed_work);

	return 0;
}

/* API implementation: configure */
static int tl521x_configure(const struct device *dev, enum ieee802154_config_type type,
			    const struct ieee802154_config *config)
{
	struct tl521x_data *tlx = dev->data;
	int result = 0;

	switch (type) {
#ifdef CONFIG_OPENTHREAD_FTD
	case IEEE802154_CONFIG_AUTO_ACK_FPB:
		if (config->auto_ack_fpb.mode == IEEE802154_FPB_ADDR_MATCH_THREAD) {
			tlx->src_match_table->enabled = config->auto_ack_fpb.enabled;
		} else {
			result = -ENOTSUP;
		}
		break;
	case IEEE802154_CONFIG_ACK_FPB:
		if (config->ack_fpb.addr) {
			if (config->ack_fpb.enabled) {
				tl521x_src_match_table_add(tlx->src_match_table,
							   config->ack_fpb.addr,
							   config->ack_fpb.extended);
			} else {
				tl521x_src_match_table_remove(tlx->src_match_table,
							      config->ack_fpb.addr,
							      config->ack_fpb.extended);
			}
		} else if (!config->ack_fpb.enabled) {
			tl521x_src_match_table_remove_group(tlx->src_match_table,
							    config->ack_fpb.extended);
		} else {
			result = -ENOTSUP;
		}
		break;
#endif /* CONFIG_OPENTHREAD_FTD */
#ifdef CONFIG_OPENTHREAD_CSL_RECEIVER
	case IEEE802154_CONFIG_EXPECTED_RX_TIME: {
		tlx->csl_sample_time_us = config->expected_rx_time / NSEC_PER_USEC;
	} break;
	case IEEE802154_CONFIG_RX_SLOT: {
		uint64_t rx_start_us = config->rx_slot.start / NSEC_PER_USEC;

		tlx->csl_rx_duration_us = config->rx_slot.duration / NSEC_PER_USEC;
		tlx->csl_rx_channel = config->rx_slot.channel;

		uint64_t now_us = k_ticks_to_us_near64(k_uptime_ticks());
		uint64_t delay_us = (rx_start_us > now_us) ? (rx_start_us - now_us) : 0;
		/* reduce by 1 tick, better to turn radio earlier (resolution is 1 tick) */
		delay_us = (delay_us > USEC_PER_SEC / CONFIG_SYS_CLOCK_TICKS_PER_SEC)
				   ? delay_us - USEC_PER_SEC / CONFIG_SYS_CLOCK_TICKS_PER_SEC
				   : 0;
		(void)k_work_reschedule(&tlx->csl_rx_work, K_USEC(delay_us));
	} break;
	case IEEE802154_CONFIG_CSL_PERIOD: {
		tlx->csl_period = config->csl_period;
	} break;
#endif /* CONFIG_OPENTHREAD_CSL_RECEIVER */
	case IEEE802154_CONFIG_EVENT_HANDLER:
		tlx->event_handler = config->event_handler;
		break;
	case IEEE802154_CONFIG_PROMISCUOUS:
		tlx->promiscuous = config->promiscuous;
		break;
	case IEEE802154_CONFIG_MAC_KEYS: {
		uint32_t cnt = tlx->mac_keys->frame_cnt;

		tl521x_mac_keys_data_clean(tlx->mac_keys);
		tlx->mac_keys->frame_cnt = cnt;
		for (size_t i = 0; config->mac_keys[i].key_value; i++) {
			if (i < TL521X_MAC_KEYS_ITEMS) {
				memcpy(tlx->mac_keys->item[i].key, config->mac_keys[i].key_value,
				       IEEE802154_CRYPTO_LENGTH_AES_BLOCK);
				tlx->mac_keys->item[i].frame_cnt_local =
					config->mac_keys[i].frame_counter_per_key;
				tlx->mac_keys->item[i].key_id = *config->mac_keys[i].key_id;
			} else {
				LOG_WRN("can't save key id %u", *config->mac_keys[i].key_id);
			}
		}
	} break;
	case IEEE802154_CONFIG_FRAME_COUNTER:
		tlx->mac_keys->frame_cnt = config->frame_counter;
		break;
	case IEEE802154_CONFIG_FRAME_COUNTER_IF_LARGER:
		if (config->frame_counter > tlx->mac_keys->frame_cnt) {
			tlx->mac_keys->frame_cnt = config->frame_counter;
		}
		break;
	case IEEE802154_CONFIG_ENH_ACK_HEADER_IE: {
		uint8_t short_addr[IEEE802154_FRAME_LENGTH_ADDR_SHORT];
		uint8_t ext_addr[IEEE802154_FRAME_LENGTH_ADDR_EXT];

		sys_put_le16(config->ack_ie.short_addr, short_addr);
		sys_memcpy_swap(ext_addr, config->ack_ie.ext_addr,
				IEEE802154_FRAME_LENGTH_ADDR_EXT);
		if (!config->ack_ie.purge_ie) {
			if (config->ack_ie.header_ie && config->ack_ie.header_ie->length) {
				tl521x_enh_ack_table_add(tlx->enh_ack_table, short_addr, ext_addr,
							 config->ack_ie.header_ie);
			} else {
				tl521x_enh_ack_table_remove(tlx->enh_ack_table, short_addr,
							    ext_addr);
			}
		} else {
			tl521x_enh_ack_table_remove(tlx->enh_ack_table, short_addr, ext_addr);
		}
	} break;
	default:
		LOG_WRN("Unhandled cfg %d", type);
		result = -ENOTSUP;
		break;
	}

	return result;
}

/* driver-allocated attribute memory - constant across all driver instances */
IEEE802154_DEFINE_PHY_SUPPORTED_CHANNELS(drv_attr, 11, 26);

/* API implementation: attr_get */
static int tl521x_attr_get(const struct device *dev, enum ieee802154_attr attr,
			   struct ieee802154_attr_value *value)
{
	ARG_UNUSED(dev);

	return ieee802154_attr_get_channel_page_and_range(
		attr, IEEE802154_ATTR_PHY_CHANNEL_PAGE_ZERO_OQPSK_2450_BPSK_868_915,
		&drv_attr.phy_supported_channels, value);
}

/* API implementation: get_sch_acc */
static uint8_t tl521x_get_sch_acc(const struct device *dev)
{
	ARG_UNUSED(dev);

	return CONFIG_IEEE802154_TL521X_DELAY_TRX_ACC;
}

/* IEEE802154 driver APIs structure */
static struct ieee802154_radio_api tl521x_radio_api = {
	.iface_api.init = tl521x_iface_init,
	.get_capabilities = tl521x_get_capabilities,
	.cca = tl521x_cca,
	.set_channel = tl521x_set_channel,
	.filter = tl521x_filter,
	.set_txpower = tl521x_set_txpower,
	.start = tl521x_start,
	.stop = tl521x_stop,
	.tx = tl521x_tx,
	.ed_scan = tl521x_ed_scan,
	.configure = tl521x_configure,
	.attr_get = tl521x_attr_get,
	.get_sch_acc = tl521x_get_sch_acc,
};

#if defined(CONFIG_NET_L2_IEEE802154)
#define L2          IEEE802154_L2
#define L2_CTX_TYPE NET_L2_GET_CTX_TYPE(IEEE802154_L2)
#define MTU         125
#elif defined(CONFIG_NET_L2_OPENTHREAD)
#define L2          OPENTHREAD_L2
#define L2_CTX_TYPE NET_L2_GET_CTX_TYPE(OPENTHREAD_L2)
#define MTU         1280
#endif

/* IEEE802154 driver registration */
#if defined(CONFIG_NET_L2_PHY_IEEE802154)
NET_DEVICE_DT_INST_DEFINE(0, tl521x_init, NULL, &data, NULL, CONFIG_IEEE802154_TL521X_INIT_PRIO,
			  &tl521x_radio_api, L2, L2_CTX_TYPE, MTU);
#else
DEVICE_DT_INST_DEFINE(0, tl521x_init, NULL, &data, NULL, POST_KERNEL,
		      CONFIG_IEEE802154_TL521X_INIT_PRIO, &tl521x_radio_api);
#endif
