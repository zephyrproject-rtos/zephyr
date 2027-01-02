/*
 * Copyright (c) 2024 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_dns_dispatcher, CONFIG_DNS_SOCKET_DISPATCHER_LOG_LEVEL);

#include <zephyr/kernel.h>
#include <zephyr/sys/check.h>
#include <zephyr/sys/slist.h>
#include <zephyr/net_buf.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_log.h>
#include <zephyr/net/dns_resolve.h>
#include <zephyr/net/socket_service.h>

#include "../../ip/net_stats.h"
#include "dns_internal.h"
#include "dns_pack.h"

static K_MUTEX_DEFINE(lock);

static sys_slist_t sockets = SYS_SLIST_STATIC_INIT(&sockets);

#define DNS_RESOLVER_MIN_BUF	1
#define DNS_RESOLVER_BUF_CTR	(DNS_RESOLVER_MIN_BUF + \
				 CONFIG_DNS_RESOLVER_ADDITIONAL_BUF_CTR)

NET_BUF_POOL_DEFINE(dns_msg_pool, DNS_RESOLVER_BUF_CTR,
		    DNS_RESOLVER_MAX_BUF_SIZE, 0, NULL);

static struct socket_dispatch_table {
	struct dns_socket_dispatcher *ctx;
} dispatch_table[ZVFS_OPEN_SIZE];

static uint16_t dns_dispatcher_addr_port(const struct net_sockaddr_storage *addr)
{
	if (IS_ENABLED(CONFIG_NET_IPV6) && addr->ss_family == NET_AF_INET6) {
		return net_sin6(net_sad(addr))->sin6_port;
	}

	if (IS_ENABLED(CONFIG_NET_IPV4) && addr->ss_family == NET_AF_INET) {
		return net_sin(net_sad(addr))->sin_port;
	}

	return 0;
}

/* Can resolver and responder share the same UDP port (e.g. mDNS 5353)?
 *
 * Pairing lets the second registration reuse the first socket. Refuse it
 * only when both sides are scoped to different interfaces: each side is
 * then bound to its own link and pairing them would mix wrong-interface
 * answers.
 *
 * When one side is unscoped (ifindex 0) it must keep pairing even on a
 * multi-interface host. Refusing is not a benign "stay independent"
 * outcome: the refused side falls through to bind the shared port, which
 * fails against the already-bound peer (these sockets do not use
 * SO_REUSEPORT), and an unpaired responder socket drops any response it
 * receives. The unscoped side pairing with an arbitrary interface's peer
 * is a known limitation, but it keeps registration working.
 */
static bool dns_dispatcher_can_pair(const struct dns_socket_dispatcher *a,
				    const struct dns_socket_dispatcher *b)
{
	return a->ifindex == 0 || b->ifindex == 0 || a->ifindex == b->ifindex;
}

/* Both dispatcher->lock and, when pair is not NULL, pair->lock are held
 * by the caller.
 */
static int dns_dispatch(struct dns_socket_dispatcher *dispatcher,
			struct dns_socket_dispatcher *pair,
			int sock, struct net_sockaddr *addr, size_t addrlen,
			struct net_buf *dns_data, size_t buf_len)
{
	/* Helper struct to track the dns msg received from the server */
	struct dns_msg_t dns_msg;
	bool is_query;
	int data_len;
	int ret;

	data_len = MIN(buf_len, DNS_RESOLVER_MAX_BUF_SIZE);

	dns_msg.msg = dns_data->data;
	dns_msg.msg_size = data_len;

	/* Make sure that we can read DNS id, flags and rcode */
	if (dns_msg.msg_size < (sizeof(uint16_t) + sizeof(uint16_t))) {
		NET_WARN("Invalid message size: %d < %zd", dns_msg.msg_size,
			 (sizeof(uint16_t) + sizeof(uint16_t)));
		ret = -EINVAL;
		goto done;
	}

	if (dns_header_rcode(dns_msg.msg) == DNS_HEADER_REFUSED) {
		NET_WARN("DNS_HEADER_REFUSED");
		ret = -EINVAL;
		goto done;
	}

