/* ieee802154_mcxw.c - NXP MCXW 802.15.4 driver */

/*
 * Copyright 2025-2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nxp_mcxw_ieee802154

#define LOG_MODULE_NAME ieee802154_mcxw

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(LOG_MODULE_NAME);

#include <zephyr/kernel.h>
#include <zephyr/arch/cpu.h>
#include <zephyr/debug/stack.h>
#include <zephyr/device.h>
#include <zephyr/drivers/counter.h>
#include <zephyr/init.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/nvmem.h>

#if defined(CONFIG_NET_L2_OPENTHREAD)
#include <zephyr/net/openthread.h>
#include <zephyr/net/ieee802154_radio_openthread.h>
#endif

#include <zephyr/sys/byteorder.h>
#include <zephyr/random/random.h>

#include <zephyr/net/ieee802154_radio.h>

#include <soc.h>
#include <errno.h>
#include <string.h>

#include "EmbeddedTypes.h"
#include "Phy.h"

#include "fwk_platform_ot.h"

#include "ieee802154_mcxw.h"
#include "ieee802154_mcxw_utils.h"

void PLATFORM_RemoteActiveReq(void);
void PLATFORM_RemoteActiveRel(void);

#if CONFIG_IEEE802154_CSL_ENDPOINT

/**
 * CSL comparison overhead: minimum time before sample to allow system preparation
 * 4 IEEE 802.15.4 symbols = 4 × 16µs = 64µs
 */
#define CMP_OVHD_US (4 * IEEE802154_SYMBOL_TIME_US)

static bool_t csl_rx = FALSE;

static void set_csl_sample_time(void);
static void start_csl_receiver(void);
static void stop_csl_receiver(void);
static uint16_t rf_compute_csl_phase(uint32_t aTimeUs);

#else /* CONFIG_IEEE802154_CSL_ENDPOINT */
#define start_csl_receiver()
#define stop_csl_receiver()
#endif /* CONFIG_IEEE802154_CSL_ENDPOINT */

/* Hardware parameters nvmem */
#if DT_NODE_HAS_STATUS(DT_NODELABEL(hw_params), okay)
#define DT_HW_PARAMS         DT_NODELABEL(hw_params)
#define EUI64_CELL           ieee802154_eui64
static const struct nvmem_cell eui64_cell = NVMEM_CELL_GET_BY_NAME(DT_HW_PARAMS, EUI64_CELL);
#define MAC_ADDRESS_OFFSET     0x00
#define MAC_ADDRESS_LEN        8
#else
#error "Node hw_params is disabled"
#endif

/* ACK guard window (µs) to avoid aborting RX just when waiting for ACK */
#ifndef ACK_GUARD_US
#define ACK_GUARD_US 2000U /* 2 ms guard window for ACK reception */
#endif

static uint8_t g_eui64[MAC_ADDRESS_LEN];

static volatile uint32_t rx_on_when_idle = RX_ON_IDLE_STOP;

/* keep RX open shortly after data poll when FP=1 and skip rf_abort while waiting for ACK */
static uint64_t waiting_ack_until_us;

/**
 * @brief Current PHY hardware channel
 *
 * Tracks the actual channel configured in the PHY hardware.
 * This may differ from mcxw_ctx.channel during temporary operations
 * (energy scans, CSL RX slots).
 *
 * The main network channel is always stored in mcxw_ctx.channel.
 */
static uint8_t phy_channel = DEFAULT_CHANNEL;

/* CSL RX slots are requested by OpenThread from its own thread, while CCA and
 * TX run from the radio workqueue. A CSL RX slot on another channel aborts the
 * radio, so skip the slot while a CCA or a TX is in progress.
 */
static K_MUTEX_DEFINE(radio_op_lock);
static bool radio_op_busy;

static void radio_op_begin(void)
{
	k_mutex_lock(&radio_op_lock, K_FOREVER);
	radio_op_busy = true;
	k_mutex_unlock(&radio_op_lock);
}

static void radio_op_end(void)
{
	k_mutex_lock(&radio_op_lock, K_FOREVER);
	radio_op_busy = false;
	k_mutex_unlock(&radio_op_lock);
}

/* Private functions */
static void rf_abort(void);
static void rf_set_channel(uint8_t channel);
static int rf_change_channel(uint8_t channel, bool temporary, bool restart_rx);
static int rf_restore_main_channel(void);
static void rf_set_tx_power(int8_t tx_power);
static uint64_t rf_adjust_tstamp_from_phy(uint64_t ts);

#if CONFIG_IEEE802154_CSL_ENDPOINT || CONFIG_NET_PKT_TXTIME
static uint32_t rf_adjust_tstamp_from_app(uint32_t time);
#endif /* CONFIG_IEEE802154_CSL_ENDPOINT || CONFIG_NET_PKT_TXTIME */

static void rf_rx_on_idle(uint32_t newValue);
static void rf_set_rx_time_poll(uint32_t time_poll);
static void set_rx_state(void);

static uint8_t ot_phy_ctx = (uint8_t)(-1);
static struct mcxw_context mcxw_ctx;

#if !DT_INST_NODE_HAS_PROP(0, counter)
#error "nxp,mcxw-ieee802154 requires a 'counter' phandle property"
#endif

#define MCXW_TIMESTAMP_COUNTER_NODE DT_INST_PHANDLE(0, counter)

#define MCXW_LPTMR_IS_SYSTEM_TIMER(node_id) \
	COND_CODE_1(DT_HAS_CHOSEN(zephyr_system_timer), \
		(DT_SAME_NODE(node_id, DT_CHOSEN(zephyr_system_timer))), \
		(0))

BUILD_ASSERT(DT_NODE_HAS_STATUS(MCXW_TIMESTAMP_COUNTER_NODE, okay),
	"nxp,mcxw-ieee802154 counter must reference an enabled device");
BUILD_ASSERT(!MCXW_LPTMR_IS_SYSTEM_TIMER(MCXW_TIMESTAMP_COUNTER_NODE),
	"nxp,mcxw-ieee802154 counter must not reference zephyr,system-timer");

static net_time_t mcxw_get_time_ns(const struct device *dev);
static uint64_t mcxw_get_time_us(void);

/**
 * Stub function used for controlling low power mode
 */
WEAK void app_allow_device_to_sleep(void)
{
}

/**
 * Stub function used for controlling low power mode
 */
WEAK void app_disallow_device_to_slepp(void)
{
}

/**
 * @brief Low-level PHY channel configuration
 *
 * Directly configures the PHY hardware channel without any validation
 * or context updates. This is a helper function that should not be
 * called directly - use rf_change_channel() instead.
 *
 * @param channel Channel to set (11-26, not validated)
 */
static void rf_set_channel(uint8_t channel)
{
	macToPlmeMessage_t msg;

	msg.msgType = gPlmeSetReq_c;
	msg.msgData.setReq.PibAttribute = gPhyPibCurrentChannel_c;
	msg.msgData.setReq.PibAttributeValue = (uint64_t)channel;

	(void)MAC_PLME_SapHandler(&msg, ot_phy_ctx);
}

/**
 * @brief Helper to restart RX if rx_on_when_idle is enabled
 *
 * @return 0 on success, error code otherwise
 */
static int rf_restart_rx_if_enabled(void)
{
	macToPlmeMessage_t msg;
	phyStatus_t phy_status;

	if (rx_on_when_idle != RX_ON_IDLE_START) {
		return 0;  /* RX on idle not enabled, nothing to do */
	}

	msg.msgType = gPlmeSetReq_c;
	msg.msgData.setReq.PibAttribute = gPhyPibRxOnWhenIdle;
	msg.msgData.setReq.PibAttributeValue = (uint64_t)RX_ON_IDLE_START;

	phy_status = MAC_PLME_SapHandler(&msg, ot_phy_ctx);
	if (phy_status != gPhySuccess_c) {
		LOG_ERR("Failed to restart RX: %d", phy_status);
		return -EIO;
	}

	mcxw_ctx.state = RADIO_STATE_RECEIVE;
	LOG_DBG("RX restarted");
	return 0;
}

/**
 * @brief Centralized channel change function
 *
 * This function handles ALL channel changes in the driver:
 * - Permanent changes (network channel change)
 * - Temporary changes (CSL RX slots, energy scan)
 * - PHY/context synchronization
 * - RX restart if necessary
 *
 * @param channel New channel (11-26)
 * @param temporary true if temporary change (RX slot, energy scan)
 *                  false if permanent change (network change)
 * @param restart_rx true to restart RX after channel change
 *
 * @return 0 on success, error code otherwise
 */
static int rf_change_channel(uint8_t channel, bool temporary, bool restart_rx)
{
	if (channel < 11 || channel > 26) {
		LOG_ERR("Invalid channel: %u", channel);
		return -EINVAL;
	}

	LOG_DBG("Channel change: %u -> %u (temp=%d, restart_rx=%d, main=%u)",
		phy_channel, channel, temporary, restart_rx, mcxw_ctx.channel);

	/* Update main channel if permanent change */
	if (!temporary) {
		mcxw_ctx.channel = channel;
		LOG_DBG("Main channel updated to %u", channel);
	}

	/* If PHY is already on the correct channel, just restart RX if needed */
	if (phy_channel == channel) {
		LOG_DBG("PHY already on channel %u", channel);
		return restart_rx ? rf_restart_rx_if_enabled() : 0;
	}

	/* Stop current RX */
	rf_abort();

	/* Configure new channel in PHY using low-level helper */
	rf_set_channel(channel);
	phy_channel = channel;

	LOG_DBG("PHY channel set to %u", channel);

	/* Restart RX if requested */
	return restart_rx ? rf_restart_rx_if_enabled() : 0;
}

