/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
 * SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The driver thread. It alone uses the bus. Packets to send, control
 * requests and management requests reach it on queues, each with an event
 * flag that wakes it, as does the device interrupt.
 */

#define DT_DRV_COMPAT infineon_airoc_wifi

#include <string.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/sys/byteorder.h>

#include "airoc.h"

LOG_MODULE_REGISTER(airoc, CONFIG_WIFI_LOG_LEVEL);

#define AIROC_EV_ALL           (AIROC_EV_IRQ | AIROC_EV_TX | AIROC_EV_REQ)
#define AIROC_RX_BURST         16
#define AIROC_TX_BURST         8
#define AIROC_RX_ERROR_MAX     8U
/*
 * The device interrupt can trail a frame by a millisecond. While a control
 * reply is waited for, frames are looked for this often without it.
 */
#define AIROC_POLL             K_USEC(500)
/* A frame from the host makes the firmware send what it holds back, credit included. */
#define AIROC_TX_POKE          K_MSEC(2)
#define AIROC_CTL_POKE         K_MSEC(50)
/*
 * Flow control can last seconds. Each poke is answered, and answers sent
 * that often keep the firmware's queue too full to lift it.
 */
#define AIROC_FLOW_POKE        K_MSEC(50)
/* Gap between data frames after a join, see WIFI_AIROC_NATIVE_TX_PACE_MS */
#define AIROC_TX_PACE_GAP      K_MSEC(1)
#define AIROC_CTL_TIMEOUT      K_SECONDS(3)
#define AIROC_CTL_TIMEOUTS_MAX 3U
/*
 * With the receive pool empty the thread waits this long for a buffer, which
 * lets the threads that free them run, before it drops the frame.
 */
#define AIROC_RX_ALLOC         K_MSEC(2)

/*
 * Under load the firmware holds back credit for up to about 450 ms. A data
 * frame that waits longer than this marks a stall. It is shorter than the 1 s
 * the stack waits for a free TX packet.
 */
#define AIROC_TX_STALL_MS      500U
/*
 * A stall this long is not load. A query then checks that the firmware still
 * answers, and AIROC_CTL_TIMEOUTS_MAX of them failing stop the device.
 */
#define AIROC_TX_DEAD          K_SECONDS(10)

#define AIROC_CDC_ERROR    BIT(0)
#define AIROC_CDC_SET      BIT(1)
#define AIROC_CDC_ID_SHIFT 16
#define AIROC_CDC_IF_SHIFT 12
#define AIROC_IF_MASK      0x0FU /* interface index in the CDC flags and the BDC header */
#define AIROC_BDC_FLAGS2   2U
#define AIROC_BDC_VERSION  0x20U
#define AIROC_ETHERTYPE    0x886CU
#define AIROC_ETH_TYPE     12U
/* Ethernet header, vendor header and event message before the event data */
#define AIROC_EVENT_MSG    (14U + 10U)
#define AIROC_EVENT_LEN    (AIROC_EVENT_MSG + 48U)
/* Event message fields, big endian */
#define AIROC_EVENT_FLAGS  2U
#define AIROC_EVENT_TYPE   4U
#define AIROC_EVENT_STATUS 8U
#define AIROC_EVENT_REASON 12U
#define AIROC_EVENT_DLEN   20U
#define AIROC_EVENT_ADDR   24U
#define AIROC_EVENT_BSSCFG 47U

/* Window bases have bits 14:0 clear, so no window equals this. */
#define AIROC_WINDOW_NONE UINT32_MAX

/* Backplane */

int airoc_reg_read(const struct device *dev, uint32_t addr, uint8_t *val)
{
	return airoc_bus_read(dev, AIROC_F1, addr, val, 1);
}

int airoc_reg_write(const struct device *dev, uint32_t addr, uint8_t val)
{
	return airoc_bus_write(dev, AIROC_F1, addr, &val, 1);
}

/* Function 1 shows 32 KB of the backplane; move that window to addr. */
static int airoc_window(const struct device *dev, uint32_t addr)
{
	struct airoc_data *data = dev->data;
	uint32_t win = addr & ~0x7FFFU;
	int ret = 0;

	if (win == data->window) {
		return 0;
	}
	for (uint32_t i = 1U; i < 4U && ret == 0; i++) {
		ret = airoc_reg_write(dev, AIROC_F1_WINDOW + i - 1U, (uint8_t)(win >> (8U * i)));
	}
	/* After a failed write the next access writes all three bytes again. */
	data->window = (ret == 0) ? win : AIROC_WINDOW_NONE;

	return ret;
}

