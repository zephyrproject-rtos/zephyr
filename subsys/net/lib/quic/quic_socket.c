/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

static int quic_connection_init(struct quic_context *ctx,
				const struct net_sockaddr *remote_addr,
				const struct net_sockaddr *local_addr)
{
	struct quic_endpoint *ep;
	int ret;

	if (remote_addr != NULL) {
		/*
		 * Drop any orphaned client endpoints for this remote first so
		 * we do not exhaust the endpoint pool or leave stale UDP
		 * sockets behind from a prior failed client open. This must
		 * happen before contexts_lock is taken: releasing an endpoint
		 * cancels its PTO work synchronously and the PTO handler
		 * itself takes contexts_lock, so running the cleanup with the
		 * lock held can deadlock against a PTO that is firing.
		 */
		quic_release_orphan_client_endpoints(remote_addr);
	}

	/* Take the locks in the same order as quic_endpoint_unref():
	 * contexts_lock before endpoints_lock.
	 */
	k_mutex_lock(&contexts_lock, K_FOREVER);
	k_mutex_lock(&endpoints_lock, K_FOREVER);

	if (remote_addr == NULL) {
		/* Server side, find endpoint by local address only */
		ep = find_local_endpoint(local_addr);
		if (ep != NULL) {
			/* A listener is in use while its connections hold it
			 * as their parent, also after its listening socket
			 * is closed. It keeps the TLS settings and socket
			 * options of that socket, and the connections send
			 * on its UDP socket, so it is not shared or taken
			 * over.
			 */
			NET_DBG("[CO:%p/%d] Listener %p is still in use", ctx,
				quic_get_by_conn(ctx), ep);

			k_mutex_unlock(&endpoints_lock);
			k_mutex_unlock(&contexts_lock);

			/* Dropped without the locks, see the fail path */
			quic_endpoint_unref(ep);

			return -EADDRINUSE;
		}

		ret = alloc_local_endpoint(ctx, local_addr, &ep);
		if (ret < 0) {
			k_mutex_unlock(&endpoints_lock);
			k_mutex_unlock(&contexts_lock);
			return ret;
		}

		ep->is_server = true;
		ctx->listen = ep;
		ctx->is_listening = true;

		NET_DBG("[EP:%p/%d] Created new endpoint from %s to %s", ep,
			quic_get_by_ep(ep), "ANY",
			net_sprint_addr(local_addr->sa_family,
					&net_sin(local_addr)->sin_addr));
	} else {
		/* Always allocate a dedicated client endpoint per connection
		 * context. Orphans from prior failed opens were dropped above.
		 */
		ret = alloc_endpoint(ctx, remote_addr, local_addr, SLAB_ALLOC_TIMEOUT,
				     &ep);
		if (ret < 0) {
			k_mutex_unlock(&endpoints_lock);
			k_mutex_unlock(&contexts_lock);
			return ret;
		}

		ep->is_server = false;
		ctx->listen = NULL;
		ctx->is_listening = false;

		ret = quic_client_endpoint_init_cids(ep, remote_addr);
		if (ret < 0) {
			NET_DBG("[EP:%p/%d] Cannot generate connection IDs (%d)",
				ep, quic_get_by_ep(ep), ret);
			goto fail;
		}

		NET_DBG("[EP:%p/%d] Created new endpoint from %s to %s", ep,
			quic_get_by_ep(ep), local_addr == NULL ? "ANY" :
			net_sprint_addr(local_addr->sa_family,
					&net_sin(local_addr)->sin_addr),
			net_sprint_addr(remote_addr->sa_family,
					&net_sin(remote_addr)->sin_addr));
	}

	memset(ctx->stream_id_counter, 0, sizeof(ctx->stream_id_counter));
	ctx->id = connection_ids++;

#if defined(CONFIG_NET_STATISTICS_QUIC)
	if (!ctx->is_listening) {
		ctx->stats_is_server = ep->is_server;
		memcpy(&ctx->stats_local_addr, &ep->local_addr, sizeof(ctx->stats_local_addr));
		memcpy(&ctx->stats_remote_addr, &ep->remote_addr, sizeof(ctx->stats_remote_addr));
		ctx->stats_metadata_valid = true;
	}
#endif /* CONFIG_NET_STATISTICS_QUIC */

	/* Create the actual UDP socket here and do the QUIC handshake.
	 */
	if (ep->sock < 0) {
		ret = endpoint_socket_create(ep);
		if (ret < 0) {
			NET_DBG("[EP:%p/%d] Cannot create endpoint socket (%d)",
				ep, quic_get_by_ep(ep), ret);
			goto fail;
		}

		if (remote_addr == NULL) {
			NET_DBG("[EP:%p/%d] Listening on socket %d for endpoint %s -> %s",
				ep, quic_get_by_ep(ep), ep->sock,
				net_sprint_addr(ep->remote_addr.ss_family,
						&net_sin(net_sad(&ep->remote_addr))->sin_addr),
				net_sprint_addr(ep->local_addr.ss_family,
						&net_sin(net_sad(&ep->local_addr))->sin_addr));
		} else {
			NET_DBG("[EP:%p/%d] Created UDP socket %d for endpoint %s -> %s",
				ep, quic_get_by_ep(ep), ep->sock,
				net_sprint_addr(ep->local_addr.ss_family,
						&net_sin(net_sad(&ep->local_addr))->sin_addr),
				net_sprint_addr(ep->remote_addr.ss_family,
						&net_sin(net_sad(&ep->remote_addr))->sin_addr));
		}
	} else {
		NET_DBG("[EP:%p/%d] Reusing existing socket %d for endpoint %s -> %s",
			ep, quic_get_by_ep(ep), ep->sock,
			net_sprint_addr(ep->local_addr.ss_family,
					&net_sin(net_sad(&ep->local_addr))->sin_addr),
			net_sprint_addr(ep->remote_addr.ss_family,
					&net_sin(net_sad(&ep->remote_addr))->sin_addr));
	}

	/* Initialize TLS context if needed if we are a server. For client, we do
	 * any initialization when the stream is opened.
	 */
	if (!ep->crypto.tls.is_initialized) {
		tls_init(ep);

		if (ep->is_server) {
			ret = quic_tls_init(&ep->crypto.tls, ep->is_server);
			if (ret < 0) {
				NET_DBG("[EP:%p/%d] Cannot %s TLS context for endpoint (%d)",
					ep, quic_get_by_ep(ep), "initialize", ret);
			} else {
				NET_DBG("[EP:%p/%d] TLS context %p initialized for endpoint",
					ep, quic_get_by_ep(ep), &ep->crypto.tls);
			}
		}
	}

	k_mutex_unlock(&endpoints_lock);
	k_mutex_unlock(&contexts_lock);

	NET_DBG("[CO:%p/%d] Connection initialized", ctx, quic_get_by_conn(ctx));

	return 0;

fail:
	sys_slist_find_and_remove(&ctx->endpoints, &ep->node);
	ep->list_ref_dropped = true;

	k_mutex_unlock(&endpoints_lock);
	k_mutex_unlock(&contexts_lock);

	/* Release only after the locks are dropped: the final unref cancels
	 * the endpoint's PTO work synchronously, and the PTO handler takes
	 * contexts_lock, so releasing under the lock can deadlock.
	 */
	quic_endpoint_unref(ep);

	NET_DBG("[CO:%p/%d] Connection initialization failed (%d)",
		ctx, quic_get_by_conn(ctx), ret);

	return ret;
}

static int quic_getsockopt_ctx(void *obj, int level, int optname,
			       void *optval, net_socklen_t *optlen)
{
	struct quic_context *ctx = obj;
	struct quic_endpoint *ep;

	/* Get the first endpoint or the listening one */
	if (ctx->listen != NULL) {
		ep = ctx->listen;
	} else {
		ep = SYS_SLIST_PEEK_HEAD_CONTAINER(&ctx->endpoints, ep, node);
	}

	if (level != ZSOCK_SOL_TLS && level != ZSOCK_SOL_SOCKET &&
	    level != ZSOCK_SOL_QUIC) {
		/* If we have not created any endpoint yet, the socket options
		 * cannot be applied.
		 */
		if (ep == NULL) {
			errno = ENOENT;
			return -1;
		}

		NET_DBG("[CO:%p/%d] Passing %cetsockopt endpoint %d socket %d (%p) "
			"for level %d, optname %d",
			ctx, quic_get_by_conn(ctx), 'g',
			quic_get_by_ep(ep), ep->sock, ep, level, optname);
		return zsock_getsockopt(ep->sock, level, optname,
					optval, optlen);
	}

	switch (level) {
	case ZSOCK_SOL_QUIC:
		switch (optname) {
		case ZSOCK_QUIC_SO_SESSION_STATE: {
			struct quic_session_state *state = optval;
			int ret;

			if (ep == NULL) {
				errno = ENOTCONN;
				return -1;
			}

			if (*optlen < sizeof(*state)) {
				errno = ENOBUFS;
				return -1;
			}

			ret = quic_tls_get_session_state(&ep->crypto.tls, state);
			if (ret < 0) {
				errno = -ret;
				return -1;
			}

			*optlen = sizeof(*state);
			return 0;
		}

		case ZSOCK_QUIC_SO_PEER_CLOSE: {
			if (!atomic_test_bit(&ctx->flags, QUIC_CONTEXT_PEER_CLOSED)) {
				errno = ENOTCONN;
				return -1;
			}

			if (*optlen < sizeof(ctx->peer_close)) {
				errno = ENOBUFS;
				return -1;
			}

			memcpy(optval, &ctx->peer_close, sizeof(ctx->peer_close));
			*optlen = sizeof(ctx->peer_close);
			return 0;
		}

		default:
			break;
		}
		break;

	case ZSOCK_SOL_TLS:
		switch (optname) {
		case ZSOCK_TLS_ALPN_LIST: {
			const char *alpn;
			size_t alpn_len;

			/* Return the negotiated ALPN protocol */
			if (ep == NULL) {
				errno = ENOTCONN;
				return -1;
			}

			alpn = ep->crypto.tls.negotiated_alpn;
			if (alpn == NULL) {
				/* No ALPN negotiated */
				if (*optlen > 0) {
					((char *)optval)[0] = '\0';
				}

				*optlen = 0;
				return 0;
			}

			alpn_len = strlen(alpn);
			if (*optlen < alpn_len + 1) {
				errno = ENOBUFS;
				return -1;
			}

			memcpy(optval, alpn, alpn_len + 1);
			*optlen = alpn_len + 1;
			return 0;
		}
		}
		break;

	case ZSOCK_SOL_SOCKET:
		switch (optname) {
		case ZSOCK_SO_ERROR: {
			if (*optlen != sizeof(int)) {
				errno = EINVAL;
				return -1;
			}

			*(int *)optval = ctx->error_code;
			return 0;
		}

		case ZSOCK_SO_TYPE: {
			int type = NET_SOCK_STREAM;

			if (*optlen != sizeof(type)) {
				errno = EINVAL;
				return -1;
			}

			*(int *)optval = type;
			return 0;
		}

		case ZSOCK_SO_PROTOCOL: {
			int proto = NET_IPPROTO_QUIC;

			if (*optlen != sizeof(proto)) {
				errno = EINVAL;
				return -1;
			}

			*(int *)optval = proto;
			return 0;
		}

		case ZSOCK_SO_DOMAIN: {
			struct quic_endpoint *ep_tmp;

			if (*optlen != sizeof(int)) {
				errno = EINVAL;
				return -1;
			}

			/* Get domain from listen endpoint or first endpoint */
			if (ctx->listen != NULL) {
				*(int *)optval = ctx->listen->local_addr.ss_family;
				return 0;
			}

			/* For accepted connections, get family from first endpoint */
			ep_tmp = SYS_SLIST_PEEK_HEAD_CONTAINER(&ctx->endpoints, ep_tmp, node);
			if (ep_tmp != NULL) {
				*(int *)optval = ep_tmp->local_addr.ss_family;
				return 0;
			}

			errno = ENOTCONN;
			return -1;
		}

		break;
		}

	break;
	}

	errno = EINVAL;
	return -1;
}