/**
 * @brief Restore main channel after temporary operation
 *
 * This function is called automatically after:
 * - CSL RX slot on temporary channel
 * - Energy scan
 * - Any temporary operation that changed PHY channel
 *
 * @return 0 on success, error code otherwise
 */
static int rf_restore_main_channel(void)
{
	/* If PHY is on a different channel than main, restore it */
	if (phy_channel != mcxw_ctx.channel) {
		LOG_DBG("Restoring main channel %u (PHY was on %u)",
			mcxw_ctx.channel, phy_channel);
		return rf_change_channel(mcxw_ctx.channel, false,
					 rx_on_when_idle == RX_ON_IDLE_START);
	}

	LOG_DBG("PHY already on main channel %u", mcxw_ctx.channel);
	return 0;
}

static int read_mac_from_nvmem(const struct nvmem_cell *cell, uint8_t *mac_addr)
{
	int ret = nvmem_cell_read(cell, mac_addr, MAC_ADDRESS_OFFSET, MAC_ADDRESS_LEN);

	if (ret != 0) {
		LOG_ERR("Failed to read MAC from the HW parameters NVMEM: %d", ret);
		return ret;
	}

	LOG_HEXDUMP_INF(mac_addr, MAC_ADDRESS_LEN,
			"Loaded MAC address from the HW parameters NVMEM:");
	return 0;
}

static int save_mac_to_nvmem(const struct nvmem_cell *cell, const uint8_t *mac_addr)
{
	int ret = nvmem_cell_write(cell, mac_addr, MAC_ADDRESS_OFFSET, MAC_ADDRESS_LEN);

	if (ret != 0) {
		LOG_ERR("Failed to write MAC address to HW parameters NVMEM: %d", ret);
		return ret;
	}

	LOG_HEXDUMP_INF(mac_addr, MAC_ADDRESS_LEN,
			"MAC address saved to the HW parameters NVMEM successfully:");
	return 0;
}

static bool is_mac_address_valid(const uint8_t *mac_addr)
{
	bool is_all_zero = true;
	bool is_all_ff = true;

	for (int i = 0; i < MAC_ADDRESS_LEN; i++) {
		if (mac_addr[i] != 0x00) {
			is_all_zero = false;
		}
		if (mac_addr[i] != 0xFF) {
			is_all_ff = false;
		}
	}

	/* Invalid if: all zeros, all 0xFF, or multicast (bit 0 = 1) */
	return !(is_all_zero || is_all_ff || (mac_addr[0] & 0x01) != 0);
}

static void generate_new_mac_address(uint8_t *mac_addr)
{
	/* Use NXP OUI (00:60:37) */
	mac_addr[0] = 0x00;
	mac_addr[1] = 0x60;
	mac_addr[2] = 0x37;

	/* Generate random bytes for remaining 5 bytes */
	sys_rand_get(&mac_addr[3], MAC_ADDRESS_LEN - 3);
}

void mcxw_get_eui64(uint8_t *eui64)
{
	bool force_regenerate = false;

	__ASSERT_NO_MSG(eui64);

	/* Initialize g_eui64 to ensure clean state */
	memset(g_eui64, 0, MAC_ADDRESS_LEN);

	/* Try to read MAC address from NVMEM */
	if (read_mac_from_nvmem(&eui64_cell, g_eui64) != 0) {
		force_regenerate = true;
	} else {
		/* Check if loaded MAC is valid */
		if (!is_mac_address_valid(g_eui64)) {
			LOG_INF("Invalid MAC address detected, will regenerate");
			force_regenerate = true;
		}
	}

	/* Generate new MAC if needed */
	if (force_regenerate) {
		LOG_INF("Generating new MAC address");
		generate_new_mac_address(g_eui64);

		/* Save to NVMEM if possible */
		save_mac_to_nvmem(&eui64_cell, g_eui64);
	}

	/* Always provide a valid address */
	memcpy(eui64, g_eui64, MAC_ADDRESS_LEN);
}

static int mcxw_set_pan_id(const struct device *dev, uint16_t aPanId)
{
	struct mcxw_context *mcxw_radio = dev->data;

	macToPlmeMessage_t msg;

	msg.msgType = gPlmeSetReq_c;
	msg.msgData.setReq.PibAttribute = gPhyPibPanId_c;
	msg.msgData.setReq.PibAttributeValue = (uint64_t)aPanId;

	(void)MAC_PLME_SapHandler(&msg, ot_phy_ctx);

	mcxw_radio->pan_id = aPanId;

	return 0;
}

static int mcxw_set_extended_address(const struct device *dev, const uint8_t *ieee_addr)
{
	ARG_UNUSED(dev);

	macToPlmeMessage_t msg;

	msg.msgType = gPlmeSetReq_c;
	msg.msgData.setReq.PibAttribute = gPhyPibLongAddress_c;
	msg.msgData.setReq.PibAttributeValue = *(uint64_t *)ieee_addr;

	/*
	 * Do NOT update mcxw_radio->mac here.  That buffer holds the
	 * factory-assigned IEEE EUI-64 (read at boot) and is referenced
	 * by the net_if link address.  Overwriting it would cause
	 * otPlatRadioGetIeeeEui64() to return the operational extended
	 * address instead of the factory EUI-64, breaking the Joiner ID
	 * derivation during Thread commissioning.
	 */

	(void)MAC_PLME_SapHandler(&msg, ot_phy_ctx);

	return 0;
}

static int mcxw_set_short_address(const struct device *dev, uint16_t aShortAddress)
{
	ARG_UNUSED(dev);

	macToPlmeMessage_t msg;

	msg.msgType = gPlmeSetReq_c;
	msg.msgData.setReq.PibAttribute = gPhyPibShortAddress_c;
	msg.msgData.setReq.PibAttributeValue = (uint64_t)aShortAddress;

	(void)MAC_PLME_SapHandler(&msg, ot_phy_ctx);

	return 0;
}

static int mcxw_filter(const struct device *dev, bool set, enum ieee802154_filter_type type,
		       const struct ieee802154_filter *filter)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	LOG_DBG("Applying filter %u", type);

	if (!set) {
		return -ENOTSUP;
	}

	if (type == IEEE802154_FILTER_TYPE_IEEE_ADDR) {
		return mcxw_set_extended_address(dev, filter->ieee_addr);
	} else if (type == IEEE802154_FILTER_TYPE_SHORT_ADDR) {
		return mcxw_set_short_address(dev, filter->short_addr);
	} else if (type == IEEE802154_FILTER_TYPE_PAN_ID) {
		return mcxw_set_pan_id(dev, filter->pan_id);
	}

	return -ENOTSUP;
}

void mcxw_radio_receive(void)
{
	macToPlmeMessage_t msg;
	phyStatus_t phy_status;

	app_disallow_device_to_slepp();

	__ASSERT(mcxw_ctx.state != RADIO_STATE_DISABLED, "Radio RX invalid state");

	mcxw_ctx.state = RADIO_STATE_RECEIVE;

	/* Ensure PHY is on correct channel */
	rf_change_channel(mcxw_ctx.channel, false, false);

	/*
	 * RX-on-idle management. CSL receiver is managed separately:
	 * - Started in mcxw_tx() when CSL period is configured
	 * - Synchronized in set_csl_sample_time() for RX slots
	 * - Stopped after PHY operations in SAP handlers
	 */
	msg.msgType = gPlmeSetReq_c;
	msg.msgData.setReq.PibAttribute = gPhyPibRxOnWhenIdle;
	msg.msgData.setReq.PibAttributeValue = (uint64_t)rx_on_when_idle;

	phy_status = MAC_PLME_SapHandler(&msg, ot_phy_ctx);
	__ASSERT_NO_MSG(phy_status == gPhySuccess_c);
}

static uint8_t mcxw_get_acc(const struct device *dev)
{
	ARG_UNUSED(dev);

	return CONFIG_IEEE802154_MCXW_CSL_ACCURACY;
}

static int mcxw_start(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct mcxw_context *mcxw_radio = dev->data;

	if (mcxw_radio->state == RADIO_STATE_RECEIVE) {
		return -EALREADY;
	}

	mcxw_radio->state = RADIO_STATE_SLEEP;

	rf_rx_on_idle(RX_ON_IDLE_START);

	mcxw_radio_receive();

	return 0;
}

static int mcxw_stop(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct mcxw_context *mcxw_radio = dev->data;

	if (mcxw_radio->state == RADIO_STATE_DISABLED) {
		return -EALREADY;
	}

	stop_csl_receiver();

	/*
	 * Force rx_on_when_idle back to 0 and push gPhyPibRxOnWhenIdle=0 to the NBU
	 * here. rf_rx_on_idle() only sends the PIB when the value changes, so if the
	 * receiver was left on (MED/scan) the software flag and the NBU PIB could get
	 * out of sync and the NBU receiver would stay on (about 14 mA). Doing this on
	 * every stop re-synchronizes both to 0 (receiver off, about 6.9 mA), matching
	 * the clean state reached after a factory reset.
	 */
	rf_rx_on_idle(RX_ON_IDLE_STOP);

	mcxw_radio->state = RADIO_STATE_DISABLED;

	return 0;
}

void mcxw_radio_sleep(void)
{
	__ASSERT_NO_MSG(((mcxw_ctx.state != RADIO_STATE_TRANSMIT) &&
			 (mcxw_ctx.state != RADIO_STATE_DISABLED)));

	rf_abort();

	stop_csl_receiver();

	app_allow_device_to_sleep();

	mcxw_ctx.state = RADIO_STATE_SLEEP;
}

