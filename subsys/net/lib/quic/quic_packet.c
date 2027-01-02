/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

static int quic_send_max_stream_data(struct quic_endpoint *ep,
				     struct quic_stream *stream);

/*
 * Several frame types are answered with a packet of their own, and a single
 * datagram can carry hundreds of them. Cap how many such replies one received
 * payload may produce, so a peer cannot turn one small datagram into hundreds
 * of encrypted sends.
 *
 * The budget lives on the parser's stack, not on the endpoint: payloads for
 * one endpoint can be parsed concurrently by the socket-service thread and
 * the QUIC service thread, and a counter shared between them would let one
 * parser reset the budget the other is still consuming.
 *
 * Frames whose reply is required for correctness, such as CONNECTION_CLOSE and
 * the ACK for the packet as a whole, are sent outside this budget.
 */
struct quic_reply_budget {
	uint16_t used;
};

#if defined(CONFIG_NET_TEST)
uint16_t quic_test_reply_budget_spent;
uint64_t quic_test_reset_final_size;
uint64_t quic_test_reset_error_code;
uint64_t quic_test_crypto_close_code;
#endif

static bool quic_reply_budget_take(struct quic_reply_budget *budget)
{
	if (budget->used >= CONFIG_QUIC_MAX_REPLIES_PER_PAYLOAD) {
		return false;
	}

	budget->used++;

#if defined(CONFIG_NET_TEST)
	quic_test_reply_budget_spent = budget->used;
#endif

	return true;
}
static int quic_send_frame_close(struct quic_endpoint *ep, uint8_t frame_type,
				 uint64_t error_code, const char *reason)
{
	int ret;

	ret = quic_endpoint_send_transport_close(ep, error_code, frame_type, reason);
	if (ret < 0) {
		NET_WARN("[EP:%p/%d] Failed to send CONNECTION_CLOSE for frame 0x%02x: %d",
			 ep, quic_get_by_ep(ep), frame_type, ret);
	}

	return -EPROTO;
}

static int quic_handle_frame_error(struct quic_endpoint *ep, uint8_t frame_type, int ret)
{
	if (ret == -EINVAL || ret == -ENOTSUP) {
		return quic_send_frame_close(ep, frame_type,
					     QUIC_ERROR_FRAME_ENCODING_ERROR,
					     "Malformed frame");
	}

	return ret;
}

static int quic_handle_crypto_frame_error(struct quic_endpoint *ep, int ret)
{
	uint64_t error_code;
	const char *reason;

	switch (ret) {
	/* Transport-level errors kept as-is. -EPROTO covers a CRYPTO overlap
	 * mismatch.
	 */
	case -EPROTO:
		error_code = QUIC_ERROR_PROTOCOL_VIOLATION;
		reason = "CRYPTO protocol violation";
		break;
	/* -ENOMSG is a handshake message that must not arrive, such as a
	 * TLS KeyUpdate (RFC 9001 Section 6).
	 */
	case -ENOMSG:
		error_code = QUIC_ERROR_CRYPTO_BASE + QUIC_CRYPTO_ERROR_UNEXPECTED_MESSAGE;
		reason = "unexpected message";
		break;
	case -ENOMEM:
		error_code = QUIC_ERROR_CRYPTO_BUFFER_EXCEEDED;
		reason = "CRYPTO reassembly exceeded";
		break;
	/* RFC 9001 Section 4.8: surface TLS handshake failures as a
	 * CONNECTION_CLOSE with error 0x0100 + TLS alert so a standard peer
	 * gets a meaningful reason instead of a generic frame-encoding error.
	 *
	 * -EACCES means the peer certificate was required but not
	 * provided/verifiable, which maps to the "certificate_required" alert
	 * (116), not "bad_certificate" (42).
	 */
	case -EACCES:
		error_code = QUIC_ERROR_CRYPTO_BASE + QUIC_CRYPTO_ERROR_CERTIFICATE_REQUIRED;
		reason = "certificate required";
		break;
	case -EBADMSG:
		error_code = QUIC_ERROR_CRYPTO_BASE + QUIC_CRYPTO_ERROR_DECRYPT_ERROR;
		reason = "decrypt error";
		break;
	case -ENOPROTOOPT:
		error_code = QUIC_ERROR_CRYPTO_BASE + QUIC_CRYPTO_ERROR_NO_APPLICATION_PROTOCOL;
		reason = "no application protocol";
		break;
	/* -EPROTONOSUPPORT means the peer replied with an extension that was
	 * not offered, which is the "unsupported_extension" alert (110).
	 */
	case -EPROTONOSUPPORT:
		error_code = QUIC_ERROR_CRYPTO_BASE + QUIC_CRYPTO_ERROR_UNSUPPORTED_EXTENSION;
		reason = "unsupported extension";
		break;
	case -ENOTSUP:
		error_code = QUIC_ERROR_CRYPTO_BASE + QUIC_CRYPTO_ERROR_HANDSHAKE_FAILURE;
		reason = "handshake failure";
		break;
	case -EIO:
		error_code = QUIC_ERROR_CRYPTO_BASE + QUIC_CRYPTO_ERROR_INTERNAL_ERROR;
		reason = "internal error";
		break;
	case -EINVAL:
		error_code = QUIC_ERROR_CRYPTO_BASE + QUIC_CRYPTO_ERROR_DECODE_ERROR;
		reason = "decode error";
		break;
	default:
		/* Not a recognized crypto/handshake failure: let the caller
		 * decide (no CONNECTION_CLOSE emitted here).
		 */
		return ret;
	}

#if defined(CONFIG_NET_TEST)
	quic_test_crypto_close_code = error_code;
#endif

	return quic_send_frame_close(ep, QUIC_FRAME_TYPE_CRYPTO, error_code, reason);
}

static int quic_handle_stream_frame_error(struct quic_endpoint *ep, uint8_t frame_type,
					  int ret)
{
	/* STREAM protocol violations already emit a specific CONNECTION_CLOSE
	 * inside handle_stream_frame() or quic_stream_receive_data().
	 */
	if (ret == -EPROTO) {
		return ret;
	}

	return quic_handle_frame_error(ep, frame_type, ret);
}

ZTESTABLE_STATIC int quic_validate_frame_type(uint8_t frame_type,
					      enum quic_secret_level level)
{
	switch (frame_type) {
	case QUIC_FRAME_TYPE_PADDING:
	case QUIC_FRAME_TYPE_PING:
	case QUIC_FRAME_TYPE_CONNECTION_CLOSE_TRANSPORT:
		return 0;

	/* RFC 9000 ch. 12.5: only in the application data packet number space */
	case QUIC_FRAME_TYPE_CONNECTION_CLOSE_APPLICATION:
		return level == QUIC_SECRET_LEVEL_APPLICATION ||
		       level == QUIC_SECRET_LEVEL_EARLY ? 0 : -EPROTO;

	case QUIC_FRAME_TYPE_ACK:
	case QUIC_FRAME_TYPE_ACK_ECN:
		return level == QUIC_SECRET_LEVEL_EARLY ? -EPROTO : 0;

	case QUIC_FRAME_TYPE_CRYPTO:
		return level == QUIC_SECRET_LEVEL_EARLY ? -EPROTO : 0;

	case QUIC_FRAME_TYPE_NEW_TOKEN:
	case QUIC_FRAME_TYPE_RETIRE_CONNECTION_ID:
	case QUIC_FRAME_TYPE_PATH_RESPONSE:
	case QUIC_FRAME_TYPE_HANDSHAKE_DONE:
		return level == QUIC_SECRET_LEVEL_APPLICATION ? 0 : -EPROTO;

	case QUIC_FRAME_TYPE_MAX_DATA:
	case QUIC_FRAME_TYPE_MAX_STREAM_DATA:
	case QUIC_FRAME_TYPE_MAX_STREAMS_BIDI:
	case QUIC_FRAME_TYPE_MAX_STREAMS_UNI:
	case QUIC_FRAME_TYPE_DATA_BLOCKED:
	case QUIC_FRAME_TYPE_STREAM_DATA_BLOCKED:
	case QUIC_FRAME_TYPE_STREAMS_BLOCKED_BIDI:
	case QUIC_FRAME_TYPE_STREAMS_BLOCKED_UNI:
	case QUIC_FRAME_TYPE_NEW_CONNECTION_ID:
	case QUIC_FRAME_TYPE_PATH_CHALLENGE:
	case QUIC_FRAME_TYPE_RESET_STREAM:
	case QUIC_FRAME_TYPE_STOP_SENDING:
		return level == QUIC_SECRET_LEVEL_APPLICATION ||
		       level == QUIC_SECRET_LEVEL_EARLY ? 0 : -EPROTO;

	default:
		if ((frame_type & 0xF8) == QUIC_FRAME_TYPE_STREAM_BASE) {
			return level == QUIC_SECRET_LEVEL_APPLICATION ||
			       level == QUIC_SECRET_LEVEL_EARLY ? 0 : -EPROTO;
		}

		return -ENOTSUP;
	}
}

/* Give back the slot of the stream limit that a peer stream took when it
 * never opened. The total goes back too: it feeds the limit handed out for
 * STREAMS_BLOCKED, so retransmissions of such a stream would otherwise grow
 * the advertised limit without bound.
 */
static void quic_stream_limit_give_back(struct quic_endpoint *ep, bool is_bidi)
{
	if (is_bidi && ep->rx_sl.open_bidi > 0) {
		ep->rx_sl.open_bidi--;
		ep->rx_sl.total_bidi--;
	} else if (!is_bidi && ep->rx_sl.open_uni > 0) {
		ep->rx_sl.open_uni--;
		ep->rx_sl.total_uni--;
	}
}

/* A frame that only the sending part of a stream sends, for a stream that is
 * send-only for us, is a connection error of type STREAM_STATE_ERROR
 * (RFC 9000 ch. 19.4, 19.8 and 19.13).
 */
static int quic_check_not_send_only(struct quic_endpoint *ep, uint64_t stream_id,
				    const char *frame_name)
{
	if (!quic_stream_id_is_send_only(ep, stream_id)) {
		return 0;
	}

	NET_DBG("[EP:%p/%d] %s for send-only stream %" PRIu64,
		ep, quic_get_by_ep(ep), frame_name, stream_id);
	quic_endpoint_send_connection_close(ep, QUIC_ERROR_STREAM_STATE_ERROR,
					    "frame for a send-only stream");

	return -EPROTO;
}

/* A frame for a stream of the peer with an ID beyond the stream limit we
 * advertised is a connection error of type STREAM_LIMIT_ERROR (RFC 9000
 * ch. 4.6). The limit only grows, so no stream with such an ID can exist,
 * and the check needs no lookup.
 */
static int quic_check_stream_limit(struct quic_endpoint *ep, uint64_t stream_id,
				   const char *frame_name)
{
	bool is_bidi = (stream_id & 2U) == 0U;
	uint64_t limit;

	/* Our own streams count against the limit of the peer */
	if (((stream_id & 1U) != 0U) == ep->is_server) {
		return 0;
	}

	limit = is_bidi ? ep->rx_sl.max_bidi : ep->rx_sl.max_uni;
	if ((stream_id >> 2) < limit) {
		return 0;
	}

	NET_DBG("[EP:%p/%d] %s for stream %" PRIu64 " beyond our %s limit %" PRIu64,
		ep, quic_get_by_ep(ep), frame_name, stream_id, is_bidi ? "bidi" : "uni", limit);
	quic_endpoint_send_connection_close(ep, QUIC_ERROR_STREAM_LIMIT_ERROR,
					    "stream limit exceeded");

	return -EPROTO;
}

/*
 * Handle STREAM frame (frame types 0x08 - 0x0f)
 *
 * STREAM Frame {
 *   Type (i) = 0x08..0x0f,
 *   Stream ID (i),
 *   [Offset (i)],
 *   [Length (i)],
 *   Stream Data (..),
 * }
 *
 * Bits in frame type:
 *   0x04 (OFF): Offset field present
 *   0x02 (LEN): Length field present
 *   0x01 (FIN): Final frame of stream
 */
/* Tell whether a peer-initiated stream with this sequence number has been
 * opened already.
 */
ZTESTABLE_STATIC bool stream_seq_was_opened(const struct quic_stream_seq_set *set, uint64_t seq)
{
	if (seq >= set->next) {
		return false;
	}

	for (uint8_t i = 0; i < set->gap_count; i++) {
		if (set->gaps[i] == seq) {
			return false;
		}
	}

	return true;
}

/* Tell whether there is room to remember the streams that opening this
 * one leaves unused below it.
 */
ZTESTABLE_STATIC bool stream_seq_gaps_fit(const struct quic_stream_seq_set *set, uint64_t seq)
{
	if (seq <= set->next) {
		return true;
	}

	return seq - set->next <= ARRAY_SIZE(set->gaps) - set->gap_count;
}

ZTESTABLE_STATIC void stream_seq_mark_opened(struct quic_stream_seq_set *set, uint64_t seq)
{
	if (seq >= set->next) {
		/* The streams in between are opened implicitly but not used
		 * yet. stream_seq_gaps_fit() made sure they fit.
		 */
		for (uint64_t gap = set->next; gap < seq; gap++) {
			set->gaps[set->gap_count++] = gap;
		}

		set->next = seq + 1U;

		return;
	}

	for (uint8_t i = 0; i < set->gap_count; i++) {
		if (set->gaps[i] == seq) {
			set->gaps[i] = set->gaps[--set->gap_count];
			break;
		}
	}
}

static int handle_stream_frame(struct quic_endpoint *ep,
			       const uint8_t *buf, size_t len,
			       size_t *consumed,
			       enum quic_secret_level level)
{
	uint8_t frame_type = buf[0];
	bool has_offset = (frame_type & 0x04) != 0;
	bool has_length = (frame_type & 0x02) != 0;
	bool is_fin = (frame_type & 0x01) != 0;
	struct quic_context *conn = NULL;
	struct quic_stream *stream;
	uint64_t stream_id;
	uint64_t offset = 0;
	uint64_t data_len;
	size_t pos = 1;
	int ret;

	/* Stream ID */
	ret = quic_get_len(&buf[pos], len - pos, &stream_id);
	if (ret < 0) {
		return ret;
	}

	pos += ret;

	/* Offset (optional) */
	if (has_offset) {
		ret = quic_get_len(&buf[pos], len - pos, &offset);
		if (ret < 0) {
			return ret;
		}

		pos += ret;
	}

	/* Length (optional) */
	if (has_length) {
		ret = quic_get_len(&buf[pos], len - pos, &data_len);
		if (ret < 0) {
			return ret;
		}

		pos += ret;
	} else {
		/* No length field means data extends to end of packet */
		data_len = len - pos;
	}

	if (pos + data_len > len) {
		NET_DBG("[EP:%p/%d] STREAM frame data exceeds packet length",
			ep, quic_get_by_ep(ep));
		return -EINVAL;
	}

	NET_DBG("[EP:%p/%d] STREAM frame: id=%" PRIu64 ", offset=%" PRIu64
		", len=%" PRIu64 ", fin=%d",
		ep, quic_get_by_ep(ep), stream_id, offset, data_len, is_fin);

	ret = quic_check_not_send_only(ep, stream_id, "STREAM");
	if (ret < 0) {
		return ret;
	}

