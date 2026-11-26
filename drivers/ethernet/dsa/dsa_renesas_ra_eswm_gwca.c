/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Renesas RA ESWM DSA driver: CPU data path.
 *
 * The user ports share the CPU descriptor queues. One cyclic RX queue takes
 * the frames of all user ports, the source port is in the descriptor. Its
 * last descriptor is a LINKFIX back to the first, so it is started once and
 * never stops: when the RX thread reaches a slot the hardware has not
 * filled, it waits. FSP's descriptor functions only handle linear queues, so
 * after the start the RX thread reads and refills the ring directly. A full
 * ring drops frames until the RX thread refills a slot, then reception
 * continues by itself. TX sends one frame at a time, the descriptor selects
 * the port.
 */

#include <errno.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/barrier.h>
#include <ethernet/eth_stats.h>
#include "dsa_renesas_ra_eswm_priv.h"

LOG_MODULE_DECLARE(dsa_renesas_ra_eswm, CONFIG_ETHERNET_LOG_LEVEL);

#define ESWM_RX_BUF_NUM CONFIG_DSA_RENESAS_RA_ESWM_RX_BUF_NUM
/* One descriptor per buffer, then the LINKFIX that closes the ring */
#define ESWM_RX_RING_LEN    (ESWM_RX_BUF_NUM + 1)
#define ESWM_TX_QUEUE_LEN   2

#define ESWM_NO_PORT        ((atomic_val_t)-1)
#define ESWM_RX_BUF_TIMEOUT K_MSEC(100)
#define ESWM_TX_TIMEOUT     K_MSEC(5)

/* Largest frame without FCS, as in FSP RMAC */
#define ESWM_MAX_FRAME_SIZE NET_ETH_MAX_FRAME_SIZE

BUILD_ASSERT(ESWM_USER_PORT_MASK != 0U, "no user port");
BUILD_ASSERT(LAYER3_SWITCH_CFG_AVAILABLE_QUEUE_NUM >= 2, "not enough descriptor queues");
/*
 * A frame takes one buffer. At the end of the ring the hardware also reads the
 * LINKFIX, which the GWMDNC.RXDMN reset value (two descriptors per frame) allows.
 */
BUILD_ASSERT(ESWM_MAX_FRAME_SIZE <= ESWM_BUF_SIZE, "buffers are too small");

/* GWCA descriptor parts, see the GWDCCi.EDE and GWDCCi.ETS descriptor formats */
#define ESWM_DESC_BASIC_SIZE 8U /* DIE, DT, DS, INFO0, PTR */
#define ESWM_DESC_EXT_SIZE   8U /* INFO1, GWDCCi.EDE = 1 */
#define ESWM_DESC_TS_SIZE    8U /* TSNS, TSS, GWDCCi.ETS = 1 */

/* LAYER3_SWITCH_CFG_GPTP_ENABLE makes descriptors 24 bytes, which needs GWDCCi.ETS on all queues */
#if defined(CONFIG_ETH_RENESAS_RA_PTP)
#define ESWM_TIMESTAMP_STORAGE LAYER3_SWITCH_RX_TIMESTAMP_STORAGE_ENABLE
#define ESWM_DESC_SIZE         (ESWM_DESC_BASIC_SIZE + ESWM_DESC_EXT_SIZE + ESWM_DESC_TS_SIZE)
#else
#define ESWM_TIMESTAMP_STORAGE LAYER3_SWITCH_RX_TIMESTAMP_STORAGE_DISABLE
#define ESWM_DESC_SIZE         (ESWM_DESC_BASIC_SIZE + ESWM_DESC_EXT_SIZE)
#endif /* CONFIG_ETH_RENESAS_RA_PTP */

BUILD_ASSERT(sizeof(layer3_switch_descriptor_t) == ESWM_DESC_SIZE,
	     "descriptor size does not match the GWDCCi.ETS setting");

static layer3_switch_descriptor_t eswm_rx_desc[ESWM_RX_RING_LEN] __eswm_desc;
static uint8_t eswm_rx_bufs[ESWM_RX_BUF_NUM][ESWM_BUF_SIZE] __eswm_buf;
static layer3_switch_descriptor_t eswm_tx_desc[ESWM_TX_QUEUE_LEN] __eswm_desc;
static uint8_t eswm_tx_buf[ESWM_BUF_SIZE] __eswm_buf;

/* FSP keeps pointers to the queue configurations */
static layer3_switch_descriptor_queue_cfg_t eswm_rx_queue_cfg;
static layer3_switch_descriptor_queue_cfg_t eswm_tx_queue_cfg;