	is_query = (dns_header_qr(dns_msg.msg) == DNS_QUERY);
	if (is_query) {
		NET_DBG("Received %d byte DNS query message", dns_msg.msg_size);
		if (dispatcher->type == DNS_SOCKET_RESPONDER) {
			/* Call the responder callback */
			ret = dispatcher->cb(dispatcher, sock,
					     addr, addrlen,
					     dns_data, data_len);
		} else if (pair != NULL) {
			ret = pair->cb(pair, sock, addr, addrlen, dns_data, data_len);
		} else {
			/* Discard the message as it was a query and there are none
			 * expecting a query.
			 */
			ret = -ENOENT;
		}
	} else {
		/* So this was an answer to a query that was made by resolver.
		 */
		NET_DBG("Received %d byte DNS answer message", dns_msg.msg_size);
		if (dispatcher->type == DNS_SOCKET_RESOLVER) {
			/* Call the resolver callback */
			ret = dispatcher->cb(dispatcher, sock,
					     addr, addrlen,
					     dns_data, data_len);
		} else if (pair != NULL) {
			ret = pair->cb(pair, sock, addr, addrlen, dns_data, data_len);
		} else {
			/* Discard the message as it was not a query reply and
			 * we were a reply.
			 */
			ret = -ENOENT;
		}
	}

done:
	if (IS_ENABLED(CONFIG_NET_STATISTICS_DNS)) {
		struct net_if *iface = NULL;

		if (IS_ENABLED(CONFIG_NET_IPV6) && addr->sa_family == NET_AF_INET6) {
			iface = net_if_ipv6_select_src_iface(&net_sin6(addr)->sin6_addr);
		} else if (IS_ENABLED(CONFIG_NET_IPV4) && addr->sa_family == NET_AF_INET) {
			iface = net_if_ipv4_select_src_iface(&net_sin(addr)->sin_addr);
		}

		if (iface != NULL) {
			if (ret < 0) {
				net_stats_update_dns_drop(iface);
			} else {
				net_stats_update_dns_recv(iface);
			}
		}
	}

	return ret;
}

static int recv_data(struct net_socket_service_event *pev)
{
	struct socket_dispatch_table *table = pev->user_data;
	struct dns_socket_dispatcher *dispatcher;
	struct dns_socket_dispatcher *pair;
	net_socklen_t optlen = sizeof(int);
	struct net_buf *dns_data = NULL;
	struct net_sockaddr_storage addr = {0};
	net_socklen_t addrlen;
	int family, sock_error;
	int ret = 0, len;

	/* Look up the dispatcher and its pair and take their locks while
	 * holding the global lock. This keeps the lookup atomic with respect
	 * to dns_dispatcher_unregister(), which clears the slot and the pair
	 * pointer under that lock: once cleared, no new dispatch can start on
	 * either context, and one that did already holds the context's lock,
	 * which the wait in unregister outlasts. The order is the global
	 * lock, then the dispatching context, then its pair.
	 */
	k_mutex_lock(&lock, K_FOREVER);

	dispatcher = table[pev->event.fd].ctx;
	if (dispatcher == NULL) {
		k_mutex_unlock(&lock);

		/* The slot has no owner: it was cleared concurrently, or the
		 * descriptor stays in a shared array that another context
		 * keeps polled. Nothing to dispatch to, but the datagram must
		 * still be read, or the socket service would report it again
		 * at once and spin.
		 */
		if ((pev->event.revents & ZSOCK_POLLIN) != 0) {
			uint8_t discard;

			if (zsock_recvfrom(pev->event.fd, &discard, sizeof(discard),
					   ZSOCK_MSG_DONTWAIT, NULL, NULL) < 0) {
				NET_DBG("DNS discard recv failed (%d)", errno);
			}
		}

		return 0;
	}

	pair = dispatcher->pair;
	k_mutex_lock(&dispatcher->lock, K_FOREVER);
	if (pair != NULL) {
		k_mutex_lock(&pair->lock, K_FOREVER);
	}
	k_mutex_unlock(&lock);

	(void)zsock_getsockopt(pev->event.fd, ZSOCK_SOL_SOCKET,
			       ZSOCK_SO_DOMAIN, &family, &optlen);

	if ((pev->event.revents & ZSOCK_POLLERR) ||
	    (pev->event.revents & ZSOCK_POLLNVAL)) {
		(void)zsock_getsockopt(pev->event.fd, ZSOCK_SOL_SOCKET,
				       ZSOCK_SO_ERROR, &sock_error, &optlen);
		if (sock_error > 0) {
			NET_ERR("Receiver IPv%d socket error (%d)",
				family == NET_AF_INET ? 4 : 6, sock_error);
			ret = DNS_EAI_SYSTEM;
		}

		goto unlock;
	}

	addrlen = (family == NET_AF_INET) ? sizeof(struct net_sockaddr_in) :
		sizeof(struct net_sockaddr_in6);

	dns_data = net_buf_alloc(&dns_msg_pool, dispatcher->buf_timeout);
	if (!dns_data) {
		uint8_t discard;

		/* Flush the pending datagram to release its net_pkt and avoid RX starvation. */
		if (zsock_recvfrom(pev->event.fd, &discard, sizeof(discard), 0,
				   NULL, NULL) < 0) {
			NET_DBG("DNS discard recv failed (%d)", errno);
		}

		ret = DNS_EAI_MEMORY;
		goto unlock;
	}

	ret = zsock_recvfrom(pev->event.fd, dns_data->data,
			     net_buf_tailroom(dns_data), 0,
			     net_sad(&addr), &addrlen);
	if (ret < 0) {
		ret = -errno;
		NET_ERR("recv failed on IPv%d socket (%d)",
			family == NET_AF_INET ? 4 : 6, -ret);
		goto free_buf;
	}

	len = ret;

	ret = dns_dispatch(dispatcher, pair, pev->event.fd,
			   net_sad(&addr), addrlen,
			   dns_data, len);
free_buf:
	if (dns_data) {
		net_buf_unref(dns_data);
	}

unlock:
	if (pair != NULL) {
		k_mutex_unlock(&pair->lock);
	}
	k_mutex_unlock(&dispatcher->lock);

	return ret;
}