static int quic_setsockopt_ctx(void *obj, int level, int optname,
			       const void *optval, net_socklen_t optlen)
{
	struct quic_context *ctx = obj;
	struct quic_endpoint *ep;
	int err;

	if (sys_slist_is_empty(&ctx->endpoints)) {
		err = -ENOTCONN;
		goto out;
	}

	/* Get the first endpoint. For server it's ctx->listen, for client it's the only one */
	if (ctx->listen != NULL) {
		ep = ctx->listen;
	} else {
		ep = SYS_SLIST_PEEK_HEAD_CONTAINER(&ctx->endpoints, ep, node);
		if (ep == NULL) {
			err = -ENOTCONN;
			goto out;
		}
	}

	if (level == ZSOCK_SOL_QUIC) {
		switch (optname) {
		case ZSOCK_QUIC_SO_CERT_CHAIN_ADD:
			if (optval == NULL || optlen != sizeof(sec_tag_t)) {
				err = -EINVAL;
				break;
			}

			err = quic_tls_add_cert_chain(&ep->crypto.tls,
						     *(const sec_tag_t *)optval);
			if (err == 0) {
				NET_DBG("[CO:%p/%d] Added intermediate cert tag=%d, "
					"chain depth=%zd",
					ctx, quic_get_by_conn(ctx),
					*(const sec_tag_t *)optval,
					ep->crypto.tls.cert_chain_count);
			}

			break;

		case ZSOCK_QUIC_SO_CERT_CHAIN_DEL:
			if (optlen > 0 && optlen != sizeof(sec_tag_t)) {
				err = -EINVAL;
				break;
			}

			if (optval == NULL && optlen > 0) {
				err = -EINVAL;
				break;
			}

			if (optlen == 0) {
				/* If optlen is 0, ignore optval and delete all certs */
				optval = NULL;
			}

			err = quic_tls_del_cert_chain(&ep->crypto.tls,
						     (const sec_tag_t *)optval);
			if (err == 0) {
				if (optval == NULL || optlen == 0) {
					NET_DBG("[CO:%p/%d] Deleted all intermediate certs, "
						"chain depth=%zd",
						ctx, quic_get_by_conn(ctx),
						ep->crypto.tls.cert_chain_count);
				} else {
					NET_DBG("[CO:%p/%d] Deleted intermediate cert tag=%d, "
						"chain depth=%zd",
						ctx, quic_get_by_conn(ctx),
						*(const sec_tag_t *)optval,
						ep->crypto.tls.cert_chain_count);
				}
			}

			break;

		case ZSOCK_QUIC_SO_SESSION_STATE:
			if (optval == NULL || optlen != sizeof(struct quic_session_state)) {
				err = -EINVAL;
				break;
			}

			err = quic_tls_set_session_state(&ep->crypto.tls, optval);
			break;

		case ZSOCK_QUIC_SO_APPLICATION_CLOSE_CODE: {
			uint64_t code;

			/* A listening socket has no connection to close */
			if (ctx->is_listening || optval == NULL || optlen != sizeof(code)) {
				err = -EINVAL;
				break;
			}

			/* The code has to fit a varint (RFC 9000 ch. 16) */
			memcpy(&code, optval, sizeof(code));
			if (code > QUIC_VARINT_MAX) {
				err = -EINVAL;
				break;
			}

			ctx->app_close_code = code;
			atomic_set_bit(&ctx->flags, QUIC_CONTEXT_APP_CLOSE);
			err = 0;
			break;
		}

		case ZSOCK_QUIC_SO_SESSION_TICKET_ENABLE:
			if (!ep->is_server || optval == NULL || optlen != sizeof(int)) {
				err = -EINVAL;
				break;
			}

			ep->crypto.tls.issue_session_tickets = *(const int *)optval != 0;
			err = 0;
			break;

		case ZSOCK_QUIC_SO_MAX_EARLY_DATA_SIZE:
			if (!ep->is_server || optval == NULL || optlen != sizeof(uint32_t)) {
				err = -EINVAL;
				break;
			}

			if (!IS_ENABLED(CONFIG_QUIC_0RTT) &&
			    *(const uint32_t *)optval > 0U) {
				err = -ENOTSUP;
				break;
			}

			ep->crypto.tls.max_early_data_size = *(const uint32_t *)optval;
			err = 0;
			break;

		default:
			err = -ENOPROTOOPT;
			break;
		}

		goto out;
	}

	if (level != ZSOCK_SOL_TLS) {
		NET_DBG("[CO:%p/%d] Passing %cetsockopt endpoint %d socket %d (%p) "
			"for level %d, optname %d",
			ctx, quic_get_by_conn(ctx), 's',
			quic_get_by_ep(ep), ep->sock, ep, level, optname);
		return zsock_setsockopt(ep->sock, level, optname,
					optval, optlen);
	}

	switch (optname) {
	case ZSOCK_TLS_SEC_TAG_LIST:
		err =  tls_opt_sec_tag_list_set(&ep->crypto.tls,
						optval, optlen);
		break;

	case ZSOCK_TLS_HOSTNAME:
		err = tls_opt_hostname_set(&ep->crypto.tls,
					   optval, optlen);
		break;

	case ZSOCK_TLS_CIPHERSUITE_LIST:
		err = tls_opt_ciphersuite_list_set(&ep->crypto.tls,
						   optval, optlen);
		break;

	case ZSOCK_TLS_PEER_VERIFY:
		err = tls_opt_peer_verify_set(&ep->crypto.tls,
					      optval, optlen);
		break;

	case ZSOCK_TLS_CERT_NOCOPY:
		err = tls_opt_cert_nocopy_set(&ep->crypto.tls,
					      optval, optlen);
		break;

	case ZSOCK_TLS_ALPN_LIST:
		err = tls_opt_alpn_list_set(&ep->crypto.tls,
					    optval, optlen);
		break;

	case ZSOCK_TLS_CERT_VERIFY_CALLBACK:
		err = tls_opt_cert_verify_callback_set(&ep->crypto.tls,
						       optval, optlen);
		break;

	default:
		/* Unknown or read-only option. */
		err = -ENOPROTOOPT;
		break;
	}

out:
	if (err < 0) {
		errno = -err;
		return -1;
	}

	return 0;
}

/*
 * Drain any peer-initiated streams that were received but never accepted via
 * zsock_accept(). Each such stream holds a reference to its parent context;
 * if these references are not released here, ctx->refcount will never reach
 * zero and the context leaks.
 *
 * stream->ep is cleared before the unref so that quic_stream_unref() does
 * not try to send MAX_STREAMS frames on a connection that is already closing.
 */
static void quic_ctx_drain_incoming_streams(struct quic_context *ctx)
{
	struct quic_stream *stream;

	while ((stream = k_fifo_get(&ctx->incoming.stream_q, K_NO_WAIT)) != NULL) {
		NET_DBG("[CO:%p/%d] Releasing unaccepted stream %" PRIu64,
			ctx, quic_get_by_conn(ctx), stream->id);
		stream->ep = NULL;
		quic_stream_unref(stream);
	}
}

/*
 * The application closes the socket of a context, so nothing is accepted on
 * it any more. Release the streams and the connections that were handed over
 * to it but not accepted yet: each holds a reference to a context. The flag is
 * set under contexts_lock, where a connection is handed over and a stream is
 * queued, so that either the hand-over or the queueing sees it or the
 * connection or stream is taken here. The connections taken are marked the
 * same way, as nobody accepts their streams either.
 */
static void quic_ctx_release_unaccepted(struct quic_context *ctx)
{
	struct quic_context *waiting[CONFIG_QUIC_MAX_CONTEXTS];
	size_t waiting_count = 0;

	k_mutex_lock(&contexts_lock, K_FOREVER);

	ctx->accept_closed = true;

	while (waiting_count < ARRAY_SIZE(waiting)) {
		waiting[waiting_count] = k_fifo_get(&ctx->pending.accept_q, K_NO_WAIT);
		if (waiting[waiting_count] == NULL) {
			break;
		}

		waiting[waiting_count]->accept_closed = true;
		waiting_count++;
	}

	k_mutex_unlock(&contexts_lock);

	quic_ctx_drain_incoming_streams(ctx);

	for (size_t i = 0; i < waiting_count; i++) {
		NET_DBG("[CO:%p/%d] Releasing connection that was not accepted",
			waiting[i], quic_get_by_conn(waiting[i]));
		quic_ctx_drain_incoming_streams(waiting[i]);
		quic_context_unref(waiting[i]);
	}
}

/* Release the streams of a connection that the application closed while they
 * waited for the ACKs of their data, and keep the streams it closes later
 * from waiting. Each holds a reference to the context, which would keep the
 * connection open until they are acknowledged. "A CONNECTION_CLOSE frame
 * causes all streams to immediately become closed" (RFC 9000 ch. 10.2), and an
 * application that needs its data delivered agrees on the end with the peer
 * before it closes the connection.
 */
static void quic_ctx_release_kept_streams(struct quic_context *ctx)
{
	struct quic_stream *stream;

	do {
		struct quic_stream *kept = NULL;

		k_mutex_lock(&streams_lock, K_FOREVER);

		ctx->app_closed = true;

		SYS_SLIST_FOR_EACH_CONTAINER(&ctx->streams, stream, node) {
			if (quic_stream_kept_end(stream)) {
				kept = stream;
				break;
			}
		}

		k_mutex_unlock(&streams_lock);

		stream = kept;
		if (stream != NULL) {
			NET_DBG("[ST:%p/%d] Releasing closed stream %" PRIu64
				" with the connection", stream, quic_get_by_stream(stream),
				stream->id);
			(void)quic_stream_unref(stream);
		}
	} while (stream != NULL);
}

/* Queue a stream the peer opened for accept(). Returns false when nothing is
 * accepted on the context any more; the stream is released then, as the
 * release of the queue would have done. Otherwise a stream queued after that
 * release would keep the context referenced for good.
 */
ZTESTABLE_STATIC bool quic_ctx_queue_incoming_stream(struct quic_context *ctx,
						     struct quic_stream *stream)
{
	bool queued = false;

	k_mutex_lock(&contexts_lock, K_FOREVER);

	if (!ctx->accept_closed) {
		k_fifo_put(&ctx->incoming.stream_q, stream);
		k_sem_give(&ctx->incoming.stream_sem);
		queued = true;
	}

	k_mutex_unlock(&contexts_lock);

	if (!queued) {
		NET_DBG("[CO:%p/%d] Releasing stream %" PRIu64 " that nobody accepts",
			ctx, quic_get_by_conn(ctx), stream->id);

		stream->ep = NULL;
		quic_stream_unref(stream);
	}

	return queued;
}

static int quic_ctx_close_vmeth(void *obj)
{
	struct quic_context *ctx = obj;

	if (!PART_OF_ARRAY(contexts, ctx)) {
		return -EINVAL;
	}

	NET_DBG("[CO:%p/%d] Releasing context directly (sock %d)", ctx,
		quic_get_by_conn(ctx), ctx->sock);

	(void)sock_obj_core_dealloc(ctx->sock);

	/*
	 * Clear ctx->sock before draining and before calling quic_context_unref
	 * so that the ref=0 path in quic_context_unref doesn't call zsock_close()
	 * on the same fd that's already being torn down by the outer zsock_close().
	 * Zephyr's zvfs_close() removes the fd from the table before calling
	 * the vtable close, so zvfs_get_fd_obj() inside quic_connection_close()
	 * would return NULL and silently skip the unref which would leak the
	 * context.
	 */
	ctx->sock = -1;

	quic_ctx_release_unaccepted(ctx);
	quic_ctx_release_kept_streams(ctx);

	quic_context_unref(ctx);

	quic_stats_update_connection_closed();

	return 0;
}

static bool quic_ctx_is_eof(struct quic_context *ctx)
{
	/* If there are no endpoints, we can consider the connection to be at EOF.
	 * This can happen if the connection was never established or if all
	 * endpoints were closed.
	 */
	return sys_slist_is_empty(&ctx->endpoints);
}

/* Tell whether quic_stream_open() can open a bidirectional stream within the
 * limit of the peer (RFC 9000 ch. 4.6), as it checks it. Before the transport
 * parameters of the peer are known, the limit is checked only once they are.
 */
static bool quic_ctx_can_open_bidi(struct quic_context *ctx)
{
	struct quic_endpoint *ep;
	bool can_open = false;

	if (ctx->is_listening || ctx->closed) {
		return false;
	}

	k_mutex_lock(&endpoints_lock, K_FOREVER);

	ep = SYS_SLIST_PEEK_HEAD_CONTAINER(&ctx->endpoints, ep, node);
	if (ep != NULL) {
		can_open = !ep->peer_params.parsed ||
			   *quic_stream_id_counter(ctx, QUIC_STREAM_BIDIRECTIONAL) <
				   ep->peer_params.max_streams_bidi;
	}

	k_mutex_unlock(&endpoints_lock);

	return can_open;
}

static int quic_conn_poll_prepare_ctx(struct quic_context *ctx,
				      struct zsock_pollfd *pfd,
				      struct k_poll_event **pev,
				      struct k_poll_event *pev_end)
{
	int ret = 0;

	if (pfd->events & ZSOCK_POLLIN) {
		/*
		 * Non-listening contexts need two poll events: one for the
		 * incoming stream FIFO (real stream arrival) and one for the
		 * stream semaphore (connection-close wakeup from
		 * quic_endpoint_notify_streams_closed).
		 */
		int needed = ctx->is_listening ? 1 : 2;

		if (*pev + needed > pev_end) {
			return -ENOMEM;
		}

		/* Wake on either an incoming stream or an incoming connection */
		if (ctx->is_listening) {
			(*pev)->obj = &ctx->pending.accept_q;
		} else {
			(*pev)->obj = &ctx->incoming.stream_q;
		}

		(*pev)->type = K_POLL_TYPE_FIFO_DATA_AVAILABLE;
		(*pev)->mode = K_POLL_MODE_NOTIFY_ONLY;
		(*pev)->state = K_POLL_STATE_NOT_READY;
		(*pev)++;

		/*
		 * For non-listening contexts also monitor the semaphore.
		 * quic_endpoint_notify_streams_closed() calls k_sem_give() on
		 * stream_sem when the peer sends CONNECTION_CLOSE, even when
		 * no new stream is queued.  Without this second event, poll()
		 * would not wake until the inactivity timer in upper layer
		 * fires.
		 */
		if (!ctx->is_listening) {
			(*pev)->obj = &ctx->incoming.stream_sem;
			(*pev)->type = K_POLL_TYPE_SEM_AVAILABLE;
			(*pev)->mode = K_POLL_MODE_NOTIFY_ONLY;
			(*pev)->state = K_POLL_STATE_NOT_READY;
			(*pev)++;
		}

		/* If there are already incoming streams queued, mark as ready
		 * immediately so the accept() call wakes up immediately.
		 */
		if (ctx->is_listening) {
			if (!k_fifo_is_empty(&ctx->pending.accept_q)) {
				ret = -EALREADY;
			}
		} else {
			if (!k_fifo_is_empty(&ctx->incoming.stream_q)) {
				ret = -EALREADY;
			} else if (k_sem_count_get(&ctx->incoming.stream_sem) > 0) {
				/* Connection already closed before poll() was called */
				ret = -EALREADY;
			}
		}
	}