struct eswm_gwca {
	ether_switch_ctrl_t *ctrl;
	/* FSP queue indexes */
	uint32_t rx_queue;
	uint32_t tx_queue;
	/* Ring slot the RX thread reads next */
	uint32_t rx_read;
	/* User port that holds the callback, ESWM_NO_PORT before the first link up */
	atomic_t cb_owner;
	struct k_sem rx_sem;
	struct k_sem tx_sem;
	struct k_mutex tx_lock;
	struct k_thread rx_thread;

	K_KERNEL_STACK_MEMBER(rx_thread_stack, CONFIG_DSA_RENESAS_RA_ESWM_RX_THREAD_STACK_SIZE);
};

static struct eswm_gwca eswm_gwca;

static void eswm_desc_set_buf(layer3_switch_descriptor_t *desc, const uint8_t *buf, uint32_t size)
{
	desc->basic.ptr_h = 0U;
	desc->basic.ptr_l = (uint32_t)(uintptr_t)buf;
	desc->basic.ds_l = (uint8_t)(size & 0xFFU);
	desc->basic.ds_h = (uint8_t)((size >> 8) & 0xFU);
}

static uint32_t eswm_desc_size(const layer3_switch_descriptor_t *desc)
{
	return ((uint32_t)desc->basic.ds_h << 8) | desc->basic.ds_l;
}

/* Gives ring slot i back to the hardware, the type is written last */
static void eswm_rx_slot_refill(uint32_t i)
{
	layer3_switch_descriptor_t *desc = &eswm_rx_desc[i];

	eswm_desc_set_buf(desc, eswm_rx_bufs[i], ESWM_MAX_FRAME_SIZE);
	desc->basic.info0 = 0U;
	desc->basic.err = 0U;
	desc->basic.die = 1U;
	barrier_dmem_fence_full();
	desc->basic.dt = LAYER3_SWITCH_DESCRIPTOR_TYPE_FEMPTY;
}

/* Fills the ring, closes it with a LINKFIX and starts it */
static int eswm_rx_ring_start(void)
{
	layer3_switch_descriptor_t desc = {
		.basic = {
			.die = 1U,
			.dt = LAYER3_SWITCH_DESCRIPTOR_TYPE_FEMPTY,
		},
	};

	/* SetDescriptor marks the queue ready, StartDescriptorQueue requires it */
	for (uint32_t i = 0U; i < ESWM_RX_BUF_NUM; i++) {
		eswm_desc_set_buf(&desc, eswm_rx_bufs[i], ESWM_MAX_FRAME_SIZE);
		if (R_LAYER3_SWITCH_SetDescriptor(eswm_gwca.ctrl, eswm_gwca.rx_queue, &desc) !=
		    FSP_SUCCESS) {
			return -EIO;
		}
	}

	/* SetDescriptor never writes the last descriptor */
	eswm_rx_desc[ESWM_RX_BUF_NUM] = (layer3_switch_descriptor_t){
		.basic = {
			.dt = LAYER3_SWITCH_DESCRIPTOR_TYPE_LINKFIX,
			.ptr_l = (uint32_t)(uintptr_t)&eswm_rx_desc[0],
		},
	};
	barrier_dmem_fence_full();

	/* Points FWPBFCSDC0 of every user port to the ring, once */
	if (R_LAYER3_SWITCH_StartDescriptorQueue(eswm_gwca.ctrl, eswm_gwca.rx_queue) !=
	    FSP_SUCCESS) {
		return -EIO;
	}

	eswm_gwca.rx_read = 0U;

	return 0;
}

static void eswm_rx_deliver(const layer3_switch_descriptor_t *desc)
{
	uint8_t channel = desc->info1_rx.spn;
	const struct eswm_port *port;
	struct net_pkt *pkt;
	struct net_if *iface;
	uint32_t len;

	port = (channel < BSP_FEATURE_ETHER_NUM_CHANNELS) ? eswm_ports[channel] : NULL;
	if ((port == NULL) || (port->data->iface == NULL)) {
		LOG_DBG("RX frame from port %u, which is not a user port", channel);
		return;
	}

	iface = port->data->iface;
	len = eswm_desc_size(desc);

	if ((desc->basic.dt != LAYER3_SWITCH_DESCRIPTOR_TYPE_FSINGLE) || (desc->basic.err != 0U)) {
		LOG_DBG("RX descriptor error, dt %u err %u", desc->basic.dt, desc->basic.err);
		goto error;
	}

	pkt = net_pkt_rx_alloc_with_buffer(iface, len, NET_AF_UNSPEC, 0, ESWM_RX_BUF_TIMEOUT);
	if (pkt == NULL) {
		LOG_DBG("Failed to obtain RX buffer");
		goto error;
	}

	if (net_pkt_write(pkt, (const void *)(uintptr_t)desc->basic.ptr_l, len) < 0) {
		LOG_DBG("Failed to append RX buffer to packet");
		goto unref;
	}

	eswm_ptp_rx_timestamp(port, desc, pkt);

	/* No tag: the descriptor tells the user port */
	if (net_recv_data(iface, pkt) == 0) {
		return;
	}

	LOG_DBG("Failed to push pkt to network stack");
unref:
	net_pkt_unref(pkt);
error:
	eth_stats_update_errors_rx(iface);
}