void dns_dispatcher_svc_handler(struct net_socket_service_event *pev)
{
	int ret;

	ret = recv_data(pev);
	if (ret < 0 && ret != DNS_EAI_ALLDONE && ret != -ENOENT) {
		NET_DBG("DNS recv error (%d)", ret);
	}
}

/* Global lock held. A dispatch can be in flight on ctx only if it is on
 * the registration list, owns a dispatch table slot or is paired; the
 * lock of any other context may never have been initialized.
 */
static bool dispatcher_is_registered(struct dns_socket_dispatcher *ctx)
{
	sys_snode_t *prev_node = NULL;

	if (ctx->paired || sys_slist_find(&sockets, &ctx->node, &prev_node)) {
		return true;
	}

	ARRAY_FOR_EACH(dispatch_table, i) {
		if (dispatch_table[i].ctx == ctx) {
			return true;
		}
	}

	return false;
}

int dns_dispatcher_try_unregister(struct dns_socket_dispatcher *ctx)
{
	int ret;

	k_mutex_lock(&lock, K_FOREVER);

	if (!dispatcher_is_registered(ctx)) {
		ret = dns_dispatcher_unregister(ctx);
		k_mutex_unlock(&lock);
		return ret;
	}

	/* A dispatch in progress on ctx holds its lock. Taking that lock
	 * without waiting, while holding the global lock that recv_data()
	 * needs to start a dispatch, makes sure that none is running and none
	 * can start before the context is unregistered. Both locks are
	 * recursive, so dns_dispatcher_unregister() then does not wait.
	 */
	if (k_mutex_lock(&ctx->lock, K_NO_WAIT) != 0) {
		k_mutex_unlock(&lock);
		return -EBUSY;
	}

	ret = dns_dispatcher_unregister(ctx);

	k_mutex_unlock(&ctx->lock);
	k_mutex_unlock(&lock);

	return ret;
}