static void mcxw_enable_src_match(bool enable)
{
	macToPlmeMessage_t msg;

	msg.msgType = gPlmeSetSAMState_c;
	msg.msgData.SAMState = enable;

	(void)MAC_PLME_SapHandler(&msg, ot_phy_ctx);
}

static int mcxw_src_match_entry(bool extended, uint8_t *address)
{
	macToPlmeMessage_t msg;

	msg.msgType = gPlmeAddToSapTable_c;
	msg.msgData.deviceAddr.panId = mcxw_ctx.pan_id;

	if (extended) {
		msg.msgData.deviceAddr.mode = 3;
		memcpy(msg.msgData.deviceAddr.addr, address, 8);
	} else {
		msg.msgData.deviceAddr.mode = 2;
		memcpy(msg.msgData.deviceAddr.addr, address, 2);
	}

	if (gPhySuccess_c != MAC_PLME_SapHandler(&msg, ot_phy_ctx)) {
		/* the status is not returned from PHY over RPMSG */
		return -ENOMEM;
	}

	return 0;
}

static int mcxw_src_clear_entry(bool extended, uint8_t *address)
{
	macToPlmeMessage_t msg;

	msg.msgType = gPlmeRemoveFromSAMTable_c;
	msg.msgData.deviceAddr.panId = mcxw_ctx.pan_id;

	if (extended) {
		msg.msgData.deviceAddr.mode = 3;
		memcpy(msg.msgData.deviceAddr.addr, address, 8);
	} else {
		msg.msgData.deviceAddr.mode = 2;
		memcpy(msg.msgData.deviceAddr.addr, address, 2);
	}

	if (gPhySuccess_c != MAC_PLME_SapHandler(&msg, ot_phy_ctx)) {
		/* the status is not returned from PHY over RPMSG */
		return -ENOENT;
	}

	return 0;
}

static int handle_ack(struct mcxw_context *mcxw_radio)
{
	uint8_t len;
	uint8_t alloc_len;
	bool is_stripped_imm_ack;
	struct net_pkt *pkt;
	int err = 0;

	len = mcxw_radio->rx_ack_frame.length;

	/* NBU firmware strips the FCS on Imm-ACKs after hardware verification,
	 * whereas Enh-ACKs are delivered with their FCS included. OpenThread
	 * expects the PSDU to always include the FCS. A stripped Imm-ACK has an
	 * exact length of FC(2) + seq(1) = 3 bytes (IEEE802154_IMM_ACK_LENGTH -
	 * IEEE802154_FCS_LENGTH). Matching both this exact length and the ACK
	 * frame type (lowest 3 bits of the first Frame Control octet) before
	 * appending the 2 dummy FCS bytes makes the intent explicit and avoids
	 * altering any other short frame that happens to have the same length
	 * but a different frame type.
	 */
	is_stripped_imm_ack =
		(len == (IEEE802154_IMM_ACK_LENGTH - IEEE802154_FCS_LENGTH)) &&
		((mcxw_radio->rx_ack_frame.psdu[0] & IEEE802154_FRM_TYPE_MASK) ==
		 IEEE802154_FRM_TYPE_ACK);

	alloc_len = len;
	if (is_stripped_imm_ack) {
		alloc_len = len + IEEE802154_FCS_LENGTH;
	}

	pkt = net_pkt_rx_alloc_with_buffer(mcxw_radio->iface, alloc_len,
					   NET_AF_UNSPEC, 0, K_NO_WAIT);

	if (!pkt) {
		LOG_ERR("No free packet available.");
		err = -ENOMEM;
		goto exit;
	}

	if (net_pkt_write(pkt, mcxw_radio->rx_ack_frame.psdu, len) < 0) {
		LOG_ERR("Failed to write to a packet.");
		err = -ENOMEM;
		goto free_ack;
	}

	if (is_stripped_imm_ack) {
		static const uint8_t dummy_fcs[IEEE802154_FCS_LENGTH] = {0};

		if (net_pkt_write(pkt, dummy_fcs, IEEE802154_FCS_LENGTH) < 0) {
			LOG_ERR("Failed to append dummy FCS.");
			err = -ENOMEM;
			goto free_ack;
		}
	}

	net_pkt_set_ieee802154_lqi(pkt, mcxw_radio->rx_ack_frame.lqi);
	net_pkt_set_ieee802154_rssi_dbm(pkt, mcxw_radio->rx_ack_frame.rssi);

	net_pkt_set_timestamp_ns(pkt, mcxw_radio->rx_ack_frame.timestamp * NSEC_PER_USEC);

	net_pkt_cursor_init(pkt);

	if (ieee802154_handle_ack(mcxw_radio->iface, pkt) != NET_OK) {
		LOG_ERR("ACK packet not handled - releasing.");
	}

free_ack:
	net_pkt_unref(pkt);

exit:
	mcxw_radio->rx_ack_frame.length = 0;
	return err;
}

static void mcxw_tx_started(const struct device *dev, struct net_pkt *pkt, struct net_buf *frag)
{
	ARG_UNUSED(pkt);

	if (mcxw_ctx.event_handler) {
		mcxw_ctx.event_handler(dev, IEEE802154_EVENT_TX_STARTED, (void *)frag);
	}
}

static int mcxw_tx_internal(const struct device *dev, enum ieee802154_tx_mode mode,
			    struct net_pkt *pkt, struct net_buf *frag)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct mcxw_context *mcxw_radio = dev->data;
	/* tx_data buffer has reserved memory for both macToPdDataMessage_t and actual data frame
	 * after
	 */
	macToPdDataMessage_t *msg = (macToPdDataMessage_t *)mcxw_radio->tx_data;
	phyStatus_t phy_status;

	uint8_t payload_len = frag->len;
	uint8_t *payload = frag->data;

	app_disallow_device_to_slepp();

	__ASSERT(mcxw_radio->state != RADIO_STATE_DISABLED, "%s: radio disabled", __func__);

	if (payload_len > IEEE802154_MTU) {
		LOG_ERR("Payload too large: %d", payload_len);
		return -EMSGSIZE;
	}

	mcxw_radio->tx_frame.length = payload_len + IEEE802154_FCS_LENGTH;
	/* Work on the caller's frame so that the header updates (CSL IE, Frame
	 * Counter reported by the NBU) are visible to the upper layer.
	 */
	mcxw_radio->tx_frame.psdu = payload;

	mcxw_radio->tx_frame.sec_processed = net_pkt_ieee802154_frame_secured(pkt);
	mcxw_radio->tx_frame.hdr_updated = net_pkt_ieee802154_mac_hdr_rdy(pkt);

	/* Ensure PHY is on correct channel before TX.
	 * For timed transmissions, use the per-packet txchannel set by the upper
	 * layer (e.g. OpenThread for CSL transmissions). The txchannel field is
	 * only valid for TXTIME modes (it shares storage with lqi/rssi for RX).
	 * For all other TX modes, use the current network channel.
	 */
#if defined(CONFIG_IEEE802154_SELECTIVE_TXCHANNEL) && defined(CONFIG_NET_PKT_TXTIME)
	if (mode == IEEE802154_TX_MODE_TXTIME || mode == IEEE802154_TX_MODE_TXTIME_CCA) {
		rf_change_channel(net_pkt_ieee802154_txchannel(pkt), false, false);
	} else {
		rf_change_channel(mcxw_radio->channel, false, false);
	}
#else
	rf_change_channel(mcxw_radio->channel, false, false);
#endif

	msg->msgType = gPdDataReq_c;
	msg->msgData.dataReq.psduLength = mcxw_radio->tx_frame.length;
	msg->msgData.dataReq.CCABeforeTx = gPhyNoCCABeforeTx_c;
	msg->msgData.dataReq.startTime = gPhySeqStartAsap_c;

	/* The PHY transport requires the PSDU right after the request header */
	msg->msgData.dataReq.pPsdu = mcxw_radio->tx_data + sizeof(macToPdDataMessage_t);

	if (ieee802154_is_ar_flag_set(frag)) {
		msg->msgData.dataReq.ackRequired = gPhyRxAckRqd_c;
		/* The 3 bytes are 1 byte frame length and 2 bytes FCS */
		msg->msgData.dataReq.txDuration =
			IEEE802154_CCA_LEN_SYM + IEEE802154_PHY_SHR_LEN_SYM +
			(3 + mcxw_radio->tx_frame.length) * RADIO_SYMBOLS_PER_OCTET +
			IEEE802154_TURNAROUND_LEN_SYM;

		if (is_frame_version_2015(frag->data, frag->len)) {
			/* Because enhanced ack can be of variable length we need to set the timeout
			 * value to account for the FCF and addressing fields only, and stop the
			 * timeout timer after they are received and validated as a valid ACK
			 */
			msg->msgData.dataReq.txDuration += IEEE802154_ENH_ACK_WAIT_SYM;
		} else {
			msg->msgData.dataReq.txDuration += IEEE802154_IMM_ACK_WAIT_SYM;
		}

		/* set ACK guard window so rf_abort() will be skipped while waiting */
		waiting_ack_until_us = mcxw_get_time_us() + ACK_GUARD_US;

	} else {
		msg->msgData.dataReq.ackRequired = gPhyNoAckRqd_c;
		msg->msgData.dataReq.txDuration = 0xFFFFFFFFU;
		waiting_ack_until_us = 0;
	}

	switch (mode) {
	case IEEE802154_TX_MODE_DIRECT:
		msg->msgData.dataReq.CCABeforeTx = gPhyNoCCABeforeTx_c;
		break;
	case IEEE802154_TX_MODE_CCA:
		msg->msgData.dataReq.CCABeforeTx = gPhyCCAMode1_c;
		break;

#if defined(CONFIG_NET_PKT_TXTIME)
	case IEEE802154_TX_MODE_TXTIME:
	case IEEE802154_TX_MODE_TXTIME_CCA:
		mcxw_radio->tx_frame.tx_delay = net_pkt_timestamp_ns(pkt) / NSEC_PER_USEC;
		mcxw_radio->tx_frame.tx_delay -= IEEE802154_SHR_DURATION_US;
		msg->msgData.dataReq.startTime =
			rf_adjust_tstamp_from_app(mcxw_radio->tx_frame.tx_delay);
		msg->msgData.dataReq.startTime /= IEEE802154_SYMBOL_TIME_US;
		break;
#endif
	default:
		break;
	}

	msg->msgData.dataReq.flags = 0;

