/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Basalte bv
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Supplicant PAE of IEEE Std 802.1X-2004 for Ethernet interfaces: EAPOL framing and the
 * supplicant state machines, with the EAP peer as higher layer. The controlled port is
 * the dormant state of the interface, during which the L2 also drops what it receives.
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_eth_8021x, CONFIG_NET_ETHERNET_8021X_LOG_LEVEL);

#include <errno.h>

#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/net/eap_peer.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/ethernet_8021x.h>
#include <zephyr/net/ethernet_mgmt.h>
#include <zephyr/net/net_core.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_log.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>

#define EAPOL_VERSION 2U

#define EAPOL_TYPE_EAP_PACKET 0U
#define EAPOL_TYPE_START      1U
#define EAPOL_TYPE_LOGOFF     2U

/* Protocol version, packet type and packet body length */
#define EAPOL_HDR_LEN  4U
#define EAPOL_BODY_MAX (NET_ETH_MTU - EAPOL_HDR_LEN)

/* Received frames of a port waiting for the supplicant thread */
#define RX_QUEUE_MAX 4

#define TX_ALLOC_TIMEOUT K_MSEC(100)

/* Bits of the flags of a port. Being in one word, they change together. */
#define PORT_ENABLED      BIT(0)
#define PORT_BLOCKED      BIT(1)
#define PORT_CARRIER_LOST BIT(2)

/* The PAE group address of IEEE Std 802.1X-2004, table 7-1 */
static const struct net_eth_addr pae_group_addr = {{0x01, 0x80, 0xc2, 0x00, 0x00, 0x03}};

static K_MUTEX_DEFINE(eth_8021x_lock);

/* A port has to keep its last EAP response, to send it again when the request is
 * repeated. The ports share one buffer: it holds the last response of resp_owner, the
 * response of a port that has to hand it over moves to network buffers.
 */
static uint8_t resp_data[EAPOL_BODY_MAX];
static size_t resp_len;
static struct net_eth_8021x_port *resp_owner;

static K_KERNEL_STACK_DEFINE(eth_8021x_stack, CONFIG_NET_ETHERNET_8021X_STACK_SIZE);
static struct k_work_q eth_8021x_wq;

static K_FIFO_DEFINE(rx_fifo);

/* The port of an Ethernet interface, whether the supplicant is enabled on it or not. */
static struct net_eth_8021x_port *port_get(struct net_if *iface)
{
	struct ethernet_context *ctx;

	if (iface == NULL || net_if_l2(iface) != &NET_L2_GET_NAME(ETHERNET)) {
		return NULL;
	}

	ctx = net_if_l2_data(iface);

	return &ctx->eth_8021x;
}

static struct net_eth_8021x_port *port_get_enabled(struct net_if *iface)
{
	struct net_eth_8021x_port *port = port_get(iface);

	return (port != NULL && port->cfg != NULL) ? port : NULL;
}

/* Forget the last response of a port. */
static void resp_drop(struct net_eth_8021x_port *port)
{
	if (resp_owner == port) {
		resp_owner = NULL;
	}

	if (port->resp_saved != NULL) {
		net_pkt_unref(port->resp_saved);
		port->resp_saved = NULL;
	}
}

/* Move the last response of the port that owns the response buffer out of it. */
static void resp_save(void)
{
	struct net_eth_8021x_port *port = resp_owner;

	resp_owner = NULL;

	if (port == NULL || resp_len == 0U) {
		return;
	}

	port->resp_saved =
		net_pkt_alloc_with_buffer(port->iface, resp_len, NET_AF_UNSPEC, 0, K_NO_WAIT);
	if (port->resp_saved != NULL && net_pkt_write(port->resp_saved, resp_data, resp_len) < 0) {
		net_pkt_unref(port->resp_saved);
		port->resp_saved = NULL;
	}

	if (port->resp_saved == NULL) {
		/* A request that the authenticator repeats goes unanswered */
		NET_WARN("No buffer to keep the response of iface %d",
			 net_if_get_by_iface(port->iface));
	}
}