int dns_dispatcher_register(struct dns_socket_dispatcher *ctx)
{
	struct dns_socket_dispatcher *entry, *next, *found = NULL;
	sys_snode_t *prev_node = NULL;
	bool dup = false;
	size_t addrlen;
	int ret = 0;

	k_mutex_lock(&lock, K_FOREVER);

	/* A paired context is not on the list, but it is registered and a
	 * delegated dispatch may hold its lock, so it must not be
	 * re-initialized below.
	 */
	if (ctx->paired || sys_slist_find(&sockets, &ctx->node, &prev_node)) {
		ret = -EALREADY;
		goto out;
	}

	(void)k_mutex_init(&ctx->lock);

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&sockets, entry, next, node) {
		uint16_t entry_port = dns_dispatcher_addr_port(&entry->local_addr_storage);
		uint16_t ctx_port = dns_dispatcher_addr_port(&ctx->local_addr_storage);
		bool ports_match = ctx_port != 0 && ctx_port == entry_port;

		/* Refuse to register context if we have identical context
		 * already registered. Port 0 means the local port is not
		 * known, so it cannot be used to tell two contexts apart.
		 */
		if (ctx->type == entry->type &&
		    ctx->local_addr_storage.ss_family == entry->local_addr_storage.ss_family &&
		    ctx->ifindex == entry->ifindex) {
			if (ports_match) {
				dup = true;
				continue;
			}
		}

		/* Then check if there is an entry with same family and
		 * port already in the list. If there is then we can act
		 * as a dispatcher for the given socket. Do not break
		 * from the loop even if we found an entry so that we
		 * can catch possible duplicates.
		 */
		if (found == NULL && ctx->type != entry->type &&
		    ctx->local_addr_storage.ss_family == entry->local_addr_storage.ss_family) {
			/* Resolver/responder socket sharing (e.g. mDNS UDP/5353):
			 * same port is not enough on multi-homed hosts — pair
			 * only when both sides listen on the same link.
			 */
			if (ports_match && dns_dispatcher_can_pair(ctx, entry)) {
				found = entry;
				continue;
			}
		}
	}

	if (dup) {
		/* Found a duplicate */
		ret = -EALREADY;
		goto out;
	}

	if (found != NULL) {
		entry = found;

		if (entry->pair != NULL) {
			NET_DBG("Already paired connection found.");
			ret = -EALREADY;
			goto out;
		}

		/* Check the descriptors before the pairing is recorded, so a
		 * failure leaves nothing pointing at this context.
		 */
		for (int i = 0; i < ctx->fds_len; i++) {
			CHECKIF((int)ctx->fds[i].fd >= (int)ARRAY_SIZE(dispatch_table)) {
				ret = -ERANGE;
				goto out;
			}
		}

		/* A resolver sends its queries from its own socket, which is
		 * not bound to the shared port, and a reply to a query from
		 * another port comes back to that port by unicast (mDNS
		 * legacy unicast, RFC 6762 ch. 6.7). Add the socket to its
		 * service, or those replies are never read and each keeps its
		 * received packet. Add only this socket: resolver contexts
		 * share one service, and registering the whole array of this
		 * context would stop the polling of another context's sockets.
		 */
		if (ctx->type == DNS_SOCKET_RESOLVER) {
			struct zsock_pollfd pfd = {
				.fd = ctx->sock,
				.events = ZSOCK_POLLIN,
			};

			ret = net_socket_service_register_single_fd(ctx->svc, &pfd,
								    &dispatch_table);
			if (ret == -EEXIST) {
				/* Already polled, for example as the socket of
				 * the context it pairs with.
				 */
				ret = 0;
			}

			if (ret < 0) {
				NET_ERR("Cannot poll the socket of a paired resolver (%d)", ret);
				goto out;
			}
		}

		entry->pair = ctx;
		ctx->paired = true;

		for (int i = 0; i < ctx->fds_len; i++) {
			if (ctx->fds[i].fd < 0) {
				continue;
			}

			if (dispatch_table[ctx->fds[i].fd].ctx == NULL) {
				dispatch_table[ctx->fds[i].fd].ctx = ctx;
			}
		}

		/* Basically we are now done. If there is incoming data to
		 * the socket, the dispatcher will then pass it to the correct
		 * recipient.
		 */
		ret = 0;
		goto out;
	}

	ctx->buf_timeout = DNS_BUF_TIMEOUT;

	if (ctx->local_addr_storage.ss_family == NET_AF_INET) {
		addrlen = sizeof(struct net_sockaddr_in);
	} else {
		addrlen = sizeof(struct net_sockaddr_in6);
	}

	/* Bind and then register a socket service with this combo */
	ret = zsock_bind(ctx->sock, net_sad(&ctx->local_addr_storage), addrlen);
	if (ret < 0) {
		ret = -errno;
		NET_DBG("Cannot bind DNS socket %d (%d)", ctx->sock, ret);
		goto out;
	}

	/* If port 0 was requested, bind() selected an ephemeral local port.
	 * Record it so that this dispatcher can be told apart from other
	 * registrations.
	 */
	if (dns_dispatcher_addr_port(&ctx->local_addr_storage) == 0) {
		struct net_sockaddr_storage local_addr = ctx->local_addr_storage;
		net_socklen_t socklen = addrlen;

		/* The local port is only used to match dispatcher
		 * registrations, so continue with an unknown port if the
		 * socket implementation cannot report it. Restore the address
		 * we bound with, as a failing call may still have written to
		 * the buffer.
		 */
		if (zsock_getsockname(ctx->sock, net_sad(&ctx->local_addr_storage),
				      &socklen) < 0) {
			NET_DBG("Cannot get DNS socket %d name (%d), local port unknown",
				ctx->sock, -errno);
			ctx->local_addr_storage = local_addr;
		}
	}

	ctx->pair = NULL;

	for (int i = 0; i < ctx->fds_len; i++) {
		if ((int)ctx->fds[i].fd >= (int)ARRAY_SIZE(dispatch_table)) {
			ret = -ERANGE;
			goto out;
		}
	}

	ret = net_socket_service_register(ctx->svc, ctx->fds, ctx->fds_len, &dispatch_table);
	if (ret < 0) {
		NET_DBG("Cannot register socket service (%d)", ret);
		goto out;
	}

	/* Claim the slots only now that nothing can fail any more, so a failed
	 * registration leaves no slot pointing at this context. The global lock
	 * is still held, so recv_data() cannot look a slot up in between.
	 */
	for (int i = 0; i < ctx->fds_len; i++) {
		if (ctx->fds[i].fd < 0) {
			continue;
		}

		if (dispatch_table[ctx->fds[i].fd].ctx == NULL) {
			dispatch_table[ctx->fds[i].fd].ctx = ctx;
		}
	}

	sys_slist_prepend(&sockets, &ctx->node);