	/* POLLOUT: a bidirectional stream can be opened. The signal is
	 * raised when the peer raises its limit, or the connection ends, and
	 * it is reset before the check so that a raise after it is seen.
	 */
	if (pfd->events & ZSOCK_POLLOUT) {
		if (*pev == pev_end) {
			return -ENOMEM;
		}

		k_poll_signal_reset(&ctx->stream_credit);

		(*pev)->obj = &ctx->stream_credit;
		(*pev)->type = K_POLL_TYPE_SIGNAL;
		(*pev)->mode = K_POLL_MODE_NOTIFY_ONLY;
		(*pev)->state = K_POLL_STATE_NOT_READY;
		(*pev)++;

		if (quic_ctx_can_open_bidi(ctx) || quic_ctx_is_eof(ctx) ||
		    (!ctx->is_listening && ctx->closed)) {
			ret = -EALREADY;
		}
	}

	return ret;
}

static int quic_conn_poll_update_ctx(struct quic_context *ctx,
				     struct zsock_pollfd *pfd,
				     struct k_poll_event **pev)
{
	if (pfd->events & ZSOCK_POLLIN) {
		bool fifo_ready = ((*pev)->state != K_POLL_STATE_NOT_READY &&
				   (*pev)->state != K_POLL_STATE_CANCELLED);
		(*pev)++;

		if (ctx->is_listening) {
			if (fifo_ready || quic_ctx_is_eof(ctx)) {
				pfd->revents |= ZSOCK_POLLIN;
			}
		} else {
			bool sem_ready = ((*pev)->state != K_POLL_STATE_NOT_READY &&
					  (*pev)->state != K_POLL_STATE_CANCELLED);
			(*pev)++;

			if (fifo_ready || quic_ctx_is_eof(ctx)) {
				pfd->revents |= ZSOCK_POLLIN;
			} else if (sem_ready && k_fifo_is_empty(&ctx->incoming.stream_q)) {
				/*
				 * Semaphore fired but FIFO is empty: peer sent
				 * CONNECTION_CLOSE. Set POLLHUP so upper layer can
				 * tear down the connection immediately via the existing
				 * POLLHUP handler, with no SO_ERROR probe needed.
				 */
				if (ctx->error_code == 0) {
					ctx->error_code = ECONNRESET;
				}

				pfd->revents |= ZSOCK_POLLHUP;
			}
		}
	}

	if (pfd->events & ZSOCK_POLLOUT) {
		if (quic_ctx_can_open_bidi(ctx)) {
			pfd->revents |= ZSOCK_POLLOUT;
		}

		(*pev)++;
	}

	/* Report POLLHUP when the connection has been closed: no endpoints
	 * remain, or the connection was closed while streams the peer opened
	 * are still waiting to be accepted. Those make the socket readable
	 * too, so the hang-up would otherwise not show until they are taken.
	 * This allows upper layers (e.g. the HTTP server) to immediately
	 * detect and clean up stale connections instead of waiting for an
	 * inactivity timer. POLLHUP is always reported regardless of the
	 * requested events, per POSIX semantics.
	 */
	if (quic_ctx_is_eof(ctx) || (!ctx->is_listening && ctx->closed)) {
		pfd->revents |= ZSOCK_POLLHUP;
	}

	return 0;
}

static int quic_ctx_poll_prepare_vmeth(void *obj, struct zvfs_pollfd *pfd,
			struct k_poll_event **pev, struct k_poll_event *pev_end)
{
	return quic_conn_poll_prepare_ctx(obj, pfd, pev, pev_end);
}

static int quic_ctx_poll_update_vmeth(void *obj, struct zvfs_pollfd *pfd,
			struct k_poll_event **pev)
{
	return quic_conn_poll_update_ctx(obj, pfd, pev);
}

static bool quic_stream_can_send(struct quic_stream *stream)
{
	struct quic_endpoint *ep = stream->ep;
	size_t tx_free;

	k_mutex_lock(&stream->tx_lock, K_FOREVER);
	tx_free = sizeof(stream->tx_buf.data) - stream->tx_buf.len;
	k_mutex_unlock(&stream->tx_lock);

	/* Check TX retransmit buffer space. We need meaningful space, not just 1 byte */
	if (tx_free < 64) {
		return false;
	}

	/* Check flow control window */
	if (ep == NULL || !ep->crypto.application.initialized) {
		return false;
	}

	/* Use signed comparison to guard against underflow if limits were
	 * ever violated, treat any negative headroom as zero (blocked).
	 */
	if (stream->bytes_sent >= stream->remote_max_data) {
		return false;
	}

	if (ep->tx_fc.bytes_sent >= ep->tx_fc.max_data) {
		return false;
	}

	return true;
}

static int quic_stream_poll_prepare(struct quic_stream *stream,
				    struct zsock_pollfd *pfd,
				    struct k_poll_event **pev,
				    struct k_poll_event *pev_end)
{
	int ret = 0;

	if (pfd->events & ZSOCK_POLLIN) {
		if (*pev == pev_end) {
			return -ENOMEM;
		}

		(*pev)->obj = &stream->recv.signal;
		(*pev)->type = K_POLL_TYPE_SIGNAL;
		(*pev)->mode = K_POLL_MODE_NOTIFY_ONLY;
		(*pev)->state = K_POLL_STATE_NOT_READY;
		(*pev)++;

		/* If there are already data pending, mark as ready immediately.
		 */
		if (stream->rx_buf.head != stream->rx_buf.tail ||
		    stream->rx_buf.fin_received) {
			ret = -EALREADY;
		}
	}

	if (pfd->events & ZSOCK_POLLOUT) {
		if (*pev == pev_end) {
			return -ENOMEM;
		}

		/* Reset the signal before polling as we only want to wake
		 * on NEW events, not stale signals from previous ACKs
		 */
		k_poll_signal_reset(&stream->send.signal);

		(*pev)->obj = &stream->send.signal;
		(*pev)->type = K_POLL_TYPE_SIGNAL;
		(*pev)->mode = K_POLL_MODE_NOTIFY_ONLY;
		(*pev)->state = K_POLL_STATE_NOT_READY;
		(*pev)++;

		/* A send on a stream that was reset fails at once */
		if (stream->tx_reset) {
			ret = -EALREADY;
		}

		NET_DBG("[%p] POLLOUT prepare: tx_free=%zu, can_send=%d",
			stream, sizeof(stream->tx_buf.data) - stream->tx_buf.len,
			quic_stream_can_send(stream));
	}

	return ret;
}

static bool quic_stream_is_eof(struct quic_stream *stream)
{
	if (stream->ep == NULL) {
		return true;
	}

	if (stream->rx_buf.head == stream->rx_buf.tail &&
	    stream->rx_buf.fin_received) {
		return true;
	}

	return false;
}

static int quic_stream_poll_update(struct quic_stream *stream,
				   struct zsock_pollfd *pfd,
				   struct k_poll_event **pev)
{
	if (pfd->events & ZSOCK_POLLIN) {
		if (((*pev)->state != K_POLL_STATE_NOT_READY &&
		     (*pev)->state != K_POLL_STATE_CANCELLED) ||
		    quic_stream_is_eof(stream)) {
			pfd->revents |= ZSOCK_POLLIN;
		}
		(*pev)++;
	}

	if (pfd->events & ZSOCK_POLLOUT) {
		bool can_send = quic_stream_can_send(stream);

		NET_DBG("[%p] POLLOUT update: state=%d, can_send=%d, tx_free=%zu",
			stream, (*pev)->state, can_send,
			sizeof(stream->tx_buf.data) - stream->tx_buf.len);

		/* Only report POLLOUT if we can actually send data.
		 * The signal being raised just means space became available at some
		 * point, but we need to verify current state. A stream that was
		 * reset is reported too, as a send on it does not block: it fails.
		 */
		if (can_send || stream->tx_reset) {
			pfd->revents |= ZSOCK_POLLOUT;
		}
		(*pev)++;
	}

	if (stream->ep == NULL) {
		pfd->revents |= ZSOCK_POLLHUP;
	}

	return 0;
}

static int quic_stream_poll_prepare_vmeth(void *obj, struct zvfs_pollfd *pfd,
			struct k_poll_event **pev, struct k_poll_event *pev_end)
{
	return quic_stream_poll_prepare(obj, pfd, pev, pev_end);
}

static int quic_stream_poll_update_vmeth(void *obj, struct zvfs_pollfd *pfd,
			struct k_poll_event **pev)
{
	return quic_stream_poll_update(obj, pfd, pev);
}

static int quic_ioctl_vmeth(void *obj, unsigned int request, va_list args)
{
	ARG_UNUSED(obj);
	ARG_UNUSED(args);

	switch (request) {
	case ZFD_IOCTL_SET_LOCK:
		return 0;

	default:
		errno = EOPNOTSUPP;
		return -1;
	}
}

/*
 * Get the endpoint of a stream for use by a socket call. stream->ep is
 * cleared under contexts_lock when the connection goes away, which can
 * happen in another thread at any time, and the endpoint is then released.
 * The endpoint is returned with a reference held so that it stays valid,
 * and must be given back with quic_endpoint_unref(). Returns NULL when the
 * stream has no endpoint any more.
 */
static struct quic_endpoint *quic_stream_endpoint_get(struct quic_stream *stream)
{
	struct quic_endpoint *ep;

	k_mutex_lock(&contexts_lock, K_FOREVER);

	ep = stream->ep;
	if (ep != NULL && !quic_endpoint_ref_unless_zero(ep)) {
		ep = NULL;
	}

	k_mutex_unlock(&contexts_lock);

	return ep;
}

static int quic_wait_for_application_send_ready(struct quic_endpoint *ep,
						enum quic_secret_level level)
{
	int ret;

	if (ep == NULL || level != QUIC_SECRET_LEVEL_APPLICATION ||
	    ep->crypto.application.initialized || ep->handshake.completed) {
		return 0;
	}

	ret = k_sem_take(&ep->handshake.sem, K_MSEC(ep->handshake.timeout_ms));
	if (ret != 0) {
		return -ETIMEDOUT;
	}

	/* Preserve the completion signal for any later waiters. */
	k_sem_give(&ep->handshake.sem);

	if (!ep->handshake.completed || !ep->crypto.application.initialized) {
		return -ENOTCONN;
	}

	return 0;
}

/**
 * Send a STREAM frame with the FIN bit set and zero payload.
 * This signals to the peer that we have finished sending on this stream.
 * RFC 9000 Section 19.8: STREAM frame with FIN bit = 1 and Length = 0.
 */
/*
 * Send the FIN of a stream. The connection can be torn down by another
 * thread at any time, which clears stream->ep, so the caller passes the
 * endpoint to use and keeps it valid for the duration of the call: either it
 * holds a reference from quic_stream_endpoint_get(), or it runs on behalf of
 * the endpoint.
 */
static int quic_send_stream_fin(struct quic_stream *stream, struct quic_endpoint *ep)
{
	uint8_t frame[32]; /* 1 type + max 8 stream_id + max 8 offset + max 2 len */
	enum quic_secret_level level;
	size_t frame_len = 0;
	uint64_t sent_pn;
	bool reset;
	int ret;

	/* RESET_STREAM fixed the final size already, and a FIN cannot change
	 * it (RFC 9000 ch. 4.5)
	 */
	k_mutex_lock(&stream->tx_lock, K_FOREVER);
	reset = stream->tx_reset;
	k_mutex_unlock(&stream->tx_lock);

	if (reset) {
		return -EPIPE;
	}

	/*
	 * STREAM frame type bits:
	 *   0x04 (OFF) = offset field present
	 *   0x02 (LEN) = length field present
	 *   0x01 (FIN) = final frame for this stream
	 */
	frame[frame_len++] = QUIC_FRAME_TYPE_STREAM_BASE | 0x04 | 0x02 | 0x01;

	/* Stream ID */
	ret = quic_put_len(&frame[frame_len], sizeof(frame) - frame_len, stream->id);
	if (ret != 0) {
		return -EINVAL;
	}
	frame_len += quic_get_varint_size(stream->id);

	/* Offset = bytes_sent (the final size of the stream) */
	ret = quic_put_len(&frame[frame_len], sizeof(frame) - frame_len, stream->bytes_sent);
	if (ret != 0) {
		return -EINVAL;
	}
	frame_len += quic_get_varint_size(stream->bytes_sent);

	/* Length = 0 (no data payload, FIN only) */
	ret = quic_put_len(&frame[frame_len], sizeof(frame) - frame_len, 0ULL);
	if (ret != 0) {
		return -EINVAL;
	}
	frame_len += quic_get_varint_size(0ULL);

	level = quic_stream_send_level(ep);
	ret = quic_wait_for_application_send_ready(ep, level);
	if (ret < 0) {
		return ret;
	}

	ret = quic_send_packet_with_pn(ep, level, frame, frame_len, &sent_pn);
	if (ret < 0) {
		NET_DBG("[ST:%p/%d] Failed to send FIN for stream %" PRIu64 " : %d",
			stream, quic_get_by_stream(stream), stream->id, ret);
		return ret;
	}

	/* Annotate the packet for loss recovery / retransmission tracking */
	quic_annotate_sent_stream(ep, level, sent_pn,
				  stream->id, stream->bytes_sent,
				  0 /* data_len */, true /* stream_fin */);

	k_mutex_lock(&stream->tx_lock, K_FOREVER);
	stream->tx_fin_sent = true;
	k_mutex_unlock(&stream->tx_lock);

#if defined(CONFIG_NET_TEST)
	quic_test_fin_stream_id = stream->id;
#endif

	NET_DBG("[ST:%p/%d] Sent FIN for stream %" PRIu64 " at offset %" PRIu64,
		stream, quic_get_by_stream(stream), stream->id, stream->bytes_sent);

	return 0;
}