/* Returns false when no frame is left to read */
static bool eswm_rx_read(void)
{
	uint32_t i = eswm_gwca.rx_read;
	layer3_switch_descriptor_t desc;

	if (eswm_rx_desc[i].basic.dt == LAYER3_SWITCH_DESCRIPTOR_TYPE_FEMPTY) {
		/* The hardware has not filled this slot yet */
		return false;
	}

	/* Read the rest of the descriptor and the frame after the type */
	barrier_dmem_fence_full();
	desc = eswm_rx_desc[i];

	/* Copies the frame out of the buffer, or drops it */
	eswm_rx_deliver(&desc);

	eswm_rx_slot_refill(i);
	eswm_gwca.rx_read = (i + 1U) % ESWM_RX_BUF_NUM;

	return true;
}

static void eswm_rx_thread(void *unused1, void *unused2, void *unused3)
{
	ARG_UNUSED(unused1);
	ARG_UNUSED(unused2);
	ARG_UNUSED(unused3);

	while (true) {
		k_sem_take(&eswm_gwca.rx_sem, K_FOREVER);
		while (eswm_rx_read()) {
		}
	}
}

static void eswm_gwca_cb(ether_switch_callback_args_t *args)
{
	switch (args->event) {
	case ETHER_SWITCH_EVENT_TX_COMPLETE:
		if (args->queue_index == eswm_gwca.tx_queue) {
			k_sem_give(&eswm_gwca.tx_sem);
		}
		break;
	case ETHER_SWITCH_EVENT_RX_COMPLETE:
	case ETHER_SWITCH_EVENT_RX_QUEUE_FULL:
	case ETHER_SWITCH_EVENT_RX_MESSAGE_LOST:
		/* FSP reports a full ring as RX_QUEUE_FULL, the RX thread handles all alike */
		k_sem_give(&eswm_gwca.rx_sem);
		break;
	default:
		break;
	}
}

void eswm_gwca_port_cfg(uint8_t channel, layer3_switch_port_cfg_t *port_cfg)
{
	/*
	 * FSP calls the callback of every port of a queue, so only one port has it.
	 * The first port to get a link keeps it: the callback serves the queues of
	 * all ports, and moving it would change the ETHA mode of a working port.
	 */
	(void)atomic_cas(&eswm_gwca.cb_owner, ESWM_NO_PORT, (atomic_val_t)channel);

	if (atomic_get(&eswm_gwca.cb_owner) == (atomic_val_t)channel) {
		port_cfg->p_callback = eswm_gwca_cb;
		port_cfg->p_context = NULL;
		port_cfg->p_callback_memory = NULL;
	}
}

int eswm_gwca_tx(const struct eswm_port *port, struct net_pkt *pkt)
{
	layer3_switch_descriptor_t desc = {
		.basic = {
			.die = 1U,
			.dt = LAYER3_SWITCH_DESCRIPTOR_TYPE_FSINGLE,
		},
		.info1_tx = {
			.fmt = 1U,
			.dv = BIT(port->config->channel),
		},
	};
	size_t len = net_pkt_get_len(pkt);
	bool tx_ts;
	int ret;

	if (len > ESWM_MAX_FRAME_SIZE) {
		LOG_DBG("TX packet too large");
		return -EINVAL;
	}

	(void)k_mutex_lock(&eswm_gwca.tx_lock, K_FOREVER);

	ret = net_pkt_read(pkt, eswm_tx_buf, len);
	if (ret < 0) {
		LOG_DBG("Failed to read TX packet");
		goto unlock;
	}

	eswm_desc_set_buf(&desc, eswm_tx_buf, (uint32_t)len);
	tx_ts = eswm_ptp_tx_request(port, pkt, &desc);

	k_sem_reset(&eswm_gwca.tx_sem);

	if ((R_LAYER3_SWITCH_SetDescriptor(eswm_gwca.ctrl, eswm_gwca.tx_queue, &desc) !=
	     FSP_SUCCESS) ||
	    (R_LAYER3_SWITCH_StartDescriptorQueue(eswm_gwca.ctrl, eswm_gwca.tx_queue) !=
	     FSP_SUCCESS)) {
		LOG_DBG("Failed to start TX queue");
		ret = -EIO;
		goto unlock;
	}

	/* The buffer is in use until the descriptor is written back */
	if (k_sem_take(&eswm_gwca.tx_sem, ESWM_TX_TIMEOUT) != 0) {
		LOG_DBG("TX timeout");
		ret = -EIO;
		goto unlock;
	}

	if (tx_ts) {
		eswm_ptp_tx_timestamp(port, pkt, &desc);
	}

unlock:
	(void)k_mutex_unlock(&eswm_gwca.tx_lock);

	return ret;
}