#if OPENTHREAD_CONFIG_THREAD_VERSION >= OT_THREAD_VERSION_1_2
	if (is_keyid_mode_1(mcxw_radio->tx_frame.psdu, mcxw_radio->tx_frame.length)) {
		if (!net_pkt_ieee802154_frame_secured(pkt)) {
			msg->msgData.dataReq.flags |= gPhyEncFrame;

			if (!net_pkt_ieee802154_mac_hdr_rdy(pkt)) {
				msg->msgData.dataReq.flags |= gPhyUpdHDr;

#if CONFIG_IEEE802154_CSL_ENDPOINT
				/* Previously aFrame->mInfo.mTxInfo.mCslPresent was used to
				 * determine if the radio code should update the IE header. This
				 * field is no longer set by the OT stack. Until the issue is fixed
				 * in OT stack check if CSL period is > 0 and always update CSL IE
				 * in that case.
				 */
				if (mcxw_radio->csl_period) {
					uint32_t hdr_time_us;

					/* wake NBU & set sample time before computing CSL phase */
					start_csl_receiver();

					/* Add TX_ENCRYPT_DELAY_SYM symbols delay to allow
					 * encryption to finish
					 */
					msg->msgData.dataReq.startTime =
						PhyTime_ReadClock() + TX_ENCRYPT_DELAY_SYM;

					hdr_time_us = (mcxw_get_time_us()) +
						      (TX_ENCRYPT_DELAY_SYM +
						       IEEE802154_PHY_SHR_LEN_SYM) *
							      IEEE802154_SYMBOL_TIME_US;

					set_csl_ie(mcxw_radio->tx_frame.psdu,
						   mcxw_radio->tx_frame.length,
						   mcxw_radio->csl_period,
						   rf_compute_csl_phase(hdr_time_us));
				}
#endif /* CONFIG_IEEE802154_CSL_ENDPOINT */
			}
		}
	}

#endif

	memcpy(msg->msgData.dataReq.pPsdu, payload, payload_len);

	k_sem_reset(&mcxw_radio->tx_wait);

	mcxw_radio_state tmp_state = mcxw_radio->state;

	mcxw_radio->state = RADIO_STATE_TRANSMIT;

	phy_status = MAC_PD_SapHandler(msg, ot_phy_ctx);
	if (phy_status == gPhySuccess_c) {
		mcxw_tx_started(dev, pkt, frag);
	} else {
		mcxw_radio->state = tmp_state;
		mcxw_radio->tx_frame.psdu = NULL;
		mcxw_radio->tx_frame.length = 0;
		return -EIO;
	}

	k_sem_take(&mcxw_radio->tx_wait, K_FOREVER);

	/* The caller's frame is no longer owned by the driver */
	mcxw_radio->tx_frame.psdu = NULL;
	mcxw_radio->tx_frame.length = 0;

	/* Propagate the security flags back to the net_pkt so that the
	 * OT platform layer (radio.c) can report the correct values to
	 * OpenThread via otPlatRadioTxDone(). This mirrors what the
	 * Nordic driver does in its TX Done path (ieee802154_nrf5.c).
	 *
	 * Without this, the net_pkt retains the pre-TX flag values and
	 * OT never learns that the NBU has encrypted the frame and
	 * updated the header (Frame Counter). On MAC-layer retries OT
	 * then re-submits the frame with the original (stale) flags,
	 * and the driver skips gPhyUpdHDr — the NBU reuses the old
	 * Frame Counter, causing the receiver to reject the frame.
	 */
	net_pkt_set_ieee802154_frame_secured(pkt, mcxw_radio->tx_frame.sec_processed);
	net_pkt_set_ieee802154_mac_hdr_rdy(pkt, mcxw_radio->tx_frame.hdr_updated);

	switch (mcxw_radio->tx_status) {
	case 0:
		if (mcxw_radio->rx_ack_frame.length) {
			return handle_ack(mcxw_radio);
		}
		return 0;

	default:
		return -(mcxw_radio->tx_status);
	}
}

static int mcxw_tx(const struct device *dev, enum ieee802154_tx_mode mode, struct net_pkt *pkt,
		   struct net_buf *frag)
{
	int ret;

	radio_op_begin();
	ret = mcxw_tx_internal(dev, mode, pkt, frag);
	radio_op_end();

	return ret;
}

void mcxw_rx_thread(void *arg1, void *arg2, void *arg3)
{
	struct mcxw_context *mcxw_radio = (struct mcxw_context *)arg1;
	struct net_pkt *pkt;
	struct mcxw_rx_frame rx_frame;

	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	while (true) {
		pkt = NULL;

		LOG_DBG("Waiting for frame");

		if (k_msgq_get(&mcxw_radio->rx_msgq, &rx_frame, K_FOREVER) < 0) {
			LOG_ERR("Failed to get RX data from message queue");
			continue;
		}

		pkt = net_pkt_rx_alloc_with_buffer(mcxw_radio->iface, rx_frame.length,
						   NET_AF_UNSPEC, 0, K_FOREVER);
		if (!pkt) {
			LOG_ERR("No free packet available.");
			goto drop;
		}

		if (net_pkt_write(pkt, rx_frame.psdu, rx_frame.length)) {
			LOG_ERR("Failed to write to a packet.");
			goto drop;
		}

		net_pkt_set_ieee802154_lqi(pkt, rx_frame.lqi);
		net_pkt_set_ieee802154_rssi_dbm(pkt, rx_frame.rssi);
		net_pkt_set_ieee802154_ack_fpb(pkt, rx_frame.ack_fpb);

#if defined(CONFIG_NET_PKT_TIMESTAMP)
		net_pkt_set_timestamp_ns(pkt, rx_frame.timestamp * NSEC_PER_USEC);
#endif

#if defined(CONFIG_NET_L2_OPENTHREAD)
		net_pkt_set_ieee802154_ack_seb(pkt, rx_frame.ack_seb);

		if (rx_frame.ack_seb) {
			net_pkt_set_ieee802154_ack_fc(pkt, rx_frame.ack_fc);
			net_pkt_set_ieee802154_ack_keyid(pkt, rx_frame.ack_keyid);
		}
#endif
		if (net_recv_data(mcxw_radio->iface, pkt) < 0) {
			LOG_ERR("Packet dropped by NET stack");
			goto drop;
		}

		k_free(rx_frame.phy_buffer);
		rx_frame.phy_buffer = NULL;

		/* restart rx on idle if enough space in message queue */
		if (k_msgq_num_free_get(&mcxw_radio->rx_msgq) >= 2) {
			rf_rx_on_idle(RX_ON_IDLE_START);
		}

		continue;

drop:
		if (pkt) {
			net_pkt_unref(pkt);
		}
		/* Free the PHY buffer even in error cases */
		if (rx_frame.phy_buffer) {
			k_free(rx_frame.phy_buffer);
			rx_frame.phy_buffer = NULL;
		}
	}
}

int8_t mcxw_get_rssi(void)
{
	macToPlmeMessage_t msg;

	msg.msgType = gPlmeGetReq_c;
	msg.msgData.getReq.PibAttribute = gPhyGetRSSILevel_c;
	msg.msgData.getReq.PibAttributeValue = 127; /* RSSI is invalid*/

	(void)MAC_PLME_SapHandler(&msg, ot_phy_ctx);

	return (int8_t)msg.msgData.getReq.PibAttributeValue;
}

void mcxw_set_promiscuous(bool aEnable)
{
	macToPlmeMessage_t msg;

	msg.msgType = gPlmeSetReq_c;
	msg.msgData.setReq.PibAttribute = gPhyPibPromiscuousMode_c;
	msg.msgData.setReq.PibAttributeValue = (uint64_t)aEnable;

	(void)MAC_PLME_SapHandler(&msg, ot_phy_ctx);
}

void mcxw_set_pan_coord(bool aEnable)
{
	macToPlmeMessage_t msg;

	msg.msgType = gPlmeSetReq_c;
	msg.msgData.setReq.PibAttribute = gPhyPibPanCoordinator_c;
	msg.msgData.setReq.PibAttributeValue = (uint64_t)aEnable;

	(void)MAC_PLME_SapHandler(&msg, ot_phy_ctx);
}