static uint64_t quic_stream_remote_tx_limit(const struct quic_endpoint *ep, uint64_t stream_id)
{
	bool local_initiator = (stream_id & 0x01U) == (ep->is_server ? 0x01U : 0x00U);
	bool bidirectional = (stream_id & 0x02U) == 0U;

	if (!bidirectional) {
		return local_initiator ? ep->peer_params.initial_max_stream_data_uni : 0U;
	}

	return local_initiator ?
		ep->peer_params.initial_max_stream_data_bidi_remote :
		ep->peer_params.initial_max_stream_data_bidi_local;
}

static ssize_t quic_stream_replay_pending_data(struct quic_stream *stream)
{
	struct quic_endpoint *ep = stream->ep;
	struct quic_stream_tx_buffer *tx = &stream->tx_buf;
	enum quic_secret_level level;
	size_t stream_window;
	size_t conn_window;
	size_t available_window;
	size_t max_payload_size;
	size_t queued_len;
	size_t source_offset;
	size_t to_send;
	uint64_t this_offset;
	uint64_t sent_pn;
	uint8_t frame[CONFIG_QUIC_TX_BUFFER_SIZE];
	size_t frame_len = 0;
	int state;
	int ret;

	if (ep == NULL) {
		return -ENOTCONN;
	}

	level = quic_stream_send_level(ep);
	state = quic_stream_get_state(stream);
	if (state == STATE_RESET_SENT || state == STATE_DATA_READ) {
		return -EPIPE;
	}

	/* No data is replayed on a stream that RESET_STREAM ended */
	k_mutex_lock(&stream->tx_lock, K_FOREVER);
	if (stream->tx_reset) {
		k_mutex_unlock(&stream->tx_lock);
		return -EPIPE;
	}
	k_mutex_unlock(&stream->tx_lock);

	if (stream->bytes_sent < tx->base_offset ||
	    stream->bytes_sent > tx->base_offset + tx->len) {
		return -EINVAL;
	}

	queued_len = tx->len - (size_t)(stream->bytes_sent - tx->base_offset);
	if (stream->bytes_sent >= stream->remote_max_data) {
		stream_window = 0;
	} else {
		stream_window = stream->remote_max_data - stream->bytes_sent;
	}

	if (ep->tx_fc.bytes_sent >= ep->tx_fc.max_data) {
		conn_window = 0;
	} else {
		conn_window = ep->tx_fc.max_data - ep->tx_fc.bytes_sent;
	}

	available_window = MIN(stream_window, conn_window);
	if (available_window == 0U) {
		if (stream_window == 0U) {
			quic_send_stream_data_blocked(ep, stream);
		}

		if (conn_window == 0U) {
			quic_send_data_blocked(ep);
		}

		return -EAGAIN;
	}

	/* Without a free sent-packet slot the packet could not be tracked,
	 * and its stream data would never be released from the TX buffer
	 * once acknowledged. Back off until an acknowledgment frees a slot.
	 */
	if (!quic_recovery_tx_slot_available(ep, level)) {
		return -EAGAIN;
	}

	max_payload_size = MIN(sizeof(frame), ep->max_tx_payload_size);

	{
		size_t quic_overhead = 1 + ep->my_cid_len + 4 + QUIC_AEAD_TAG_LEN;
		size_t stream_hdr = 1 + quic_get_varint_size(stream->id) +
				    quic_get_varint_size(stream->bytes_sent) + 2;

		if (max_payload_size > quic_overhead + stream_hdr) {
			max_payload_size -= quic_overhead + stream_hdr;
		} else {
			max_payload_size = 0U;
		}
	}

	to_send = MIN(queued_len, available_window);
	to_send = MIN(to_send, max_payload_size);
	if (to_send == 0U) {
		return -EAGAIN;
	}

	this_offset = stream->bytes_sent;
	source_offset = (size_t)(stream->bytes_sent - tx->base_offset);

	frame[frame_len++] = QUIC_FRAME_TYPE_STREAM_BASE | 0x04 | 0x02;

	ret = quic_put_len(&frame[frame_len], sizeof(frame) - frame_len, stream->id);
	if (ret != 0) {
		return -EINVAL;
	}

	frame_len += quic_get_varint_size(stream->id);

	ret = quic_put_len(&frame[frame_len], sizeof(frame) - frame_len, stream->bytes_sent);
	if (ret != 0) {
		return -EINVAL;
	}

	frame_len += quic_get_varint_size(stream->bytes_sent);

	ret = quic_put_len(&frame[frame_len], sizeof(frame) - frame_len, to_send);
	if (ret != 0) {
		return -EINVAL;
	}

	frame_len += quic_get_varint_size(to_send);

	if (frame_len + to_send > sizeof(frame)) {
		return -ENOBUFS;
	}

	memcpy(&frame[frame_len], &tx->data[source_offset], to_send);
	frame_len += to_send;

	ret = quic_send_packet_with_pn(ep, level, frame, frame_len, &sent_pn);
	if (ret < 0) {
		return ret;
	}

	/* A reset counted the data in its final size already */
	k_mutex_lock(&stream->tx_lock, K_FOREVER);
	if (!stream->tx_reset) {
		stream->bytes_sent += to_send;
		ep->tx_fc.bytes_sent += to_send;
	}
	k_mutex_unlock(&stream->tx_lock);

	quic_annotate_sent_stream(ep, level, sent_pn, stream->id, this_offset,
				  (uint16_t)to_send, false);

	return (ssize_t)to_send;
}

int quic_prepare_rejected_early_data_replay(struct quic_endpoint *ep)
{
	struct quic_context *ctx = quic_find_context(ep);
	struct quic_stream *stream, *tmp;
	int ret = 0;

	if (!IS_ENABLED(CONFIG_QUIC_0RTT)) {
		return 0;
	}

	if (ctx == NULL) {
		return -ENOENT;
	}

	/* The stream list is changed under streams_lock */
	k_mutex_lock(&contexts_lock, K_FOREVER);
	k_mutex_lock(&streams_lock, K_FOREVER);

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&ctx->streams, stream, tmp, node) {
		uint64_t outstanding;

		if (stream->ep != ep) {
			continue;
		}

		stream->remote_max_data = quic_stream_remote_tx_limit(ep, stream->id);

		if (stream->bytes_sent <= stream->bytes_acked) {
			continue;
		}

		outstanding = stream->bytes_sent - stream->bytes_acked;
		if (outstanding > ep->tx_fc.bytes_sent) {
			ret = -EOVERFLOW;
			break;
		}

		ep->tx_fc.bytes_sent -= outstanding;
		stream->bytes_sent = stream->bytes_acked;
	}

	k_mutex_unlock(&streams_lock);
	k_mutex_unlock(&contexts_lock);

	return ret;
}

static int quic_stream_replay_rejected_early_data(struct quic_stream *stream,
						  struct quic_endpoint *ep)
{
	int ret = 0;

	while (stream->bytes_sent < stream->tx_buf.base_offset + stream->tx_buf.len) {
		ret = quic_stream_replay_pending_data(stream);
		if (ret == -EAGAIN || ret == -EPIPE) {
			break;
		}

		if (ret < 0) {
			return ret;
		}
	}

	/* A reset stream has nothing left to replay and gets no FIN.
	 * It is skipped, so that it does not hold up the streams after
	 * it.
	 */
	if (ret == -EPIPE) {
		stream->replay_fin_pending = false;
		return 0;
	}

	if (!stream->replay_fin_pending ||
	    stream->bytes_sent != stream->tx_buf.base_offset + stream->tx_buf.len) {
		return 0;
	}

	ret = quic_send_stream_fin(stream, ep);
	if (ret == -EAGAIN) {
		return 0;
	}

	if (ret < 0 && ret != -EPIPE) {
		return ret;
	}

	stream->replay_fin_pending = false;

	return 0;
}

static struct quic_stream *quic_replay_snapshot[ARRAY_SIZE(streams)];
static K_MUTEX_DEFINE(quic_replay_lock);

int quic_replay_rejected_early_data(struct quic_endpoint *ep)
{
	struct quic_context *ctx = quic_find_context(ep);
	struct quic_stream *stream, *tmp;
	size_t count = 0;
	int ret = 0;

	if (!IS_ENABLED(CONFIG_QUIC_0RTT)) {
		return 0;
	}

	if (ctx == NULL) {
		return -ENOENT;
	}

	k_mutex_lock(&quic_replay_lock, K_FOREVER);

	/* The stream list is changed under streams_lock, but sending takes
	 * other locks, so the streams are sent on with the list unlocked.
	 * Each one is held with a reference meanwhile, so that its slot is
	 * not reused.
	 */
	k_mutex_lock(&contexts_lock, K_FOREVER);
	k_mutex_lock(&streams_lock, K_FOREVER);

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&ctx->streams, stream, tmp, node) {
		if (count >= ARRAY_SIZE(quic_replay_snapshot)) {
			break;
		}

		if (stream->ep != ep || !quic_stream_ref_if_used(stream)) {
			continue;
		}

		quic_replay_snapshot[count++] = stream;
	}

	k_mutex_unlock(&streams_lock);
	k_mutex_unlock(&contexts_lock);

	for (size_t i = 0; i < count; i++) {
		if (ret == 0) {
			ret = quic_stream_replay_rejected_early_data(quic_replay_snapshot[i], ep);
		}

		(void)quic_stream_unref(quic_replay_snapshot[i]);
	}

	k_mutex_unlock(&quic_replay_lock);

	return ret;
}

