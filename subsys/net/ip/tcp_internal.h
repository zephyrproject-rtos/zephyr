/** @file
 * @brief Transmission Control Protocol (TCP)
 *
 * - net_tcp_get() is called by net_context_get(NET_AF_INET, NET_SOCK_STREAM,
     NET_IPPROTO_TCP, ...) and creates struct tcp for the net_context
 * - net_tcp_listen()/net_tcp_accept() listen/accept
 * - At the reception of SYN on the listening net_context, a new pair
 *   of net_context/struct tcp registers a new net_conn handle
 *   with the tcp_recv() as a callback
 * - net_tcp_queue() queues the data for the transmission
 * - The incoming data is delivered up through the context->recv_cb
 * - net_tcp_put() closes the connection
 *
 * NOTE: The present API is provided in order to make the integration
 *       into the ip stack and the socket layer less intrusive.
 *
 *       Semantically cleaner use is possible (and might be exposed),
 *       look into the unit test tests/net/tcp for insights.
 */

/*
 * Copyright (c) 2016-2019 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef __TCP_INTERNAL_H
#define __TCP_INTERNAL_H

#include <zephyr/types.h>
#include <zephyr/random/random.h>

#include <zephyr/net/net_core.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/net_context.h>

#include "connection.h"

#ifdef __cplusplus
extern "C" {
#endif


#include "tcp_private.h"

enum tcp_conn_option {
	TCP_OPT_NODELAY	= 1,
	TCP_OPT_KEEPALIVE = 2,
	TCP_OPT_KEEPIDLE = 3,
	TCP_OPT_KEEPINTVL = 4,
	TCP_OPT_KEEPCNT = 5,
	TCP_OPT_QUICKACK = 6,
};

/**
 * @brief Calculates and returns the MSS for a given TCP context
 *
 * @param tcp TCP context
 *
 * @return Maximum Segment Size
 */
#if defined(CONFIG_NET_NATIVE_TCP)
uint16_t net_tcp_get_supported_mss(const struct tcp *conn);
#else
static inline uint16_t net_tcp_get_supported_mss(const struct tcp *conn)
{
	ARG_UNUSED(conn);
	return 0;
}
#endif

/**
 * @brief Obtains the current retransmission timeout of a TCP context
 *
 * @param conn TCP context
 *
 * @return RTO in milliseconds, with its randomization and backoff
 */
#if defined(CONFIG_NET_NATIVE_TCP)
uint32_t net_tcp_get_rto(const struct tcp *conn);
#else
static inline uint32_t net_tcp_get_rto(const struct tcp *conn)
{
	ARG_UNUSED(conn);
	return 0;
}
#endif

const char *net_tcp_state_str(enum tcp_state state);

/**
 * @brief Obtains the state for a TCP context
 *
 * @param tcp TCP context
 */
#if defined(CONFIG_NET_NATIVE_TCP)
static inline enum tcp_state net_tcp_get_state(const struct tcp *conn)
{
	return conn->state;
}
#else
static inline enum tcp_state net_tcp_get_state(const struct tcp *conn)
{
	ARG_UNUSED(conn);
	return TCP_CLOSED;
}
#endif

/**
 * @brief Go through all the TCP connections and call callback
 * for each of them.
 *
 * @param cb User supplied callback function to call.
 * @param user_data User specified data.
 */
#if defined(CONFIG_NET_NATIVE_TCP)
void net_tcp_foreach(net_tcp_cb_t cb, void *user_data);
#else
static inline void net_tcp_foreach(net_tcp_cb_t cb, void *user_data)
{
	ARG_UNUSED(cb);
	ARG_UNUSED(user_data);
}
#endif

/**
 * @brief Allocate a TCP connection for the net_context
 *        and mutually link the net_context and TCP connection.
 *
 * @param context Network context
 *
 * @return 0 on success, < 0 on error
 */
#if defined(CONFIG_NET_NATIVE_TCP)
int net_tcp_get(struct net_context *context);
#else
static inline int net_tcp_get(struct net_context *context)
{
	ARG_UNUSED(context);

	return -EPROTONOSUPPORT;
}
#endif