static int mcxw_energy_scan(const struct device *dev, uint16_t duration,
			    energy_scan_done_cb_t done_cb)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	int status = 0;
	phyStatus_t phy_status;
	macToPlmeMessage_t msg;

	app_disallow_device_to_slepp();

	struct mcxw_context *mcxw_radio = dev->data;

	__ASSERT_NO_MSG(((mcxw_radio->state != RADIO_STATE_TRANSMIT) &&
			 (mcxw_radio->state != RADIO_STATE_DISABLED)));

	rf_abort();

	/* Use centralized channel function */
	rf_change_channel(mcxw_radio->channel, false, false);

	mcxw_radio->energy_scan_done = done_cb;

	msg.msgType = gPlmeEdReq_c;
	msg.msgData.edReq.startTime = gPhySeqStartAsap_c;
	msg.msgData.edReq.measureDurationSym = duration * 1000;

	phy_status = MAC_PLME_SapHandler(&msg, ot_phy_ctx);
	if (phy_status != gPhySuccess_c) {
		mcxw_radio->energy_scan_done = NULL;
		status = -EIO;
	}

	return status;
}

static int mcxw_set_txpower(const struct device *dev, int16_t dbm)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct mcxw_context *mcxw_radio = dev->data;

	LOG_DBG("%d", dbm);

	if (dbm != mcxw_radio->tx_pwr_lvl) {
		/* Set Power level for TX */
		rf_set_tx_power(dbm);
		mcxw_radio->tx_pwr_lvl = dbm;
	}

	return 0;
}

static void mcxw_configure_enh_ack_probing(const struct ieee802154_config *config)
{
	uint32_t ie_param = 0;
	macToPlmeMessage_t msg;

	uint8_t *header_ie_buf = (uint8_t *)(config->ack_ie.header_ie);
	uint8_t ie_length = header_ie_buf[0] & 0x7F; /* Bits 0-6 = length */

	/* Number of tokens = total length - 4 (OUI=3 bytes + SubType=1 byte) */
	uint8_t num_tokens = (ie_length > 4) ? (ie_length - 4) : 0;

	/* Parse all tokens present */
	for (uint8_t i = 0; i < num_tokens; i++) {
		uint8_t token = header_ie_buf[6 + i];

		switch (token) {
		case 0x01:
			/* RSSI */
			ie_param |= IeData_Rssi_c;
			break;
		case 0x02:
			/* Link Margin */
			ie_param |= IeData_LinkMargin_c;
			break;
		case 0x03:
			/* LQI */
			ie_param |= IeData_Lqi_c;
			break;
		default:
			break;
		}
	}
	msg.msgType = gPlmeConfigureAckIeData_c;
	msg.msgData.AckIeData.param = (ie_param > 0 ? IeData_MSB_VALID_DATA : 0);
	msg.msgData.AckIeData.param |= ie_param;
	msg.msgData.AckIeData.shortAddr = config->ack_ie.short_addr;
	memcpy(msg.msgData.AckIeData.extAddr, config->ack_ie.ext_addr, 8);
	memcpy(msg.msgData.AckIeData.data, config->ack_ie.header_ie,
	       config->ack_ie.header_ie->length);

	(void)MAC_PLME_SapHandler(&msg, ot_phy_ctx);
}

static void mcxw_set_mac_key(struct ieee802154_key *mac_keys)
{
	macToPlmeMessage_t msg;

	__ASSERT_NO_MSG(mac_keys);
	__ASSERT_NO_MSG(mac_keys[0].key_id && mac_keys[0].key_value);
	__ASSERT_NO_MSG(mac_keys[1].key_id && mac_keys[1].key_value);
	__ASSERT_NO_MSG(mac_keys[2].key_id && mac_keys[2].key_value);

	msg.msgType = gPlmeSetMacKey_c;
	msg.msgData.MacKeyData.keyId = *(mac_keys[1].key_id);

	memcpy(msg.msgData.MacKeyData.prevKey, mac_keys[0].key_value, 16);
	memcpy(msg.msgData.MacKeyData.currKey, mac_keys[1].key_value, 16);
	memcpy(msg.msgData.MacKeyData.nextKey, mac_keys[2].key_value, 16);

	(void)MAC_PLME_SapHandler(&msg, ot_phy_ctx);
}

void mcxw_set_mac_frame_counter(uint32_t frame_counter)
{
	macToPlmeMessage_t msg;

	msg.msgType = gPlmeSetMacFrameCounter_c;
	msg.msgData.MacFrameCounter = frame_counter;

	(void)MAC_PLME_SapHandler(&msg, ot_phy_ctx);
}

void mcxw_set_mac_frame_counter_if_larger(uint32_t frame_counter)
{
	macToPlmeMessage_t msg;

	msg.msgType = gPlmeSetMacFrameCounterIfLarger_c;
	msg.msgData.MacFrameCounter = frame_counter;

	(void)MAC_PLME_SapHandler(&msg, ot_phy_ctx);
}

#if CONFIG_IEEE802154_CSL_ENDPOINT

static void mcxw_receive_at(uint8_t channel, uint32_t start, uint32_t duration)
{
	macToPlmeMessage_t msg;

	k_mutex_lock(&radio_op_lock, K_FOREVER);
	if (radio_op_busy) {
		/* The parent retries on a next CSL slot */
		k_mutex_unlock(&radio_op_lock);
		return;
	}

	__ASSERT_NO_MSG(mcxw_ctx.state == RADIO_STATE_SLEEP);
	mcxw_ctx.state = RADIO_STATE_RECEIVE;

	/* Update CSL sample time before RX slot */
	if (mcxw_ctx.csl_period) {
		set_csl_sample_time();
	}

	/* Use centralized function for temporary channel change */
	if (channel != mcxw_ctx.channel) {
		LOG_DBG("RX_SLOT: temporary channel %u (main=%u)",
			channel, mcxw_ctx.channel);
		rf_change_channel(channel, true, false);
	}

	start = rf_adjust_tstamp_from_app(start);

	msg.msgType = gPlmeSetTRxStateReq_c;
	msg.msgData.setTRxStateReq.state = gPhySetRxOn_c;
	msg.msgData.setTRxStateReq.rxDuration = duration / IEEE802154_SYMBOL_TIME_US;
	msg.msgData.setTRxStateReq.startTime = start / IEEE802154_SYMBOL_TIME_US;

	(void)MAC_PLME_SapHandler(&msg, ot_phy_ctx);

	k_mutex_unlock(&radio_op_lock);
}

static void mcxw_enable_csl(uint16_t period)
{
	mcxw_ctx.csl_period = period;

	macToPlmeMessage_t msg;

	msg.msgType = gPlmeCslEnable_c;
	msg.msgData.cslPeriod = period;

	(void)MAC_PLME_SapHandler(&msg, ot_phy_ctx);
}

static void set_csl_sample_time(void)
{
	if (!mcxw_ctx.csl_period) {
		return;
	}

	uint64_t sample_time_before_us = mcxw_ctx.csl_sample_time;
	macToPlmeMessage_t msg;

	const uint32_t csl_period = mcxw_ctx.csl_period * 10U * IEEE802154_SYMBOL_TIME_US;
	const uint64_t now_us = mcxw_get_time_us();
	int64_t dt = (int64_t)(mcxw_ctx.csl_sample_time - now_us);

	const int64_t min = (int64_t)CMP_OVHD_US;
	const int64_t max = (int64_t)(CMP_OVHD_US + 2U * csl_period);

	/* Fast convergence in both directions */
	if (dt < min) {
		/* Folding applied */
		const uint32_t need = (uint32_t)(min - dt);
		const uint32_t n = (need + csl_period - 1U) / csl_period;

		mcxw_ctx.csl_sample_time += n * csl_period;
		LOG_DBG("CSL: sample too early, +%u periods", n);
	} else if (dt > max) {
		/* Folding applied */
		const uint32_t over = (uint32_t)(dt - max);
		const uint32_t m = (over + csl_period - 1U) / csl_period;

		mcxw_ctx.csl_sample_time -= m * csl_period;
		LOG_DBG("CSL: sample too late, -%u periods", m);
	}

	msg.msgType = gPlmeCslSetSampleTime_c;
	msg.msgData.cslSampleTime = rf_adjust_tstamp_from_app((uint32_t)mcxw_ctx.csl_sample_time);

	if (mcxw_ctx.csl_sample_time != sample_time_before_us) {
		/* TRACE: after folding and conversion anchor */
		LOG_DBG("After folding, sample time modified %llu -> %llu us",
			sample_time_before_us, mcxw_ctx.csl_sample_time);
	}

	(void)MAC_PLME_SapHandler(&msg, ot_phy_ctx);
}

static void start_csl_receiver(void)
{
	if (!mcxw_ctx.csl_period) {
		return;
	}

	/* NBU has to be awake during CSL receiver trx  so that conversion from
	 * PHY timebase (NBU) to TMR timebase (host) is valid
	 */
	if (!csl_rx) {
		PLATFORM_RemoteActiveReq();

		csl_rx = TRUE;
	}

	/* sample time is converted to PHY time */
	set_csl_sample_time();
}

static void stop_csl_receiver(void)
{
	if (csl_rx) {
		PLATFORM_RemoteActiveRel();

		csl_rx = FALSE;
	}
}

/*
 * Compute the CSL Phase for the time_us - i.e. the time from the time_us to
 * mcxw_ctx.csl_sample_time. The assumption is that mcxw_ctx.csl_sample_time > time_us. Since the
 * time is kept with a limited timer in reality it means that sometimes mcxw_ctx.csl_sample_time <
 * time_us, when the timer overflows. Therefore the formula should be:
 *
 * if (time_us <= mcxw_ctx.csl_sample_time)
 *         csl_phase_us = mcxw_ctx.csl_sample_time - time_us;
 * else
 *         csl_phase_us = MAX_TIMER_VALUE - time_us + mcxw_ctx.csl_sample_time;
 *
 * For simplicity the formula below has been used.
 */