int airoc_bp_read32(const struct device *dev, uint32_t addr, uint32_t *val)
{
	struct airoc_data *data = dev->data;
	int ret = airoc_window(dev, addr);

	if (ret == 0) {
		ret = airoc_bus_read(dev, AIROC_F1, (addr & 0x7FFFU) | 0x8000U, data->reg_buf, 4);
	}
	if (ret == 0) {
		*val = sys_get_le32(data->reg_buf);
	}

	return ret;
}

int airoc_bp_write32(const struct device *dev, uint32_t addr, uint32_t val)
{
	struct airoc_data *data = dev->data;
	int ret = airoc_window(dev, addr);

	if (ret != 0) {
		return ret;
	}
	sys_put_le32(val, data->reg_buf);

	return airoc_bus_write(dev, AIROC_F1, (addr & 0x7FFFU) | 0x8000U, data->reg_buf, 4);
}

/* Bulk write before the firmware runs, staged in the idle transmit buffer. */
int airoc_bp_write(const struct device *dev, uint32_t addr, const uint8_t *buf, size_t len)
{
	const struct airoc_config *cfg = dev->config;
	struct airoc_data *data = dev->data;

	while (len > 0U) {
		size_t n = MIN(MIN(len, cfg->bus.api->bp_chunk), 0x8000U - (addr & 0x7FFFU));
		int ret = airoc_window(dev, addr);

		if (ret != 0) {
			return ret;
		}
		memcpy(data->tx_buf, buf, n);
		ret = airoc_bus_write(dev, AIROC_F1, addr & 0x7FFFU, data->tx_buf, n);
		if (ret != 0) {
			return ret;
		}
		addr += n;
		buf += n;
		len -= n;
	}

	return 0;
}

/* Send queue */

static void airoc_txq_flush(struct airoc_data *data)
{
	struct net_pkt *pkt;

	while ((pkt = k_fifo_get(&data->txq, K_NO_WAIT)) != NULL) {
		net_pkt_unref(pkt);
	}
}

/* Frames */

/* Sequence numbers the firmware still takes. Both counters wrap at 8 bits. */
static uint8_t airoc_credit(const struct airoc_data *data)
{
	uint8_t n = data->tx.max - data->tx.seq;

	return ((n & 0x80U) != 0U) ? 0U : n;
}

/* How long a blocked frame waits between pokes */
static k_timeout_t airoc_poke_gap(const struct airoc_data *data)
{
	return (data->tx.stop != 0U) ? AIROC_FLOW_POKE : AIROC_TX_POKE;
}

static int airoc_frame_send(const struct device *dev, uint8_t chan, uint8_t hdr_len, size_t len)
{
	struct airoc_data *data = dev->data;
	struct airoc_sdpcm *h = (struct airoc_sdpcm *)data->tx_buf;

	memset(h, 0, sizeof(*h));
	h->size = sys_cpu_to_le16((uint16_t)len);
	h->size_inv = sys_cpu_to_le16((uint16_t)~len);
	h->seq = data->tx.seq++;
	h->chan = chan;
	h->hdr_len = hdr_len;

	return airoc_bus_tx_frame(dev, data->tx_buf, len);
}

static void airoc_ctl_end(const struct device *dev, struct airoc_ctl *ctl, int status)
{
	ctl->status = status;
	if (ctl->done != NULL) {
		ctl->done(dev, ctl);
	}
}

/* Send a control message. A NULL ctl sends one whose reply nobody waits for. */
static int airoc_ctl_send(const struct device *dev, struct airoc_ctl *ctl)
{
	struct airoc_data *data = dev->data;
	struct airoc_cdc *cdc = (struct airoc_cdc *)(data->tx_buf + sizeof(struct airoc_sdpcm));
	uint8_t *p = data->tx_buf + AIROC_CTL_HDR_LEN;
	uint32_t cmd = AIROC_C_GET_MAGIC;
	uint32_t flags = 0;
	size_t len = 4;

	if (ctl != NULL) {
		size_t name_len = (ctl->iovar != NULL) ? strlen(ctl->iovar) + 1U : 0U;

		len = name_len + ctl->len + ctl->tail_len;
		if (AIROC_CTL_HDR_LEN + len > sizeof(data->tx_buf)) {
			return -EMSGSIZE;
		}
		cmd = ctl->cmd;
		if (name_len > 0U) {
			cmd = ctl->set ? AIROC_C_SET_VAR : AIROC_C_GET_VAR;
			memcpy(p, ctl->iovar, name_len);
		}
		if (ctl->len > 0U) {
			memcpy(p + name_len, ctl->buf, ctl->len);
		}
		if (ctl->tail_len > 0U) {
			memcpy(p + name_len + ctl->len, ctl->tail, ctl->tail_len);
		}
		if (++data->ctl.id == 0U) {
			data->ctl.id = 1;
		}
		flags = ((uint32_t)data->ctl.id << AIROC_CDC_ID_SHIFT) |
			(ctl->set ? AIROC_CDC_SET : 0U);
		if (IS_ENABLED(CONFIG_WIFI_AIROC_AP_STA)) {
			flags |= (uint32_t)(ctl->ifidx & AIROC_IF_MASK) << AIROC_CDC_IF_SHIFT;
		}
	} else {
		memset(p, 0, len);
	}
	cdc->cmd = sys_cpu_to_le32(cmd);
	cdc->len = sys_cpu_to_le32(len);
	cdc->flags = sys_cpu_to_le32(flags);
	cdc->status = 0;

	return airoc_frame_send(dev, AIROC_CHAN_CTL, sizeof(struct airoc_sdpcm),
				AIROC_CTL_HDR_LEN + len);
}