static ssize_t quic_stream_send(struct quic_stream *stream, const uint8_t *buf,
				size_t buf_len, int32_t timeout)
{
	struct quic_endpoint *ep;
	enum quic_secret_level level;
	size_t stream_window;
	size_t conn_window;
	size_t available_window;
	struct quic_stream_tx_buffer *tx;
	size_t tx_free;
	uint64_t this_offset;
	size_t to_send;
	uint8_t frame[CONFIG_QUIC_TX_BUFFER_SIZE];
	size_t max_payload_size;
	size_t frame_len = 0;
	uint8_t frame_type;
	uint64_t sent_pn;
	int state;
	int ret;

	ARG_UNUSED(timeout);

	ep = stream->ep;
	level = quic_stream_send_level(ep);
	ret = quic_wait_for_application_send_ready(ep, level);
	if (ret < 0) {
		return ret;
	}

	/* Check if stream has a valid endpoint with crypto context */
	if (ep == NULL) {
		NET_DBG("[ST:%p/%d] No endpoint with crypto context",
			stream, quic_get_by_stream(stream));
		return -ENOTCONN;
	}

	/* A unidirectional stream of the peer has no sending part on our
	 * side, and the peer would take any STREAM frame on it as a
	 * connection error (RFC 9000 ch. 19.8).
	 */
	if (quic_stream_id_is_receive_only(ep, stream->id)) {
		NET_DBG("[ST:%p/%d] Stream %" PRIu64 " is receive-only", stream,
			quic_get_by_stream(stream), stream->id);
		return -EPIPE;
	}

	/* Check if the stream is in a state that allows sending */
	state = quic_stream_get_state(stream);
	if (state == STATE_RESET_SENT || state == STATE_DATA_READ) {
		NET_DBG("[ST:%p/%d] Wrong state %d for sending", stream,
			quic_get_by_stream(stream), state);
		return -EPIPE;
	}

	/* A stream that RESET_STREAM ended fails before flow control is
	 * looked at. A full window would return EAGAIN for good, while poll()
	 * reports the stream as writable. The check under tx_lock below is
	 * the one that keeps data past the final size from being sent.
	 */
	k_mutex_lock(&stream->tx_lock, K_FOREVER);
	ret = stream->tx_reset ? -EPIPE : 0;
	k_mutex_unlock(&stream->tx_lock);

	if (ret < 0) {
		return ret;
	}

	/* Handle QUIC Flow Control.
	 * We cannot send more data than the peer's MAX_STREAM_DATA limit
	 * or the connection-level MAX_DATA limit.
	 * Guard against unsigned underflow if limits are somehow breached.
	 */
	if (stream->bytes_sent >= stream->remote_max_data) {
		stream_window = 0;
	} else {
		stream_window = stream->remote_max_data - stream->bytes_sent;
	}

	if (ep->tx_fc.bytes_sent >= ep->tx_fc.max_data) {
		conn_window = 0;
	} else {
		conn_window = ep->tx_fc.max_data - ep->tx_fc.bytes_sent;
	}

	available_window = MIN(stream_window, conn_window);

	if (available_window == 0) {
		/* Window is full, send blocked frame to request more credit */
		if (stream_window == 0) {
			quic_send_stream_data_blocked(ep, stream);
		}

		if (conn_window == 0) {
			quic_send_data_blocked(ep);
		}

		NET_DBG("[ST:%p/%d] Window is full (stream=%zu, conn=%zu)",
			stream, quic_get_by_stream(stream), stream_window, conn_window);
		return -EAGAIN;
	}

	/* Without a free sent-packet slot the packet could not be tracked,
	 * and its stream data would never be released from the TX buffer
	 * once acknowledged. Back off until an acknowledgment frees a slot;
	 * the ACK processing raises the send signal so poll() wakes up.
	 */
	if (!quic_recovery_tx_slot_available(ep, level)) {
		NET_DBG("[ST:%p/%d] Sent packet history full on stream %" PRIu64,
			stream, quic_get_by_stream(stream), stream->id);
		return -EAGAIN;
	}

	max_payload_size = MIN(sizeof(frame), ep->max_tx_payload_size);

	/* Subtract QUIC packet-level overhead from max_payload_size.
	 * max_tx_payload_size is the max UDP payload (MTU - IP - UDP headers),
	 * but the QUIC packet adds:
	 *   - Short header: 1 (first byte) + my_cid_len + 4 (max PN length)
	 *   - AEAD authentication tag: 16 bytes
	 * Additionally, the STREAM frame has its own header:
	 *   - 1 (frame type) + varint(stream_id) + varint(offset) + varint(len)
	 */
	{
		size_t quic_overhead = 1 + ep->my_cid_len + 4 + QUIC_AEAD_TAG_LEN;
		size_t stream_hdr = 1 + quic_get_varint_size(stream->id) +
				    quic_get_varint_size(stream->bytes_sent);

		/* Reserve space for the length varint too (estimate 2 bytes) */
		stream_hdr += 2;

		if (max_payload_size > quic_overhead + stream_hdr) {
			max_payload_size -= quic_overhead + stream_hdr;
		} else {
			max_payload_size = 0;
		}
	}

	/* Limit to what fits in frame buffer */
	to_send = MIN(buf_len, available_window);
	to_send = MIN(to_send, max_payload_size);

	/* Also limit by TX retransmit buffer space */
	k_mutex_lock(&stream->tx_lock, K_FOREVER);

	/* No data is sent at or beyond the final size of a RESET_STREAM
	 * (RFC 9000 ch. 4.5)
	 */
	if (stream->tx_reset) {
		k_mutex_unlock(&stream->tx_lock);
		return -EPIPE;
	}

	tx = &stream->tx_buf;
	tx_free = sizeof(tx->data) - tx->len;

	if (tx_free == 0) {
		k_mutex_unlock(&stream->tx_lock);
		NET_DBG("[ST:%p/%d] TX retransmit buffer full on stream %" PRIu64,
			stream, quic_get_by_stream(stream), stream->id);
		return -EAGAIN;
	}

	if (to_send > tx_free) {
		to_send = tx_free;
	}

	this_offset = stream->bytes_sent;
	k_mutex_unlock(&stream->tx_lock);

	if (to_send == 0) {
		return -EAGAIN;
	}

	if (to_send != buf_len) {
		NET_DBG("[ST:%p/%d] Limiting send from %zd to %zd bytes due to flow control/buffer",
			stream, quic_get_by_stream(stream), buf_len, to_send);
	} else {
		NET_DBG("[ST:%p/%d] Sending %zd bytes on stream %" PRIu64, stream,
			quic_get_by_stream(stream), to_send, stream->id);
	}

	/* Build STREAM frame:
	 * Type: 0x08 base + 0x04 (offset present) + 0x02 (length present)
	 * We always include offset and length for simplicity.
	 */
	frame_type = QUIC_FRAME_TYPE_STREAM_BASE | 0x04 | 0x02;
	frame[frame_len++] = frame_type;

	/* Stream ID (variable-length integer) */
	ret = quic_put_len(&frame[frame_len], sizeof(frame) - frame_len, stream->id);
	if (ret != 0) {
		return -EINVAL;
	}

	frame_len += quic_get_varint_size(stream->id);

	/* Offset (variable-length integer) */
	ret = quic_put_len(&frame[frame_len], sizeof(frame) - frame_len, stream->bytes_sent);
	if (ret != 0) {
		return -EINVAL;
	}

	frame_len += quic_get_varint_size(stream->bytes_sent);

	/* Length (variable-length integer) */
	ret = quic_put_len(&frame[frame_len], sizeof(frame) - frame_len, to_send);
	if (ret != 0) {
		return -EINVAL;
	}

	frame_len += quic_get_varint_size(to_send);

	/* Data */
	if (frame_len + to_send > sizeof(frame)) {
		return -ENOBUFS;
	}

	memcpy(&frame[frame_len], buf, to_send);
	frame_len += to_send;

	/* Copy into retransmit buffer before sending. If the send fails the
	 * data stays here for PTO / loss detection retransmission. A reset
	 * takes its final size from the end of this buffer, so data is not
	 * queued once the stream is reset.
	 */
	k_mutex_lock(&stream->tx_lock, K_FOREVER);
	if (stream->tx_reset) {
		k_mutex_unlock(&stream->tx_lock);
		return -EPIPE;
	}

	memcpy(&tx->data[tx->len], buf, to_send);
	tx->len += to_send;
	k_mutex_unlock(&stream->tx_lock);

	/* Send the packet */
	ret = quic_send_packet_with_pn(ep, level, frame, frame_len, &sent_pn);
	if (ret < 0) {
		/* Roll back TX buffer on send failure. Data that a reset
		 * has counted in its final size stays in the buffer, and the
		 * reset counted it as sent already.
		 */
		k_mutex_lock(&stream->tx_lock, K_FOREVER);
		if (!stream->tx_reset && stream->bytes_sent == this_offset) {
			size_t buf_off = (size_t)(this_offset - tx->base_offset);

			if (buf_off < tx->len && buf_off + to_send <= tx->len) {
				if (buf_off + to_send < tx->len) {
					memmove(&tx->data[buf_off],
						&tx->data[buf_off + to_send],
						tx->len - buf_off - to_send);
				}
				tx->len -= to_send;
			}
		}
		k_mutex_unlock(&stream->tx_lock);

		NET_DBG("[ST:%p/%d] Failed to send STREAM frame: %d",
			stream, quic_get_by_stream(stream), ret);
		return ret;
	}

	/* Update flow control tracking, unless a reset counted the data in
	 * its final size already
	 */
	k_mutex_lock(&stream->tx_lock, K_FOREVER);
	if (!stream->tx_reset) {
		stream->bytes_sent += to_send;
		ep->tx_fc.bytes_sent += to_send;
	}
	k_mutex_unlock(&stream->tx_lock);

	/* Annotate the sent_pkt ring-buffer entry with stream frame info
	 * so loss detection knows what to retransmit.
	 */
	quic_annotate_sent_stream(ep, level, sent_pn,
				  stream->id, this_offset,
				  (uint16_t)to_send, false);

	NET_DBG("[ST:%p/%d] Sent %zd bytes, stream total=%" PRIu64 ", conn total=%" PRIu64,
		stream, quic_get_by_stream(stream), to_send, stream->bytes_sent,
		ep->tx_fc.bytes_sent);

	return (ssize_t)to_send;
}

ZTESTABLE_STATIC int quic_stream_recv(struct quic_stream *stream, uint8_t *buf,
				      size_t buf_len, int32_t timeout)
{
	struct quic_stream_rx_buffer *rx = &stream->rx_buf;
	struct quic_endpoint *ep;
	k_timeout_t tout;
	size_t available;
	size_t to_copy;
	int threshold;
	int ret;
	bool buffer_empty = false;

	if (timeout == SYS_FOREVER_MS) {
		tout = K_FOREVER;
	} else if (timeout == 0) {
		tout = K_NO_WAIT;
	} else {
		tout = K_MSEC(timeout);
	}

	k_mutex_lock(&stream->cond.data_available, K_FOREVER);

	/* A unidirectional stream of our own has no receiving part, so
	 * nothing ever arrives on it. Report the end of the stream at once,
	 * as for a receiving part that is shut down, instead of waiting until
	 * the connection is closed.
	 */
	if (stream->ep != NULL && quic_stream_id_is_send_only(stream->ep, stream->id)) {
		ret = 0;
		goto out;
	}

	/* Wait for data if buffer is empty */
	while (rx->head == rx->tail && !rx->fin_received) {
		/* Check if connection was closed */
		if (stream->ep == NULL) {
			ret = -ECONNRESET;
			goto out;
		}

		if (K_TIMEOUT_EQ(tout, K_NO_WAIT)) {
			ret = -EAGAIN;
			goto out;
		}

		NET_DBG("[ST:%p/%d] Waiting data, buf len %zd bytes",
			stream, quic_get_by_stream(stream), buf_len);

		ret = k_condvar_wait(&stream->cond.recv, &stream->cond.data_available,
				     tout);
		if (ret == -EAGAIN) {
			ret = -ETIMEDOUT;
			goto out;
		}

		/* Check again after waking up */
		if (stream->ep == NULL) {
			ret = -ECONNRESET;
			goto out;
		}
	}

	/* End of data: what the peer sent is read. A stream the peer reset
	 * is reported as an error once the data received before the reset
	 * is read, so that it is not taken for a complete one (RFC 9000
	 * ch. 3.2, the reset is read).
	 */
	if (quic_stream_is_eof(stream)) {
		ret = atomic_get(&stream->peer_reset_received) != 0 ? -ECONNRESET : 0;
		goto out;
	}

	/* Copy data to user buffer */
	available = rx->tail - rx->head;
	to_copy = MIN(available, buf_len);

	memcpy(buf, &rx->data[rx->head], to_copy);
	rx->head += to_copy;
	rx->read_offset += to_copy;
	stream->rx_credited += to_copy;

	/* Compact buffer if needed */
	if (rx->head == rx->tail) {
		rx->head = 0;
		rx->tail = 0;
		buffer_empty = true;

		/* Buffer is now empty, reset the poll signal so poll()
		 * doesn't immediately return POLLIN when there's no data.
		 */
		k_poll_signal_reset(&stream->recv.signal);
	} else if (rx->head > rx->size / 2) {
		/* Shift remaining data to beginning */
		memmove(rx->data, &rx->data[rx->head], rx->tail - rx->head);
		rx->tail -= rx->head;
		rx->head = 0;
	}

	/* Remember endpoint while the mutex is still held.
	 * The quic_endpoint_notify_streams_closed() can set stream->ep = NULL from
	 * another thread at any point after we release the mutex. We must not
	 * dereference stream->ep after the unlock without checking.
	 */
	ep = stream->ep;

	k_mutex_unlock(&stream->cond.data_available);

	NET_DBG("[ST:%p/%d] Received %zd bytes", stream, quic_get_by_stream(stream), to_copy);

	/* Update flow control: increase window and mark for sending update */
	stream->local_max_data += to_copy;

	/* Update at desired number of bytes consumed */
	threshold = (int)(stream->local_max_data_sent /
			  (100 / CONFIG_QUIC_STREAM_RX_WINDOW_UPDATE_THRESHOLD));

	if (stream->local_max_data > (stream->local_max_data_sent + threshold)) {
		/* Send update when we've consumed enough data */
		NET_DBG("[ST:%p/%d] Update stream window (threshold %d)", stream,
			quic_get_by_stream(stream), threshold);
		NET_DBG("[ST:%p/%d] Stream local_max_data=%" PRIu64
			", local_max_data_sent=%" PRIu64,
			stream, quic_get_by_stream(stream), stream->local_max_data,
			stream->local_max_data_sent);

		if (ep != NULL) {
			quic_send_max_stream_data(ep, stream);
		}

	} else if (buffer_empty &&
		   stream->local_max_data > stream->local_max_data_sent) {
		/* Buffer is empty and we have window credit not yet advertised.
		 * The peer may be blocked at the flow control limit. Send update
		 * to prevent deadlock, but only if the unadvertised credit is
		 * meaningful (more than half the RX buffer size).
		 */
		uint64_t unadvertised = stream->local_max_data -
					stream->local_max_data_sent;
		if (unadvertised > rx->size / 2) {
			NET_DBG("[ST:%p/%d] Buffer empty, unadvertised=%" PRIu64
				", sending window update",
				stream, quic_get_by_stream(stream), unadvertised);

			if (ep != NULL) {
				quic_send_max_stream_data(ep, stream);
			}
		}
	}

	/* Also advance connection-level flow control window, which the
	 * receive thread grows too when a stream is reset.
	 */
	if (ep != NULL) {
		k_spinlock_key_t key = k_spin_lock(&ep->rx_fc.lock);
		bool over_threshold;
		bool update;
		uint64_t max_data;
		uint64_t max_data_sent;
		uint64_t conn_threshold;

		ep->rx_fc.max_data += to_copy;
		max_data = ep->rx_fc.max_data;
		max_data_sent = ep->rx_fc.max_data_sent;

		conn_threshold = max_data_sent /
				 (uint64_t)(100 / CONFIG_QUIC_STREAM_RX_WINDOW_UPDATE_THRESHOLD);

		over_threshold = max_data > (max_data_sent + conn_threshold);
		update = over_threshold ||
			 (buffer_empty && max_data > max_data_sent &&
			  (max_data - max_data_sent) > rx->size / 2);

		if (update) {
			ep->rx_fc.max_data_sent = max_data;
		}

		k_spin_unlock(&ep->rx_fc.lock, key);

		/* Logged and sent with the window lock released */
		if (update) {
			NET_DBG("[EP:%p/%d] Update conn window%s: max_data=%" PRIu64
				" sent=%" PRIu64,
				ep, quic_get_by_ep(ep), over_threshold ? "" : " (buffer empty)",
				max_data, max_data_sent);
			quic_send_max_data(ep);
		}
	}

	return to_copy;

out:
	k_mutex_unlock(&stream->cond.data_available);

	if (ret < 0) {
		errno = -ret;
		return -1;
	}

	return ret;
}