	/* Find the connection context for the accepting endpoint */
	conn = quic_find_context(ep);
	if (conn == NULL) {
		NET_DBG("[EP:%p/%d] No connection context for endpoint", ep, quic_get_by_ep(ep));
		return -ENOENT;
	}

	/* Find or create the stream */
	stream = quic_find_stream(conn, ep, stream_id);
	if (stream == NULL) {
		bool local_init = ((stream_id & 1U) != 0U) == ep->is_server;
		struct quic_stream_seq_set *opened =
			((stream_id & 2U) == 0U) ? &ep->rx_sl.opened_bidi : &ep->rx_sl.opened_uni;

		/* Stream IDs are used in order (RFC 9000 ch. 2.1), so a stream
		 * of ours with an ID below the next one we would open was
		 * opened before, and one at or above it was never created. A
		 * STREAM frame for a stream of ours that was never created is
		 * a connection error of type STREAM_STATE_ERROR (ch. 19.8).
		 */
		if (local_init && (stream_id >> 2) >= *quic_stream_id_counter(conn, stream_id)) {
			NET_DBG("[EP:%p/%d] STREAM frame for stream %" PRIu64
				" that was never opened",
				ep, quic_get_by_ep(ep), stream_id);
			quic_endpoint_send_connection_close(
				ep, QUIC_ERROR_STREAM_STATE_ERROR,
				"STREAM for a stream that was never opened");
			return -EPROTO;
		}

		/* A stream that is not found can be one that was closed
		 * already, and the frame a late one, for example a FIN that
		 * crossed our STOP_SENDING. All its data was received or is
		 * not wanted any more, so the frame is discarded (RFC 9000
		 * ch. 3.2) instead of opening the stream again.
		 */
		if (local_init || stream_seq_was_opened(opened, stream_id >> 2)) {
			NET_DBG("[EP:%p/%d] STREAM frame for closed stream %" PRIu64 " ignored",
				ep, quic_get_by_ep(ep), stream_id);
			ret = quic_rx_closed_stream_data(ep, stream_id, offset + data_len,
							 is_fin);
			if (ret < 0) {
				return ret;
			}

			*consumed = pos + data_len;

			return pos + data_len;
		}

		/*
		 * This is a new peer-initiated stream. Before allocating a slot,
		 * verify the peer has not exceeded the stream limit we advertised.
		 *
		 * RFC 9000 ch. 4.6: if a peer opens more streams than permitted,
		 * the endpoint MUST close the connection with STREAM_LIMIT_ERROR.
		 *
		 * Stream ID encoding (RFC 9000 ch. 2.1):
		 *   bit 0 = initiator: 0 = client, 1 = server
		 *   bit 1 = direction: 0 = bidi,   1 = uni
		 *   bits 63-2 = sequence number
		 *
		 * We only count peer-initiated streams against our rx_sl budget.
		 * Peer-initiated: bit0==0 when we are server, bit0==1 when client.
		 */
		bool peer_init = ((stream_id & 1u) == 0u) == ep->is_server;
		bool is_bidi = (stream_id & 2u) == 0u;
		uint64_t stream_seq = stream_id >> 2;

		if (peer_init) {
			uint64_t limit = is_bidi ? ep->rx_sl.max_bidi : ep->rx_sl.max_uni;

			/* The stream IDs a peer leaves unused count against
			 * its limit too, so with the limit kept there is
			 * always room to remember them.
			 */
			if (stream_seq >= limit || !stream_seq_gaps_fit(opened, stream_seq)) {
				NET_ERR("[EP:%p/%d] Stream %" PRIu64
					" exceeds our %s limit %" PRIu64
					", sending STREAM_LIMIT_ERROR",
					ep, quic_get_by_ep(ep), stream_id,
					is_bidi ? "bidi" : "uni", limit);
				quic_endpoint_send_connection_close(
					ep,
					QUIC_ERROR_STREAM_LIMIT_ERROR,
					"stream limit exceeded");
				return -EPROTO;
			}

			/* Consume one slot from the open-stream budget */
			if (is_bidi) {
				ep->rx_sl.open_bidi++;
				ep->rx_sl.total_bidi++;
			} else {
				ep->rx_sl.open_uni++;
				ep->rx_sl.total_uni++;
			}
		}

		/* New stream from peer, create and queue for accept */
		stream = quic_create_stream_from_peer(conn, ep, stream_id);
		if (stream == NULL) {
			/* Pool exhausted, roll back the counters we just
			 * incremented.
			 */
			if (peer_init) {
				quic_stream_limit_give_back(ep, is_bidi);
			}

			NET_DBG("[CO:%p/%d] Failed to create stream %" PRIu64,
				conn, quic_get_by_conn(conn), stream_id);
			return -ENOMEM;
		}

		if (!local_init) {
			stream_seq_mark_opened(opened, stream_id >> 2);
		}

		/* The reference of the new stream goes to the accept queue,
		 * where the application can take the stream and close it at
		 * once. Keep one until the data of this frame is delivered.
		 */
		quic_stream_ref(stream);

		/* Queue for accept() call. The socket can be closed while
		 * the stream was set up, and the stream is released then.
		 */
		if (!quic_ctx_queue_incoming_stream(conn, stream)) {
			/* The stream was released without its endpoint, so
			 * its release gave nothing back to the stream limit.
			 * The frame is consumed: an error would drop the rest
			 * of the packet and the peer would send it again.
			 */
			if (peer_init) {
				quic_stream_limit_give_back(ep, is_bidi);
			}

			*consumed = pos + data_len;
			ret = pos + data_len;
			goto out;
		}

		NET_DBG("[CO:%p/%d] Queued new incoming stream %" PRIu64 " for accept on sock %d",
			conn, quic_get_by_conn(conn), stream_id, conn->sock);

		k_yield();
	}

	/* Deliver data to the stream */
	ret = quic_stream_receive_data(stream, offset, &buf[pos], data_len, is_fin);
	if (ret < 0 && ret != -EAGAIN) {
		/* A fatal receive error. -EAGAIN is not fatal: it only means the
		 * data was out of order and has been stashed for later reassembly.
		 */
		NET_DBG("[CO:%p/%d] Failed to deliver stream data: %d",
			conn, quic_get_by_conn(conn), ret);
		goto out;
	}

	if (level == QUIC_SECRET_LEVEL_EARLY) {
		/* RFC 9001 4.6.1: the amount of 0-RTT data a client may send is
		 * bounded by the connection's flow-control limits (transport
		 * parameters), which quic_stream_receive_data() enforces above.
		 * Mark that this stream carried accepted early data only after the
		 * data has actually been accepted (delivered in order, or stashed
		 * on -EAGAIN), so a fatal receive error does not leave the stream
		 * wrongly flagged and trigger replay protection (e.g. HTTP/3 425)
		 * for early data that was never accepted.
		 */
		stream->received_early_data = true;
	}

	*consumed = pos + data_len;
	ret = pos + data_len;

out:
	quic_stream_unref(stream);

	return ret;
}

/*
 * Stub handlers for other frame types
 */
/* Charge and credit the connection window for bytes the application never
 * reads: the peer counted them, so they are charged like data received and
 * handed back, the window being shared with the application thread that
 * reads. Only the receive thread charges, so that it alone writes the count
 * of bytes received. A MAX_DATA goes out at once for a one-off event such
 * as a reset, out of the reply budget of the payload when the event is a
 * frame, and at the usual threshold for data discarded frame by frame or
 * left unread by a close.
 */
static void quic_rx_credit(struct quic_endpoint *ep, uint64_t charged, uint64_t credited,
			   bool at_once, struct quic_reply_budget *budget)
{
	k_spinlock_key_t key = k_spin_lock(&ep->rx_fc.lock);
	uint64_t threshold;
	bool update = false;

	if (charged > 0U) {
		ep->rx_fc.bytes_received += charged;
	}

	ep->rx_fc.max_data += credited;

	/* A share of all that was announced outgrows the window, so no more
	 * than half the window is held back.
	 */
	threshold = ep->rx_fc.max_data_sent /
		    (uint64_t)(100 / CONFIG_QUIC_STREAM_RX_WINDOW_UPDATE_THRESHOLD);
	threshold = MIN(threshold, (uint64_t)(CONFIG_QUIC_INITIAL_MAX_DATA / 2));
	if (ep->rx_fc.max_data > ep->rx_fc.max_data_sent &&
	    (at_once || ep->rx_fc.max_data > ep->rx_fc.max_data_sent + threshold)) {
		/* The reply to a frame comes out of the budget of its payload */
		update = true;
		if (budget != NULL) {
			update = quic_reply_budget_take(budget);
		}
	}

	if (update) {
		ep->rx_fc.max_data_sent = ep->rx_fc.max_data;
	}

	k_spin_unlock(&ep->rx_fc.lock, key);

	if (update) {
		(void)quic_send_max_data(ep);
	}
}

/* A stream is released: what was charged for it and never read is credited
 * back, told to the peer with the usual MAX_DATA threshold as a close is
 * not urgent.
 */
ZTESTABLE_STATIC void quic_rx_stream_closed(struct quic_endpoint *ep, struct quic_stream *stream)
{
	uint64_t unread = stream->highest_offset_received - stream->rx_credited;

	if (unread > 0U) {
		quic_rx_credit(ep, 0, unread, false, NULL);
	}
}

/* The streams followed after their close are looked up under rx_fc.lock:
 * the application thread adds them as it closes streams, the receive
 * thread updates and drops them.
 */
static struct quic_closed_stream_rx *quic_rx_closed_stream_find(struct quic_endpoint *ep,
								 uint64_t stream_id)
{
	ARRAY_FOR_EACH_PTR(ep->rx_fc.closed, entry) {
		if (entry->stream_id == stream_id) {
			return entry;
		}
	}

	return NULL;
}

/* A stream released before its final size is known is followed, so that
 * what the peer sends on it later is credited too. Once every entry is in
 * use they are taken over in turn, and the credit of that stream is given
 * up with it.
 */
ZTESTABLE_STATIC void quic_rx_stream_follow(struct quic_endpoint *ep, struct quic_stream *stream)
{
	struct quic_closed_stream_rx *entry;
	k_spinlock_key_t key;

	if (stream->final_size_known || quic_stream_id_is_send_only(ep, stream->id)) {
		return;
	}

	key = k_spin_lock(&ep->rx_fc.lock);

	entry = quic_rx_closed_stream_find(ep, QUIC_STREAM_ID_UNASSIGNED);
	if (entry == NULL) {
		entry = &ep->rx_fc.closed[ep->rx_fc.closed_next];
		ep->rx_fc.closed_next++;
		if (ep->rx_fc.closed_next == ARRAY_SIZE(ep->rx_fc.closed)) {
			ep->rx_fc.closed_next = 0;
		}
	}

	entry->stream_id = stream->id;
	entry->received = stream->highest_offset_received;
	entry->limit = stream->local_max_data;

	k_spin_unlock(&ep->rx_fc.lock, key);
}

/* Data for a stream followed after its close: what the peer charged for it
 * is credited back, and the stream is not followed any more once its final
 * size is known.
 */
static int quic_rx_closed_stream_data(struct quic_endpoint *ep, uint64_t stream_id,
				      uint64_t end, bool is_fin)
{
	k_spinlock_key_t key = k_spin_lock(&ep->rx_fc.lock);
	struct quic_closed_stream_rx *entry = quic_rx_closed_stream_find(ep, stream_id);
	uint64_t new_bytes = 0;
	uint64_t error = QUIC_ERROR_NO_ERROR;

	if (entry != NULL) {
		if (is_fin && end < entry->received) {
			error = QUIC_ERROR_FINAL_SIZE_ERROR;
		} else if (end > entry->received) {
			new_bytes = end - entry->received;
			if (end > entry->limit ||
			    new_bytes > ep->rx_fc.max_data - ep->rx_fc.bytes_received) {
				error = QUIC_ERROR_FLOW_CONTROL_ERROR;
			} else {
				entry->received = end;
			}
		} else {
			/* No new bytes to charge */
		}

		if (error == QUIC_ERROR_NO_ERROR && is_fin) {
			entry->stream_id = QUIC_STREAM_ID_UNASSIGNED;
		}
	}

	k_spin_unlock(&ep->rx_fc.lock, key);

	if (error != QUIC_ERROR_NO_ERROR) {
		NET_DBG("[EP:%p/%d] Data for closed stream %" PRIu64 " against its final size "
			"or flow control", ep, quic_get_by_ep(ep), stream_id);
		quic_endpoint_send_connection_close(ep, error,
						    "stream data against the final size "
						    "or flow control");
		return -EPROTO;
	}

	if (new_bytes > 0U) {
		quic_rx_credit(ep, new_bytes, new_bytes, false, NULL);
	}

	return 0;
}

/* A RESET_STREAM for a stream followed after its close: the rest up to the
 * final size is credited back and the stream is not followed any more.
 */
static int quic_rx_closed_stream_reset(struct quic_endpoint *ep, uint64_t stream_id,
				       uint64_t final_size, struct quic_reply_budget *budget)
{
	k_spinlock_key_t key = k_spin_lock(&ep->rx_fc.lock);
	struct quic_closed_stream_rx *entry = quic_rx_closed_stream_find(ep, stream_id);
	uint64_t error = QUIC_ERROR_NO_ERROR;
	uint64_t rest = 0;

	if (entry != NULL) {
		if (final_size < entry->received) {
			error = QUIC_ERROR_FINAL_SIZE_ERROR;
		} else if (final_size > entry->limit ||
			   final_size - entry->received >
			   ep->rx_fc.max_data - ep->rx_fc.bytes_received) {
			error = QUIC_ERROR_FLOW_CONTROL_ERROR;
		} else {
			rest = final_size - entry->received;
			entry->stream_id = QUIC_STREAM_ID_UNASSIGNED;
		}
	}

	k_spin_unlock(&ep->rx_fc.lock, key);

	if (error != QUIC_ERROR_NO_ERROR) {
		NET_DBG("[EP:%p/%d] RESET_STREAM for closed stream %" PRIu64 " against its "
			"final size or flow control", ep, quic_get_by_ep(ep), stream_id);
		quic_endpoint_send_connection_close(ep, error,
						    "RESET_STREAM against the final size "
						    "or flow control");
		return -EPROTO;
	}

	if (rest > 0U) {
		quic_rx_credit(ep, rest, rest, true, budget);
	}

	return 0;
}

/* A RESET_STREAM for a stream that is not found. A stream of ours that was
 * never opened cannot be reset, as it cannot take a STREAM or STOP_SENDING
 * frame (RFC 9000 ch. 19.5, 19.8). One that was opened, like a stream of the
 * peer's that was, is closed by the application already and is credited what
 * the peer charged for it since. A stream the peer never sent data on is
 * opened by the reset (ch. 2.1), its slot free again at once as nothing is
 * read from it (ch. 4.6), and its final size counts like data (ch. 4.5), all
 * of it unreadable. The replies come out of the reply budget of the
 * payload: a flood of such frames opens no more than that many replies.
 */
static int quic_reset_unknown_stream(struct quic_endpoint *ep, uint64_t stream_id,
				     uint64_t final_size, int pos,
				     struct quic_reply_budget *budget)
{
	bool is_bidi = (stream_id & 2U) == 0U;
	bool is_local = quic_stream_id_is_local(ep, stream_id);
	uint64_t seq = stream_id >> 2;
	struct quic_stream_seq_set *opened = is_bidi ? &ep->rx_sl.opened_bidi
						     : &ep->rx_sl.opened_uni;
	int stream_type;
	int ret;