/* Send the next queued control request once the one before has its reply. */
static void airoc_ctl_pass(const struct device *dev)
{
	struct airoc_data *data = dev->data;
	struct airoc_ctl *ctl;
	int ret;

	while (data->ctl.cur == NULL && airoc_credit(data) > 0U) {
		sys_snode_t *node = sys_slist_get(&data->ctl.pending);

		if (node == NULL) {
			return;
		}
		ctl = CONTAINER_OF(node, struct airoc_ctl, node);
		ret = airoc_ctl_send(dev, ctl);
		if (ret != 0) {
			airoc_ctl_end(dev, ctl, ret);
			continue;
		}
		data->ctl.cur = ctl;
		data->ctl.poked = false;
		data->ctl.deadline = sys_timepoint_calc(AIROC_CTL_TIMEOUT);
		data->ctl.poke_at = sys_timepoint_calc(AIROC_CTL_POKE);
	}
}

static void airoc_rx_ctl(const struct device *dev, const uint8_t *p, size_t len)
{
	struct airoc_data *data = dev->data;
	const struct airoc_cdc *cdc = (const struct airoc_cdc *)p;
	struct airoc_ctl *ctl = data->ctl.cur;
	uint32_t flags;

	if (len < sizeof(*cdc) || ctl == NULL) {
		return;
	}
	flags = sys_le32_to_cpu(cdc->flags);
	if ((flags >> AIROC_CDC_ID_SHIFT) != data->ctl.id) {
		return;
	}
	data->ctl.timeouts = 0;
	if (!ctl->set) {
		memcpy(ctl->buf, p + sizeof(*cdc), MIN(ctl->len, len - sizeof(*cdc)));
	}
	data->ctl.cur = NULL;
	if ((flags & AIROC_CDC_ERROR) != 0U) {
		LOG_DBG("%s refused: %d", ctl->iovar != NULL ? ctl->iovar : "ioctl",
			(int32_t)sys_le32_to_cpu(cdc->status));
	}
	airoc_ctl_end(dev, ctl, (flags & AIROC_CDC_ERROR) != 0U ? -EIO : 0);
}

/* Event and data frames carry an Ethernet frame behind a header of variable length. */
static const uint8_t *airoc_rx_ether(const uint8_t *p, size_t *len)
{
	size_t skip;

	if (*len < AIROC_BDC_HDR_LEN) {
		return NULL;
	}
	skip = AIROC_BDC_HDR_LEN + 4U * p[3];
	if (*len < skip + sizeof(struct net_eth_hdr)) {
		return NULL;
	}
	*len -= skip;

	return p + skip;
}

static void airoc_rx_event(const struct device *dev, const uint8_t *p, size_t len)
{
	const uint8_t *msg = p + AIROC_EVENT_MSG;
	struct airoc_event ev;

	if (len < AIROC_EVENT_LEN || sys_get_be16(p + AIROC_ETH_TYPE) != AIROC_ETHERTYPE) {
		return;
	}
	ev.flags = sys_get_be16(msg + AIROC_EVENT_FLAGS);
	ev.type = sys_get_be32(msg + AIROC_EVENT_TYPE);
	ev.status = sys_get_be32(msg + AIROC_EVENT_STATUS);
	ev.reason = sys_get_be32(msg + AIROC_EVENT_REASON);
	if (IS_ENABLED(CONFIG_WIFI_AIROC_AP_STA)) {
		ev.bsscfg = msg[AIROC_EVENT_BSSCFG];
	}
	ev.addr = msg + AIROC_EVENT_ADDR;
	ev.data = p + AIROC_EVENT_LEN;
	ev.len = MIN(sys_get_be32(msg + AIROC_EVENT_DLEN), len - AIROC_EVENT_LEN);
	airoc_mgmt_event(dev, &ev);
}