out:
	k_mutex_unlock(&lock);

	return ret;
}

int dns_dispatcher_unregister(struct dns_socket_dispatcher *ctx)
{
	struct dns_socket_dispatcher *entry;
	const struct net_socket_service_desc *svc;
	bool was_registered;
	int ret = 0;

	k_mutex_lock(&lock, K_FOREVER);

	svc = ctx->svc;

	was_registered = sys_slist_find_and_remove(&sockets, &ctx->node);
	ctx->sock = -1;

	/* Registration claims a slot for every descriptor in ctx->fds that
	 * had none, not only for ctx->sock, so release every slot this
	 * context owns: a slot left behind would deliver the next datagram on
	 * that descriptor to an unregistered context.
	 */
	ARRAY_FOR_EACH(dispatch_table, i) {
		if (dispatch_table[i].ctx == ctx) {
			dispatch_table[i].ctx = NULL;
			was_registered = true;
		}
	}

	/* A paired context is on neither, but its lock is initialized and a
	 * delegated dispatch holds it.
	 */
	if (ctx->paired) {
		was_registered = true;
		ctx->paired = false;
	}

	/* Drop any pairing that referenced this dispatcher so that a
	 * surviving dispatcher does not delegate to an unregistered context.
	 * Also clear our own pair so a later re-register does not inherit a
	 * stale partner. A dispatch that read the pointer before this runs
	 * this context's callback under this context's lock, which the
	 * barrier below waits for.
	 */
	SYS_SLIST_FOR_EACH_CONTAINER(&sockets, entry, node) {
		if (entry->pair == ctx) {
			entry->pair = NULL;
		}
	}

	ctx->pair = NULL;

	SYS_SLIST_FOR_EACH_CONTAINER(&sockets, entry, node) {
		if (entry->svc == svc) {
			ret = net_socket_service_register(entry->svc, entry->fds,
							  entry->fds_len,
							  &dispatch_table);
			goto out;
		}
	}

	/* The socket of a resolver paired with a responder is polled by this
	 * service too (see dns_dispatcher_register()), but the resolver is not
	 * on the list, and no responder on it may point to the resolver any
	 * more: one that was unregistered and registered again, as
	 * mdns_responder_disable_iface() and mdns_responder_enable_iface() do,
	 * does not pair with it again. The resolver keeps its slot in the
	 * dispatch table, so find it there.
	 */
	ARRAY_FOR_EACH(dispatch_table, i) {
		entry = dispatch_table[i].ctx;

		if (entry != NULL && entry->paired && entry->type == DNS_SOCKET_RESOLVER &&
		    entry->svc == svc) {
			ret = net_socket_service_register(svc, entry->fds, entry->fds_len,
							  &dispatch_table);
			goto out;
		}
	}

	(void)net_socket_service_unregister(svc);

out:
	k_mutex_unlock(&lock);

	/*
	 * recv_data() looks the context up and takes ctx->lock under the
	 * global lock, so now that dispatch_table[sock] is cleared, no new
	 * dispatch can pick this ctx up, and any dispatch that already did
	 * holds ctx->lock, as does a dispatch delegated here through a pair
	 * pointer. Wait for it here so the caller can safely reuse/reinit
	 * ctx once we return. This runs with the global lock released: the
	 * dispatch may re-enter the dispatcher before it returns (an
	 * application result callback closing the resolver, or a lookup it
	 * starts that renews another server's source port) and then needs
	 * that lock.
	 *
	 * Only do this for a context that was actually registered: ctx->lock
	 * is initialized in dns_dispatcher_register(), and a context that
	 * never made it into the registration list, the dispatch table or a
	 * pairing can have no dispatch in flight, but may hold an
	 * uninitialized mutex.
	 */
	if (was_registered) {
		k_mutex_lock(&ctx->lock, K_FOREVER);
		k_mutex_unlock(&ctx->lock);
	}

	return ret;
}