/* Give the response buffer, with its last response if that is still known, to a port. */
static void resp_load(struct net_eth_8021x_port *port)
{
	if (resp_owner == port) {
		return;
	}

	resp_save();
	resp_len = 0U;

	if (port->resp_saved != NULL) {
		size_t len = net_pkt_get_len(port->resp_saved);

		net_pkt_cursor_init(port->resp_saved);
		if (len <= sizeof(resp_data) &&
		    net_pkt_read(port->resp_saved, resp_data, len) == 0) {
			resp_len = len;
		}

		net_pkt_unref(port->resp_saved);
		port->resp_saved = NULL;
	}

	resp_owner = port;
}

static void port_eap_reset(struct net_eth_8021x_port *port)
{
	net_eap_peer_reset(&port->eap);
	resp_drop(port);
}

static void timer_set(struct net_eth_8021x_port *port, k_timeout_t timeout)
{
	port->deadline = sys_timepoint_calc(timeout);
	(void)k_work_reschedule_for_queue(&eth_8021x_wq, &port->timer, timeout);
}

static void timer_stop(struct net_eth_8021x_port *port)
{
	port->deadline = sys_timepoint_calc(K_FOREVER);
	(void)k_work_cancel_delayable(&port->timer);
}

static void eapol_send(struct net_eth_8021x_port *port, uint8_t type, const uint8_t *body,
		       size_t len)
{
	uint8_t hdr[EAPOL_HDR_LEN] = {EAPOL_VERSION, type, 0U, 0U};
	struct net_pkt *pkt;

	sys_put_be16(len, &hdr[2]);

	pkt = net_pkt_alloc_with_buffer(port->iface, sizeof(hdr) + len, NET_AF_UNSPEC, 0,
					TX_ALLOC_TIMEOUT);
	if (pkt == NULL) {
		NET_WARN("No buffer for an EAPOL frame of type %u", type);
		return;
	}

	net_pkt_set_ll_proto_type(pkt, NET_ETH_PTYPE_EAPOL);

	if (net_pkt_write(pkt, hdr, sizeof(hdr)) < 0 ||
	    (len > 0U && net_pkt_write(pkt, body, len) < 0)) {
		net_pkt_unref(pkt);
		return;
	}

	(void)net_linkaddr_copy(net_pkt_lladdr_src(pkt), net_if_get_link_addr(port->iface));
	(void)net_linkaddr_set(net_pkt_lladdr_dst(pkt), pae_group_addr.addr,
			       sizeof(pae_group_addr.addr));

	if (net_if_try_send_data(port->iface, pkt, K_NO_WAIT) == NET_DROP) {
		NET_DBG("EAPOL frame of type %u dropped", type);
		net_pkt_unref(pkt);
		return;
	}

	NET_DBG("EAPOL frame of type %u with %zu octets sent on iface %d", type, len,
		net_if_get_by_iface(port->iface));
}

static void port_status_get(const struct net_eth_8021x_port *port,
			    struct net_eth_8021x_status *status)
{
	status->state = port->state;
	status->authorized = port->authorized;
	status->authenticated = port->authenticated;
}

/* Open or close the controlled port. */
static void port_authorize(struct net_eth_8021x_port *port, bool authorized, bool authenticated)
{
	bool changed = port->authorized != authorized;
	/* A port that was open without an authenticator and is authenticated now counts too */
	bool notify = authorized && (changed || (authenticated && !port->authenticated));

	if (authorized) {
		bool lost;

		/* A loss of the carrier closes the port from another context. The port only
		 * opens when none is pending, and the two cannot both have their way: if the
		 * link this was decided on is gone, the port is disconnected next.
		 */
		if (changed) {
			lost = !atomic_cas(&port->flags, PORT_ENABLED | PORT_BLOCKED,
					   PORT_ENABLED);
		} else {
			lost = (atomic_get(&port->flags) & PORT_CARRIER_LOST) != 0;
		}

		if (lost) {
			return;
		}
	} else {
		(void)atomic_or(&port->flags, PORT_BLOCKED);
	}

	port->authorized = authorized;
	port->authenticated = authenticated;

	if (changed) {
		if (authorized) {
			net_if_dormant_off(port->iface);
		} else {
			net_if_dormant_on(port->iface);
		}
	}

	if (notify) {
		struct net_eth_8021x_status status;

		port_status_get(port, &status);
		ethernet_mgmt_raise_8021x_authorized_event(port->iface, &status);
	}
}