static uint16_t rf_compute_csl_phase(uint32_t time_us)
{
	/* convert CSL Period in microseconds - it was given in 10 symbols */
	uint32_t csl_period_us = mcxw_ctx.csl_period * 10 * IEEE802154_SYMBOL_TIME_US;
	uint32_t csl_phase_us = (csl_period_us - (time_us % csl_period_us) +
				 (mcxw_ctx.csl_sample_time % csl_period_us)) %
				csl_period_us;

	return (uint16_t)(csl_phase_us / (10 * IEEE802154_SYMBOL_TIME_US) + 1);
}
#endif /* CONFIG_IEEE802154_CSL_ENDPOINT */

/*
 * Stops all current radio operations
 * Forces the transceiver to the OFF state and temporarily disables RX on when idle.
 * The rx_on_when_idle state is preserved and will be restored during the next
 * mcxw_radio_receive().
 */
static void rf_abort(void)
{
	macToPlmeMessage_t msg;
	uint64_t now_us = mcxw_get_time_us();

	/* Skip abort during ACK guard window */
	if (waiting_ack_until_us && (now_us < waiting_ack_until_us)) {
		LOG_DBG("rf_abort: skipped (ACK guard)");
		return;
	}

	/* Disable RX on idle temporarily */
	msg.msgType = gPlmeSetReq_c;
	msg.msgData.setReq.PibAttribute = gPhyPibRxOnWhenIdle;
	msg.msgData.setReq.PibAttributeValue = (uint64_t)RX_ON_IDLE_STOP;
	(void)MAC_PLME_SapHandler(&msg, ot_phy_ctx);

	/* Force TRx OFF */
	msg.msgType = gPlmeSetTRxStateReq_c;
	msg.msgData.setTRxStateReq.state = gPhyForceTRxOff_c;
	(void)MAC_PLME_SapHandler(&msg, ot_phy_ctx);
}

static int mcxw_cca(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	macToPlmeMessage_t msg;
	phyStatus_t phy_status;

	struct mcxw_context *mcxw_radio = dev->data;

	radio_op_begin();

	msg.msgType = gPlmeCcaReq_c;
	msg.msgData.ccaReq.ccaType = gPhyCCAMode1_c;
	msg.msgData.ccaReq.contCcaMode = gPhyContCcaDisabled;

	mcxw_radio->state = RADIO_STATE_CCA;

	phy_status = MAC_PLME_SapHandler(&msg, ot_phy_ctx);

	__ASSERT_NO_MSG(phy_status == gPhySuccess_c);

	k_sem_take(&mcxw_radio->cca_wait, K_FOREVER);

	radio_op_end();

	if (mcxw_radio->tx_status == EIO) {
		/* abort or timeout */
		return -EIO;
	} else if (mcxw_radio->tx_status > 0) {
		/* channel busy */
		return -EBUSY;
	}

	return 0;
}

static int mcxw_set_channel(const struct device *dev, uint16_t channel)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct mcxw_context *mcxw_radio = dev->data;
	int ret = 0;

	LOG_DBG("Set channel: %u -> %u", mcxw_radio->channel, channel);

	/* After a CSL RX slot on another channel, the PHY may still be on the
	 * CSL channel: only skip the change if the PHY is on the requested
	 * channel too.
	 */
	if (channel == mcxw_radio->channel && channel == phy_channel) {
		return 0;
	}

	if (channel < 11 || channel > 26) {
		return channel < 11 ? -ENOTSUP : -EINVAL;
	}

	/* Use centralized function */
	/* Permanent change, restart RX if radio is active */
	bool restart_rx = (mcxw_radio->state == RADIO_STATE_RECEIVE);

	ret = rf_change_channel(channel, false, restart_rx);

	if (ret == 0 && !restart_rx && mcxw_ctx.csl_period == 0U) {
		macToPlmeMessage_t msg;

		msg.msgType = gPlmeSetReq_c;
		msg.msgData.setReq.PibAttribute = gPhyPibRxOnWhenIdle;
		msg.msgData.setReq.PibAttributeValue = (uint64_t)rx_on_when_idle;
		(void)MAC_PLME_SapHandler(&msg, ot_phy_ctx);
	}

	return ret;
}

static net_time_t mcxw_get_time_ns(const struct device *dev)
{
	static uint64_t sw_timestamp; /* µs, last timestamp, monotonous */
	static uint64_t hw_timestamp; /* µs, last converted raw reading */

	ARG_UNUSED(dev);

	/* Get new 32bit HW timestamp */
	uint32_t ticks;
	uint64_t hw_timestamp_new;
	uint64_t wrapped_val = 0;
	uint64_t increment;
	unsigned int key;

	key = irq_lock();

	if (counter_get_value(mcxw_ctx.counter, &ticks)) {
		irq_unlock(key);
		return (net_time_t)-1;
	}

	hw_timestamp_new = counter_ticks_to_us(mcxw_ctx.counter, ticks);

	/* Check if the timestamp has wrapped around */
	if (hw_timestamp > hw_timestamp_new) {
		wrapped_val =
			COUNT_TO_USEC(((uint64_t)1 << 32), counter_get_frequency(mcxw_ctx.counter));
	}

	increment = (hw_timestamp_new + wrapped_val) - hw_timestamp;
	sw_timestamp += increment;

	/* Store new HW timestamp for next iteration */
	hw_timestamp = hw_timestamp_new;

	irq_unlock(key);

	return (net_time_t)sw_timestamp * NSEC_PER_USEC;
}

/* Get platform time in microseconds (for CSL and internal use) */
static uint64_t mcxw_get_time_us(void)
{
	return (uint64_t)(mcxw_get_time_ns(NULL)) / NSEC_PER_USEC;
}

static void rf_set_tx_power(int8_t tx_power)
{
	macToPlmeMessage_t msg;

	msg.msgType = gPlmeSetReq_c;
	msg.msgData.setReq.PibAttribute = gPhyPibTransmitPower_c;
	msg.msgData.setReq.PibAttributeValue = (uint64_t)tx_power;

	MAC_PLME_SapHandler(&msg, ot_phy_ctx);
}

/* Used to convert from phy clock timestamp (in symbols) to platform time (in us)
 * the reception timestamp which must use a true 64bit timestamp source
 */
static uint64_t rf_adjust_tstamp_from_phy(uint64_t ts)
{
	uint64_t now = PhyTime_ReadClock();
	uint64_t delta;

	delta = (now >= ts) ? (now - ts) : ((PHY_TMR_MAX_VALUE + now) - ts);
	delta *= IEEE802154_SYMBOL_TIME_US;

	return (mcxw_get_time_us()) - delta;
}

#if CONFIG_IEEE802154_CSL_ENDPOINT || CONFIG_NET_PKT_TXTIME
static uint32_t rf_adjust_tstamp_from_app(uint32_t time_us)
{
	/* The phy timestamp is in symbols so we need to convert it to microseconds */
	uint64_t ts_phy_us = PhyTime_ReadClock() * IEEE802154_SYMBOL_TIME_US;
	int64_t delta_us = (int64_t)time_us - (int64_t)(mcxw_get_time_us());

	return (uint32_t)(ts_phy_us + delta_us);
}
#endif /* CONFIG_IEEE802154_CSL_ENDPOINT || CONFIG_NET_PKT_TXTIME */

/* Phy Data Service Access Point handler
 * Called by Phy to notify when Tx has been done or Rx data is available
 */