/**
 * @brief Connect TCP connection
 *
 * @param context Network context
 * @param addr Remote address
 * @param laddr Local address
 * @param rport Remote port
 * @param lport Local port
 * @param timeout Connect timeout
 * @param cb Connect callback
 * @param user_data Connect callback user data
 *
 * @return 0 on success, < 0 on error
 */
#if defined(CONFIG_NET_NATIVE_TCP)
int net_tcp_connect(struct net_context *context,
		    const struct net_sockaddr *addr,
		    struct net_sockaddr *laddr,
		    uint16_t rport,
		    uint16_t lport,
		    k_timeout_t timeout,
		    net_context_connect_cb_t cb,
		    void *user_data);
#else
static inline int net_tcp_connect(struct net_context *context,
				  const struct net_sockaddr *addr,
				  struct net_sockaddr *laddr,
				  uint16_t rport, uint16_t lport,
				  k_timeout_t timeout,
				  net_context_connect_cb_t cb, void *user_data)
{
	ARG_UNUSED(context);
	ARG_UNUSED(addr);
	ARG_UNUSED(laddr);
	ARG_UNUSED(rport);
	ARG_UNUSED(lport);
	ARG_UNUSED(cb);
	ARG_UNUSED(user_data);

	return -EPROTONOSUPPORT;
}
#endif

/**
 * @brief Set TCP socket into listening state
 *
 * @param context Network context
 * @param backlog The size of the pending connections backlog.
 *
 * @return 0 if successful, < 0 on error
 */
#if defined(CONFIG_NET_NATIVE_TCP)
int net_tcp_listen(struct net_context *context, int backlog);
#else
static inline int net_tcp_listen(struct net_context *context, int backlog)
{
	ARG_UNUSED(context);

	return -EPROTONOSUPPORT;
}
#endif

/**
 * @brief Register an accept callback
 *
 * @param context Network context
 * @param cb net_tcp_accept_cb_t callback
 * @param user_data User data passed as an argument in the callback
 *
 * @return 0 if successful, < 0 on error
 */
#if defined(CONFIG_NET_NATIVE_TCP)
int net_tcp_accept(struct net_context *context, net_tcp_accept_cb_t cb,
		   void *user_data);
#else
static inline int net_tcp_accept(struct net_context *context,
				 net_tcp_accept_cb_t cb, void *user_data)
{
	ARG_UNUSED(context);
	ARG_UNUSED(cb);
	ARG_UNUSED(user_data);

	return -EPROTONOSUPPORT;
}
#endif

/**
 * @brief Send available queued data over TCP connection
 *
 * @param context TCP context
 * @param cb TCP callback function
 * @param user_data User specified data
 *
 * @return 0 if ok, < 0 if error
 */
#if defined(CONFIG_NET_NATIVE_TCP)
int net_tcp_send_data(struct net_context *context, net_context_send_cb_t cb,
		      void *user_data);
#else
static inline int net_tcp_send_data(struct net_context *context,
				    net_context_send_cb_t cb,
				    void *user_data)
{
	ARG_UNUSED(context);
	ARG_UNUSED(cb);
	ARG_UNUSED(user_data);

	return 0;
}
#endif

/**
 * @brief TCP receive function
 *
 * @param context Network context
 * @param cb TCP receive callback function
 * @param user_data TCP receive callback user data
 *
 * @return 0 if no error, < 0 in case of error
 */
#if defined(CONFIG_NET_NATIVE_TCP)
int net_tcp_recv(struct net_context *context, net_context_recv_cb_t cb,
		 void *user_data);
#else
static inline int net_tcp_recv(struct net_context *context,
			       net_context_recv_cb_t cb, void *user_data)
{
	ARG_UNUSED(context);
	ARG_UNUSED(cb);
	ARG_UNUSED(user_data);

	return -EPROTOTYPE;
}
#endif

/**
 * @brief Finalize TCP packet
 *
 * @param pkt Network packet
 *
 * @return 0 on success, negative errno otherwise.
 */
#if defined(CONFIG_NET_NATIVE_TCP)
int net_tcp_finalize(struct net_pkt *pkt, bool force_chksum);
#else
static inline int net_tcp_finalize(struct net_pkt *pkt, bool force_chksum)
{
	ARG_UNUSED(pkt);
	ARG_UNUSED(force_chksum);
	return 0;
}
#endif