static void airoc_rx_data(const struct device *dev, const uint8_t *p, size_t len)
{
	struct airoc_data *data = dev->data;
	struct net_pkt *pkt;

	if (data->iface == NULL) {
		return;
	}
	pkt = net_pkt_rx_alloc_with_buffer(data->iface, len, NET_AF_UNSPEC, 0, AIROC_RX_ALLOC);
	if (pkt == NULL) {
		return;
	}
	if (net_pkt_write(pkt, p, len) != 0 || net_recv_data(data->iface, pkt) != 0) {
		net_pkt_unref(pkt);
	}
}

#if defined(CONFIG_WIFI_AIROC_AP_STA)
/* A data frame for the AP's interface */
static void airoc_rx_iface(struct net_if *iface, const uint8_t *p, size_t len)
{
	struct net_pkt *pkt;

	if (iface == NULL) {
		return;
	}
	pkt = net_pkt_rx_alloc_with_buffer(iface, len, NET_AF_UNSPEC, 0, AIROC_RX_ALLOC);
	if (pkt == NULL) {
		return;
	}
	if (net_pkt_write(pkt, p, len) != 0 || net_recv_data(iface, pkt) != 0) {
		net_pkt_unref(pkt);
	}
}
#endif

static void airoc_rx_frame(const struct device *dev, const uint8_t *frame, size_t len)
{
	struct airoc_data *data = dev->data;
	const struct airoc_sdpcm *h = (const struct airoc_sdpcm *)frame;
	size_t size;
	uint8_t chan;
	const uint8_t *p;

	if (len < sizeof(*h)) {
		return;
	}
	size = sys_le16_to_cpu(h->size);
	chan = h->chan & 0x0FU;
	if ((size ^ sys_le16_to_cpu(h->size_inv)) != 0xFFFFU || size > len ||
	    h->hdr_len < sizeof(*h) || h->hdr_len > size || chan > AIROC_CHAN_DATA) {
		LOG_DBG("bad frame, %u of %u bytes", (uint32_t)size, (uint32_t)len);
		return;
	}
	data->tx.stop = h->flow_ctl;
	/* A limit far ahead of the next sequence number is not believable. */
	if ((uint8_t)(h->credit - data->tx.seq) <= 0x40U) {
		data->tx.max = h->credit;
	}
	p = frame + h->hdr_len;
	size -= h->hdr_len;
	if (chan == AIROC_CHAN_CTL) {
		airoc_rx_ctl(dev, p, size);
		return;
	}
#if defined(CONFIG_WIFI_AIROC_AP_STA)
	if (chan == AIROC_CHAN_DATA && size > AIROC_BDC_FLAGS2 && data->ap.ifidx != 0U &&
	    (p[AIROC_BDC_FLAGS2] & AIROC_IF_MASK) == data->ap.ifidx) {
		p = airoc_rx_ether(p, &size);
		if (p != NULL) {
			airoc_rx_iface(data->ap.iface, p, size);
		}
		return;
	}
#endif
	p = airoc_rx_ether(p, &size);
	if (p == NULL) {
		return;
	}
	if (chan == AIROC_CHAN_EVENT) {
		airoc_rx_event(dev, p, size);
	} else {
		airoc_rx_data(dev, p, size);
	}
}

/* Stop using the device and power it off. The driver thread then leaves its loop. */
static void airoc_die(const struct device *dev)
{
	const struct airoc_config *cfg = dev->config;
	struct airoc_data *data = dev->data;

	if (atomic_set(&data->dead, 1) != 0) {
		return;
	}
	LOG_ERR("device stopped, powered off");
	if (gpio_is_ready_dt(&cfg->reg_on)) {
		(void)gpio_pin_set_dt(&cfg->reg_on, 0);
	}
}

/* Read frames until there is none. Returns true if more may wait. */
static bool airoc_rx_pass(const struct device *dev)
{
	struct airoc_data *data = dev->data;
	uint8_t *frame;
	size_t len;

	for (int i = 0; i < AIROC_RX_BURST; i++) {
		/* An interrupt from here on is for a frame this read may miss. */
		k_event_clear(&data->events, AIROC_EV_IRQ);
		if (airoc_bus_rx_frame(dev, &frame, &len) != 0) {
			if (++data->rx_errors >= AIROC_RX_ERROR_MAX) {
				LOG_ERR("%u frame reads failed", data->rx_errors);
				airoc_die(dev);
			}
			return false;
		}
		data->rx_errors = 0;
		if (len == 0U) {
			return false;
		}
		airoc_rx_frame(dev, frame, len);
	}

	return true;
}