/* Start to look for an authenticator, the first EAPOL-Start is sent after the delay. */
static void port_connect(struct net_eth_8021x_port *port, k_timeout_t delay)
{
	port_eap_reset(port);

	port->state = NET_ETH_8021X_CONNECTING;
	port->start_count = 0U;

	timer_set(port, delay);
}

/* Close the port and wait before the next attempt. */
static void port_hold(struct net_eth_8021x_port *port)
{
	struct net_eth_8021x_status status;

	port->state = NET_ETH_8021X_HELD;

	port_authorize(port, false, false);
	port_status_get(port, &status);
	ethernet_mgmt_raise_8021x_failed_event(port->iface, &status);
	timer_set(port, K_SECONDS(CONFIG_NET_ETHERNET_8021X_HELD_PERIOD));
}

static void port_disconnect(struct net_eth_8021x_port *port)
{
	timer_stop(port);
	port_eap_reset(port);

	port->state = NET_ETH_8021X_DISCONNECTED;
	port->authenticator_seen = false;

	port_authorize(port, false, false);
}

/* Tell the authenticator that the port is not used any longer, and keep it closed. */
static void port_logoff(struct net_eth_8021x_port *port)
{
	timer_stop(port);
	port_eap_reset(port);

	port->state = NET_ETH_8021X_LOGOFF;

	eapol_send(port, EAPOL_TYPE_LOGOFF, NULL, 0U);
	port_authorize(port, false, false);
}

static void port_authorize_unauthenticated(struct net_eth_8021x_port *port)
{
	port->state = NET_ETH_8021X_AUTHENTICATED;

	timer_stop(port);
	port_authorize(port, true, false);
}

static void port_timeout(struct net_eth_8021x_port *port)
{
	switch (port->state) {
	case NET_ETH_8021X_CONNECTING:
		if (port->start_count < CONFIG_NET_ETHERNET_8021X_MAX_START) {
			port->start_count++;
			eapol_send(port, EAPOL_TYPE_START, NULL, 0U);
			timer_set(port, K_SECONDS(CONFIG_NET_ETHERNET_8021X_START_PERIOD));
		} else if (port->cfg->allow_unauthenticated && !port->authenticator_seen) {
			NET_INFO("No authenticator on iface %d, port authorized",
				 net_if_get_by_iface(port->iface));
			port_authorize_unauthenticated(port);
		} else {
			NET_WARN("No authentication on iface %d", net_if_get_by_iface(port->iface));
			port_hold(port);
		}
		break;
	case NET_ETH_8021X_AUTHENTICATING:
		NET_WARN("Authenticator on iface %d stopped responding",
			 net_if_get_by_iface(port->iface));
		port_connect(port, K_NO_WAIT);
		break;
	case NET_ETH_8021X_HELD:
		port_connect(port, K_NO_WAIT);
		break;
	default:
		break;
	}
}

static void port_timer_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct net_eth_8021x_port *port = CONTAINER_OF(dwork, struct net_eth_8021x_port, timer);

	(void)k_mutex_lock(&eth_8021x_lock, K_FOREVER);

	if (port->cfg != NULL && sys_timepoint_expired(port->deadline)) {
		port_timeout(port);
	}

	(void)k_mutex_unlock(&eth_8021x_lock);
}