static ssize_t quic_stream_read_vmeth(void *obj, void *buffer, size_t count)
{
	ssize_t ret;

	ret = quic_stream_recv(obj, buffer, count, SYS_FOREVER_MS);
	if (ret < 0) {
		errno = -ret;
		ret = -1;
	}

	return ret;
}

static ssize_t quic_stream_write_vmeth(void *obj, const void *buffer, size_t count)
{
	ssize_t ret;

	ret = quic_stream_send(obj, buffer, count, SYS_FOREVER_MS);
	if (ret < 0) {
		errno = -ret;
		ret = -1;
	}

	return ret;
}

static void quic_stream_flush_queue(struct quic_stream *stream)
{
	/* Wake reader if it was sleeping */
	(void)k_condvar_signal(&stream->cond.recv);
	(void)k_mutex_unlock(&stream->cond.data_available);
}

static int quic_stream_accept(struct quic_context *ctx, k_timeout_t timeout,
			      struct quic_stream **new_stream)
{
	struct quic_stream *stream;
	int fd;
	int ret;

	/* Wait for an incoming stream to be queued by handle_stream_frame.
	 * Don't pre-allocate a stream, let the packet handler create it
	 * when actual traffic arrives. This avoids consuming stream slots
	 * for idle listeners.
	 */
	ret = k_sem_take(&ctx->incoming.stream_sem, timeout);
	if (ret < 0) {
		return ret;
	}

	/* Get the stream from the incoming queue */
	stream = k_fifo_get(&ctx->incoming.stream_q, K_NO_WAIT);
	if (stream == NULL) {
		/* Semaphore was signaled but no stream in queue, this should not happen */
		NET_DBG("Stream semaphore signaled but queue empty");
		return -EAGAIN;
	}

	/* Create file descriptor for the stream */
	fd = zvfs_reserve_fd();
	if (fd < 0) {
		quic_stream_unref(stream);
		return -ENOSPC;
	}

	zvfs_finalize_typed_fd(fd, stream,
			       (const struct fd_op_vtable *)&quic_stream_fd_op_vtable,
			       ZVFS_MODE_IFSOCK);

	stream->sock = fd;
	*new_stream = stream;

	if (stream->rx_buf.head != stream->rx_buf.tail || stream->rx_buf.fin_received) {
		k_poll_signal_raise(&stream->recv.signal, 0);
	}

	NET_DBG("[CO:%p/%d] Accepted stream %" PRIu64 " on fd %d",
		ctx, quic_get_by_conn(ctx), stream->id, fd);

	return fd;
}

/**
 * Accept a fully-established connection from the listening context's
 * pending.accept_q. Returns the new connection fd, or <0 on error.
 */
static int quic_connection_accept(struct quic_context *listen_ctx,
				  k_timeout_t timeout,
				  struct quic_context **new_ctx_out)
{
	struct quic_context *child_ctx;
	int fd;
	int ret;

	ret = k_sem_take(&listen_ctx->pending.accept_sem, timeout);
	if (ret < 0) {
		return ret;   /* -EAGAIN on K_NO_WAIT, -ETIMEDOUT otherwise */
	}

	child_ctx = k_fifo_get(&listen_ctx->pending.accept_q, K_NO_WAIT);
	if (child_ctx == NULL) {
		/* Semaphore was given but queue is empty, shouldn't happen */
		NET_DBG("Connection semaphore signalled but queue empty");
		return -EAGAIN;
	}

	fd = zvfs_reserve_fd();
	if (fd < 0) {
		/* Streams moved to the connection before it was accepted hold
		 * references to it, so release them with the connection.
		 */
		quic_ctx_release_unaccepted(child_ctx);
		quic_context_unref(child_ctx);
		return -ENOSPC;
	}

	zvfs_finalize_typed_fd(fd, child_ctx,
			       (const struct fd_op_vtable *)&quic_ctx_fd_op_vtable,
			       ZVFS_MODE_IFSOCK);

	child_ctx->sock = fd;
	*new_ctx_out = child_ctx;

	quic_stats_update_connection_opened();

	NET_DBG("[CO:%p/%d] Accepted connection context %p/%d on fd %d",
		listen_ctx, quic_get_by_conn(listen_ctx),
		child_ctx, quic_get_by_conn(child_ctx), fd);

	return fd;
}

static int quic_accept_ctx(void *obj, struct net_sockaddr *addr,
			   net_socklen_t *addrlen)
{
	struct quic_context *ctx = obj;
	k_timeout_t timeout = K_FOREVER;
	struct quic_context *new_ctx = NULL;
	struct quic_stream *new_stream = NULL;
	int ret, fd;

	/*
	 * Prefer connection-level accept over stream-level accept.
	 * If a fully-established connection is waiting in pending.accept_q,
	 * return a connection socket (quic_ctx_fd_op_vtable).
	 * Otherwise fall through to the stream accept path.
	 */
	if (!k_fifo_is_empty(&ctx->pending.accept_q)) {
		fd = quic_connection_accept(ctx, timeout, &new_ctx);
		if (fd < 0) {
			errno = -fd;
			return -1;
		}

		if (addr != NULL && addrlen != NULL && new_ctx != NULL) {
			struct quic_endpoint *ep =
				SYS_SLIST_PEEK_HEAD_CONTAINER(&new_ctx->endpoints,
							      ep, node);

			if (ep != NULL) {
				int len = MIN(*addrlen, sizeof(ep->remote_addr));

				memcpy(addr, &ep->remote_addr, len);

				if (ep->remote_addr.ss_family == NET_AF_INET) {
					*addrlen = sizeof(struct net_sockaddr_in);
				} else if (ep->remote_addr.ss_family == NET_AF_INET6) {
					*addrlen = sizeof(struct net_sockaddr_in6);
				}
			}
		}

		return fd;
	}

	/* No pending connection, fall back to stream accept */
	fd = quic_stream_accept(ctx, timeout, &new_stream);
	if (fd < 0) {
		errno = -fd;
		return -1;
	}

	if (new_stream == NULL) {
		errno = EAGAIN;
		return -1;
	}

	if (addr != NULL && addrlen != NULL) {
		int len;

		if (new_stream->conn == NULL || new_stream->ep == NULL) {
			ret = -ENOTCONN;
			goto fail;
		}

		len = MIN(*addrlen, sizeof(new_stream->ep->remote_addr));

		memcpy(addr, &new_stream->ep->remote_addr, len);

		/* addrlen is a value-result argument, set to actual
		 * size of source address
		 */
		if (new_stream->ep->remote_addr.ss_family == NET_AF_INET) {
			*addrlen = sizeof(struct net_sockaddr_in);
		} else if (new_stream->ep->remote_addr.ss_family == NET_AF_INET6) {
			*addrlen = sizeof(struct net_sockaddr_in6);
		} else {
			ret = -ENOTSUP;
			goto fail;
		}
	}

	return fd;

fail:
	zvfs_free_fd(fd);
	quic_stream_flush_queue(new_stream);
	quic_stream_unref(new_stream);

	errno = -ret;

	return -1;
}

static ssize_t quic_stream_sendto_ctx(void *obj, const void *buf, size_t len,
				      int flags, const struct net_sockaddr *dest_addr,
				      net_socklen_t addrlen)
{
	struct quic_stream *stream = obj;
	int32_t timeout = SYS_FOREVER_MS;
	ssize_t ret;

	if (flags & ZSOCK_MSG_DONTWAIT) {
		timeout = 0;
	}

	ARG_UNUSED(dest_addr);
	ARG_UNUSED(addrlen);

	ret = quic_stream_send(stream, buf, len, timeout);
	if (ret < 0) {
		errno = -ret;
		ret = -1;
	}

	return ret;
}

static ssize_t quic_stream_recvfrom_ctx(void *obj, void *buf, size_t max_len,
					int flags, struct net_sockaddr *src_addr,
					net_socklen_t *addrlen)
{
	struct quic_stream *stream = obj;
	int32_t timeout = SYS_FOREVER_MS;
	ssize_t ret;

	if (flags & ZSOCK_MSG_DONTWAIT) {
		timeout = 0;
	}

	if (src_addr != NULL && addrlen != NULL && stream->ep != NULL) {
		int len;

		len = MIN(*addrlen, sizeof(stream->ep->remote_addr));

		/* addrlen is a value-result argument, set to actual
		 * size of source address
		 */
		if (stream->ep->remote_addr.ss_family == NET_AF_INET) {
			*addrlen = sizeof(struct net_sockaddr_in);
		} else if (stream->ep->remote_addr.ss_family == NET_AF_INET6) {
			*addrlen = sizeof(struct net_sockaddr_in6);
		} else {
			errno = ENOTSUP;
			return -1;
		}

		memcpy(src_addr, &stream->ep->remote_addr, len);
	}

	ret = quic_stream_recv(stream, buf, max_len, timeout);
	/* quic_stream_recv returns -1 with errno set on error,
	 * or number of bytes on success. Don't overwrite errno.
	 */

	return ret;
}

static int quic_stream_getsockopt_ctx(void *obj, int level, int optname,
				      void *optval, net_socklen_t *optlen)
{
	struct quic_stream *stream = obj;

	switch (level) {
	case ZSOCK_SOL_SOCKET:
		switch (optname) {
		case ZSOCK_SO_ERROR: {
			if (*optlen != sizeof(int)) {
				errno = EINVAL;
				return -1;
			}

			/* The connection is gone, or nothing is wrong: a reset
			 * of the stream itself is read from it.
			 */
			*(int *)optval = stream->ep == NULL ? ECONNRESET : 0;
			return 0;
		}

		case ZSOCK_SO_TYPE: {
			int type = NET_SOCK_STREAM;

			if (*optlen != sizeof(type)) {
				errno = EINVAL;
				return -1;
			}

			*(int *)optval = type;
			return 0;
		}

		case ZSOCK_SO_PROTOCOL: {
			int proto = NET_IPPROTO_QUIC;

			if (*optlen != sizeof(proto)) {
				errno = EINVAL;
				return -1;
			}

			*(int *)optval = proto;
			return 0;
		}

		case ZSOCK_SO_DOMAIN: {
			struct quic_endpoint *ep;

			if (*optlen != sizeof(int)) {
				errno = EINVAL;
				return -1;
			}

			if (stream->ep != NULL) {
				*(int *)optval = stream->ep->local_addr.ss_family;
				return 0;
			}

			if (stream->conn != NULL) {
				if (stream->conn->listen != NULL) {
					*(int *)optval =
						stream->conn->listen->local_addr.ss_family;
					return 0;
				}

				ep = SYS_SLIST_PEEK_HEAD_CONTAINER(
					&stream->conn->endpoints, ep, node);
				if (ep != NULL) {
					*(int *)optval = ep->local_addr.ss_family;
					return 0;
				}
			}

			errno = ENOTCONN;
			return -1;
		}

		default:
			errno = ENOTSUP;
			return -1;
		}

	case ZSOCK_SOL_TLS:
		switch (optname) {
		case ZSOCK_TLS_ALPN_LIST: {
			const char *alpn;
			size_t alpn_len;

			/* Return the negotiated ALPN protocol from the stream's endpoint */
			if (stream->ep == NULL || !stream->ep->crypto.tls.is_initialized) {
				errno = ENOTCONN;
				return -1;
			}

			alpn = stream->ep->crypto.tls.negotiated_alpn;
			if (alpn == NULL) {
				/* No ALPN negotiated */
				if (*optlen > 0) {
					((char *)optval)[0] = '\0';
				}
				*optlen = 0;
				return 0;
			}

			alpn_len = strlen(alpn);
			if (*optlen < alpn_len + 1) {
				errno = ENOBUFS;
				return -1;
			}

			memcpy(optval, alpn, alpn_len + 1);
			*optlen = alpn_len + 1;
			return 0;
		}
		}
		break;

	case ZSOCK_SOL_QUIC:
		switch (optname) {
		case ZSOCK_QUIC_SO_STREAM_TYPE: {
			if (*optlen != sizeof(int)) {
				errno = EINVAL;
				return -1;
			}

			/* Return stream type (combination of direction | initiator) */
			*(int *)optval = stream->type;
			return 0;
		}

		case ZSOCK_QUIC_SO_STREAM_EARLY_DATA: {
			if (*optlen != sizeof(int)) {
				errno = EINVAL;
				return -1;
			}

			*(int *)optval = stream->received_early_data ? 1 : 0;
			return 0;
		}

		case ZSOCK_QUIC_SO_STREAM_PEER_RESET_CODE: {
			if (*optlen != sizeof(uint64_t)) {
				errno = EINVAL;
				return -1;
			}

			if (atomic_get(&stream->peer_reset_received) == 0) {
				errno = ENODATA;
				return -1;
			}

			*(uint64_t *)optval = stream->peer_reset_error_code;
			return 0;
		}
		}
		break;

	default:
		errno = ENOTSUP;
		return -1;
	}

	errno = ENOPROTOOPT;
	return -1;
}