/* Send queued packets while the firmware takes them. Returns true if any went out. */
static bool airoc_tx_pass(const struct device *dev)
{
	struct airoc_data *data = dev->data;
	uint8_t *p = data->tx_buf + sizeof(struct airoc_sdpcm);
	struct net_pkt *pkt;
	size_t len;
	int n;

	for (n = 0; n < AIROC_TX_BURST; n++) {
		if (data->tx.pkt == NULL) {
			data->tx.pkt = k_fifo_get(&data->txq, K_NO_WAIT);
		}
		pkt = data->tx.pkt;
		if (pkt == NULL) {
			data->tx.blocked = false;
			break;
		}
		if (!sys_timepoint_expired(data->tx.pace_end) &&
		    !sys_timepoint_expired(data->tx.pace_at)) {
			break;
		}
		/* The last credit stays free for control requests. */
		if (data->tx.stop != 0U || airoc_credit(data) <= 1U) {
			if (!data->tx.blocked) {
				data->tx.blocked = true;
				data->tx.poke_at = sys_timepoint_calc(airoc_poke_gap(data));
				data->tx.stall_at = sys_timepoint_calc(K_MSEC(AIROC_TX_STALL_MS));
			}
			break;
		}
		data->tx.blocked = false;
		data->tx.pkt = NULL;
		(void)atomic_clear(&data->txq_stalled);
		len = net_pkt_get_len(pkt);
		/* Pad, then the BDC header: version, priority, interface, offset. */
		memset(p, 0, AIROC_DATA_PAD_LEN + AIROC_BDC_HDR_LEN);
		p[AIROC_DATA_PAD_LEN] = AIROC_BDC_VERSION;
#if defined(CONFIG_WIFI_AIROC_AP_STA)
		if (net_pkt_iface(pkt) == data->ap.iface) {
			p[AIROC_DATA_PAD_LEN + AIROC_BDC_FLAGS2] = data->ap.ifidx & AIROC_IF_MASK;
		}
#endif
		net_pkt_cursor_init(pkt);
		if (AIROC_DATA_HDR_LEN + len > sizeof(data->tx_buf) ||
		    net_pkt_read(pkt, data->tx_buf + AIROC_DATA_HDR_LEN, len) != 0 ||
		    airoc_frame_send(dev, AIROC_CHAN_DATA,
				     sizeof(struct airoc_sdpcm) + AIROC_DATA_PAD_LEN,
				     AIROC_DATA_HDR_LEN + len) != 0) {
			LOG_DBG("packet of %u bytes dropped", (uint32_t)len);
		}
		net_pkt_unref(pkt);
		if (!sys_timepoint_expired(data->tx.pace_end)) {
			data->tx.pace_at = sys_timepoint_calc(AIROC_TX_PACE_GAP);
		}
	}

	return n > 0;
}

/*
 * End a request that timed out. A crashed firmware still reads as an empty
 * bus; it only stops answering.
 */
static void airoc_ctl_timeout(const struct device *dev, struct airoc_ctl *ctl)
{
	struct airoc_data *data = dev->data;

	if (++data->ctl.timeouts >= AIROC_CTL_TIMEOUTS_MAX) {
		LOG_ERR("%u control requests in a row timed out", data->ctl.timeouts);
		airoc_die(dev);
	}
	airoc_ctl_end(dev, ctl, -ETIMEDOUT);
}

/* An answer to the query in a stall; without one the next query goes out at once. */
static void airoc_alive_done(const struct device *dev, struct airoc_ctl *ctl)
{
	struct airoc_data *data = dev->data;

	if (ctl->status != -ETIMEDOUT) {
		data->tx.stall_at = sys_timepoint_calc(AIROC_TX_DEAD);
	}
}

/*
 * In a stall the queue would soon hold all of the TX pools: drop its packets,
 * and new ones until a data frame goes out. If the stall lasts, ask whether
 * the firmware still answers.
 */