static int eswm_gwca_create_queue(layer3_switch_descriptor_queue_cfg_t *cfg,
				  layer3_switch_descriptor_t *desc, uint32_t len,
				  layer3_switch_queue_type_t type, uint32_t ports, uint32_t *index)
{
	*cfg = (layer3_switch_descriptor_queue_cfg_t){
		.descriptor_format = LAYER3_SWITCH_DISCRIPTOR_FORMTAT_EXTENDED,
		.type = type,
		.write_back_mode = LAYER3_SWITCH_WRITE_BACK_MODE_FULL,
		.p_descriptor_array = desc,
		.p_ts_descriptor_array = NULL,
		.rx_timestamp_storage = ESWM_TIMESTAMP_STORAGE,
		.array_length = len,
		.ports = ports,
	};

	return (R_LAYER3_SWITCH_CreateDescriptorQueue(eswm_gwca.ctrl, index, cfg) == FSP_SUCCESS)
		       ? 0
		       : -EIO;
}

int eswm_gwca_init(ether_switch_ctrl_t *ctrl)
{
	int ret;

	eswm_gwca.ctrl = ctrl;
	eswm_gwca.rx_read = 0U;
	(void)atomic_set(&eswm_gwca.cb_owner, ESWM_NO_PORT);
	k_sem_init(&eswm_gwca.rx_sem, 0, K_SEM_MAX_LIMIT);
	k_sem_init(&eswm_gwca.tx_sem, 0, 1);
	k_mutex_init(&eswm_gwca.tx_lock);

	/* The mask points FWPBFCSDC0 of every user port to the ring */
	ret = eswm_gwca_create_queue(&eswm_rx_queue_cfg, eswm_rx_desc, ESWM_RX_RING_LEN,
				     LAYER3_SWITCH_QUEUE_TYPE_RX, ESWM_USER_PORT_MASK,
				     &eswm_gwca.rx_queue);
	if (ret < 0) {
		LOG_ERR("Failed to create RX queue");
		return ret;
	}

	/*
	 * The DV field of each descriptor selects the port, the mask only selects the
	 * callback, which can be on any user port
	 */
	ret = eswm_gwca_create_queue(&eswm_tx_queue_cfg, eswm_tx_desc, ESWM_TX_QUEUE_LEN,
				     LAYER3_SWITCH_QUEUE_TYPE_TX, ESWM_USER_PORT_MASK,
				     &eswm_gwca.tx_queue);
	if (ret < 0) {
		LOG_ERR("Failed to create TX queue");
		return ret;
	}

	/* This changes the GWCA mode, so it comes before reception starts */
	ret = eswm_ptp_init(ctrl);
	if (ret < 0) {
		LOG_ERR("Failed to create TX timestamp queues");
		return ret;
	}

	/* No frame arrives before a link up */
	ret = eswm_rx_ring_start();
	if (ret < 0) {
		LOG_ERR("Failed to start RX queue");
		return ret;
	}

	k_thread_create(&eswm_gwca.rx_thread, eswm_gwca.rx_thread_stack,
			K_KERNEL_STACK_SIZEOF(eswm_gwca.rx_thread_stack), eswm_rx_thread, NULL,
			NULL, NULL, K_PRIO_COOP(CONFIG_DSA_RENESAS_RA_ESWM_RX_THREAD_PRIORITY), 0,
			K_NO_WAIT);
	k_thread_name_set(&eswm_gwca.rx_thread, "dsa_eswm_rx");

	return 0;
}