static void eap_input(struct net_eth_8021x_port *port, const uint8_t *data, size_t len)
{
	enum net_eap_peer_result result;
	size_t new_len;

	if (port->state == NET_ETH_8021X_DISCONNECTED || port->state == NET_ETH_8021X_LOGOFF ||
	    len < NET_EAP_HDR_LEN) {
		return;
	}

	if (data[0] == NET_EAP_CODE_SUCCESS && !port->authenticator_seen) {
		/* An authenticator that does not authenticate on this port says so with a
		 * Success that follows no request.
		 */
		if (port->cfg->allow_unauthenticated && port->state == NET_ETH_8021X_CONNECTING) {
			NET_INFO("No authentication on iface %d, port authorized",
				 net_if_get_by_iface(port->iface));
			port_authorize_unauthenticated(port);
		} else {
			NET_DBG("Success without a request on iface %d",
				net_if_get_by_iface(port->iface));
		}

		return;
	}

	if (data[0] == NET_EAP_CODE_REQUEST || data[0] == NET_EAP_CODE_FAILURE) {
		port->authenticator_seen = true;
	}

	/* The EAP peer writes its response over the previous one of the port */
	resp_load(port);
	result = net_eap_peer_input(&port->eap, data, len, resp_data, sizeof(resp_data), &new_len);

	switch (result) {
	case NET_EAP_PEER_RESPONSE:
		resp_len = new_len;
		__fallthrough;
	case NET_EAP_PEER_REPEAT:
		if (resp_len == 0U) {
			/* The response to repeat could not be kept */
			break;
		}

		port->state = NET_ETH_8021X_AUTHENTICATING;
		eapol_send(port, EAPOL_TYPE_EAP_PACKET, resp_data, resp_len);
		timer_set(port, K_SECONDS(CONFIG_NET_ETHERNET_8021X_AUTH_PERIOD));
		break;
	case NET_EAP_PEER_SUCCESS:
		NET_INFO("Authenticated on iface %d", net_if_get_by_iface(port->iface));
		port->state = NET_ETH_8021X_AUTHENTICATED;
		timer_stop(port);
		port_authorize(port, true, true);
		break;
	case NET_EAP_PEER_FAILURE:
		NET_WARN("Authentication failed on iface %d", net_if_get_by_iface(port->iface));
		port_hold(port);
		break;
	default:
		break;
	}
}

static void eapol_input(struct net_pkt *pkt)
{
	static uint8_t body[EAPOL_BODY_MAX];
	struct net_eth_8021x_port *port;
	uint8_t hdr[EAPOL_HDR_LEN];
	uint16_t len;

	net_pkt_cursor_init(pkt);

	if (net_pkt_read(pkt, hdr, sizeof(hdr)) < 0) {
		return;
	}

	/* Frames of any protocol version are processed. A supplicant has no use for the
	 * frames that start or end an authentication, nor for key frames.
	 */
	if (hdr[1] != EAPOL_TYPE_EAP_PACKET) {
		return;
	}

	len = sys_get_be16(&hdr[2]);
	if (len > sizeof(body) || net_pkt_read(pkt, body, len) < 0) {
		NET_DBG("Invalid EAPOL packet body length %u", len);
		return;
	}

	(void)k_mutex_lock(&eth_8021x_lock, K_FOREVER);

	port = port_get_enabled(net_pkt_iface(pkt));
	if (port != NULL) {
		eap_input(port, body, len);
	}

	(void)k_mutex_unlock(&eth_8021x_lock);
}

static void rx_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	while (true) {
		struct net_pkt *pkt = k_fifo_get(&rx_fifo, K_NO_WAIT);

		if (pkt == NULL) {
			break;
		}

		(void)atomic_dec(&port_get(net_pkt_iface(pkt))->rx_queued);
		eapol_input(pkt);
		net_pkt_unref(pkt);
	}
}

static K_WORK_DEFINE(rx_work, rx_work_handler);

static enum net_verdict eapol_recv(struct net_if *iface, uint16_t ptype, struct net_pkt *pkt)
{
	struct net_eth_8021x_port *port = port_get(net_pkt_iface(pkt));

	ARG_UNUSED(iface);
	ARG_UNUSED(ptype);

	if (port == NULL || (atomic_get(&port->flags) & PORT_ENABLED) == 0) {
		/* Not for a supplicant, the frame goes on as one of an unknown protocol */
		net_pkt_set_family(pkt, NET_AF_UNSPEC);
		return NET_CONTINUE;
	}

	/* An authentication takes its time. Frames that arrive faster than they are
	 * processed are not allowed to use up the receive buffers, nor to keep the
	 * frames of another port out.
	 */
	if (atomic_inc(&port->rx_queued) >= RX_QUEUE_MAX) {
		(void)atomic_dec(&port->rx_queued);
		return NET_DROP;
	}