static void airoc_tx_stall(const struct device *dev)
{
	struct airoc_data *data = dev->data;
	struct airoc_ctl *ctl = &data->ctl.alive;

	if (atomic_get(&data->txq_stalled) == 0) {
		LOG_WRN("no frame sent for %u ms, dropping queued packets", AIROC_TX_STALL_MS);
		(void)atomic_set(&data->txq_stalled, 1);
		airoc_txq_flush(data);
		data->tx.stall_at = sys_timepoint_calc(AIROC_TX_DEAD);
	} else if (ctl->status != -EINPROGRESS) {
		*ctl = (struct airoc_ctl){
			.cmd = AIROC_C_GET_MAGIC,
			.buf = &data->ctl.magic,
			.len = sizeof(data->ctl.magic),
			.status = -EINPROGRESS,
			.done = airoc_alive_done,
		};
		airoc_ctl_submit(dev, ctl);
	} else {
		/* The query waits for its reply. */
	}
}

/* Deadlines of the thread itself: the control reply, the pokes and a stall. */
static void airoc_timeouts(const struct device *dev)
{
	struct airoc_data *data = dev->data;
	struct airoc_ctl *ctl = data->ctl.cur;

	if (ctl != NULL && sys_timepoint_expired(data->ctl.deadline)) {
		LOG_WRN("no reply to %s %u", ctl->iovar != NULL ? ctl->iovar : "ioctl", ctl->cmd);
		data->ctl.cur = NULL;
		airoc_ctl_timeout(dev, ctl);
		if (airoc_is_dead(data)) {
			return;
		}
	}
	if (data->tx.blocked && sys_timepoint_expired(data->tx.stall_at)) {
		airoc_tx_stall(dev);
	}
	/* Credit and flow control only change in the header of a frame from the device. */
	if (data->tx.blocked && sys_timepoint_expired(data->tx.poke_at)) {
		data->tx.poke_at = sys_timepoint_calc(airoc_poke_gap(data));
		if (airoc_credit(data) > 0U) {
			(void)airoc_ctl_send(dev, NULL);
		}
	}
	if (airoc_credit(data) == 0U) {
		/*
		 * The firmware can hold back credit for seconds under load. A request
		 * that waits that long for it fails as one that got no reply.
		 */
		if (sys_slist_is_empty(&data->ctl.pending)) {
			data->ctl.waiting = false;
		} else if (!data->ctl.waiting) {
			data->ctl.waiting = true;
			data->ctl.wait_end = sys_timepoint_calc(AIROC_CTL_TIMEOUT);
		} else if (sys_timepoint_expired(data->ctl.wait_end)) {
			data->ctl.waiting = false;
			ctl = CONTAINER_OF(sys_slist_get(&data->ctl.pending), struct airoc_ctl,
					   node);
			LOG_WRN("no credit for %s %u", ctl->iovar != NULL ? ctl->iovar : "ioctl",
				ctl->cmd);
			airoc_ctl_timeout(dev, ctl);
		} else {
			/* The request keeps waiting for credit. */
		}
		return;
	}
	data->ctl.waiting = false;
	if (!data->tx.blocked && data->ctl.cur != NULL && !data->ctl.poked &&
	    sys_timepoint_expired(data->ctl.poke_at)) {
		data->ctl.poked = true;
		(void)airoc_ctl_send(dev, NULL);
	}
}

void airoc_ctl_submit(const struct device *dev, struct airoc_ctl *ctl)
{
	struct airoc_data *data = dev->data;

	sys_slist_append(&data->ctl.pending, &ctl->node);
}

int airoc_ctl_sync(const struct device *dev, uint32_t cmd, const char *iovar, bool set, void *buf,
		   size_t len, const void *tail, size_t tail_len)
{
	struct airoc_data *data = dev->data;
	struct airoc_ctl ctl = {
		.cmd = cmd,
		.iovar = iovar,
		.set = set,
		.buf = buf,
		.len = (uint16_t)len,
		.tail = tail,
		.tail_len = (uint16_t)tail_len,
		.status = -EINPROGRESS,
	};

	airoc_ctl_submit(dev, &ctl);
	/* Every path ends the request, with a timeout if need be. */
	while (ctl.status == -EINPROGRESS && !airoc_is_dead(data)) {
		airoc_ctl_pass(dev);
		if (airoc_rx_pass(dev) || airoc_is_dead(data) || ctl.status != -EINPROGRESS) {
			continue;
		}
		k_sleep(AIROC_POLL);
		airoc_timeouts(dev);
	}
	if (airoc_is_dead(data)) {
		/* ctl lives on this stack; take it back from the queue. */
		if (data->ctl.cur == &ctl) {
			data->ctl.cur = NULL;
		} else {
			(void)sys_slist_find_and_remove(&data->ctl.pending, &ctl.node);
		}
		return -EIO;
	}

	return ctl.status;
}