	if (is_local) {
		struct quic_context *conn = quic_find_context(ep);

		if (conn != NULL && seq >= *quic_stream_id_counter(conn, stream_id)) {
			NET_DBG("[EP:%p/%d] RESET_STREAM for stream %" PRIu64
				" that was never opened", ep, quic_get_by_ep(ep), stream_id);
			quic_endpoint_send_connection_close(
				ep, QUIC_ERROR_STREAM_STATE_ERROR,
				"RESET_STREAM for a stream that was never opened");
			return -EPROTO;
		}
	}

	if (is_local || stream_seq_was_opened(opened, seq)) {
		ret = quic_rx_closed_stream_reset(ep, stream_id, final_size, budget);

		return ret < 0 ? ret : pos;
	}

	/* The stream is within the limit, which the caller checked */
	if (!stream_seq_gaps_fit(opened, seq)) {
		NET_DBG("[EP:%p/%d] RESET_STREAM for stream %" PRIu64 " over the limit",
			ep, quic_get_by_ep(ep), stream_id);
		quic_endpoint_send_connection_close(ep, QUIC_ERROR_STREAM_LIMIT_ERROR,
						    "RESET_STREAM for a stream over the limit");
		return -EPROTO;
	}

	/* The limits a stream of the peer's of that direction gets */
	stream_type = (is_bidi ? 0 : QUIC_STREAM_UNIDIRECTIONAL) |
		      (ep->is_server ? 0 : QUIC_STREAM_SERVER);
	if (final_size > quic_stream_local_rx_limit(ep, stream_type) ||
	    final_size > quic_rx_window_left(ep)) {
		NET_DBG("[EP:%p/%d] RESET_STREAM for stream %" PRIu64 " exceeds flow control",
			ep, quic_get_by_ep(ep), stream_id);
		quic_endpoint_send_connection_close(ep, QUIC_ERROR_FLOW_CONTROL_ERROR,
						    "RESET_STREAM final size exceeds "
						    "flow control");
		return -EPROTO;
	}

	stream_seq_mark_opened(opened, seq);
	if (is_bidi) {
		ep->rx_sl.total_bidi++;
		ep->rx_sl.max_bidi++;
	} else {
		ep->rx_sl.total_uni++;
		ep->rx_sl.max_uni++;
	}

	quic_rx_credit(ep, final_size, final_size, true, budget);
	if (quic_reply_budget_take(budget)) {
		(void)quic_send_max_streams(ep, is_bidi);
	} else if (is_bidi) {
		ep->rx_sl.max_bidi_pending = true;
	} else {
		ep->rx_sl.max_uni_pending = true;
	}

	return pos;
}

/* The stream limits raised while handling a payload whose reply budget was
 * used up are told now, once each, outside the budget.
 */
static void quic_send_pending_max_streams(struct quic_endpoint *ep)
{
	if (ep->rx_sl.max_bidi_pending) {
		ep->rx_sl.max_bidi_pending = false;
		(void)quic_send_max_streams(ep, true);
	}

	if (ep->rx_sl.max_uni_pending) {
		ep->rx_sl.max_uni_pending = false;
		(void)quic_send_max_streams(ep, false);
	}
}

static int handle_reset_stream_frame(struct quic_endpoint *ep,
				     const uint8_t *buf, size_t len,
				     struct quic_reply_budget *budget)
{
	uint64_t stream_id, error_code, final_size;
	uint64_t unreceived, unreadable;
	struct quic_stream *stream;
	int pos = 1;
	int ret;

	ret = quic_get_len(&buf[pos], len - pos, &stream_id);
	if (ret < 0) {
		return ret;
	}

	pos += ret;

	ret = quic_get_len(&buf[pos], len - pos, &error_code);
	if (ret < 0) {
		return ret;
	}

	pos += ret;

	ret = quic_get_len(&buf[pos], len - pos, &final_size);
	if (ret < 0) {
		return ret;
	}

	pos += ret;

	NET_DBG("[EP:%p/%d] RESET_STREAM: stream=%" PRIu64 ", error=0x%" PRIx64
		", final_size=%" PRIu64,
		ep, quic_get_by_ep(ep), stream_id, error_code, final_size);

	ret = quic_check_not_send_only(ep, stream_id, "RESET_STREAM");
	if (ret < 0) {
		return ret;
	}

	ret = quic_check_stream_limit(ep, stream_id, "RESET_STREAM");
	if (ret < 0) {
		return ret;
	}

	stream = quic_find_stream_by_id(ep, stream_id);
	if (stream == NULL) {
		return quic_reset_unknown_stream(ep, stream_id, final_size, pos, budget);
	}

	k_mutex_lock(&stream->cond.data_available, K_FOREVER);

	/* RFC 9000 ch. 4.5: the final size cannot be below the data received
	 * on the stream already, nor differ from a final size known already.
	 */
	if (final_size < stream->highest_offset_received ||
	    (stream->final_size_known && final_size != stream->peer_final_size)) {
		NET_DBG("[ST:%p/%d] RESET_STREAM final size %" PRIu64
			" against %" PRIu64 " bytes received, final size %" PRIu64,
			stream, quic_get_by_stream(stream), final_size,
			stream->highest_offset_received,
			stream->final_size_known ? stream->peer_final_size : 0U);
		k_mutex_unlock(&stream->cond.data_available);
		quic_endpoint_send_connection_close(ep, QUIC_ERROR_FINAL_SIZE_ERROR,
						    "RESET_STREAM changes the final size");
		quic_stream_unref(stream);
		return -EPROTO;
	}

	/* A repeat of a RESET_STREAM taken already, sent again by a peer
	 * that did not see it acknowledged: all of it was accounted for the
	 * first time.
	 */
	if (atomic_get(&stream->peer_reset_received) != 0) {
		k_mutex_unlock(&stream->cond.data_available);
		quic_stream_unref(stream);
		return pos;
	}

	/* RFC 9000 ch. 4.5: the final size counts against the flow control
	 * limits like data would. The bytes between the data received and
	 * the final size were never charged.
	 */
	unreceived = final_size - stream->highest_offset_received;
	if (final_size > stream->local_max_data || unreceived > quic_rx_window_left(ep)) {
		NET_DBG("[ST:%p/%d] RESET_STREAM final size %" PRIu64
			" exceeds flow control",
			stream, quic_get_by_stream(stream), final_size);
		k_mutex_unlock(&stream->cond.data_available);
		quic_endpoint_send_connection_close(ep, QUIC_ERROR_FLOW_CONTROL_ERROR,
						    "RESET_STREAM final size exceeds "
						    "flow control");
		quic_stream_unref(stream);
		return -EPROTO;
	}

	/* What the application can still read, the contiguous data in the
	 * buffer, is credited back as it is read or when the stream is
	 * closed; everything else up to the final size, segments held behind
	 * a gap included, is never read and is credited back now, as far as
	 * it was not already. The segments are dropped with the rest of what
	 * is in flight.
	 */
	unreadable = final_size - stream->rx_credited -
		     (stream->rx_buf.tail - stream->rx_buf.head);
	stream->rx_credited += unreadable;
	stream->rx_buf.ooo_count = 0;
	stream->highest_offset_received = final_size;
	stream->fc_bytes_received += unreceived;

	/* Keep the code of the reset for the application, which reads it
	 * with ZSOCK_QUIC_SO_STREAM_PEER_RESET_CODE.
	 */
	stream->peer_reset_error_code = error_code;
	stream->peer_final_size = final_size;
	stream->final_size_known = true;
	atomic_set(&stream->peer_reset_received, 1);

	/*
	 * Mark the read half as closed, so that data still in flight is
	 * dropped, and wake any thread blocked in quic_stream_recv() so it
	 * reads the reset rather than blocking forever.
	 */
	stream->read_closed = true;
	stream->rx_buf.fin_received = true;  /* unblocks the wait loop */

	k_poll_signal_raise(&stream->recv.signal, 0);
	k_condvar_signal(&stream->cond.recv);
	k_mutex_unlock(&stream->cond.data_available);

	NET_DBG("[ST:%p/%d] RESET_STREAM: woke blocked readers on "
		"stream %" PRIu64, stream, quic_get_by_stream(stream),
		stream_id);

	quic_stream_unref(stream);
	quic_rx_credit(ep, unreceived, unreadable, true, budget);

	return pos;
}

static int quic_send_reset_stream(struct quic_endpoint *ep,
				  uint64_t stream_id,
				  uint64_t error_code,
				  uint64_t final_size)
{
	uint8_t frame[32];
	uint64_t sent_pn = UINT64_MAX;
	int pos = 0;
	int ret;
	int n;

	frame[pos++] = QUIC_FRAME_TYPE_RESET_STREAM;

	n = quic_put_varint(&frame[pos], sizeof(frame) - pos, stream_id);
	if (n <= 0) {
		return -EINVAL;
	}
	pos += n;

	n = quic_put_varint(&frame[pos], sizeof(frame) - pos, error_code);
	if (n <= 0) {
		return -EINVAL;
	}
	pos += n;

	/* The final size of the stream (RFC 9000 ch. 4.5) */
	n = quic_put_varint(&frame[pos], sizeof(frame) - pos, final_size);
	if (n <= 0) {
		return -EINVAL;
	}
	pos += n;

#if defined(CONFIG_NET_TEST)
	quic_test_reset_final_size = final_size;
	quic_test_reset_error_code = error_code;
#endif

	NET_DBG("[EP:%p/%d] Sending RESET_STREAM: stream=%" PRIu64
		" error=0x%" PRIx64,
		ep, quic_get_by_ep(ep), stream_id, error_code);

	ret = quic_send_packet_with_pn(ep, QUIC_SECRET_LEVEL_APPLICATION, frame, pos, &sent_pn);
	if (ret < 0) {
		return ret;
	}

	/* Loss recovery sends the frame again until a RESET_STREAM for the
	 * stream is acknowledged (RFC 9000 ch. 13.3)
	 */
	quic_annotate_sent_reset_stream(ep, QUIC_SECRET_LEVEL_APPLICATION, sent_pn, stream_id,
					error_code, final_size);

	return 0;
}

/**
 * @brief Send STOP_SENDING frame (RFC 9000 ch. 19.5)
 *
 * Tells the peer to stop sending on this stream. The peer must respond
 * with RESET_STREAM. Used when we close the read half of a stream before
 * all data has been received (SHUT_RD).
 *
 * @param ep          The endpoint
 * @param stream_id   Stream to stop
 * @param error_code  Application error code (H3_NO_ERROR = 0x0100 for clean stop)
 * @return 0 on success, negative errno on error
 */
static int quic_send_stop_sending(struct quic_endpoint *ep,
				  uint64_t stream_id,
				  uint64_t error_code)
{
	uint8_t frame[32];
	int pos = 0;
	int varint_len;

	frame[pos++] = QUIC_FRAME_TYPE_STOP_SENDING;

	varint_len = quic_put_varint(&frame[pos], sizeof(frame) - pos, stream_id);
	if (varint_len <= 0) {
		return -EINVAL;
	}
	pos += varint_len;

	varint_len = quic_put_varint(&frame[pos], sizeof(frame) - pos, error_code);
	if (varint_len <= 0) {
		return -EINVAL;
	}
	pos += varint_len;

	NET_DBG("[EP:%p/%d] Sending STOP_SENDING: stream=%" PRIu64 " error=0x%" PRIx64,
		ep, quic_get_by_ep(ep), stream_id, error_code);

	return quic_send_packet(ep, QUIC_SECRET_LEVEL_APPLICATION, frame, pos);
}

/*
 * Reset the sending part of a stream, for a STOP_SENDING from the peer or on
 * request of the application. The first reset fixes the final size and the
 * error code, and every RESET_STREAM for the stream carries the same values:
 * "The content of a RESET_STREAM frame MUST NOT change when it is sent
 * again" (RFC 9000 ch. 13.3).
 *
 * The final size is the end of the data queued for sending by then, which
 * can be more than bytes_sent while a send is under way or a rejected 0-RTT
 * replay is pending. The send paths check tx_reset under the same lock
 * before they queue or replay data, so nothing is sent past the final size.
 * The peer counts the final size against connection flow control (RFC 9000
 * ch. 4.5), so the sent counters are raised to it here and the send paths
 * leave them alone once the stream is reset. A sender waiting for room is
 * woken up.
 *
 * @param error_code In: the code to reset with. Out: the code of the
 *                   first reset.
 * @param final_size Out: the final size of the first reset.
 *
 * @return true if the stream was reset already.
 */
static bool quic_stream_reset_sending(struct quic_endpoint *ep, struct quic_stream *stream,
				      uint64_t *error_code, uint64_t *final_size)
{
	bool repeated;

	k_mutex_lock(&stream->tx_lock, K_FOREVER);

	repeated = stream->tx_reset;
	if (!repeated) {
		stream->tx_reset = true;
		stream->tx_reset_error_code = *error_code;
		stream->tx_final_size = stream->tx_buf.base_offset + stream->tx_buf.len;

		if (stream->tx_final_size > stream->bytes_sent) {
			ep->tx_fc.bytes_sent += stream->tx_final_size - stream->bytes_sent;
			stream->bytes_sent = stream->tx_final_size;
		}
	}

	*error_code = stream->tx_reset_error_code;
	*final_size = stream->tx_final_size;

	k_mutex_unlock(&stream->tx_lock);

	/* A sender that waits in poll() for room is woken up: nothing more
	 * is sent on the stream and its next send fails.
	 */
	if (!repeated) {
		k_poll_signal_raise(&stream->send.signal, 0);
	}

	return repeated;
}

static int handle_stop_sending_frame(struct quic_endpoint *ep,
				     const uint8_t *buf, size_t len,
				     struct quic_reply_budget *budget)
{
	uint64_t stream_id, error_code;
	struct quic_stream *stream;
	uint64_t final_size;
	bool local_init;
	bool repeated;
	bool is_uni;
	int pos = 1;
	int ret;

	ret = quic_get_len(&buf[pos], len - pos, &stream_id);
	if (ret < 0) {
		return ret;
	}

	pos += ret;

	ret = quic_get_len(&buf[pos], len - pos, &error_code);
	if (ret < 0) {
		return ret;
	}

	pos += ret;

	NET_DBG("[EP:%p/%d] STOP_SENDING: stream=%" PRIu64 ", error=0x%" PRIx64,
		ep, quic_get_by_ep(ep), stream_id, error_code);

	/* Stream ID encoding (RFC 9000 ch. 2.1): bit 0 is the initiator,
	 * 0 for the client and 1 for the server, bit 1 is set for a
	 * unidirectional stream.
	 */
	local_init = ((stream_id & 1U) != 0U) == ep->is_server;
	is_uni = (stream_id & 2U) != 0U;

	/* RFC 9000 ch. 19.5: a unidirectional stream opened by the peer is
	 * receive-only for us, there is nothing we could stop sending on it.
	 * The frame is a connection error of type STREAM_STATE_ERROR.
	 */
	if (is_uni && !local_init) {
		NET_DBG("[EP:%p/%d] STOP_SENDING for receive-only stream %" PRIu64,
			ep, quic_get_by_ep(ep), stream_id);
		quic_endpoint_send_connection_close(ep, QUIC_ERROR_STREAM_STATE_ERROR,
						    "STOP_SENDING for a receive-only stream");
		return -EPROTO;
	}