	k_fifo_put(&rx_fifo, pkt);
	(void)k_work_submit_to_queue(&eth_8021x_wq, &rx_work);

	return NET_OK;
}

ETH_NET_L3_REGISTER(EAPOL, NET_ETH_PTYPE_EAPOL, eapol_recv);

static void carrier_work_handler(struct k_work *work)
{
	struct net_eth_8021x_port *port =
		CONTAINER_OF(work, struct net_eth_8021x_port, carrier_work);
	bool lost = (atomic_and(&port->flags, ~PORT_CARRIER_LOST) & PORT_CARRIER_LOST) != 0;

	(void)k_mutex_lock(&eth_8021x_lock, K_FOREVER);

	if (port->cfg != NULL) {
		bool carrier = net_if_is_carrier_ok(port->iface);

		/* The carrier can be back already, the port still has to be authorized anew */
		if (port->state != NET_ETH_8021X_DISCONNECTED && (lost || !carrier)) {
			port_disconnect(port);
		}

		if (port->state == NET_ETH_8021X_DISCONNECTED && carrier) {
			if (port->user_logoff) {
				port_logoff(port);
			} else {
				/* The link partner can still drop frames right after the link
				 * came up
				 */
				port_connect(port, K_MSEC(CONFIG_NET_ETHERNET_8021X_START_DELAY));
			}
		}
	}

	(void)k_mutex_unlock(&eth_8021x_lock);
}

void net_eth_8021x_init(struct net_if *iface)
{
	struct net_eth_8021x_port *port = port_get(iface);

	port->iface = iface;
	port->deadline = sys_timepoint_calc(K_FOREVER);

	k_work_init_delayable(&port->timer, port_timer_handler);
	k_work_init(&port->carrier_work, carrier_work_handler);
}

void net_eth_8021x_carrier_changed(struct net_if *iface)
{
	struct net_eth_8021x_port *port = port_get(iface);

	if (!net_if_is_carrier_ok(iface)) {
		(void)atomic_or(&port->flags, PORT_CARRIER_LOST);
	}

	(void)k_work_submit_to_queue(&eth_8021x_wq, &port->carrier_work);
}

void net_eth_8021x_carrier_lost(struct net_if *iface)
{
	struct net_eth_8021x_port *port = port_get(iface);

	if (port == NULL || (atomic_get(&port->flags) & PORT_ENABLED) == 0) {
		return;
	}

	/* The port is closed here and now, for whatever link comes next. The supplicant
	 * follows in its thread.
	 */
	(void)atomic_or(&port->flags, PORT_CARRIER_LOST | PORT_BLOCKED);

	(void)k_work_submit_to_queue(&eth_8021x_wq, &port->carrier_work);
}

bool net_eth_8021x_frame_blocked(struct net_if *iface, struct net_pkt *pkt)
{
	struct net_eth_8021x_port *port = port_get(iface);
	const struct net_buf *buf = pkt->buffer;
	uint16_t type;

	/* Called for every frame, the lock is not taken */
	if (port == NULL ||
	    (atomic_get(&port->flags) & (PORT_ENABLED | PORT_BLOCKED)) !=
		    (PORT_ENABLED | PORT_BLOCKED)) {
		return false;
	}

	if (buf == NULL || buf->len < sizeof(struct net_eth_hdr)) {
		return true;
	}

	type = ((const struct net_eth_hdr *)buf->data)->type;

	/* The authenticator may send its frames with a priority tag */
	if (type == net_htons(NET_ETH_PTYPE_VLAN) && buf->len >= sizeof(struct net_eth_vlan_hdr)) {
		type = ((const struct net_eth_vlan_hdr *)buf->data)->type;
	}

	return type != net_htons(NET_ETH_PTYPE_EAPOL);
}