/* The driver thread's work while the device answers */
static void airoc_run(const struct device *dev)
{
	struct airoc_data *data = dev->data;
	struct airoc_req *req;
	k_timepoint_t wake;
	uint32_t ev;
	bool poll, more, sent;

	for (;;) {
		poll = data->ctl.cur != NULL || !sys_slist_is_empty(&data->ctl.pending);
		if (poll) {
			wake = sys_timepoint_calc(AIROC_POLL);
		} else {
			wake = airoc_mgmt_deadline(dev);
			if (data->tx.blocked && sys_timepoint_cmp(data->tx.poke_at, wake) < 0) {
				wake = data->tx.poke_at;
			}
			airoc_bus_int_enable(dev);
		}
		if (data->tx.pkt != NULL && !sys_timepoint_expired(data->tx.pace_at) &&
		    sys_timepoint_cmp(data->tx.pace_at, wake) < 0) {
			wake = data->tx.pace_at;
		}
		ev = k_event_wait_safe(&data->events, AIROC_EV_ALL, false,
				       sys_timepoint_timeout(wake));
		if ((ev & AIROC_EV_IRQ) != 0U) {
			airoc_bus_int_ack(dev);
		}
		/*
		 * A frame that only returns credit may not raise the interrupt.
		 * Without credit there is no poke to send, so read the bus instead.
		 */
		more = poll || (ev & AIROC_EV_IRQ) != 0U ||
		       (data->tx.blocked && airoc_credit(data) == 0U &&
			sys_timepoint_expired(data->tx.poke_at));
		do {
			more = more && airoc_rx_pass(dev);
			if (airoc_is_dead(data)) {
				return;
			}
			while ((req = k_fifo_get(&data->reqq, K_NO_WAIT)) != NULL) {
				airoc_mgmt_request(dev, req);
			}
			airoc_ctl_pass(dev);
			sent = airoc_tx_pass(dev);
		} while (more || sent);
		airoc_timeouts(dev);
		if (airoc_is_dead(data)) {
			return;
		}
		airoc_mgmt_timeout(dev);
	}
}

/* After death the bus is not used again: fail what is left, then whatever arrives. */
static FUNC_NORETURN void airoc_dead_loop(const struct device *dev)
{
	struct airoc_data *data = dev->data;
	struct airoc_ctl *ctl = data->ctl.cur;
	struct airoc_req *req;
	sys_snode_t *node;

	/* Failing a request can submit the next one of its state machine. */
	data->ctl.cur = NULL;
	if (ctl != NULL) {
		airoc_ctl_end(dev, ctl, -EIO);
	}
	while ((node = sys_slist_get(&data->ctl.pending)) != NULL) {
		airoc_ctl_end(dev, CONTAINER_OF(node, struct airoc_ctl, node), -EIO);
	}
	if (data->tx.pkt != NULL) {
		net_pkt_unref(data->tx.pkt);
		data->tx.pkt = NULL;
	}
	airoc_mgmt_dead(dev);
	for (;;) {
		airoc_txq_flush(data);
		while ((req = k_fifo_get(&data->reqq, K_NO_WAIT)) != NULL) {
			airoc_mgmt_request(dev, req);
		}
		(void)k_event_wait_safe(&data->events, AIROC_EV_TX | AIROC_EV_REQ, false,
					K_FOREVER);
	}
}

/* Firmware start, handed from the init thread to the driver thread */
struct airoc_start {
	struct k_sem done;
	int ret;
};

static void airoc_thread(void *p1, void *p2, void *p3)
{
	const struct device *dev = p1;
	struct airoc_start *start = p2;
	int ret;

	ARG_UNUSED(p3);

	ret = airoc_boot(dev);
	if (ret == 0) {
		ret = airoc_setup(dev);
	}
	if (ret != 0) {
		LOG_ERR("firmware start failed: %d", ret);
		airoc_die(dev);
	}
	start->ret = ret;
	k_sem_give(&start->done);
	if (ret == 0) {
		airoc_run(dev);
	}
	airoc_dead_loop(dev);
}

/* Inputs from other threads */

int airoc_request(const struct device *dev, enum airoc_req_type type, void *arg)
{
	struct airoc_data *data = dev->data;
	struct airoc_req req = {.type = type, .arg = arg};

	/* The driver thread answers requests; it cannot wait for one of its own. */
	if (k_current_get() == &data->thread) {
		return -EDEADLK;
	}
	k_sem_init(&req.done, 0, 1);
	k_fifo_put(&data->reqq, &req);
	k_event_post(&data->events, AIROC_EV_REQ);
	(void)k_sem_take(&req.done, K_FOREVER);

	return req.result;
}