phyStatus_t pd_mac_sap_handler(void *msg, instanceId_t instance)
{
	pdDataToMacMessage_t *data_msg = (pdDataToMacMessage_t *)msg;
	bool free_msg = true;

	__ASSERT_NO_MSG(msg != NULL);

	switch (data_msg->msgType) {
	case gPdDataCnf_c:
		/* TX is done */
#if OPENTHREAD_CONFIG_THREAD_VERSION >= OT_THREAD_VERSION_1_2
		if (is_keyid_mode_1(mcxw_ctx.tx_frame.psdu, mcxw_ctx.tx_frame.length) &&
		    !mcxw_ctx.tx_frame.sec_processed && !mcxw_ctx.tx_frame.hdr_updated) {
			set_frame_counter(mcxw_ctx.tx_frame.psdu, mcxw_ctx.tx_frame.length,
					  data_msg->fc);
			mcxw_ctx.tx_frame.hdr_updated = true;
		}
#endif

		mcxw_ctx.tx_frame.length = 0;
		mcxw_ctx.tx_status = 0;
		set_rx_state();

		mcxw_ctx.rx_ack_frame.channel = mcxw_ctx.channel;
		mcxw_ctx.rx_ack_frame.lqi = data_msg->msgData.dataCnf.ppduLinkQuality;
		mcxw_ctx.rx_ack_frame.rssi = data_msg->msgData.dataCnf.ppduRssi;
		mcxw_ctx.rx_ack_frame.timestamp =
			rf_adjust_tstamp_from_phy(data_msg->msgData.dataCnf.timeStamp);

		/* ackLength is supplied by the NBU radio firmware and indexes a
		 * fixed rx_ack_data[IEEE802154_MAX_PHY_PACKET_SIZE] buffer, so
		 * drop an ACK that does not fit rather than copying past its
		 * end. A zero length tells mcxw_tx() that no ACK was received.
		 */
		if (data_msg->msgData.dataCnf.ackLength > IEEE802154_MAX_PHY_PACKET_SIZE) {
			LOG_ERR("Invalid ACK length %u", data_msg->msgData.dataCnf.ackLength);
			mcxw_ctx.rx_ack_frame.length = 0;
		} else {
			mcxw_ctx.rx_ack_frame.length = data_msg->msgData.dataCnf.ackLength;
			memcpy(mcxw_ctx.rx_ack_frame.psdu, data_msg->msgData.dataCnf.ackData,
			       mcxw_ctx.rx_ack_frame.length);
		}

		waiting_ack_until_us = 0;
		k_sem_give(&mcxw_ctx.tx_wait);

		break;

	case gPdDataInd_c:
		/* RX is done */
		struct mcxw_rx_frame rx_frame;

		/* retrieve frame information and data */
		rx_frame.lqi = data_msg->msgData.dataInd.ppduLinkQuality;
		rx_frame.rssi = data_msg->msgData.dataInd.ppduRssi;
		rx_frame.timestamp = rf_adjust_tstamp_from_phy(data_msg->msgData.dataInd.timeStamp);
		rx_frame.ack_fpb = data_msg->msgData.dataInd.rxAckFp;
		rx_frame.length = data_msg->msgData.dataInd.psduLength;
		rx_frame.psdu = data_msg->msgData.dataInd.pPsdu;

#if defined(CONFIG_NET_L2_OPENTHREAD)
		rx_frame.ack_seb = data_msg->msgData.dataInd.ackedWithSecEnhAck;
		if (rx_frame.ack_seb) {
			rx_frame.ack_fc = data_msg->msgData.dataInd.ackFrameCounter;
			rx_frame.ack_keyid = data_msg->msgData.dataInd.ackKeyId;
		}
#endif

		rx_frame.phy_buffer = (void *)msg;

		/* stop rx on idle if message queue is almost full */
		if (k_msgq_num_free_get(&mcxw_ctx.rx_msgq) == 1) {
			rf_rx_on_idle(RX_ON_IDLE_STOP);
		}

		/* add the rx message in queue */
		if (k_msgq_put(&mcxw_ctx.rx_msgq, &rx_frame, K_NO_WAIT) < 0) {
			LOG_ERR("Failed to push RX data to message queue");
		} else {
			/* message will be freed by the rx thread, k_msgq_put does a shallow copy */
			free_msg = false;
		}
		break;

	default:
		break;
	}

	/* The message has been allocated by the Phy, free it if needed */
	if (free_msg) {
		k_free(msg);
	}

	/* Restore main channel after a CSL RX slot on a temporary channel.
	 * Channel restore is needed for both successful (gPdDataInd_c) and
	 * failed (gPlmeTimeoutInd_c) CSL receptions.
	 */
	rf_restore_main_channel();

	/* Always stop, the CSL restarts as needed */
	stop_csl_receiver();

	return gPhySuccess_c;
}

/* Phy Layer Management Entities Service Access Point handler
 * Called by Phy to notify PLME event
 */
phyStatus_t plme_mac_sap_handler(void *msg, instanceId_t instance)
{
	plmeToMacMessage_t *plme_msg = (plmeToMacMessage_t *)msg;

	__ASSERT_NO_MSG(msg != NULL);

	switch (plme_msg->msgType) {
	case gPlmeCcaCnf_c:
		if (plme_msg->msgData.ccaCnf.status == gPhyChannelBusy_c) {
			/* Channel is busy */
			mcxw_ctx.tx_status = EBUSY;
		} else {
			mcxw_ctx.tx_status = 0;
		}

		if (RADIO_STATE_CCA == mcxw_ctx.state) {
			set_rx_state();
			k_sem_give(&mcxw_ctx.cca_wait);
		} else if (RADIO_STATE_TRANSMIT == mcxw_ctx.state) {
			set_rx_state();
			k_sem_give(&mcxw_ctx.tx_wait);
		}
		break;
	case gPlmeEdCnf_c:
		/* Scan done */
		if (mcxw_ctx.energy_scan_done != NULL) {
			energy_scan_done_cb_t callback = mcxw_ctx.energy_scan_done;

			mcxw_ctx.max_ed = plme_msg->msgData.edCnf.maxEnergyLeveldB;

			mcxw_ctx.energy_scan_done = NULL;
			callback(net_if_get_device(mcxw_ctx.iface), mcxw_ctx.max_ed);
		}
		/*
		 * rf_abort() was called before the energy scan which set gPhyPibRxOnWhenIdle=0
		 * in the PHY hardware. Since the scan may span multiple channels (each call to
		 * mcxw_energy_scan() permanently updates mcxw_ctx.channel via rf_change_channel),
		 * restore the main network channel and re-enable PHY RX here.
		 * Without this, the PHY stays deaf after the scan: subsequent TX (e.g. a CoAP
		 * energy report) completes but the PHY never re-enters RX, causing the DUT to
		 * stop sending MAC-level ACKs and retransmit indefinitely.
		 */
		rf_restore_main_channel();
		rf_restart_rx_if_enabled();
		break;
	case gPlmeTimeoutInd_c:
		if (RADIO_STATE_CCA == mcxw_ctx.state) {
			mcxw_ctx.tx_status = EIO;
			set_rx_state();
			k_sem_give(&mcxw_ctx.cca_wait);
		} else if (RADIO_STATE_TRANSMIT == mcxw_ctx.state) {
			/* Ack timeout */
#if OPENTHREAD_CONFIG_THREAD_VERSION >= OT_THREAD_VERSION_1_2
			if (is_keyid_mode_1(mcxw_ctx.tx_frame.psdu, mcxw_ctx.tx_frame.length) &&
			    !mcxw_ctx.tx_frame.sec_processed && !mcxw_ctx.tx_frame.hdr_updated) {
				set_frame_counter(mcxw_ctx.tx_frame.psdu, mcxw_ctx.tx_frame.length,
						  plme_msg->fc);
				mcxw_ctx.tx_frame.hdr_updated = true;
			}
#endif

			set_rx_state();
			/* No ack */
			mcxw_ctx.tx_status = ENOMSG;

			k_sem_give(&mcxw_ctx.tx_wait);
		} else if (RADIO_STATE_RECEIVE == mcxw_ctx.state) {
			/* CSL Receive AT state has ended with timeout and we are returning to SLEEP
			 * state
			 */
			mcxw_ctx.state = RADIO_STATE_SLEEP;

			/* Restore main channel if on temporary channel */
			rf_restore_main_channel();
		}
		break;
	case gPlmeAbortInd_c:
		if (RADIO_STATE_CCA == mcxw_ctx.state) {
			mcxw_ctx.tx_status = EIO;
			set_rx_state();
			k_sem_give(&mcxw_ctx.cca_wait);
		} else {
			/* the TX/TR seq did not end ok */
#if OPENTHREAD_CONFIG_THREAD_VERSION >= OT_THREAD_VERSION_1_2
			if (RADIO_STATE_TRANSMIT == mcxw_ctx.state &&
				is_keyid_mode_1(mcxw_ctx.tx_frame.psdu, mcxw_ctx.tx_frame.length) &&
				!mcxw_ctx.tx_frame.sec_processed &&
				!mcxw_ctx.tx_frame.hdr_updated) {
				set_frame_counter(mcxw_ctx.tx_frame.psdu, mcxw_ctx.tx_frame.length,
						  plme_msg->fc);
				mcxw_ctx.tx_frame.hdr_updated = true;
			}
#endif

			set_rx_state();
			mcxw_ctx.tx_status = EIO;

			k_sem_give(&mcxw_ctx.tx_wait);
		}
		break;
	default:
		/* PWR_AllowDeviceToSleep(); */
		break;
	}
	/* The message has been allocated by the Phy, we have to free it */
	k_free(msg);

	/* CSL is stopped after each PLME event as well,
	 * The next RX CSL/TX slot will explicitly restart start_csl_receiver().
	 */
	stop_csl_receiver();

	return gPhySuccess_c;
}

static int mcxw_configure(const struct device *dev, enum ieee802154_config_type type,
			  const struct ieee802154_config *config)
{
	ARG_UNUSED(dev);

	switch (type) {

	case IEEE802154_CONFIG_AUTO_ACK_FPB:
		if (config->auto_ack_fpb.mode == IEEE802154_FPB_ADDR_MATCH_THREAD) {
			mcxw_enable_src_match(config->auto_ack_fpb.enabled);
		}
		/* TODO IEEE802154_FPB_ADDR_MATCH_ZIGBEE */
		break;

	case IEEE802154_CONFIG_ACK_FPB:
		if (config->ack_fpb.enabled) {
			return mcxw_src_match_entry(config->ack_fpb.extended, config->ack_fpb.addr);
		} else {
			return mcxw_src_clear_entry(config->ack_fpb.extended, config->ack_fpb.addr);
		}

		/* TODO otPlatRadioClearSrcMatchShortEntries */
		/* TODO otPlatRadioClearSrcMatchExtEntries */
		break;

	case IEEE802154_CONFIG_PAN_COORDINATOR:
		mcxw_set_pan_coord(config->pan_coordinator);
		break;

	case IEEE802154_CONFIG_PROMISCUOUS:
		mcxw_set_promiscuous(config->promiscuous);
		break;

	case IEEE802154_CONFIG_MAC_KEYS:
		mcxw_set_mac_key(config->mac_keys);
		break;

	case IEEE802154_CONFIG_FRAME_COUNTER:
		mcxw_set_mac_frame_counter(config->frame_counter);
		break;

	case IEEE802154_CONFIG_FRAME_COUNTER_IF_LARGER:
		mcxw_set_mac_frame_counter_if_larger(config->frame_counter);
		break;

	case IEEE802154_CONFIG_ENH_ACK_HEADER_IE:
		mcxw_configure_enh_ack_probing(config);
		break;

#if defined(CONFIG_IEEE802154_CSL_ENDPOINT)
	case IEEE802154_CONFIG_EXPECTED_RX_TIME:
		/* CSL endpoint (SSED)
		 *
		 * The expected_rx_time is already adjusted by the OpenThread platform
		 * layer (radio.c) which converts from "start of MAC" to "end of SFD".
		 */
		mcxw_ctx.csl_sample_time = config->expected_rx_time / NSEC_PER_USEC;

		LOG_DBG("CSL: expected_rx_time=%llu ns -> sample_time=%llu us",
			config->expected_rx_time, mcxw_ctx.csl_sample_time);

		/* If CSL is active, immediately update the PHY to avoid waiting for
		 * the next start_csl_receiver() call and prevent synchronization issues.
		 */
		if (mcxw_ctx.csl_period) {
			set_csl_sample_time();
		}
		break;

	case IEEE802154_CONFIG_RX_SLOT:
		mcxw_receive_at(config->rx_slot.channel, config->rx_slot.start / NSEC_PER_USEC,
				config->rx_slot.duration / NSEC_PER_USEC);
		break;

	case IEEE802154_CONFIG_CSL_PERIOD:
		mcxw_enable_csl(config->csl_period);
		break;
#endif /* CONFIG_IEEE802154_CSL_ENDPOINT */

	case IEEE802154_CONFIG_RX_ON_WHEN_IDLE:
		if (config->rx_on_when_idle) {
			rf_rx_on_idle(RX_ON_IDLE_START);
		} else {
			rf_rx_on_idle(RX_ON_IDLE_STOP);
		}
		set_rx_state();
		break;

	case IEEE802154_CONFIG_EVENT_HANDLER:
		mcxw_ctx.event_handler = config->event_handler;
		break;

	default:
		return -EINVAL;
	}

	return 0;
}