/*
 * Abort the sending part of a stream with RESET_STREAM (RFC 9000 ch. 3.1,
 * 19.4). The stream then counts as reset: nothing more is sent on it, and
 * closing it sends no FIN. Setting it again sends the same RESET_STREAM.
 */
static int quic_stream_reset_send(struct quic_stream *stream, const void *optval,
				  net_socklen_t optlen)
{
	struct quic_endpoint *ep;
	uint64_t final_size;
	uint64_t code;
	int ret;

	if (optlen != sizeof(code)) {
		errno = EINVAL;
		return -1;
	}

	memcpy(&code, optval, sizeof(code));
	if (code > QUIC_VARINT_MAX) {
		errno = EINVAL;
		return -1;
	}

	ep = quic_stream_endpoint_get(stream);
	if (ep == NULL) {
		errno = ENOTCONN;
		return -1;
	}

	/* A unidirectional stream that the peer opened has no sending part */
	if ((stream->id & QUIC_STREAM_UNIDIRECTIONAL) != 0U &&
	    ((stream->id & QUIC_STREAM_SERVER) != 0U) != ep->is_server) {
		errno = EINVAL;
		ret = -1;
		goto out;
	}

	/* RESET_STREAM goes in a 1-RTT packet */
	if (!ep->crypto.application.initialized) {
		errno = ENOTCONN;
		ret = -1;
		goto out;
	}

	(void)quic_stream_reset_sending(ep, stream, &code, &final_size);

	ret = quic_send_reset_stream(ep, stream->id, code, final_size);
	if (ret < 0) {
		/* The stream stays reset, and setting the option again sends
		 * the same frame
		 */
		errno = -ret;
		ret = -1;
		goto out;
	}

	ret = 0;

out:
	quic_endpoint_unref(ep);

	return ret;
}

static int quic_stream_setsockopt_ctx(void *obj, int level, int optname,
				      const void *optval, net_socklen_t optlen)
{
	struct quic_stream *stream = obj;

	switch (level) {
	case ZSOCK_SOL_SOCKET:
		switch (optname) {
		default:
			return -ENOTSUP;
		}

	case ZSOCK_SOL_QUIC:
		switch (optname) {
		case ZSOCK_QUIC_SO_STOP_SENDING_CODE: {
			uint64_t code;

			if (optlen != sizeof(code)) {
				errno = EINVAL;
				return -1;
			}

			memcpy(&code, optval, sizeof(code));
			stream->stop_sending_error_code = code;
			return 0;
		}
		case ZSOCK_QUIC_SO_STREAM_RESET:
			return quic_stream_reset_send(stream, optval, optlen);
		default:
			return -ENOTSUP;
		}

	default:
		return -ENOTSUP;
	}

	return 0;
}

/* Tell the peer to stop sending on a stream that is closed before its final
 * size is known (RFC 9000 ch. 3.5): it then ends the stream with RESET_STREAM,
 * and the credit of what it sent since comes back with it. Not when the peer
 * was told at a shutdown already or cannot send on the stream, nor once the
 * application closed the connection socket, so that a stream which has to
 * stay open for the life of the connection can be closed after it.
 */
static void quic_stream_close_stop_peer(struct quic_stream *stream, struct quic_endpoint *ep,
					bool app_closed)
{
	bool stop_peer;

	if (app_closed || !ep->crypto.application.initialized ||
	    quic_stream_id_is_send_only(ep, stream->id)) {
		return;
	}

	/* The receive thread sets both as the peer ends or resets the stream */
	k_mutex_lock(&stream->cond.data_available, K_FOREVER);
	stop_peer = !stream->final_size_known && !stream->read_closed;
	k_mutex_unlock(&stream->cond.data_available);

	if (stop_peer) {
		(void)quic_send_stop_sending(ep, stream->id, stream->stop_sending_error_code);
	}
}

static int quic_stream_close_vmeth(void *obj)
{
	struct quic_stream *stream = obj;
	struct quic_endpoint *ep;
	int sock = stream->sock;
	bool app_closed;
	int state;

	NET_DBG("[ST:%p/%d] Closing stream id %" PRIu64 ", sock %d",
		stream, quic_get_by_stream(stream), stream->id, sock);

	/* Hold the endpoint while the peer is told, it is NULL when the
	 * connection is gone already.
	 */
	ep = quic_stream_endpoint_get(stream);

	k_mutex_lock(&streams_lock, K_FOREVER);
	app_closed = stream->conn != NULL && stream->conn->app_closed;
	k_mutex_unlock(&streams_lock);

	/*
	 * Send FIN to the peer to cleanly terminate the send side of the stream.
	 * Skip if:
	 *   - No endpoint (connection already gone)
	 *   - The application closed the connection: it ends with its last
	 *     stream, and the peer is told nothing about the streams
	 *   - Stream was reset (RESET_STREAM already sent/received)
	 *   - FIN was already sent (DATA_SENT or DATA_RECVD)
	 *   - The stream is receive-only, a unidirectional stream of the peer
	 */
	if (ep != NULL && ep->crypto.application.initialized && !app_closed &&
	    !quic_stream_id_is_receive_only(ep, stream->id)) {
		state = quic_stream_get_state(stream);

		if (state != STATE_RESET_SENT &&
		    state != STATE_RESET_RECVD &&
		    state != STATE_RESET_READ &&
		    state != STATE_DATA_SENT &&
		    state != STATE_DATA_RECVD &&
		    state != STATE_DATA_READ) {
			(void)quic_send_stream_fin(stream, ep);
		}
	}

	if (ep != NULL) {
		quic_stream_close_stop_peer(stream, ep, app_closed);
		quic_endpoint_unref(ep);
	}

	/* Clear the socket fd first to prevent recursive close in unref */
	stream->sock = -1;

	/* Dealloc the socket object core tracking */
	(void)sock_obj_core_dealloc(sock);

	/* Release the stream back to the pool, unless its data and FIN are
	 * still sent until they are acknowledged
	 */
	if (!quic_stream_keep_until_acked(stream)) {
		(void)quic_stream_unref(stream);
	}

	quic_stats_update_stream_closed();

	return 0;
}

static int quic_stream_shutdown_vmeth(void *obj, int how)
{
	struct quic_stream *stream = obj;
	struct quic_endpoint *ep;
	int wr_ret = 0;
	int ret = 0;

	if (!PART_OF_ARRAY(streams, stream)) {
		errno = EINVAL;
		return -1;
	}

	/* One endpoint, held by a reference, is used for everything that is
	 * sent below. When the connection is gone already, or cannot carry
	 * application data yet, there is nobody to tell and nothing to do.
	 */
	ep = quic_stream_endpoint_get(stream);
	if (ep == NULL) {
		return 0;
	}

	if (!ep->crypto.application.initialized) {
		goto out;
	}

	/*
	 * SHUT_WR (or SHUT_RDWR): send a STREAM+FIN to close our sending half.
	 * RFC 9000 ch. 2.4.
	 *
	 * A receive-only stream has no sending half to close, and the peer
	 * would take a FIN on it as a connection error (ch. 19.8).
	 */
	if ((how == ZSOCK_SHUT_WR || how == ZSOCK_SHUT_RDWR) &&
	    !quic_stream_id_is_receive_only(ep, stream->id)) {
		int state;

		state = quic_stream_get_state(stream);

		/* Only send FIN if we haven't already (state machine guard) */
		if (state != STATE_DATA_SENT &&
		    state != STATE_DATA_RECVD &&
		    state != STATE_DATA_READ &&
		    state != STATE_RESET_SENT &&
		    state != STATE_RESET_RECVD &&
		    state != STATE_RESET_READ) {
			ret = quic_send_stream_fin(stream, ep);
			if (ret == -EPIPE) {
				/* RESET_STREAM ended the sending half, no FIN is
				 * sent and the state stays. The receiving half is
				 * still shut down below, and the error is returned.
				 */
				wr_ret = ret;
				ret = 0;
				NET_DBG("[ST:%p/%d] shutdown(SHUT_WR): no FIN after a reset",
					stream, quic_get_by_stream(stream));
			} else if (ret < 0) {
				NET_DBG("[ST:%p/%d] shutdown(SHUT_WR): FIN send failed (%d)",
					stream, quic_get_by_stream(stream), ret);
				goto out;
			} else {
				/* Advance state so that close does not send a second FIN */
				smf_set_state(SMF_CTX(&stream->state.ctx),
					      &quic_stream_bidirectional_states[STATE_DATA_SENT]);

				NET_DBG("[ST:%p/%d] shutdown(SHUT_WR): FIN sent on stream %" PRIu64,
					stream, quic_get_by_stream(stream), stream->id);
			}
		} else {
			NET_DBG("[ST:%p/%d] shutdown(SHUT_WR): FIN already sent (state=%d)",
				stream, quic_get_by_stream(stream), state);
		}
	}

	/*
	 * SHUT_RD (or SHUT_RDWR): tell the peer to stop sending via STOP_SENDING.
	 * RFC 9000 ch. 2.5.
	 *
	 * Skip if the peer already sent FIN (stream is in SIZE_KNOWN or later),
	 * all data has already arrived so there is nothing left to stop.
	 *
	 * A send-only stream has no receiving half, and the peer would take a
	 * STOP_SENDING on it as a connection error (ch. 19.5).
	 */
	if ((how == ZSOCK_SHUT_RD || how == ZSOCK_SHUT_RDWR) &&
	    !quic_stream_id_is_send_only(ep, stream->id)) {
		int state;

		state = quic_stream_get_state(stream);
		if (state != STATE_SIZE_KNOWN &&
		    state != STATE_DATA_RECVD &&
		    state != STATE_DATA_READ  &&
		    state != STATE_RESET_RECVD &&
		    state != STATE_RESET_READ) {
			stream->read_closed = true;

			/*
			 * Callers that want a specific error code should call can set the
			 * desired error code using setsockopt().
			 */
			ret = quic_send_stop_sending(ep, stream->id,
						     stream->stop_sending_error_code);
			if (ret < 0) {
				NET_DBG("[ST:%p/%d] shutdown with error %" PRIu64
					" : STOP_SENDING failed (%d)",
					stream, quic_get_by_stream(stream),
					stream->stop_sending_error_code, ret);
				goto out;
			}

			NET_DBG("[ST:%p/%d] shutdown(SHUT_RD): STOP_SENDING sent on stream "
				"%" PRIu64, stream, quic_get_by_stream(stream), stream->id);
		} else {
			NET_DBG("[ST:%p/%d] shutdown(SHUT_RD): peer already done (state=%d), "
				"skipping STOP_SENDING", stream, quic_get_by_stream(stream), state);
		}
	}

out:
	quic_endpoint_unref(ep);

	if (ret >= 0 && wr_ret < 0) {
		ret = wr_ret;
	}

	/* zsock_shutdown() returns the result as it is: -1 and errno */
	if (ret < 0) {
		errno = -ret;
		return -1;
	}

	return 0;
}

static const struct socket_op_vtable quic_ctx_fd_op_vtable = {
	.fd_vtable = {
		.close = quic_ctx_close_vmeth,
		.ioctl = quic_ioctl_vmeth,
		.poll_prepare = quic_ctx_poll_prepare_vmeth,
		.poll_update = quic_ctx_poll_update_vmeth,
	},
	.accept = quic_accept_ctx,
	.getsockopt = quic_getsockopt_ctx,
	.setsockopt = quic_setsockopt_ctx,
};

static const struct socket_op_vtable quic_stream_fd_op_vtable = {
	.fd_vtable = {
		.read = quic_stream_read_vmeth,
		.write = quic_stream_write_vmeth,
		.close = quic_stream_close_vmeth,
		.ioctl = quic_ioctl_vmeth,
		.poll_prepare = quic_stream_poll_prepare_vmeth,
		.poll_update = quic_stream_poll_update_vmeth,
	},
	.sendto = quic_stream_sendto_ctx,
	.recvfrom = quic_stream_recvfrom_ctx,
	.getsockopt = quic_stream_getsockopt_ctx,
	.setsockopt = quic_stream_setsockopt_ctx,
	.shutdown = quic_stream_shutdown_vmeth,
};