/**
 * @brief Return struct net_tcp_hdr pointer
 *
 * @param pkt Network packet
 * @param tcp_access Helper variable for accessing TCP header
 *
 * @return Pointer to the TCP header on success, NULL on error
 */
#if defined(CONFIG_NET_NATIVE_TCP)
struct net_tcp_hdr *net_tcp_input(struct net_pkt *pkt,
				  struct net_pkt_data_access *tcp_access);
#else
static inline
struct net_tcp_hdr *net_tcp_input(struct net_pkt *pkt,
				  struct net_pkt_data_access *tcp_access)
{
	ARG_UNUSED(pkt);
	ARG_UNUSED(tcp_access);

	return NULL;
}
#endif

/**
 * @brief Enqueue data for transmission
 *
 * @param context	Network context
 * @param data		Pointer to the data
 * @param len		Number of bytes
 * @param msg		Data for a vector array operation
 *
 * @return 0 if ok, < 0 if error
 */
#if defined(CONFIG_NET_NATIVE_TCP)
int net_tcp_queue(struct net_context *context, const void *data, size_t len,
		  const struct net_msghdr *msg);
#else
static inline int net_tcp_queue(struct net_context *context, const void *data,
				size_t len, const struct net_msghdr *msg)
{
	ARG_UNUSED(context);
	ARG_UNUSED(data);
	ARG_UNUSED(len);
	ARG_UNUSED(msg);

	return -EPROTONOSUPPORT;
}
#endif

/**
 * @brief Update TCP receive window
 *
 * @param context Network context
 * @param delta Receive window delta
 *
 * @return 0 on success, -EPROTOTYPE if there is no TCP context, -EINVAL
 *         if the receive window delta is out of bounds, -EPROTONOSUPPORT
 *         if TCP is not supported
 */
#if defined(CONFIG_NET_NATIVE_TCP)
int net_tcp_update_recv_wnd(struct net_context *context, int32_t delta);
#else
static inline int net_tcp_update_recv_wnd(struct net_context *context,
					  int32_t delta)
{
	ARG_UNUSED(context);
	ARG_UNUSED(delta);

	return -EPROTONOSUPPORT;
}
#endif

/**
 * @brief Close and delete the TCP connection for the net_context
 *
 * @param context Network context
 * @param force_close If true, close the connection immediately. This is
 * used e.g., when network interface goes down and we cannot wait for proper
 * connection close procedure as we cannot send any packets anymore.
 *
 * @return 0 on success, < 0 on error
 */
#if defined(CONFIG_NET_NATIVE_TCP)
int net_tcp_put(struct net_context *context, bool force_close);
#else
static inline int net_tcp_put(struct net_context *context, bool force_close)
{
	ARG_UNUSED(context);
	ARG_UNUSED(force_close);

	return -EPROTONOSUPPORT;
}
#endif

/**
 * @brief Free a TCP connection that was allocated but never used
 *
 * Frees the connection that net_tcp_get() allocated for the net_context
 * right away, without the close procedure, if it is still in its initial
 * state. Used when the context ended up on an offloaded interface.
 *
 * The caller must own the context and may hold its lock.
 *
 * @param context Network context
 *
 * @retval 0 The connection was freed.
 * @retval -ENOENT The context has no TCP connection, or does not own it.
 * @retval -EBUSY The connection has been used.
 */
#if defined(CONFIG_NET_NATIVE_TCP)
int net_tcp_free_unused(struct net_context *context);
#else
static inline int net_tcp_free_unused(struct net_context *context)
{
	ARG_UNUSED(context);

	return -ENOENT;
}
#endif

#define NET_TCP_MAX_OPT_SIZE  12

#if defined(CONFIG_NET_TEST) && defined(CONFIG_NET_NATIVE_TCP)
/** @brief Test hook to intercept TCP TX packets. Only for unit tests. */
extern int (*tcp_send_cb)(struct net_pkt *pkt);
#endif

#if defined(CONFIG_NET_NATIVE_TCP)
void net_tcp_init(void);
#else
#define net_tcp_init(...)
#endif

/**
 * @brief Set tcp specific options of a socket
 *
 * @param context Network context
 *
 * @return 0 on success, -EINVAL if the value is not allowed
 */