	ret = quic_check_stream_limit(ep, stream_id, "STOP_SENDING");
	if (ret < 0) {
		return ret;
	}

	/*
	 * RFC 9000 ch. 3.5: a sender that receives STOP_SENDING MUST respond
	 * with either RESET_STREAM or a stream FIN. Send RESET_STREAM to
	 * immediately release our TX side, then wake a sender that waits on
	 * the stream, whose next send fails.
	 *
	 * Re-use the peer's error code so the HTTP layer (and any logging)
	 * can see why the stream was reset.
	 *
	 * Every stream is answered, but one payload can carry a great many
	 * STOP_SENDING frames and the RESET_STREAM is a packet of its own.
	 * The first frame for a stream is always answered, which is bounded
	 * by the number of streams. A frame for a stream that was reset
	 * already is a repeat, sent by a peer that did not get our
	 * RESET_STREAM: it is answered again, but out of the reply budget of
	 * the payload.
	 */
	stream = quic_find_stream_by_id(ep, stream_id);
	if (stream == NULL && local_init) {
		struct quic_context *conn = quic_find_context(ep);

		/* RFC 9000 ch. 19.5: a STOP_SENDING for a stream of ours that
		 * was never created is a connection error of type
		 * STREAM_STATE_ERROR. A stream that is not found can also be
		 * one that is closed already, which is fine, so only an ID
		 * past everything opened so far is taken as never created.
		 */
		if (conn != NULL && (stream_id >> 2) >= *quic_stream_id_counter(conn, stream_id)) {
			NET_DBG("[EP:%p/%d] STOP_SENDING for stream %" PRIu64
				" that was never opened",
				ep, quic_get_by_ep(ep), stream_id);
			quic_endpoint_send_connection_close(
				ep, QUIC_ERROR_STREAM_STATE_ERROR,
				"STOP_SENDING for a stream that was never opened");
			return -EPROTO;
		}
	}

	if (stream == NULL) {
		return pos;
	}

	/* The RESET_STREAM carries the code of the STOP_SENDING (RFC 9000
	 * ch. 3.5), unless the stream was reset already, by an earlier
	 * STOP_SENDING or by the application.
	 */
	repeated = quic_stream_reset_sending(ep, stream, &error_code, &final_size);

	if (repeated) {
		if (quic_reply_budget_take(budget)) {
			quic_send_reset_stream(ep, stream_id, error_code, final_size);
		}
	} else {
		/* Send RESET_STREAM, our TX side is being abandoned */
		quic_send_reset_stream(ep, stream_id, error_code, final_size);

		/* Only the sending part is stopped, the peer may go on
		 * sending (RFC 9000 ch. 3.5), so the receiving part is left
		 * alone. quic_stream_reset_sending() woke a sender that waits
		 * for room: its next send fails.
		 */
		NET_DBG("[ST:%p/%d] STOP_SENDING: sent RESET_STREAM and woke "
			"the sender of stream %" PRIu64,
			stream, quic_get_by_stream(stream), stream_id);
	}

	if (stream != NULL) {
		/* A stream the application closed waited for the ACKs of
		 * data that is not sent again after the reset (RFC 9000
		 * ch. 19.4).
		 */
		if (quic_stream_kept_end(stream)) {
			quic_stream_unref(stream);
		}

		quic_stream_unref(stream);
	}

	return pos;
}

static int handle_new_token_frame(struct quic_endpoint *ep,
				  const uint8_t *buf, size_t len)
{
	uint64_t token_len;
	int pos = 1;
	int ret;

	ret = quic_get_len(&buf[pos], len - pos, &token_len);
	if (ret < 0) {
		return ret;
	}

	pos += ret;

	if (pos + token_len > len) {
		return -EINVAL;
	}

	NET_DBG("[EP:%p/%d] NEW_TOKEN: len=%" PRIu64, ep, quic_get_by_ep(ep), token_len);

	if (!ep->is_server) {
		quic_token_cache_store(net_sad(&ep->remote_addr), &buf[pos], token_len);
	}

	return pos + token_len;
}

static int handle_max_data_frame(struct quic_endpoint *ep,
				 const uint8_t *buf, size_t len)
{
	uint64_t max_data;
	int pos = 1;
	int ret;

	ret = quic_get_len(&buf[pos], len - pos, &max_data);
	if (ret < 0) {
		return ret;
	}

	pos += ret;

	/* Update connection-level TX flow control if increased */
	if (max_data > ep->tx_fc.max_data) {
		struct quic_stream *stream, *tmp;
		struct quic_context *ctx;

		NET_DBG("[EP:%p/%d] MAX_DATA: %" PRIu64 " -> %" PRIu64 " (delta=%" PRIu64 ")",
			ep, quic_get_by_ep(ep), ep->tx_fc.max_data, max_data,
			max_data - ep->tx_fc.max_data);

		ep->tx_fc.max_data = max_data;

		/* Signal all streams on this endpoint that they may be writable now.
		 * Connection-level flow control affects all streams.
		 */
		ctx = quic_find_context(ep);
		if (ctx != NULL) {
			k_mutex_lock(&contexts_lock, K_FOREVER);
			k_mutex_lock(&streams_lock, K_FOREVER);

			SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&ctx->streams, stream, tmp, node) {
				if (stream->ep == ep) {
					k_poll_signal_raise(&stream->send.signal, 0);
				}
			}

			k_mutex_unlock(&streams_lock);
			k_mutex_unlock(&contexts_lock);
		}

		if (IS_ENABLED(CONFIG_QUIC_0RTT) &&
		    ep->crypto.tls.early_data_rejected) {
			(void)quic_replay_rejected_early_data(ep);
		}
	} else {
		NET_DBG("[EP:%p/%d] MAX_DATA: %" PRIu64 " (no change)",
			ep, quic_get_by_ep(ep), max_data);
	}

	return pos;
}

static int handle_max_stream_data_frame(struct quic_endpoint *ep,
					const uint8_t *buf, size_t len)
{
	uint64_t stream_id, max_stream_data;
	struct quic_stream *stream;
	int pos = 1;
	int ret;

	ret = quic_get_len(&buf[pos], len - pos, &stream_id);
	if (ret < 0) {
		return ret;
	}

	pos += ret;

	ret = quic_get_len(&buf[pos], len - pos, &max_stream_data);
	if (ret < 0) {
		return ret;
	}

	pos += ret;

	/* RFC 9000 ch. 19.10: a unidirectional stream opened by the peer is
	 * receive-only for us, there is nothing we could send on it. The
	 * frame is a connection error of type STREAM_STATE_ERROR.
	 */
	if (quic_stream_id_is_receive_only(ep, stream_id)) {
		NET_DBG("[EP:%p/%d] MAX_STREAM_DATA for receive-only stream %" PRIu64,
			ep, quic_get_by_ep(ep), stream_id);
		quic_endpoint_send_connection_close(ep, QUIC_ERROR_STREAM_STATE_ERROR,
						    "MAX_STREAM_DATA for a receive-only stream");
		return -EPROTO;
	}

	ret = quic_check_stream_limit(ep, stream_id, "MAX_STREAM_DATA");
	if (ret < 0) {
		return ret;
	}

	/* Find the stream and update its TX flow control */
	stream = quic_find_stream_by_id(ep, stream_id);
	if (stream == NULL && ((stream_id & 1U) != 0U) == ep->is_server) {
		struct quic_context *conn = quic_find_context(ep);

		/* RFC 9000 ch. 19.10: a MAX_STREAM_DATA for a stream of ours
		 * that was never created is a connection error of type
		 * STREAM_STATE_ERROR. A stream that is not found can also be
		 * one that is closed already, which is fine, so only an ID
		 * past everything opened so far is taken as never created.
		 */
		if (conn != NULL && (stream_id >> 2) >= *quic_stream_id_counter(conn, stream_id)) {
			NET_DBG("[EP:%p/%d] MAX_STREAM_DATA for stream %" PRIu64
				" that was never opened",
				ep, quic_get_by_ep(ep), stream_id);
			quic_endpoint_send_connection_close(
				ep, QUIC_ERROR_STREAM_STATE_ERROR,
				"MAX_STREAM_DATA for a stream that was never opened");
			return -EPROTO;
		}
	}

	if (stream != NULL) {
		if (max_stream_data > stream->remote_max_data) {
			NET_DBG("[EP:%p/%d] MAX_STREAM_DATA: stream=%" PRIu64
				", %" PRIu64 " -> %" PRIu64,
				ep, quic_get_by_ep(ep), stream_id,
				stream->remote_max_data, max_stream_data);
			stream->remote_max_data = max_stream_data;
			/* Signal that stream may now be writable */
			k_poll_signal_raise(&stream->send.signal, 0);

			if (IS_ENABLED(CONFIG_QUIC_0RTT) &&
			    ep->crypto.tls.early_data_rejected) {
				(void)quic_replay_rejected_early_data(ep);
			}
		}

		quic_stream_unref(stream);
	} else {
		NET_DBG("[EP:%p/%d] MAX_STREAM_DATA: stream=%" PRIu64
			" not found, max=%" PRIu64,
			ep, quic_get_by_ep(ep), stream_id, max_stream_data);
	}

	return pos;
}

static int handle_max_streams_frame(struct quic_endpoint *ep, int frame_type,
				    const uint8_t *buf, size_t len)
{
	uint64_t max_streams;
	int pos = 1;
	int ret;

	ret = quic_get_len(&buf[pos], len - pos, &max_streams);
	if (ret < 0) {
		return ret;
	}

	pos += ret;

	/* RFC 9000 ch. 19.11: a limit above 2^60 "MUST be treated as a
	 * connection error of type FRAME_ENCODING_ERROR"
	 */
	if (max_streams > QUIC_MAX_STREAMS_LIMIT) {
		NET_DBG("[EP:%p/%d] MAX_STREAMS: limit %" PRIu64 " too large",
			ep, quic_get_by_ep(ep), max_streams);
		return -EINVAL;
	}

	if (frame_type == QUIC_FRAME_TYPE_MAX_STREAMS_BIDI) {
		if (max_streams > ep->peer_params.max_streams_bidi) {
			struct quic_context *ctx;

			NET_DBG("[EP:%p/%d] MAX_STREAMS_BIDI: %" PRIu64 " -> %" PRIu64,
				ep, quic_get_by_ep(ep), ep->peer_params.max_streams_bidi,
				max_streams);
			ep->peer_params.max_streams_bidi = max_streams;

			/* Wake a poll() that waits for a stream to open */
			ctx = quic_find_context(ep);
			if (ctx != NULL) {
				k_poll_signal_raise(&ctx->stream_credit, 0);
			}
		} else {
			NET_DBG("[EP:%p/%d] MAX_STREAMS_BIDI: %" PRIu64 " (no change)",
				ep, quic_get_by_ep(ep), max_streams);
		}
	} else {
		if (max_streams > ep->peer_params.max_streams_uni) {
			NET_DBG("[EP:%p/%d] MAX_STREAMS_UNI: %" PRIu64 " -> %" PRIu64,
				ep, quic_get_by_ep(ep), ep->peer_params.max_streams_uni,
				max_streams);
			ep->peer_params.max_streams_uni = max_streams;
		} else {
			NET_DBG("[EP:%p/%d] MAX_STREAMS_UNI: %" PRIu64 " (no change)",
				ep, quic_get_by_ep(ep), max_streams);
		}
	}

	return pos;
}

static int quic_send_max_data(struct quic_endpoint *ep)
{
	k_spinlock_key_t key = k_spin_lock(&ep->rx_fc.lock);
	uint64_t max_data = ep->rx_fc.max_data;
	uint8_t frame[16];
	int pos = 0;
	int varint_len;

	k_spin_unlock(&ep->rx_fc.lock, key);

	frame[pos++] = QUIC_FRAME_TYPE_MAX_DATA;

	varint_len = quic_put_varint(&frame[pos], sizeof(frame) - pos, max_data);
	if (varint_len <= 0) {
		return -EINVAL;
	}
	pos += varint_len;

	NET_DBG("[EP:%p/%d] Sending MAX_DATA: %" PRIu64, ep, quic_get_by_ep(ep), max_data);

	return quic_send_packet(ep, QUIC_SECRET_LEVEL_APPLICATION, frame, pos);
}

static int quic_send_max_stream_data(struct quic_endpoint *ep,
				     struct quic_stream *stream)
{
	uint8_t frame[24];
	int pos = 0;
	int varint_len;

	frame[pos++] = QUIC_FRAME_TYPE_MAX_STREAM_DATA;

	varint_len = quic_put_varint(&frame[pos], sizeof(frame) - pos, stream->id);
	if (varint_len <= 0) {
		return -EINVAL;
	}
	pos += varint_len;

	varint_len = quic_put_varint(&frame[pos], sizeof(frame) - pos,
				     stream->local_max_data);
	if (varint_len <= 0) {
		return -EINVAL;
	}
	pos += varint_len;

	stream->local_max_data_sent = stream->local_max_data;

	NET_DBG("[EP:%p/%d] Sending MAX_STREAM_DATA: stream=%" PRIu64 ", max=%" PRIu64,
		ep, quic_get_by_ep(ep), stream->id, stream->local_max_data);

	return quic_send_packet(ep, QUIC_SECRET_LEVEL_APPLICATION, frame, pos);
}

/**
 * @brief Send DATA_BLOCKED frame to notify peer that we are blocked
 *
 * This is sent when the sender is blocked by connection-level flow control.
 * The receiver should respond with MAX_DATA to increase the limit.
 *
 * @param ep The endpoint
 * @return 0 on success, negative errno on error
 */
static int quic_send_data_blocked(struct quic_endpoint *ep)
{
	uint8_t frame[16];
	int pos = 0;
	int varint_len;

	/* Only send if we haven't already sent DATA_BLOCKED for this limit */
	if (ep->tx_fc.blocked_sent >= ep->tx_fc.max_data) {
		return 0;
	}

	frame[pos++] = QUIC_FRAME_TYPE_DATA_BLOCKED;

	varint_len = quic_put_varint(&frame[pos], sizeof(frame) - pos,
				     ep->tx_fc.max_data);
	if (varint_len <= 0) {
		return -EINVAL;
	}
	pos += varint_len;

	ep->tx_fc.blocked_sent = ep->tx_fc.max_data;

	NET_DBG("[EP:%p/%d] Sending DATA_BLOCKED: limit=%" PRIu64, ep, quic_get_by_ep(ep),
		ep->tx_fc.max_data);

	return quic_send_packet(ep, QUIC_SECRET_LEVEL_APPLICATION, frame, pos);
}

/**
 * @brief Send STREAM_DATA_BLOCKED frame when stream flow control blocks sending
 *
 * This notifies the peer that we are blocked by stream-level flow control.
 * The peer should respond with MAX_STREAM_DATA to increase the limit.
 *
 * @param ep The endpoint
 * @param stream The stream that is blocked
 * @return 0 on success, negative errno on error
 */