int quic_connection_open(const struct net_sockaddr *remote_addr,
			 const struct net_sockaddr *local_addr)
{
	struct quic_context *ctx;
	int ret;
	int fd;

	ctx = quic_get();
	if (ctx == NULL) {
		quic_stats_update_connection_open_failed();
		return -ENOMEM;
	}

	fd = zvfs_reserve_fd();
	if (fd < 0) {
		ret = -ENOSPC;
		goto out;
	}

	zvfs_finalize_typed_fd(fd, ctx,
			       (const struct fd_op_vtable *)&quic_ctx_fd_op_vtable,
			       ZVFS_MODE_IFSOCK);

	ret = quic_connection_init(ctx, remote_addr, local_addr);
	if (ret < 0) {
		NET_DBG("Failed to initialize connection (%d)", ret);
		goto out;
	}

	ctx->sock = fd;

	if (ctx->listen != NULL) {
		(void)sock_obj_core_alloc_find(ctx->listen->sock, fd, NET_SOCK_STREAM);
	}

	/* For client connections, just return the connection socket.
	 * The handshake will be initiated when the first stream is opened,
	 * allowing the user to set certificates and ALPN first.
	 */

	ret = fd;

out:
	if (ret < 0) {
		quic_context_unref(ctx);

		if (fd >= 0) {
			zvfs_free_fd(fd);
		}

		quic_stats_update_connection_open_failed();
	} else {
		quic_stats_update_connection_opened();
	}

	return ret;
}

int quic_connection_close(int sock)
{
	struct quic_context *ctx;

	if (sock < 0) {
		return -EBADF;
	}

	ctx = zvfs_get_fd_obj(sock, (const struct fd_op_vtable *)&quic_ctx_fd_op_vtable,
			      ENOENT);
	if (ctx == NULL) {
		/* It might be that the connection is already closed, in which case
		 * ignore the error.
		 */
		if (errno == EBADF) {
			/* EBADF is returned if the socket fd refcount is 0,
			 * which means the connection is already closed and
			 * cleaned up. It can also be returned if the fd is invalid,
			 * but we have no way to distinguish that case.
			 * In either case, just return success since the connection
			 * is effectively closed.
			 */
			return 0;
		}

		quic_stats_update_connection_close_failed();
		return -errno;
	}

	if (!PART_OF_ARRAY(contexts, ctx)) {
		quic_stats_update_connection_close_failed();
		return -EINVAL;
	}

	/*
	 * Release any peer-initiated streams and connections that were
	 * received but never accepted via zsock_accept(). Each holds a context
	 * reference; without this the context refcount stays elevated and
	 * quic_context_unref() below never reaches zero, leaving the context
	 * pool slot occupied.
	 */
	quic_ctx_release_unaccepted(ctx);
	quic_ctx_release_kept_streams(ctx);

	(void)sock_obj_core_dealloc(ctx->sock);
	quic_context_unref(ctx);

	quic_stats_update_connection_closed();
	return 0;
}

static uint64_t quic_stream_id_get(struct quic_stream *stream)
{
	uint64_t *counter = quic_stream_id_counter(stream->conn, stream->type);

	return ((*counter)++ << 2) | (uint64_t)stream->type;
}

int quic_stream_open(int connection_sock,
		     enum quic_stream_initiator initiator,
		     enum quic_stream_direction direction,
		     uint8_t priority)
{
	struct quic_context *ctx;
	struct quic_stream *stream;
	struct quic_stream *existing_stream;
	struct quic_endpoint *ep;
	int ret;
	int fd;

	ctx = zvfs_get_fd_obj(connection_sock,
			      (const struct fd_op_vtable *)&quic_ctx_fd_op_vtable,
			      ENOENT);
	if (ctx == NULL) {
		/* Try to get endpoint from a stream socket instead */
		existing_stream = zvfs_get_fd_obj(connection_sock,
				(const struct fd_op_vtable *)&quic_stream_fd_op_vtable,
				ENOENT);
		if (existing_stream != NULL && PART_OF_ARRAY(streams, existing_stream)) {
			ep = existing_stream->ep;
			ctx = existing_stream->conn;
			goto have_endpoint;
		}

		quic_stats_update_stream_open_failed();
		return -errno;
	}

	if (!PART_OF_ARRAY(contexts, ctx)) {
		quic_stats_update_stream_open_failed();
		return -EINVAL;
	}

	/* Get the endpoint for this context */
	ep = SYS_SLIST_PEEK_HEAD_CONTAINER(&ctx->endpoints, ep, node);
	if (ep == NULL) {
		NET_DBG("No endpoint for connection context");
		quic_stats_update_stream_open_failed();
		return -ENOTCONN;
	}

have_endpoint:

	/* We do the TLS init here so that user has a chance to
	 * set TLS options on the endpoint before the handshake starts.
	 */
	if (!ep->crypto.tls.is_initialized && !ep->is_server) {
		ret = quic_tls_init(&ep->crypto.tls, ep->is_server);
		if (ret < 0) {
			NET_DBG("[EP:%p/%d] Cannot %s TLS context for endpoint (%d)",
				ep, quic_get_by_ep(ep), "initialize", ret);
		} else {
			NET_DBG("[EP:%p/%d] TLS context %p initialized for endpoint",
				ep, quic_get_by_ep(ep), &ep->crypto.tls);
		}
	}

	/* For client connections, initiate handshake if not yet started */
	if (!ep->is_server && ep->crypto.tls.is_initialized) {
		if (ep->crypto.tls.state == QUIC_TLS_STATE_INITIAL) {
			NET_DBG("[EP:%p/%d] Initiating client handshake on stream open",
				ep, quic_get_by_ep(ep));

			quic_endpoint_init_handshake_timeout(ep, CONFIG_QUIC_CONNECT_TIMEOUT);

			/* The handshake timeout counts from here, so the
			 * checker has to run from here on too
			 */
			quic_start_idle_timeout_checker();

			/* Derive Initial secrets from the server's connection ID */
			if (!quic_conn_init_setup(ep, ep->peer_cid, ep->peer_cid_len)) {
				NET_DBG("[EP:%p/%d] Failed to setup initial crypto",
					ep, quic_get_by_ep(ep));
				quic_stats_update_stream_open_failed();
				return -EIO;
			}

			/* Start the TLS handshake (send ClientHello) */
			ret = quic_tls_client_start(&ep->crypto.tls);
			if (ret != 0) {
				NET_DBG("[EP:%p/%d] Failed to start client TLS: %d",
					ep, quic_get_by_ep(ep), ret);
				quic_stats_update_stream_open_failed();
				return ret;
			}
		}

		/* Wait for handshake to complete if not already done */
		if (!ep->handshake.completed && !quic_early_data_is_armed(ep)) {
			ret = k_sem_take(&ep->handshake.sem,
					 K_MSEC(ep->handshake.timeout_ms));
			if (ret != 0) {
				NET_ERR("[EP:%p/%d] Handshake timeout", ep, quic_get_by_ep(ep));
				quic_stats_update_stream_open_failed();
				return -ETIMEDOUT;
			}

			if (!ep->handshake.completed) {
				NET_ERR("[EP:%p/%d] Handshake failed", ep, quic_get_by_ep(ep));
				quic_stats_update_stream_open_failed();
				return -ECONNREFUSED;
			}
		} else if (!ep->handshake.completed) {
			NET_DBG("[EP:%p/%d] Allowing client stream open with 0-RTT armed",
				ep, quic_get_by_ep(ep));
		}
	}

	/* RFC 9000 ch. 4.6: no more streams of a type than the peer allows.
	 * It raises the limit with a MAX_STREAMS frame; tell it once per
	 * limit that we are waiting for one.
	 */
	if (ep->peer_params.parsed) {
		bool bidi = direction == QUIC_STREAM_BIDIRECTIONAL;
		uint64_t limit = bidi ? ep->peer_params.max_streams_bidi
				      : ep->peer_params.max_streams_uni;
		uint64_t opened = *quic_stream_id_counter(ctx, direction);
		uint64_t *blocked_sent = bidi ? &ep->tx_sl.blocked_sent_bidi
					      : &ep->tx_sl.blocked_sent_uni;

		if (opened >= limit) {
			NET_DBG("[EP:%p/%d] Peer allows no more than %" PRIu64 " %s streams",
				ep, quic_get_by_ep(ep), limit, bidi ? "bidi" : "uni");

			if (*blocked_sent != limit) {
				if (quic_send_streams_blocked(ep, bidi, limit) == 0) {
					*blocked_sent = limit;
				}
			}

			quic_stats_update_stream_open_failed();
			return -EAGAIN;
		}
	}

	stream = quic_get_stream(ctx);
	if (stream == NULL) {
		quic_stats_update_stream_open_failed();
		return -ENOMEM;
	}

	fd = zvfs_reserve_fd();
	if (fd < 0) {
		ret = -ENOSPC;
		goto out;
	}

	zvfs_finalize_typed_fd(fd, stream,
			       (const struct fd_op_vtable *)&quic_stream_fd_op_vtable,
			       ZVFS_MODE_IFSOCK);

	stream->sock = fd;
	stream->ep = ep;  /* Associate stream with endpoint */

	(void)sock_obj_core_alloc_find(stream->conn->sock, fd, NET_SOCK_STREAM);

	stream->type = initiator | direction;
	stream->priority = priority;
	stream->id = quic_stream_id_get(stream);
	stream->local_max_data = quic_stream_local_rx_limit(ep, stream->type);
	stream->local_max_data_sent = stream->local_max_data;
	stream->fc_bytes_received = 0;
	stream->highest_offset_received = 0;
	stream->rx_credited = 0;

	/* Initialize TX flow control from peer transport parameters */
	if (ep->peer_params.parsed) {
		if (direction == QUIC_STREAM_BIDIRECTIONAL) {
			/* For locally-initiated bidi stream, peer's bidi_remote is our TX limit */
			stream->remote_max_data =
				ep->peer_params.initial_max_stream_data_bidi_remote;
		} else {
			/* For locally-initiated uni stream, peer's uni is our TX limit */
			stream->remote_max_data =
				ep->peer_params.initial_max_stream_data_uni;
		}
		NET_DBG("[%p] Stream TX flow control: remote_max_data=%" PRIu64,
			stream, stream->remote_max_data);
	}

	if (initiator == QUIC_STREAM_CLIENT) {
		NET_DBG("[ST:%p/%d] Opened %s %s stream id %" PRIu64 " prio %u on conn %p",
			stream, quic_get_by_stream(stream), "client",
			direction == QUIC_STREAM_BIDIRECTIONAL ?
			"bidirectional" : "unidirectional",
			stream->id, priority, ctx);

		/* Client initiated streams start in READY state. */
		smf_set_initial(SMF_CTX(&stream->state.ctx),
				&quic_stream_bidirectional_states[STATE_READY]);
	} else {
		NET_DBG("[ST:%p/%d] Opened %s %s stream id %" PRIu64 " prio %u on conn %p",
			stream, quic_get_by_stream(stream), "server",
			direction == QUIC_STREAM_BIDIRECTIONAL ?
			"bidirectional" : "unidirectional",
			stream->id, priority, ctx);

		/* Server initiated streams start in RECV state. */
		smf_set_initial(SMF_CTX(&stream->state.ctx),
				&quic_stream_bidirectional_states[STATE_RECV]);
	}

	ret = smf_run_state(SMF_CTX(&stream->state.ctx));
	if (ret != 0) {
		NET_DBG("[ST:%p/%d] Failed to run initial stream state (%d)",
			stream, quic_get_by_stream(stream), ret);
		goto out;
	}

	ret = fd;
out:
	if (ret < 0) {
		(void)quic_stream_unref(stream);

		if (fd >= 0) {
			zvfs_free_fd(fd);
		}

		quic_stats_update_stream_open_failed();
	} else {
		quic_stats_update_stream_opened();
	}

	return ret;
}

int quic_stream_close(int sock)
{
	struct quic_stream *stream;

	stream = zvfs_get_fd_obj(sock,
				 (const struct fd_op_vtable *)&quic_stream_fd_op_vtable,
				 ENOENT);
	if (stream == NULL) {
		quic_stats_update_stream_close_failed();
		return -errno;
	}

	if (!PART_OF_ARRAY(contexts, stream->conn)) {
		quic_stats_update_stream_close_failed();
		return -EINVAL;
	}

	/* The same as zsock_close(), which ends the sending part with a FIN
	 * through quic_stream_close_vmeth().
	 */
	if (zsock_close(sock) < 0) {
		return -errno;
	}

	return 0;
}

bool quic_is_stream_socket(int sock)
{
	struct quic_stream *stream;

	stream = zvfs_get_fd_obj(sock,
				 (const struct fd_op_vtable *)&quic_stream_fd_op_vtable,
				 ENOENT);
	if (stream == NULL) {
		return false;
	}

	if (!PART_OF_ARRAY(streams, stream)) {
		return false;
	}

	return true;
}

bool quic_is_connection_socket(int sock)
{
	return quic_get_context(sock) != NULL;
}

int quic_stream_get_id(int sock, uint64_t *stream_id)
{
	struct quic_stream *stream;

	stream = zvfs_get_fd_obj(sock,
				 (const struct fd_op_vtable *)&quic_stream_fd_op_vtable,
				 ENOENT);
	if (stream == NULL) {
		return -ENOENT;
	}

	if (!PART_OF_ARRAY(streams, stream)) {
		return -EINVAL;
	}

	*stream_id = stream->id;

	return 0;
}