IEEE802154_DEFINE_PHY_SUPPORTED_CHANNELS(drv_attr, 11, 26);

static int mcxw_attr_get(const struct device *dev, enum ieee802154_attr attr,
			 struct ieee802154_attr_value *value)
{
	ARG_UNUSED(dev);

	if (ieee802154_attr_get_channel_page_and_range(
		    attr, IEEE802154_ATTR_PHY_CHANNEL_PAGE_ZERO_OQPSK_2450_BPSK_868_915,
		    &drv_attr.phy_supported_channels, value) == 0) {
		return 0;
	}

	return -EIO;
}

static enum ieee802154_hw_caps mcxw_get_capabilities(const struct device *dev)
{
	enum ieee802154_hw_caps caps;

	caps = IEEE802154_HW_FCS | IEEE802154_HW_PROMISC | IEEE802154_HW_FILTER |
	       IEEE802154_HW_TX_RX_ACK | IEEE802154_HW_RX_TX_ACK | IEEE802154_HW_ENERGY_SCAN |
	       IEEE802154_HW_TXTIME | IEEE802154_HW_RXTIME |
	       IEEE802154_RX_ON_WHEN_IDLE | IEEE802154_HW_TX_SEC
#if defined(CONFIG_IEEE802154_SELECTIVE_TXCHANNEL)
	       | IEEE802154_HW_SELECTIVE_TXCHANNEL
#endif
	       ;
	return caps;
}

static int mcxw_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct mcxw_context *mcxw_radio = dev->data;

	macToPlmeMessage_t msg;

	if (PLATFORM_InitOT() < 0) {
		return -EIO;
	}

	Phy_Init();

	ot_phy_ctx = PHY_get_ctx();

	/* Register Phy Data Service Access Point and Phy Layer Management Entities Service Access
	 * Point handlers
	 */
	Phy_RegisterSapHandlers((PD_MAC_SapHandler_t)pd_mac_sap_handler,
				(PLME_MAC_SapHandler_t)plme_mac_sap_handler, ot_phy_ctx);

	msg.msgType = gPlmeEnableEncryption_c;
	(void)MAC_PLME_SapHandler(&msg, ot_phy_ctx);

	/* Disable poll optimization by default while CSL active */
	rf_set_rx_time_poll(0);

	mcxw_radio->state = RADIO_STATE_DISABLED;
	mcxw_radio->energy_scan_done = NULL;

	mcxw_radio->channel = DEFAULT_CHANNEL;

	/* Initialize PHY channel tracking */
	phy_channel = DEFAULT_CHANNEL;

	/* Configure PHY to default channel using low-level helper */
	rf_set_channel(DEFAULT_CHANNEL);

	mcxw_radio->tx_frame.length = 0;

	/* Use the board-provided dedicated counter for radio timestamps. */
	mcxw_radio->counter = DEVICE_DT_GET(MCXW_TIMESTAMP_COUNTER_NODE);
	if (!device_is_ready(mcxw_radio->counter)) {
		return -ENODEV;
	}

	/* Start counter */
	if (counter_start(mcxw_radio->counter)) {
		return -EIO;
	}

	/* Init TX semaphore */
	k_sem_init(&mcxw_radio->tx_wait, 0, 1);
	/* Init CCA semaphore */
	k_sem_init(&mcxw_radio->cca_wait, 0, 1);

	/* Init RX message queue */
	k_msgq_init(&mcxw_radio->rx_msgq, mcxw_radio->rx_msgq_buffer, sizeof(mcxw_rx_frame),
		    NMAX_RXRING_BUFFERS);

	memset(&(mcxw_radio->rx_ack_frame), 0, sizeof(mcxw_radio->rx_ack_frame));
	mcxw_radio->rx_ack_frame.psdu = mcxw_radio->rx_ack_data;

	k_thread_create(&mcxw_radio->rx_thread, mcxw_radio->rx_stack,
			CONFIG_IEEE802154_MCXW_RX_STACK_SIZE, mcxw_rx_thread, mcxw_radio, NULL,
			NULL, K_PRIO_COOP(2), 0, K_NO_WAIT);

	k_thread_name_set(&mcxw_radio->rx_thread, "mcxw_rx");

	return 0;
}

static void mcxw_iface_init(struct net_if *iface)
{
	const struct device *dev = net_if_get_device(iface);

	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct mcxw_context *mcxw_radio = dev->data;

	mcxw_get_eui64(mcxw_radio->mac);

	net_if_set_link_addr(iface, mcxw_radio->mac, sizeof(mcxw_radio->mac), NET_LINK_IEEE802154);
	mcxw_radio->iface = iface;
	ieee802154_init(iface);
}

static void rf_rx_on_idle(uint32_t new_val)
{
	macToPlmeMessage_t msg;
	phyStatus_t phy_status;

	new_val %= 2;
	if (rx_on_when_idle != new_val) {
		rx_on_when_idle = new_val;
		msg.msgType = gPlmeSetReq_c;
		msg.msgData.setReq.PibAttribute = gPhyPibRxOnWhenIdle;
		msg.msgData.setReq.PibAttributeValue = (uint64_t)rx_on_when_idle;

		phy_status = MAC_PLME_SapHandler(&msg, ot_phy_ctx);

		__ASSERT_NO_MSG(phy_status == gPhySuccess_c);
	}
}

static void rf_set_rx_time_poll(uint32_t time_poll)
{
	macToPlmeMessage_t msg;

	msg.msgType = gPlmeSetReq_c;
	msg.msgData.setReq.PibAttribute = gPhyPibRxTimePoll_c;
	msg.msgData.setReq.PibAttributeValue = time_poll;

	MAC_PLME_SapHandler(&msg, ot_phy_ctx);
}

static void set_rx_state(void)
{
	if (rx_on_when_idle) {
		mcxw_ctx.state = RADIO_STATE_RECEIVE;
	} else {
		mcxw_ctx.state = RADIO_STATE_DISABLED;
	}
}

static DEVICE_API(ieee802154_radio, mcxw71_radio_api) = {
	.iface_api.init = mcxw_iface_init,

	.get_capabilities = mcxw_get_capabilities,
	.cca = mcxw_cca,
	.set_channel = mcxw_set_channel,
	.filter = mcxw_filter,
	.set_txpower = mcxw_set_txpower,
	.start = mcxw_start,
	.stop = mcxw_stop,
	.configure = mcxw_configure,
	.tx = mcxw_tx,
	.ed_scan = mcxw_energy_scan,
	.get_time = mcxw_get_time_ns,
	.get_sch_acc = mcxw_get_acc,
	.attr_get = mcxw_attr_get,
};

#if defined(CONFIG_NET_L2_IEEE802154)
#define L2          IEEE802154_L2
#define L2_CTX_TYPE NET_L2_GET_CTX_TYPE(IEEE802154_L2)
#define MTU         IEEE802154_MTU
#elif defined(CONFIG_NET_L2_OPENTHREAD)
#define L2          OPENTHREAD_L2
#define L2_CTX_TYPE NET_L2_GET_CTX_TYPE(OPENTHREAD_L2)
#define MTU         1280
#elif defined(CONFIG_NET_L2_CUSTOM_IEEE802154)
#define L2          CUSTOM_IEEE802154_L2
#define L2_CTX_TYPE NET_L2_GET_CTX_TYPE(CUSTOM_IEEE802154_L2)
#define MTU         CONFIG_NET_L2_CUSTOM_IEEE802154_MTU
#endif

#if defined(CONFIG_NET_L2_PHY_IEEE802154)
NET_DEVICE_DT_INST_DEFINE(0, mcxw_init, NULL, &mcxw_ctx, NULL, CONFIG_IEEE802154_MCXW_INIT_PRIO,
			  &mcxw71_radio_api, L2, L2_CTX_TYPE, MTU);
#else
DEVICE_DT_INST_DEFINE(0, mcxw_init, NULL, &mcxw_ctx, NULL, POST_KERNEL,
		      CONFIG_IEEE802154_MCXW_INIT_PRIO, &mcxw71_radio_api);
#endif