static int quic_send_stream_data_blocked(struct quic_endpoint *ep,
					 struct quic_stream *stream)
{
	uint8_t frame[24];
	int pos = 0;
	int varint_len;

	/* Only send if we haven't already sent STREAM_DATA_BLOCKED for this limit */
	if (stream->blocked_sent >= stream->remote_max_data) {
		return 0;
	}

	frame[pos++] = QUIC_FRAME_TYPE_STREAM_DATA_BLOCKED;

	varint_len = quic_put_varint(&frame[pos], sizeof(frame) - pos, stream->id);
	if (varint_len <= 0) {
		return -EINVAL;
	}
	pos += varint_len;

	varint_len = quic_put_varint(&frame[pos], sizeof(frame) - pos,
				     stream->remote_max_data);
	if (varint_len <= 0) {
		return -EINVAL;
	}
	pos += varint_len;

	stream->blocked_sent = stream->remote_max_data;

	NET_DBG("[EP:%p/%d] Sending STREAM_DATA_BLOCKED: stream=%" PRIu64 ", limit=%" PRIu64,
		ep, quic_get_by_ep(ep), stream->id, stream->remote_max_data);

	return quic_send_packet(ep, QUIC_SECRET_LEVEL_APPLICATION, frame, pos);
}

static int handle_data_blocked_frame(struct quic_endpoint *ep,
				     const uint8_t *buf, size_t len,
				     struct quic_reply_budget *budget)
{
	uint64_t our_max_data;
	k_spinlock_key_t key;
	uint64_t max_data;
	int pos = 1;
	int ret;

	ret = quic_get_len(&buf[pos], len - pos, &max_data);
	if (ret < 0) {
		return ret;
	}

	pos += ret;

	NET_DBG("[EP:%p/%d] DATA_BLOCKED: limit=%" PRIu64,
		ep, quic_get_by_ep(ep), max_data);

	key = k_spin_lock(&ep->rx_fc.lock);
	our_max_data = ep->rx_fc.max_data;
	k_spin_unlock(&ep->rx_fc.lock, key);

	/* Peer is blocked, send MAX_DATA to increase their limit */
	if (our_max_data > max_data && quic_reply_budget_take(budget)) {
		quic_send_max_data(ep);
	}

	return pos;
}

static int handle_stream_data_blocked_frame(struct quic_endpoint *ep,
					    const uint8_t *buf, size_t len,
					    struct quic_reply_budget *budget)
{
	struct quic_stream *stream;
	uint64_t stream_id, max_stream_data;
	int pos = 1;
	int ret;

	ret = quic_get_len(&buf[pos], len - pos, &stream_id);
	if (ret < 0) {
		return ret;
	}

	pos += ret;

	ret = quic_get_len(&buf[pos], len - pos, &max_stream_data);
	if (ret < 0) {
		return ret;
	}

	pos += ret;

	NET_DBG("[EP:%p/%d] STREAM_DATA_BLOCKED: stream=%" PRIu64 ", limit=%" PRIu64,
		ep, quic_get_by_ep(ep), stream_id, max_stream_data);

	ret = quic_check_not_send_only(ep, stream_id, "STREAM_DATA_BLOCKED");
	if (ret < 0) {
		return ret;
	}

	ret = quic_check_stream_limit(ep, stream_id, "STREAM_DATA_BLOCKED");
	if (ret < 0) {
		return ret;
	}

	/* Find the stream and send MAX_STREAM_DATA */
	stream = quic_find_stream_by_id(ep, stream_id);
	if (stream == NULL) {
		return pos;
	}

	if (stream->local_max_data > max_stream_data && quic_reply_budget_take(budget)) {
		quic_send_max_stream_data(ep, stream);
	}

	quic_stream_unref(stream);

	return pos;
}

static int quic_send_max_streams(struct quic_endpoint *ep, bool bidi)
{
	uint8_t frame[16];
	int pos = 0;
	int varint_len;
	uint64_t limit = bidi ? ep->rx_sl.max_bidi : ep->rx_sl.max_uni;

	frame[pos++] = bidi ? QUIC_FRAME_TYPE_MAX_STREAMS_BIDI
			    : QUIC_FRAME_TYPE_MAX_STREAMS_UNI;

	varint_len = quic_put_varint(&frame[pos], sizeof(frame) - pos, limit);
	if (varint_len <= 0) {
		return -EINVAL;
	}

	pos += varint_len;

	NET_DBG("[EP:%p/%d] Sending MAX_STREAMS_%s: %" PRIu64,
		ep, quic_get_by_ep(ep),
		bidi ? "BIDI" : "UNI", limit);

	return quic_send_packet(ep, QUIC_SECRET_LEVEL_APPLICATION, frame, pos);
}

/* Tell the peer that its stream limit stops us from opening a stream
 * (RFC 9000 ch. 19.14).
 */
static int quic_send_streams_blocked(struct quic_endpoint *ep, bool bidi, uint64_t limit)
{
	uint8_t frame[16];
	int pos = 0;
	int varint_len;

	frame[pos++] = bidi ? QUIC_FRAME_TYPE_STREAMS_BLOCKED_BIDI
			    : QUIC_FRAME_TYPE_STREAMS_BLOCKED_UNI;

	varint_len = quic_put_varint(&frame[pos], sizeof(frame) - pos, limit);
	if (varint_len <= 0) {
		return -EINVAL;
	}
	pos += varint_len;

	NET_DBG("[EP:%p/%d] Sending STREAMS_BLOCKED_%s: %" PRIu64,
		ep, quic_get_by_ep(ep),
		bidi ? "BIDI" : "UNI", limit);

	return quic_send_packet(ep, quic_stream_send_level(ep), frame, pos);
}

static int handle_streams_blocked_frame(struct quic_endpoint *ep,
					const uint8_t *buf, size_t len,
					struct quic_reply_budget *budget)
{
	bool is_bidi = (buf[0] == QUIC_FRAME_TYPE_STREAMS_BLOCKED_BIDI);
	uint64_t max_streams;
	int pos = 1;
	int ret;

	ret = quic_get_len(&buf[pos], len - pos, &max_streams);
	if (ret < 0) {
		return ret;
	}

	pos += ret;

	NET_DBG("[EP:%p/%d] STREAMS_BLOCKED: limit=%" PRIu64,
		ep, quic_get_by_ep(ep), max_streams);

	/* RFC 9000 ch. 19.14: a limit above 2^60 "MUST be treated as a
	 * connection error of type STREAM_LIMIT_ERROR or FRAME_ENCODING_ERROR"
	 */
	if (max_streams > QUIC_MAX_STREAMS_LIMIT) {
		return -EINVAL;
	}

	/*
	 * Only extend the peer's stream credit if we have free pool slots.
	 * The number of free bidi slots = pool_capacity - currently open.
	 * Handing out more credit than we have slots would cause the pool
	 * to run dry and produce the -ENOMEM error.
	 */
	if (is_bidi) {
		uint64_t free_slots = (uint64_t)CONFIG_QUIC_MAX_STREAMS_BIDI
							- ep->rx_sl.open_bidi;
		/* MAX_STREAMS is a cumulative limit, so derive it from how many
		 * streams the peer has actually opened. Adding the free slots
		 * to the current limit instead would let a peer raise it once
		 * per frame without ever opening or closing anything.
		 */
		uint64_t new_limit = ep->rx_sl.total_bidi + free_slots;

		if (free_slots > 0 && new_limit > ep->rx_sl.max_bidi &&
		    ep->rx_sl.max_bidi <= max_streams &&
		    quic_reply_budget_take(budget)) {
			ep->rx_sl.max_bidi = new_limit;
			quic_send_max_streams(ep, true);

			NET_DBG("[EP:%p/%d] STREAMS_BLOCKED: advanced bidi limit to "
				"%" PRIu64 " (%" PRIu64 " free slots)",
				ep, quic_get_by_ep(ep),
				ep->rx_sl.max_bidi, free_slots);
		} else {
			NET_DBG("[EP:%p/%d] STREAMS_BLOCKED: not advancing bidi limit "
				"(open=%" PRIu64 ", limit=%" PRIu64 ")",
				ep, quic_get_by_ep(ep), ep->rx_sl.open_bidi,
				ep->rx_sl.max_bidi);
		}
	} else {
		uint64_t free_slots = (uint64_t)CONFIG_QUIC_MAX_STREAMS_UNI - ep->rx_sl.open_uni;
		uint64_t new_limit = ep->rx_sl.total_uni + free_slots;

		if (free_slots > 0 && new_limit > ep->rx_sl.max_uni &&
		    ep->rx_sl.max_uni <= max_streams &&
		    quic_reply_budget_take(budget)) {
			ep->rx_sl.max_uni = new_limit;
			quic_send_max_streams(ep, false);
		}
	}

	return pos;
}

static int send_retire_connection_id(struct quic_endpoint *ep, uint64_t seq_num)
{
	uint8_t frame[16]; /* 1 (type) + up to 15 (varint) */
	int pos = 0;
	int varint_len;

	frame[pos++] = QUIC_FRAME_TYPE_RETIRE_CONNECTION_ID;

	varint_len = quic_put_varint(&frame[pos], sizeof(frame) - pos, seq_num);
	if (varint_len <= 0) {
		return -EINVAL;
	}
	pos += varint_len;

	NET_DBG("[EP:%p/%d] Sending RETIRE_CONNECTION_ID: seq=%" PRIu64,
		ep, quic_get_by_ep(ep), seq_num);

	return quic_send_packet(ep, QUIC_SECRET_LEVEL_APPLICATION, frame, pos);
}

/* Remember a RETIRE_CONNECTION_ID that could not be sent right away */
static void quic_cid_retire_defer(struct quic_endpoint *ep, uint64_t seq_num)
{
	k_spinlock_key_t key = k_spin_lock(&ep->retire_backlog.lock);

	if (ep->retire_backlog.count == ARRAY_SIZE(ep->retire_backlog.seq)) {
		NET_WARN("[EP:%p/%d] Retire backlog full, dropping seq=%" PRIu64,
			 ep, quic_get_by_ep(ep), ep->retire_backlog.seq[0]);
		ep->retire_backlog.count--;
		memmove(&ep->retire_backlog.seq[0], &ep->retire_backlog.seq[1],
			ep->retire_backlog.count * sizeof(uint64_t));
	}

	ep->retire_backlog.seq[ep->retire_backlog.count++] = seq_num;

	k_spin_unlock(&ep->retire_backlog.lock, key);
}

/* Send retirements deferred by earlier payloads, using this payload's budget */
static void quic_cid_retire_flush(struct quic_endpoint *ep,
				  struct quic_reply_budget *budget)
{
	while (true) {
		k_spinlock_key_t key;
		uint64_t seq_num;

		key = k_spin_lock(&ep->retire_backlog.lock);
		if (ep->retire_backlog.count == 0U) {
			k_spin_unlock(&ep->retire_backlog.lock, key);
			return;
		}
		seq_num = ep->retire_backlog.seq[0];
		k_spin_unlock(&ep->retire_backlog.lock, key);

		if (!quic_reply_budget_take(budget) ||
		    send_retire_connection_id(ep, seq_num) != 0) {
			/* Keep it queued and try again with a later payload */
			return;
		}

		key = k_spin_lock(&ep->retire_backlog.lock);
		if (ep->retire_backlog.count > 0U &&
		    ep->retire_backlog.seq[0] == seq_num) {
			ep->retire_backlog.count--;
			memmove(&ep->retire_backlog.seq[0], &ep->retire_backlog.seq[1],
				ep->retire_backlog.count * sizeof(uint64_t));
		}
		k_spin_unlock(&ep->retire_backlog.lock, key);
	}
}

static int handle_new_connection_id_frame(struct quic_endpoint *ep,
					  const uint8_t *buf, size_t len,
					  struct quic_reply_budget *budget)
{
	uint64_t seq_num, retire_prior_to;
	uint8_t cid_len;
	const uint8_t *cid;
	const uint8_t *stateless_reset_token;
	int pos = 1;
	int ret;
	int i;

	ret = quic_get_len(&buf[pos], len - pos, &seq_num);
	if (ret < 0) {
		return ret;
	}

	pos += ret;

	ret = quic_get_len(&buf[pos], len - pos, &retire_prior_to);
	if (ret < 0) {
		return ret;
	}

	pos += ret;

	if (pos >= len) {
		return -EINVAL;
	}

	if (retire_prior_to > seq_num) {
		NET_DBG("[EP:%p/%d] NEW_CONNECTION_ID: retire_prior_to (%"
			PRIu64 ") > seq_num (%" PRIu64 ")",
			ep, quic_get_by_ep(ep), retire_prior_to, seq_num);
		return -EINVAL;
	}

	cid_len = buf[pos++];

	if (cid_len > MAX_CONN_ID_LEN || pos + cid_len + QUIC_RESET_TOKEN_LEN > len) {
		return -EINVAL;
	}

	cid = &buf[pos];
	pos += cid_len;

	stateless_reset_token = &buf[pos];
	pos += QUIC_RESET_TOKEN_LEN;

	NET_DBG("[EP:%p/%d] NEW_CONNECTION_ID: seq=%" PRIu64
		", retire_prior=%" PRIu64 ", cid_len=%u",
		ep, quic_get_by_ep(ep), seq_num, retire_prior_to, cid_len);

	/* Update retire_prior_to tracking */
	if (retire_prior_to > ep->peer_cid_retire_prior_to) {
		ep->peer_cid_retire_prior_to = retire_prior_to;

		/* Retire CIDs with seq_num < retire_prior_to */
		for (i = 0; i < CONFIG_QUIC_MAX_PEER_CIDS; i++) {
			if (ep->peer_cid_pool[i].active &&
			    ep->peer_cid_pool[i].seq_num < retire_prior_to) {
				NET_DBG("[EP:%p/%d] Retiring peer CID seq=%" PRIu64,
					ep, quic_get_by_ep(ep), ep->peer_cid_pool[i].seq_num);
				/* RFC 9000 ch. 5.1.2: the peer counts this CID
				 * as active until it sees RETIRE_CONNECTION_ID,
				 * and the packet carrying this frame is ACKed
				 * whether or not we manage to reply. When the
				 * reply budget is used up or the send fails,
				 * remember the sequence number and send it with
				 * a later payload's budget instead of dropping
				 * the retirement.
				 */
				if (!quic_reply_budget_take(budget) ||
				    send_retire_connection_id(
					    ep, ep->peer_cid_pool[i].seq_num) != 0) {
					quic_cid_retire_defer(
						ep, ep->peer_cid_pool[i].seq_num);
				}
				ep->peer_cid_pool[i].active = false;
			}
		}
	}

	/* Store the new connection ID in the pool */
	for (i = 0; i < CONFIG_QUIC_MAX_PEER_CIDS; i++) {
		if (!ep->peer_cid_pool[i].active) {
			ep->peer_cid_pool[i].seq_num = seq_num;
			ep->peer_cid_pool[i].cid_len = cid_len;
			memcpy(ep->peer_cid_pool[i].cid, cid, cid_len);
			memcpy(ep->peer_cid_pool[i].stateless_reset_token,
			       stateless_reset_token, QUIC_RESET_TOKEN_LEN);
			ep->peer_cid_pool[i].active = true;
			NET_DBG("[EP:%p/%d] Stored peer CID seq=%" PRIu64 " in slot %d",
				ep, quic_get_by_ep(ep), seq_num, i);
			break;
		}
	}