/*
 * The packet waits in the queue with a reference of its own; the caller is not
 * held up. In a stall packets are dropped, so the stack can still allocate.
 */
static int airoc_send(const struct device *dev, struct net_pkt *pkt)
{
	struct airoc_data *data = dev->data;

	if (airoc_is_dead(data)) {
		return -EIO;
	}
	if (atomic_get(&data->txq_stalled) != 0) {
		return -ENOBUFS;
	}
	net_pkt_ref(pkt);
	k_fifo_put(&data->txq, pkt);
	k_event_post(&data->events, AIROC_EV_TX);

	return 0;
}

/*
 * The first interface is the station's. With WIFI_AIROC_AP_STA a second
 * one is the AP's, with a locally administered variant of the MAC address.
 */
static void airoc_iface_init(struct net_if *iface)
{
	const struct device *dev = net_if_get_device(iface);
	struct airoc_data *data = dev->data;

#if defined(CONFIG_WIFI_AIROC_AP_STA)
	if (data->iface != NULL) {
		memcpy(data->ap.mac, data->mac, sizeof(data->mac));
		data->ap.mac[0] |= 0x02U;
		if (data->ap.mac[0] == data->mac[0]) {
			data->ap.mac[0] ^= 0x04U;
		}
		data->ap.iface = iface;
		(void)net_if_set_link_addr(iface, data->ap.mac, sizeof(data->ap.mac),
					   NET_LINK_ETHERNET);
		ethernet_init(iface);
		net_eth_set_if_type_wifi(iface);
		net_if_dormant_on(iface);
		return;
	}
#endif
	(void)net_if_set_link_addr(iface, data->mac, sizeof(data->mac), NET_LINK_ETHERNET);
	ethernet_init(iface);
	net_eth_set_if_type_wifi(iface);
	net_if_dormant_on(iface);
	data->iface = iface;
}

static DEVICE_API(wifi_native, airoc_api) = {
	.wifi_iface.iface_api.init = airoc_iface_init,
	.wifi_iface.send = airoc_send,
	.wifi_mgmt_api = &airoc_mgmt_ops,
};

static K_KERNEL_STACK_DEFINE(airoc_stack, CONFIG_WIFI_AIROC_NATIVE_STACK_SIZE);

static int airoc_init(const struct device *dev)
{
	struct airoc_data *data = dev->data;
	struct airoc_start start = {0};

	data->window = AIROC_WINDOW_NONE;
	/* The firmware takes one frame before it has said how many it takes. */
	data->tx.max = 1;
	k_event_init(&data->events);
	k_fifo_init(&data->txq);
	k_fifo_init(&data->reqq);
	k_sem_init(&start.done, 0, 1);
	k_thread_create(&data->thread, airoc_stack, K_KERNEL_STACK_SIZEOF(airoc_stack),
			airoc_thread, (void *)dev, &start, NULL,
			K_PRIO_COOP(CONFIG_WIFI_AIROC_NATIVE_THREAD_PRIORITY), 0, K_NO_WAIT);
	k_thread_name_set(&data->thread, "airoc");
	(void)k_sem_take(&start.done, K_FOREVER);

	return start.ret;
}

BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) == 1, "the driver supports one device");
BUILD_ASSERT(DT_INST_NODE_HAS_PROP(0, wifi_reg_on_gpios), "the driver needs wifi-reg-on-gpios");

#if DT_INST_PROP_OR(0, spi_data_irq_shared, 0)
PINCTRL_DT_INST_DEFINE(0);
#endif

static struct airoc_data airoc_data_0;

static const struct airoc_config airoc_config_0 = {
	.bus = AIROC_BUS_DT_INST(0),
	.reg_on = GPIO_DT_SPEC_INST_GET(0, wifi_reg_on_gpios),
};

NET_DEVICE_DT_INST_DEFINE(0, airoc_init, NULL, &airoc_data_0, &airoc_config_0,
			  CONFIG_WIFI_INIT_PRIORITY, &airoc_api, ETHERNET_L2,
			  NET_L2_GET_CTX_TYPE(ETHERNET_L2), NET_ETH_MTU);

#if defined(CONFIG_WIFI_AIROC_AP_STA)
NET_DEVICE_DT_INST_ADD_IFACE(0, ETHERNET_L2, NET_L2_GET_CTX_TYPE(ETHERNET_L2), NET_ETH_MTU, 1);
#endif