#if defined(CONFIG_NET_NATIVE_TCP)
int net_tcp_set_option(struct net_context *context,
		       enum tcp_conn_option option,
		       const void *value, uint32_t len);
#else
static inline int net_tcp_set_option(struct net_context *context,
				     enum tcp_conn_option option,
				     const void *value, uint32_t len)
{
	ARG_UNUSED(context);
	ARG_UNUSED(option);
	ARG_UNUSED(value);
	ARG_UNUSED(len);

	return -EPROTONOSUPPORT;
}
#endif


/**
 * @brief Obtain tcp specific options of a socket
 *
 * @param context Network context
 *
 * @return 0 on success
 */
#if defined(CONFIG_NET_NATIVE_TCP)
int net_tcp_get_option(struct net_context *context,
		       enum tcp_conn_option option,
		       void *value, uint32_t *len);
#else
static inline int net_tcp_get_option(struct net_context *context,
				     enum tcp_conn_option option,
				     void *value, uint32_t *len)
{
	ARG_UNUSED(context);
	ARG_UNUSED(option);
	ARG_UNUSED(value);
	ARG_UNUSED(len);

	return -EPROTONOSUPPORT;
}
#endif

/**
 * @brief Get the number of bytes queued for TCP TX that have not yet been acknowledged
 *
 * @param context Network context
 * @param outq_bytes Destination for the queued byte count
 *
 * @return 0 on success
 */
#if defined(CONFIG_NET_NATIVE_TCP)
int net_tcp_get_outq(struct net_context *context, int *outq_bytes);
#else
static inline int net_tcp_get_outq(struct net_context *context,
				   int *outq_bytes)
{
	ARG_UNUSED(context);
	ARG_UNUSED(outq_bytes);

	return -EPROTONOSUPPORT;
}
#endif

/**
 * @brief Obtain a semaphore indicating if transfers are blocked (either due to
 *        filling TX window or entering retransmission mode).
 *
 * @param context Network context
 *
 * @return semaphore indicating if transfers are blocked
 */
struct k_sem *net_tcp_tx_sem_get(struct net_context *context);

/**
 * @brief Obtain a semaphore indicating if connection is connected.
 *
 * @param context Network context
 *
 * @return semaphore indicating if connection is connected
 */
struct k_sem *net_tcp_conn_sem_get(struct net_context *context);

/**
 * @brief Send a TCP RST reply for the received packet w/o associated connection.
 *
 * @param pkt TCP packet to reply for.
 */
#if defined(CONFIG_NET_NATIVE_TCP)
void net_tcp_reply_rst(struct net_pkt *pkt);
#else
static inline void net_tcp_reply_rst(struct net_pkt *pkt)
{
	ARG_UNUSED(pkt);
}
#endif

/**
 * @brief Get the TCP connection endpoint information.
 *
 * @param context Network context
 * @param local TCP connection local socket information is copied here
 * @param peer TCP connection peer socket information is copied here
 * @param addrlen Size of the net_sockaddr struct. Copied size is returned.
 *
 * @return <0 if there was an error, 0 if ok
 */
int net_tcp_endpoint_copy(struct net_context *ctx,
			  struct net_sockaddr *local,
			  struct net_sockaddr *peer,
			  net_socklen_t *addrlen);

/**
 * @brief Notify TCP layer that connection has been accepted by the application
 *        layer.
 *
 * @param child_ctx Network context of the child connection
 */
#if defined(CONFIG_NET_NATIVE_TCP)
void net_tcp_conn_accepted(struct net_context *child_ctx);
#else
static inline void net_tcp_conn_accepted(struct net_context *child_ctx)
{
	ARG_UNUSED(child_ctx);
}
#endif

/**
 * @brief Close and unref all TCP context bound to an network interface.
 *
 * @details This releases all the TCP contexts that are bound to a specific
 * network interface. It is not possible to send or receive data via those
 * contexts after this call.
 *
 * @param iface The network interface to use to find out the bound contexts.
 */
#if defined(CONFIG_NET_NATIVE_TCP)
void net_tcp_close_all_for_iface(struct net_if *iface);
#else
static inline void net_tcp_close_all_for_iface(struct net_if *iface)
{
	ARG_UNUSED(iface);
}
#endif

#ifdef __cplusplus
}
#endif

#endif /* __TCP_INTERNAL_H */