	if (i == CONFIG_QUIC_MAX_PEER_CIDS) {
		NET_WARN("[EP:%p/%d] Peer CID pool full, ignoring new CID seq=%" PRIu64,
			 ep, quic_get_by_ep(ep), seq_num);
	}

	return pos;
}

static int handle_retire_connection_id_frame(struct quic_endpoint *ep,
					     const uint8_t *buf, size_t len)
{
	uint64_t seq_num;
	int pos = 1;
	int ret;

	ret = quic_get_len(&buf[pos], len - pos, &seq_num);
	if (ret < 0) {
		return ret;
	}

	pos += ret;

	NET_DBG("[EP:%p/%d] RETIRE_CONNECTION_ID: seq=%" PRIu64, ep, quic_get_by_ep(ep), seq_num);

	/* TODO: Handle retirement of our own CIDs that the peer wants to retire */

	return pos;
}

static int handle_path_challenge_frame(struct quic_endpoint *ep,
				       const uint8_t *buf, size_t len,
				       struct quic_reply_budget *budget)
{
	uint8_t response[9];
	int pos = 1;
	int ret;

	if (pos + 8 > len) {
		return -EINVAL;
	}

	NET_DBG("[EP:%p/%d] PATH_CHALLENGE received", ep, quic_get_by_ep(ep));

	/* Must respond with PATH_RESPONSE containing same 8 bytes */
	if (!quic_reply_budget_take(budget)) {
		NET_DBG("[EP:%p/%d] PATH_RESPONSE budget for this payload used up",
			ep, quic_get_by_ep(ep));
		return pos + 8;
	}

	response[0] = QUIC_FRAME_TYPE_PATH_RESPONSE;
	memcpy(&response[1], &buf[pos], 8);

	ret = quic_send_packet(ep, QUIC_SECRET_LEVEL_APPLICATION, response, 9);
	if (ret != 0) {
		NET_WARN("Failed to send PATH_RESPONSE: %d", ret);
	}

	return pos + 8;
}

static int handle_path_response_frame(struct quic_endpoint *ep,
				      const uint8_t *buf, size_t len)
{
	int pos = 1;

	if (pos + 8 > len) {
		return -EINVAL;
	}

	NET_DBG("[EP:%p/%d] PATH_RESPONSE received", ep, quic_get_by_ep(ep));

	/* TODO: Validate against pending PATH_CHALLENGE */

	return pos + 8;
}

/*
 * Parse and handle ACK frame
 *
 * ACK Frame {
 *   Type (i) = 0x02..0x03,
 *   Largest Acknowledged (i),
 *   ACK Delay (i),
 *   ACK Range Count (i),
 *   First ACK Range (i),
 *   ACK Range (. .) ...,
 *   [ECN Counts (. .)],
 * }
 */
static int handle_ack_frame(struct quic_endpoint *ep,
			    enum quic_secret_level level,
			    const uint8_t *data,
			    size_t len,
			    size_t *consumed)
{
	size_t pos = 0;
	uint64_t largest_ack;
	uint64_t ack_delay;
	uint64_t ack_range_count;
	uint64_t first_ack_range;
	uint64_t ack_delay_us;
	struct quic_ack_range ranges[QUIC_MAX_ACK_RANGES];
	int range_idx = 0;
	int ret;
	bool has_ecn = (data[pos] == QUIC_FRAME_TYPE_ACK_ECN);

	/* Skip frame type */
	pos++;

	/* Parse Largest Acknowledged */
	ret = quic_get_len(&data[pos], len - pos, &largest_ack);
	if (ret < 0) {
		return ret;
	}

	pos += ret;

	/* Parse ACK Delay */
	ret = quic_get_len(&data[pos], len - pos, &ack_delay);
	if (ret < 0) {
		return ret;
	}

	pos += ret;

	/* Parse ACK Range Count */
	ret = quic_get_len(&data[pos], len - pos, &ack_range_count);
	if (ret < 0) {
		return ret;
	}

	pos += ret;

	/* Parse First ACK Range */
	ret = quic_get_len(&data[pos], len - pos, &first_ack_range);
	if (ret < 0) {
		return ret;
	}

	pos += ret;

	/* Build the first ACK range: [largest_ack - first_ack_range, largest_ack] */
	if (first_ack_range > largest_ack) {
		return -EINVAL;
	}

	ranges[range_idx].end = largest_ack;
	ranges[range_idx].start = largest_ack - first_ack_range;
	range_idx++;

	/* RFC 9001 Section 6.1: a new key update may only be initiated once
	 * the peer has acknowledged a packet sent in the current key phase.
	 * The peer acknowledging a packet number from this phase means it
	 * decrypted it, so record that the gate is open.
	 */
	if (level == QUIC_SECRET_LEVEL_APPLICATION && ep->crypto.ku.initialized &&
	    !ep->crypto.ku.tx_phase_acked &&
	    largest_ack >= ep->crypto.ku.tx_phase_first_pn) {
		ep->crypto.ku.tx_phase_acked = true;
	}

	NET_DBG("[EP:%p/%d] ACK frame: largest=%" PRIu64 ", delay=%" PRIu64
		", ranges=%" PRIu64 ", first_range=%" PRIu64,
		ep, quic_get_by_ep(ep), largest_ack, ack_delay, ack_range_count,
		first_ack_range);

	/* Parse additional ACK ranges and build range entries.
	 * Per RFC 9000 Section 19.3.1:
	 *   smallest = previous_range.start
	 *   gap means (gap + 1) unacknowledged packets
	 *   range_end = smallest - gap - 2
	 *   range_start = range_end - ack_range
	 */
	for (uint64_t i = 0; i < ack_range_count; i++) {
		uint64_t gap, ack_range;

		/* Gap */
		ret = quic_get_len(&data[pos], len - pos, &gap);
		if (ret < 0) {
			return ret;
		}

		pos += ret;

		/* ACK Range */
		ret = quic_get_len(&data[pos], len - pos, &ack_range);
		if (ret < 0) {
			return ret;
		}

		pos += ret;

		/* Build range entry if we have room */
		if (range_idx < QUIC_MAX_ACK_RANGES) {
			uint64_t smallest = ranges[range_idx - 1].start;

			if (smallest < gap + 2) {
				/* Malformed: gap exceeds available PN space
				 * (RFC 9000 19.3.1, FRAME_ENCODING_ERROR)
				 */
				return -EINVAL;
			}

			ranges[range_idx].end = smallest - gap - 2;

			if (ranges[range_idx].end < ack_range) {
				/* Malformed: the range extends below zero */
				return -EINVAL;
			}

			ranges[range_idx].start = ranges[range_idx].end - ack_range;
			range_idx++;
		}
	}

	/* Parse ECN counts if present */
	if (has_ecn) {
		uint64_t ect0, ect1, ecn_ce;

		ret = quic_get_len(&data[pos], len - pos, &ect0);
		if (ret < 0) {
			return ret;
		}

		pos += ret;

		ret = quic_get_len(&data[pos], len - pos, &ect1);
		if (ret < 0) {
			return ret;
		}

		pos += ret;

		ret = quic_get_len(&data[pos], len - pos, &ecn_ce);
		if (ret < 0) {
			return ret;
		}

		pos += ret;
	}

	/* Convert ACK delay to microseconds.
	 * The ack_delay field is encoded in units of 2^ack_delay_exponent microseconds.
	 * Default ack_delay_exponent is 3, so default unit is 8 microseconds.
	 * TODO: Use peer's ack_delay_exponent from transport params.
	 */
	ack_delay_us = ack_delay << 3; /* Default exponent = 3 */

	/* Update RTT and bytes_in_flight based on ACK ranges */
	quic_recovery_on_ack_received(ep, level, ranges, range_idx, ack_delay_us);

	*consumed = pos;

	return 0;
}

/*
 * Store out-of-order CRYPTO segment metadata
 */
static int crypto_store_ooo_segment(struct quic_endpoint *ep,
				    uint32_t offset, uint16_t len)
{
	int i;

	/* Check if this segment overlaps or is adjacent to existing ones */
	for (i = 0; i < CONFIG_QUIC_CRYPTO_OOO_SLOTS; i++) {
		struct quic_crypto_ooo_seg *seg = &ep->crypto.ooo[i];

		if (!seg->valid) {
			continue;
		}

		/* Check for overlap or adjacency */
		if (offset <= seg->offset + seg->len &&
		    offset + len >= seg->offset) {
			/* Merge: extend existing segment */
			uint32_t new_start = MIN(seg->offset, offset);
			uint32_t new_end = MAX(seg->offset + seg->len, offset + len);

			seg->offset = new_start;
			seg->len = new_end - new_start;
			return 0;
		}
	}

	/* Find empty slot */
	for (i = 0; i < CONFIG_QUIC_CRYPTO_OOO_SLOTS; i++) {
		if (!ep->crypto.ooo[i].valid) {
			ep->crypto.ooo[i].offset = offset;
			ep->crypto.ooo[i].len = len;
			ep->crypto.ooo[i].valid = true;
			return 0;
		}
	}

	NET_WARN("[EP:%p/%d] CRYPTO OOO slots exhausted", ep, quic_get_by_ep(ep));

	return -ENOMEM;
}

/*
 * Try to advance rx_offset by consuming contiguous data from the buffer
 * Returns bytes of new contiguous data available (0 if none)
 */
static uint32_t crypto_try_advance_offset(struct quic_endpoint *ep,
					  enum quic_secret_level level)
{
	uint32_t rx_offset = ep->crypto.stream[level].rx_offset;
	uint32_t contiguous_end = rx_offset;
	bool progress;
	int i;

	/* Keep merging OOO segments that are now contiguous */
	do {
		progress = false;

		for (i = 0; i < CONFIG_QUIC_CRYPTO_OOO_SLOTS; i++) {
			struct quic_crypto_ooo_seg *seg = &ep->crypto.ooo[i];

			if (!seg->valid) {
				continue;
			}

			/* If segment starts at or before contiguous_end and extends past it */
			if (seg->offset <= contiguous_end &&
			    seg->offset + seg->len > contiguous_end) {
				contiguous_end = seg->offset + seg->len;
				seg->valid = false; /* Consumed */
				progress = true;
			}
		}
	} while (progress);

	return contiguous_end - rx_offset;
}

/*
 * Reset CRYPTO reassembly buffer for a new encryption level
 */
static void crypto_reset_rx_buffer(struct quic_endpoint *ep,
				   enum quic_secret_level level)
{
	int i;

	ep->crypto.rx_buf_level = level;
	ep->crypto.rx_buf_len = 0;

	for (i = 0; i < CONFIG_QUIC_CRYPTO_OOO_SLOTS; i++) {
		ep->crypto.ooo[i].valid = false;
	}
}

static int crypto_compare_overlap_range(const struct quic_endpoint *ep,
					const uint8_t *incoming,
					uint64_t offset,
					uint64_t crypto_len,
					uint64_t range_start,
					uint64_t range_end)
{
	uint64_t overlap_start;
	uint64_t overlap_end;
	size_t overlap_len;

	if (incoming == NULL || range_end <= range_start) {
		return 0;
	}

	overlap_start = MAX(offset, range_start);
	overlap_end = MIN(offset + crypto_len, range_end);
	if (overlap_end <= overlap_start) {
		return 0;
	}

	overlap_len = (size_t)(overlap_end - overlap_start);
	if (memcmp(&ep->crypto.rx_buffer[overlap_start],
		   &incoming[overlap_start - offset], overlap_len) != 0) {
		return -EPROTO;
	}

	return 0;
}

static int crypto_compare_overlap(const struct quic_endpoint *ep,
				  const uint8_t *incoming,
				  enum quic_secret_level level,
				  uint64_t offset,
				  uint64_t crypto_len)
{
	int i;
	int ret;

	ret = crypto_compare_overlap_range(ep, incoming, offset, crypto_len, 0,
					   ep->crypto.stream[level].rx_offset);
	if (ret < 0) {
		return ret;
	}

	for (i = 0; i < CONFIG_QUIC_CRYPTO_OOO_SLOTS; i++) {
		uint64_t seg_end;

		if (!ep->crypto.ooo[i].valid) {
			continue;
		}

		seg_end = (uint64_t)ep->crypto.ooo[i].offset + ep->crypto.ooo[i].len;
		ret = crypto_compare_overlap_range(ep, incoming, offset, crypto_len,
						   ep->crypto.ooo[i].offset, seg_end);
		if (ret < 0) {
			return ret;
		}
	}

	return 0;
}

/*
 * Parse and handle CRYPTO frame
 *
 * CRYPTO Frame {
 *   Type (i) = 0x06,
 *   Offset (i),
 *   Length (i),
 *   Crypto Data (..),
 * }
 */