int net_eth_8021x_enable(struct net_if *iface, const struct net_eth_8021x_config *cfg)
{
	struct net_eth_8021x_port *port;
	int ret = 0;

	port = port_get(iface);
	if (port == NULL || cfg == NULL) {
		return -EINVAL;
	}

	if (port->iface == NULL) {
		/* The driver did not initialize the L2 */
		return -ENOTSUP;
	}

	(void)k_mutex_lock(&eth_8021x_lock, K_FOREVER);

	if (port->cfg != NULL) {
		ret = -EALREADY;
		goto unlock;
	}

	/* The authenticator addresses a supplicant it does not know yet by the group
	 * address.
	 */
	ret = net_eth_mcast_addr_add(iface, &pae_group_addr);
	if (ret < 0) {
		goto unlock;
	}

	port->cfg = cfg;
	(void)atomic_set(&port->flags, PORT_ENABLED | PORT_BLOCKED);
	port->state = NET_ETH_8021X_DISCONNECTED;
	port->authorized = false;
	port->authenticated = false;
	port->authenticator_seen = false;
	port->user_logoff = false;
	port->deadline = sys_timepoint_calc(K_FOREVER);

	net_eap_peer_init(&port->eap, &cfg->eap);

	net_if_dormant_on(iface);

	if (net_if_is_carrier_ok(iface)) {
		port_connect(port, K_NO_WAIT);
	}

unlock:
	(void)k_mutex_unlock(&eth_8021x_lock);

	return ret;
}

int net_eth_8021x_disable(struct net_if *iface)
{
	struct net_eth_8021x_port *port;
	int ret = 0;

	(void)k_mutex_lock(&eth_8021x_lock, K_FOREVER);

	port = port_get_enabled(iface);
	if (port == NULL) {
		ret = -ENOENT;
		goto unlock;
	}

	timer_stop(port);
	port_eap_reset(port);
	(void)net_eth_mcast_addr_rm(iface, &pae_group_addr);

	port->cfg = NULL;
	(void)atomic_set(&port->flags, 0);

	net_if_dormant_off(iface);

unlock:
	(void)k_mutex_unlock(&eth_8021x_lock);

	return ret;
}

int net_eth_8021x_logoff(struct net_if *iface)
{
	struct net_eth_8021x_port *port;
	int ret = 0;

	(void)k_mutex_lock(&eth_8021x_lock, K_FOREVER);

	port = port_get_enabled(iface);
	if (port == NULL) {
		ret = -ENOENT;
	} else if (port->user_logoff) {
		ret = -EALREADY;
	} else {
		port->user_logoff = true;

		/* Without carrier the frame is sent once the carrier is there */
		if (port->state != NET_ETH_8021X_DISCONNECTED) {
			port_logoff(port);
		}
	}

	(void)k_mutex_unlock(&eth_8021x_lock);

	return ret;
}

int net_eth_8021x_logon(struct net_if *iface)
{
	struct net_eth_8021x_port *port;
	int ret = 0;

	(void)k_mutex_lock(&eth_8021x_lock, K_FOREVER);

	port = port_get_enabled(iface);
	if (port == NULL) {
		ret = -ENOENT;
	} else if (!port->user_logoff) {
		ret = -EALREADY;
	} else {
		port->user_logoff = false;

		if (port->state == NET_ETH_8021X_LOGOFF) {
			port_connect(port, K_NO_WAIT);
		}
	}

	(void)k_mutex_unlock(&eth_8021x_lock);

	return ret;
}

int net_eth_8021x_status_get(struct net_if *iface, struct net_eth_8021x_status *status)
{
	struct net_eth_8021x_port *port;
	int ret = 0;

	if (status == NULL) {
		return -EINVAL;
	}

	(void)k_mutex_lock(&eth_8021x_lock, K_FOREVER);

	port = port_get_enabled(iface);
	if (port == NULL) {
		ret = -ENOENT;
	} else {
		port_status_get(port, status);
	}

	(void)k_mutex_unlock(&eth_8021x_lock);

	return ret;
}

static int eth_8021x_init(void)
{
	k_work_queue_start(&eth_8021x_wq, eth_8021x_stack, K_KERNEL_STACK_SIZEOF(eth_8021x_stack),
			   K_PRIO_PREEMPT(MIN(CONFIG_NET_ETHERNET_8021X_THREAD_PRIORITY,
					      K_LOWEST_APPLICATION_THREAD_PRIO)),
			   NULL);
	(void)k_thread_name_set(k_work_queue_thread_get(&eth_8021x_wq), "net_eth_8021x");

	return 0;
}

SYS_INIT(eth_8021x_init, POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);