ZTESTABLE_STATIC int handle_crypto_frame(struct quic_endpoint *ep,
					 enum quic_secret_level level,
					 const uint8_t *data,
					 size_t len,
					 size_t *consumed)
{
	size_t pos = 0;
	uint64_t buffer_size = CONFIG_QUIC_CRYPTO_RX_BUFFER_SIZE;
	uint64_t offset;
	uint64_t crypto_len;
	uint32_t contiguous_bytes;
	int ret;

	/* Skip frame type (0x06) */
	pos++;

	/* Parse Offset */
	ret = quic_get_len(&data[pos], len - pos, &offset);
	if (ret < 0) {
		return ret;
	}

	pos += ret;

	/* Parse Length */
	ret = quic_get_len(&data[pos], len - pos, &crypto_len);
	if (ret < 0) {
		return ret;
	}

	pos += ret;

	/* Validate we have enough data */
	if (pos + crypto_len > len) {
		NET_DBG("[EP:%p/%d] CRYPTO frame truncated: need %" PRIu64 " bytes, have %zu",
			ep, quic_get_by_ep(ep), crypto_len, len - pos);
		return -EINVAL;
	}

	NET_DBG("[EP:%p/%d] CRYPTO frame: offset=%" PRIu64 ", len=%" PRIu64,
		ep, quic_get_by_ep(ep), offset, crypto_len);

	/* Reset buffer if switching to a new encryption level */
	if (ep->crypto.rx_buf_level != level) {
		crypto_reset_rx_buffer(ep, level);
	}

	if (crypto_len > buffer_size || offset > buffer_size - crypto_len) {
		NET_ERR("CRYPTO data exceeds buffer: offset=%" PRIu64
			" len=%" PRIu64 " max=%" PRIu64,
			offset, crypto_len, buffer_size);
		return -ENOMEM;
	}

	ret = crypto_compare_overlap(ep, &data[pos], level, offset, crypto_len);
	if (ret < 0) {
		NET_ERR("[EP:%p/%d] Conflicting CRYPTO data at offset=%" PRIu64
			" len=%" PRIu64,
			ep, quic_get_by_ep(ep), offset, crypto_len);
		return ret;
	}

	/* Check for duplicate/already-received CRYPTO data */
	if (offset + crypto_len <= ep->crypto.stream[level].rx_offset) {
		NET_DBG("[EP:%p/%d] Duplicate CRYPTO data: offset=%" PRIu64 " len=%" PRIu64
			", already have up to %u",
			ep, quic_get_by_ep(ep), offset, crypto_len,
			ep->crypto.stream[level].rx_offset);
		*consumed = pos + crypto_len;
		return 0;
	}

	/* Copy data into reassembly buffer at the correct offset */
	memcpy(&ep->crypto.rx_buffer[offset], &data[pos], crypto_len);

	/* Track highest byte written */
	if (offset + crypto_len > ep->crypto.rx_buf_len) {
		ep->crypto.rx_buf_len = offset + crypto_len;
	}

	/* Record this segment (for tracking contiguity) */
	if (offset != ep->crypto.stream[level].rx_offset) {
		/* Out-of-order: store segment info */
		ret = crypto_store_ooo_segment(ep, (uint32_t)offset, (uint16_t)crypto_len);
		if (ret < 0) {
			return ret;
		}
	} else {
		/* In-order: directly advances contiguous region */
		ep->crypto.stream[level].rx_offset += crypto_len;
	}

	/* Try to advance rx_offset with any newly-contiguous OOO segments */
	contiguous_bytes = crypto_try_advance_offset(ep, level);
	if (contiguous_bytes > 0) {
		ep->crypto.stream[level].rx_offset += contiguous_bytes;
	}

	*consumed = pos + crypto_len;

	/* Initialize crypto context if needed (first CRYPTO frame) */
	if (!ep->crypto.initial.initialized && !ep->crypto.initial.discarded) {
		if (!quic_conn_init_setup(ep, ep->my_cid, ep->my_cid_len)) {
			NET_DBG("[EP:%p/%d] Failed to setup Initial crypto context",
				ep, quic_get_by_ep(ep));
			return -EINVAL;
		}
		NET_DBG("[EP:%p/%d] Initialized Initial crypto context for endpoint",
			ep, quic_get_by_ep(ep));
	}

	if (!ep->crypto.tls.is_initialized) {
		ret = quic_tls_init(&ep->crypto.tls, ep->is_server);
		if (ret < 0) {
			NET_DBG("[EP:%p/%d] Failed to initialize TLS context: %d",
				ep, quic_get_by_ep(ep), ret);
			return ret;
		}
	}

	/* Process all contiguous data from the reassembly buffer
	 * that TLS hasn't consumed yet.
	 */
	uint32_t tls_consumed = ep->crypto.stream[level].tls_offset;
	uint32_t contiguous_end = ep->crypto.stream[level].rx_offset;
	uint32_t process_len = contiguous_end - tls_consumed;

	if (process_len > 0) {
		size_t tls_bytes_consumed = 0;

		NET_DBG("[EP:%p/%d] Processing %u bytes of CRYPTO data (offset %u to %u)",
			ep, quic_get_by_ep(ep), process_len, tls_consumed, contiguous_end);
		ret = quic_tls_process(&ep->crypto.tls, level,
				       &ep->crypto.rx_buffer[tls_consumed],
				       process_len, &tls_bytes_consumed);
		if (ret < 0) {
			NET_DBG("[EP:%p/%d] TLS processing failed: %d",
				ep, quic_get_by_ep(ep), ret);
			return ret;
		}
		/* Update how much TLS has actually consumed */
		ep->crypto.stream[level].tls_offset += tls_bytes_consumed;

		NET_DBG("[EP:%p/%d] TLS consumed %zu bytes, tls_offset now %u",
			ep, quic_get_by_ep(ep), tls_bytes_consumed,
			ep->crypto.stream[level].tls_offset);
	}

	return ret;
}

/*
 * Parse CONNECTION_CLOSE frame
 */
static int handle_connection_close_frame(struct quic_endpoint *ep,
					 const uint8_t *data,
					 size_t len,
					 size_t *consumed)
{
	size_t pos = 0;
	uint8_t frame_type = data[pos++];
	struct quic_context *ctx;
	uint64_t error_code;
	uint64_t frame_type_field = 0;
	uint64_t reason_len;
	int ret;

	/* Parse Error Code */
	ret = quic_get_len(&data[pos], len - pos, &error_code);
	if (ret < 0) {
		return ret;
	}

	pos += ret;

	/* For transport errors, there's a Frame Type field */
	if (frame_type == QUIC_FRAME_TYPE_CONNECTION_CLOSE_TRANSPORT) {
		ret = quic_get_len(&data[pos], len - pos, &frame_type_field);
		if (ret < 0) {
			return ret;
		}

		pos += ret;
	}

	/* Parse Reason Phrase Length */
	ret = quic_get_len(&data[pos], len - pos, &reason_len);
	if (ret < 0) {
		return ret;
	}

	pos += ret;

	/* Skip reason phrase */
	if (pos + reason_len > len) {
		return -EINVAL;
	}

	NET_DBG("[EP:%p/%d] CONNECTION_CLOSE:  error=0x%" PRIx64 ", frame_type=0x%" PRIx64
		", reason_len=%" PRIu64,
		ep, quic_get_by_ep(ep), error_code, frame_type_field, reason_len);

	if (reason_len > 0) {
#define MAX_REASON_LEN 128
		char reason[MAX_REASON_LEN + 1];
		size_t reason_len_copy = MIN(reason_len,
					     sizeof(reason) - 1);

		memcpy(reason, &data[pos], reason_len_copy);
		reason[reason_len_copy] = '\0';

		NET_DBG("[EP:%p/%d] Close reason: \"%s\"", ep, quic_get_by_ep(ep), reason);
	}

	pos += reason_len;

	ep->draining = true;

	/* Keep what the peer said for the application to read. A connection
	 * that is still on its listening context has no socket to read it
	 * from. Only the first close is kept: the connection is draining
	 * after it, and the application may be reading what was stored.
	 */
	ctx = quic_find_context(ep);
	if (ctx != NULL && !ctx->is_listening &&
	    !atomic_test_bit(&ctx->flags, QUIC_CONTEXT_PEER_CLOSED)) {
		ctx->peer_close.error_code = error_code;
		ctx->peer_close.frame_type = frame_type_field;
		ctx->peer_close.application =
			frame_type == QUIC_FRAME_TYPE_CONNECTION_CLOSE_APPLICATION;
		atomic_set_bit(&ctx->flags, QUIC_CONTEXT_PEER_CLOSED);
	}

	*consumed = pos;

	return 0;
}

static int quic_send_ack(struct quic_endpoint *ep,
			 enum quic_secret_level level,
			 uint64_t largest_pn)
{
	uint8_t frame[32];
	int len;

	len = quic_put_ack_frame(frame, sizeof(frame), largest_pn);
	if (len < 0) {
		return len;
	}

	return quic_send_packet(ep, level, frame, len);
}

/*
 * Handle 1-RTT (short header) packet
 *
 * These packets carry application data after the handshake is complete.
 * They can contain various frame types including STREAM, ACK, PING, etc.
 */
static int handle_1rtt_packet(struct quic_pkt *pkt)
{
	struct quic_endpoint *ep = pkt->ep;
	int pending_pos = pkt->pos;
	size_t len = pkt->len;
	uint8_t *buf = &pkt->data[pending_pos];
	struct quic_reply_budget budget = { 0 };
	size_t consumed;
	int pos = 0;
	int ret = 0;
	bool ack_eliciting = true;  /* Track if packet has ack-eliciting frames */

	NET_DBG("[EP:%p/%d] Processing 1-RTT packet, pn=%" PRIu64 ", len=%zu",
		ep, quic_get_by_ep(ep), pkt->pkt_num, len);

	/* Retirements deferred by earlier payloads go out under this budget */
	quic_cid_retire_flush(ep, &budget);

	/* Parse frames in the packet */

	while (pos < (int)len) {
		uint8_t frame_type = buf[pos];

		ret = quic_validate_frame_type(frame_type, QUIC_SECRET_LEVEL_APPLICATION);
		if (ret == -ENOTSUP) {
			ret = quic_send_frame_close(ep, frame_type,
						    QUIC_ERROR_FRAME_ENCODING_ERROR,
						    "Unknown frame type");
			goto close;
		} else if (ret == -EPROTO) {
			ret = quic_send_frame_close(ep, frame_type,
						    QUIC_ERROR_PROTOCOL_VIOLATION,
						    "Frame not allowed in packet type");
			goto close;
		}

		/* Check for STREAM frames (0x08 - 0x0f) */
		if ((frame_type & 0xF8) == QUIC_FRAME_TYPE_STREAM_BASE) {
			ret = handle_stream_frame(ep, &buf[pos], len - pos, &consumed,
						QUIC_SECRET_LEVEL_APPLICATION);
			if (ret < 0) {
				ret = quic_handle_stream_frame_error(ep, frame_type, ret);
				NET_DBG("[EP:%p/%d] Failed to handle STREAM frame: %d",
					ep, quic_get_by_ep(ep), ret);
				if (ret == -EPROTO) {
					goto close;
				}
				goto fail;
			}

			pos += consumed;
			continue;
		}

		switch (frame_type) {
		case QUIC_FRAME_TYPE_PADDING:
			/* Skip padding bytes, not ack-eliciting */
			ack_eliciting = false;
			pos++;
			break;

		case QUIC_FRAME_TYPE_PING:
			/* PING frame has no payload, just acknowledge it */
			NET_DBG("[EP:%p/%d] Received PING frame", ep, quic_get_by_ep(ep));
			pos++;
			break;

		case QUIC_FRAME_TYPE_ACK:
		case QUIC_FRAME_TYPE_ACK_ECN:
			/* ACK frames are NOT ack-eliciting per RFC 9000 Section 13.2 */
			ret = handle_ack_frame(ep, QUIC_SECRET_LEVEL_APPLICATION,
					       &buf[pos], len - pos, &consumed);
			if (ret < 0) {
				ret = quic_handle_frame_error(ep, frame_type, ret);
				NET_DBG("[EP:%p/%d] Failed to handle ACK frame: %d",
					ep, quic_get_by_ep(ep), ret);
				if (ret == -EPROTO) {
					goto close;
				}
				goto fail;
			}

			pos += consumed;

			/* Do NOT set ack_eliciting as ACK frames don't need ACKs */
			ack_eliciting = false;
			break;

		case QUIC_FRAME_TYPE_RESET_STREAM:
			ret = handle_reset_stream_frame(ep, &buf[pos], len - pos, &budget);
			if (ret < 0) {
				ret = quic_handle_frame_error(ep, frame_type, ret);
				if (ret == -EPROTO) {
					goto close;
				}
				goto fail;
			}

			pos += ret;
			break;

		case QUIC_FRAME_TYPE_STOP_SENDING:
			ret = handle_stop_sending_frame(ep, &buf[pos], len - pos,
							&budget);
			if (ret < 0) {
				ret = quic_handle_frame_error(ep, frame_type, ret);
				if (ret == -EPROTO) {
					goto close;
				}
				goto fail;
			}

			pos += ret;
			break;

		case QUIC_FRAME_TYPE_CRYPTO:
			/* Post-handshake CRYPTO (e.g., NewSessionTicket) */
			ret = handle_crypto_frame(ep, QUIC_SECRET_LEVEL_APPLICATION,
						  &buf[pos], len - pos, &consumed);
			if (ret < 0) {
				ret = quic_handle_crypto_frame_error(ep, ret);
				if (ret == -EPROTO) {
					goto close;
				}
				goto fail;
			}

			pos += consumed;
			break;

		case QUIC_FRAME_TYPE_NEW_TOKEN:
			ret = handle_new_token_frame(ep, &buf[pos], len - pos);
			if (ret < 0) {
				ret = quic_handle_frame_error(ep, frame_type, ret);
				if (ret == -EPROTO) {
					goto close;
				}
				goto fail;
			}

			pos += ret;
			break;

		case QUIC_FRAME_TYPE_MAX_DATA:
			ret = handle_max_data_frame(ep, &buf[pos], len - pos);
			if (ret < 0) {
				ret = quic_handle_frame_error(ep, frame_type, ret);
				if (ret == -EPROTO) {
					goto close;
				}
				goto fail;
			}

			pos += ret;
			break;

		case QUIC_FRAME_TYPE_MAX_STREAM_DATA:
			ret = handle_max_stream_data_frame(ep, &buf[pos], len - pos);
			if (ret < 0) {
				ret = quic_handle_frame_error(ep, frame_type, ret);
				if (ret == -EPROTO) {
					goto close;
				}
				goto fail;
			}

			pos += ret;
			break;

		case QUIC_FRAME_TYPE_MAX_STREAMS_BIDI:
		case QUIC_FRAME_TYPE_MAX_STREAMS_UNI:
			ret = handle_max_streams_frame(ep, frame_type, &buf[pos],
						       len - pos);
			if (ret < 0) {
				ret = quic_handle_frame_error(ep, frame_type, ret);
				if (ret == -EPROTO) {
					goto close;
				}
				goto fail;
			}

			pos += ret;
			break;

		case QUIC_FRAME_TYPE_DATA_BLOCKED:
			ret = handle_data_blocked_frame(ep, &buf[pos], len - pos,
							&budget);
			if (ret < 0) {
				ret = quic_handle_frame_error(ep, frame_type, ret);
				if (ret == -EPROTO) {
					goto close;
				}
				goto fail;
			}

			pos += ret;
			break;

		case QUIC_FRAME_TYPE_STREAM_DATA_BLOCKED:
			ret = handle_stream_data_blocked_frame(ep, &buf[pos], len - pos,
							       &budget);
			if (ret < 0) {
				ret = quic_handle_frame_error(ep, frame_type, ret);
				if (ret == -EPROTO) {
					goto close;
				}
				goto fail;
			}

			pos += ret;
			break;

		case QUIC_FRAME_TYPE_STREAMS_BLOCKED_BIDI:
		case QUIC_FRAME_TYPE_STREAMS_BLOCKED_UNI:
			ret = handle_streams_blocked_frame(ep, &buf[pos], len - pos,
							   &budget);
			if (ret < 0) {
				ret = quic_handle_frame_error(ep, frame_type, ret);
				if (ret == -EPROTO) {
					goto close;
				}
				goto fail;
			}

			pos += ret;
			break;

		case QUIC_FRAME_TYPE_NEW_CONNECTION_ID:
			ret = handle_new_connection_id_frame(ep, &buf[pos], len - pos,
							     &budget);
			if (ret < 0) {
				ret = quic_handle_frame_error(ep, frame_type, ret);
				if (ret == -EPROTO) {
					goto close;
				}
				goto fail;
			}

			pos += ret;
			break;

		case QUIC_FRAME_TYPE_RETIRE_CONNECTION_ID:
			ret = handle_retire_connection_id_frame(ep, &buf[pos], len - pos);
			if (ret < 0) {
				ret = quic_handle_frame_error(ep, frame_type, ret);
				if (ret == -EPROTO) {
					goto close;
				}
				goto fail;
			}

			pos += ret;
			break;

		case QUIC_FRAME_TYPE_PATH_CHALLENGE:
			ret = handle_path_challenge_frame(ep, &buf[pos], len - pos,
							  &budget);
			if (ret < 0) {
				ret = quic_handle_frame_error(ep, frame_type, ret);
				if (ret == -EPROTO) {
					goto close;
				}
				goto fail;
			}

			pos += ret;
			break;

		case QUIC_FRAME_TYPE_PATH_RESPONSE:
			ret = handle_path_response_frame(ep, &buf[pos], len - pos);
			if (ret < 0) {
				ret = quic_handle_frame_error(ep, frame_type, ret);
				if (ret == -EPROTO) {
					goto close;
				}
				goto fail;
			}

			pos += ret;
			break;

		case QUIC_FRAME_TYPE_CONNECTION_CLOSE_TRANSPORT:
		case QUIC_FRAME_TYPE_CONNECTION_CLOSE_APPLICATION:
			ret = handle_connection_close_frame(ep, &buf[pos], len - pos,
							    &consumed);
			if (ret < 0) {
				ret = quic_handle_frame_error(ep, frame_type, ret);
				if (ret == -EPROTO) {
					goto close;
				}
				goto fail;
			}

			/* Connection is being closed by peer */
			NET_DBG("[EP:%p/%d] Connection closed by peer", ep, quic_get_by_ep(ep));
			pos += ret;
			ack_eliciting = false;
			goto close;

		case QUIC_FRAME_TYPE_HANDSHAKE_DONE:
			/* Client receives this from server */
			NET_DBG("[EP:%p/%d] Received HANDSHAKE_DONE frame", ep, quic_get_by_ep(ep));
			pos++;

			/* Mark handshake as complete and confirmed on client
			 * side (RFC 9001 Section 4.1.2)
			 */
			if (!ep->is_server) {
				ep->crypto.tls.state = QUIC_TLS_STATE_CONNECTED;
				ep->handshake_confirmed = true;

				/* RFC 9001 ch. 4.9.2 */
				quic_endpoint_discard_keys(ep, QUIC_SECRET_LEVEL_HANDSHAKE);
			}

			break;

		default:
			ret = quic_send_frame_close(ep, frame_type,
						    QUIC_ERROR_FRAME_ENCODING_ERROR,
						    "Unknown frame type");
			goto close;
		}
	}

	/* Send ACK only for packets containing ack-eliciting frames.
	 * Per RFC 9000 Section 13.2.1: "A sender MUST NOT send an ACK frame
	 * in response to a packet containing only ACK frames."
	 */
	QUIC_EP_STAT_INC(ep, valid_rx);

	quic_send_pending_max_streams(ep);

	if (ack_eliciting) {
		ret = quic_send_ack(ep, QUIC_SECRET_LEVEL_APPLICATION, pkt->pkt_num);
		if (ret != 0) {
			NET_DBG("[EP:%p/%d] Failed to send 1-RTT ACK: %d",
				ep, quic_get_by_ep(ep), ret);
		}
	}

	return ret;

close:
	if (ret == 0) {
		QUIC_EP_STAT_INC(ep, valid_rx);
	} else {
		QUIC_EP_STAT_INC(ep, drop_rx);
	}

	/* Connection closed by peer. Notify streams and release endpoint */
	quic_endpoint_notify_streams_closed(ep);
	quic_endpoint_drop_list_ref(ep);
	return ret;

fail:
	QUIC_EP_STAT_INC(ep, drop_rx);
	quic_endpoint_drop_list_ref(ep);
	return ret;
}

/*
 * Handle frames in Initial/Handshake/Application packets.
 *
 * This function processes all frames in the decrypted payload.
 * For Initial packets, valid frames are:
 * - CRYPTO frames (0x06): TLS handshake data
 * - ACK frames (0x02, 0x03): Acknowledgments
 * - PADDING frames (0x00): Padding
 * - PING frames (0x01): Keep-alive
 * - CONNECTION_CLOSE frames (0x1c, 0x1d): Connection termination
 */
ZTESTABLE_STATIC int handle_crypto_level_packet(struct quic_endpoint *ep,
						enum quic_secret_level level,
						const uint8_t *payload,
						size_t payload_len,
						size_t total_packet_len,
						bool *ack_only)
{
	struct quic_reply_budget budget = { 0 };
	size_t pos = 0;
	int ret;
	bool saw_ack_frame = false;
	bool saw_other_frame = false;

	NET_DBG("[EP:%p/%d] Processing %s packet, payload %zu bytes",
		ep, quic_get_by_ep(ep),
		level == QUIC_SECRET_LEVEL_INITIAL ? "Initial" :
		level == QUIC_SECRET_LEVEL_HANDSHAKE ? "Handshake" :
		level == QUIC_SECRET_LEVEL_EARLY ? "0-RTT" : "Application",
		payload_len);

	if (level == QUIC_SECRET_LEVEL_APPLICATION) {
		/* Retirements deferred by earlier payloads go out under this
		 * budget; they need the 1-RTT keys this level guarantees.
		 */
		quic_cid_retire_flush(ep, &budget);
	}

	while (pos < payload_len) {
		uint8_t frame_type = payload[pos];
		size_t consumed = 0;

		ret = quic_validate_frame_type(frame_type, level);
		if (ret == -ENOTSUP) {
			return quic_send_frame_close(ep, frame_type,
						     QUIC_ERROR_FRAME_ENCODING_ERROR,
						     "Unknown frame type");
		} else if (ret == -EPROTO) {
			return quic_send_frame_close(ep, frame_type,
						     QUIC_ERROR_PROTOCOL_VIOLATION,
						     "Frame not allowed in packet type");
		}

		/* Handle PADDING frames (type 0x00), just skip them. */
		/* PADDING is not ack-eliciting */
		if (frame_type == QUIC_FRAME_TYPE_PADDING) {
			pos++;
			continue;
		}

		/* Handle PING frames (type 0x01), no content, just acknowledge */
		if (frame_type == QUIC_FRAME_TYPE_PING) {
			NET_DBG("[EP:%p/%d] PING frame at offset %zu",
				ep, quic_get_by_ep(ep), pos);
			pos++;
			saw_other_frame = true;
			continue;
		}

		/* Handle ACK frames (type 0x02 or 0x03) */
		/* ACK is NOT ack-eliciting per RFC 9000 Section 13.2 */
		if (frame_type == QUIC_FRAME_TYPE_ACK ||
		    frame_type == QUIC_FRAME_TYPE_ACK_ECN) {
			ret = handle_ack_frame(ep, level, &payload[pos],
					       payload_len - pos, &consumed);
			if (ret < 0) {
				ret = quic_handle_frame_error(ep, frame_type, ret);
				NET_DBG("[EP:%p/%d] Failed to parse %s frame: %d",
					ep, quic_get_by_ep(ep), "ACK", ret);
				return ret;
			}
			pos += consumed;
			saw_ack_frame = true;
			continue;
		}

		/* Handle CRYPTO frames (type 0x06) */
		if (frame_type == QUIC_FRAME_TYPE_CRYPTO) {
			ret = handle_crypto_frame(ep, level, &payload[pos],
						  payload_len - pos, &consumed);
			NET_DBG("[EP:%p/%d] CRYPTO frame processed: pos=%zu, consumed=%zu, "
				"payload_len=%zu, ret=%d",
				ep, quic_get_by_ep(ep), pos, consumed, payload_len, ret);
			if (ret < 0) {
				ret = quic_handle_crypto_frame_error(ep, ret);
				NET_DBG("[EP:%p/%d] Failed to handle %s frame: %d",
					ep, quic_get_by_ep(ep), "CRYPTO", ret);
				return ret;
			}
			pos += consumed;
			saw_other_frame = true;

			if (ret == QUIC_HANDSHAKE_COMPLETED) {
				NET_DBG("[EP:%p/%d] TLS handshake complete, deriving "
					"application secrets", ep, quic_get_by_ep(ep));
				ret = quic_handshake_complete(ep);
				if (ret != 0) {
					NET_DBG("[EP:%p/%d] Failed to complete handshake: %d",
						ep, quic_get_by_ep(ep), ret);
					return ret;
				}
			}

			continue;
		}

		/* Handle STREAM frames (type 0x08-0x0f) */
		if ((frame_type & 0xF8) == QUIC_FRAME_TYPE_STREAM_BASE) {
			ret = handle_stream_frame(ep, &payload[pos],
						  payload_len - pos, &consumed, level);
			if (ret < 0) {
				ret = quic_handle_stream_frame_error(ep, frame_type, ret);
				NET_DBG("[EP:%p/%d] Failed to handle %s frame: %d",
					ep, quic_get_by_ep(ep), "STREAM", ret);
				return ret;
			}
			pos += consumed;
			saw_other_frame = true;

			continue;
		}

		/* Handle CONNECTION_CLOSE frames */
		if (frame_type == QUIC_FRAME_TYPE_CONNECTION_CLOSE_TRANSPORT ||
		    frame_type == QUIC_FRAME_TYPE_CONNECTION_CLOSE_APPLICATION) {
			ret = handle_connection_close_frame(ep, &payload[pos],
							    payload_len - pos,
							    &consumed);
			if (ret < 0) {
				ret = quic_handle_frame_error(ep, frame_type, ret);
				return ret;
			}

			/* Connection close is handled in the caller. */
			return 1; /* Signal connection closing */
		}

		/* Handle application-data packet number space frame types. */
		if (level == QUIC_SECRET_LEVEL_APPLICATION ||
		    level == QUIC_SECRET_LEVEL_EARLY) {
			switch (frame_type) {
			case QUIC_FRAME_TYPE_NEW_CONNECTION_ID:
				ret = handle_new_connection_id_frame(ep, &payload[pos],
								     payload_len - pos,
								     &budget);
				if (ret < 0) {
					ret = quic_handle_frame_error(ep, frame_type, ret);
					return ret;
				}
				pos += ret;
				saw_other_frame = true;
				continue;

			case QUIC_FRAME_TYPE_RETIRE_CONNECTION_ID:
				ret = handle_retire_connection_id_frame(ep, &payload[pos],
									payload_len - pos);
				if (ret < 0) {
					ret = quic_handle_frame_error(ep, frame_type, ret);
					return ret;
				}
				pos += ret;
				saw_other_frame = true;
				continue;

			case QUIC_FRAME_TYPE_PATH_CHALLENGE:
				ret = handle_path_challenge_frame(ep, &payload[pos],
								  payload_len - pos,
								  &budget);
				if (ret < 0) {
					ret = quic_handle_frame_error(ep, frame_type, ret);
					return ret;
				}
				pos += ret;
				saw_other_frame = true;
				continue;

			case QUIC_FRAME_TYPE_PATH_RESPONSE:
				ret = handle_path_response_frame(ep, &payload[pos],
								 payload_len - pos);
				if (ret < 0) {
					ret = quic_handle_frame_error(ep, frame_type, ret);
					return ret;
				}
				pos += ret;
				saw_other_frame = true;
				continue;

			case QUIC_FRAME_TYPE_HANDSHAKE_DONE:
				/* Client receives this from server */
				NET_DBG("[EP:%p/%d] Received HANDSHAKE_DONE frame",
					ep, quic_get_by_ep(ep));

				pos++;
				saw_other_frame = true;
				if (!ep->is_server) {
					ep->crypto.tls.state = QUIC_TLS_STATE_CONNECTED;
					ep->handshake_confirmed = true;

					/* Discard Initial and Handshake spaces */
					quic_recovery_discard_pn_space(ep,
						level_to_pn_space(QUIC_SECRET_LEVEL_INITIAL));
					quic_recovery_discard_pn_space(ep,
						level_to_pn_space(QUIC_SECRET_LEVEL_HANDSHAKE));

					/* RFC 9001 ch. 4.9.2 */
					quic_endpoint_discard_keys(
						ep, QUIC_SECRET_LEVEL_HANDSHAKE);
				}
				continue;

			case QUIC_FRAME_TYPE_NEW_TOKEN:
				ret = handle_new_token_frame(ep, &payload[pos],
							     payload_len - pos);
				if (ret < 0) {
					ret = quic_handle_frame_error(ep, frame_type, ret);
					return ret;
				}
				pos += ret;
				saw_other_frame = true;
				continue;

			case QUIC_FRAME_TYPE_MAX_DATA:
				ret = handle_max_data_frame(ep, &payload[pos],
							    payload_len - pos);
				if (ret < 0) {
					ret = quic_handle_frame_error(ep, frame_type, ret);
					return ret;
				}
				pos += ret;
				saw_other_frame = true;
				continue;

			case QUIC_FRAME_TYPE_MAX_STREAM_DATA:
				ret = handle_max_stream_data_frame(ep, &payload[pos],
								   payload_len - pos);
				if (ret < 0) {
					ret = quic_handle_frame_error(ep, frame_type, ret);
					return ret;
				}
				pos += ret;
				saw_other_frame = true;
				continue;

			case QUIC_FRAME_TYPE_MAX_STREAMS_BIDI:
			case QUIC_FRAME_TYPE_MAX_STREAMS_UNI:
				ret = handle_max_streams_frame(ep, frame_type, &payload[pos],
							       payload_len - pos);
				if (ret < 0) {
					ret = quic_handle_frame_error(ep, frame_type, ret);
					return ret;
				}
				pos += ret;
				saw_other_frame = true;
				continue;

			case QUIC_FRAME_TYPE_DATA_BLOCKED:
				ret = handle_data_blocked_frame(ep, &payload[pos],
								payload_len - pos,
								&budget);
				if (ret < 0) {
					ret = quic_handle_frame_error(ep, frame_type, ret);
					return ret;
				}
				pos += ret;
				saw_other_frame = true;
				continue;

			case QUIC_FRAME_TYPE_STREAM_DATA_BLOCKED:
				ret = handle_stream_data_blocked_frame(ep, &payload[pos],
								       payload_len - pos,
								       &budget);
				if (ret < 0) {
					ret = quic_handle_frame_error(ep, frame_type, ret);
					return ret;
				}
				pos += ret;
				saw_other_frame = true;
				continue;

			case QUIC_FRAME_TYPE_STREAMS_BLOCKED_BIDI:
			case QUIC_FRAME_TYPE_STREAMS_BLOCKED_UNI:
				ret = handle_streams_blocked_frame(ep, &payload[pos],
								   payload_len - pos,
								   &budget);
				if (ret < 0) {
					ret = quic_handle_frame_error(ep, frame_type, ret);
					return ret;
				}
				pos += ret;
				saw_other_frame = true;
				continue;

			case QUIC_FRAME_TYPE_RESET_STREAM:
				ret = handle_reset_stream_frame(ep, &payload[pos],
								payload_len - pos, &budget);
				if (ret < 0) {
					ret = quic_handle_frame_error(ep, frame_type, ret);
					return ret;
				}
				pos += ret;
				saw_other_frame = true;
				continue;

			case QUIC_FRAME_TYPE_STOP_SENDING:
				ret = handle_stop_sending_frame(ep, &payload[pos],
								payload_len - pos,
								&budget);
				if (ret < 0) {
					ret = quic_handle_frame_error(ep, frame_type, ret);
					return ret;
				}
				pos += ret;
				saw_other_frame = true;
				continue;

			default:
				break;
			}
		}

		/* Unhandled frame type */
		NET_DBG("[EP:%p/%d] Unhandled frame type 0x%02x at offset %zu",
			ep, quic_get_by_ep(ep), frame_type, pos);
		return quic_send_frame_close(ep, frame_type,
					     QUIC_ERROR_FRAME_ENCODING_ERROR,
					     "Unknown frame type");
	}

	quic_send_pending_max_streams(ep);

	/* Set ack_only flag: true if we saw ACK frame(s) but no other frames */
	if (ack_only != NULL) {
		*ack_only = saw_ack_frame && !saw_other_frame;
	}

	return 0;
}
