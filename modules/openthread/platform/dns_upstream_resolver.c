/*
 * Copyright 2025 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "openthread_border_router.h"
#include <zephyr/net/dns_resolve.h>
#include <zephyr/sys/slist.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/atomic.h>
#include "dns_pack.h"
#include <common/code_utils.hpp>
#include <openthread.h>
#include <openthread/platform/dns.h>
#include <openthread/dnssd_server.h>

#define DNS_TIMEOUT (2 * MSEC_PER_SEC)

/* DNS header + question: QNAME in wire format (one byte more than its text
 * form) + QTYPE + QCLASS
 */
#define DNS_QUESTION_MAX_LEN (DNS_MSG_HEADER_SIZE + CONFIG_DNS_RESOLVER_MAX_QUERY_LEN + 1 + \
			      DNS_QTYPE_LEN + DNS_QCLASS_LEN)

NET_BUF_POOL_DEFINE(dns_qname_pool, 1,
		    CONFIG_DNS_RESOLVER_MAX_QUERY_LEN,
		    0, NULL);

/*
 * Ownership of the query contexts
 *
 * A context is created by otPlatDnsStartUpstreamQuery() and lives until the
 * resolver reports the end of its query. The resolver keeps a query alive after
 * relaying a reply when it cannot use it (NXDOMAIN, NODATA, CNAME, record types
 * it does not parse, ...): it waits for the other servers or follows the CNAME,
 * so more replies and the final status may come later.
 *
 * The resolver callbacks run in other threads (socket service, network work
 * queue) and never touch the context: dns_pkt_recv_cb() copies the reply and
 * posts it, dns_resolve_cb() queues the context on done_list. Everything else
 * runs in the OpenThread work queue, which is the only user of query_list and
 * the only place where a context is freed: once the resolver has given the
 * final status of the query (exactly once, after all its replies) and all the
 * posted replies are handled.
 */
struct query_context {
	/** Node in query_list (OpenThread work queue only) */
	sys_snode_t node;
	/** The context is allocated */
	bool in_use;
	/** Node in done_list */
	sys_snode_t done_node;
	/** OpenThread upstream query transaction */
	otPlatDnsUpstreamQuery *transaction;
	/** DNS ID returned by the resolver, needed for cancelling */
	uint16_t resolve_query_id;
	/** DNS ID of the OpenThread query, written into the relayed answer */
	uint16_t originated_query_id;
	/** An answer was relayed to OpenThread */
	bool answered;
	/** OpenThread cancelled the transaction */
	bool cancelled;
	/** The resolver has given the final status of the query */
	atomic_t resolver_done;
	/** The final status is handled (OpenThread work queue only) */
	bool ended;
	/** Replies posted to the OpenThread work queue and not handled yet */
	atomic_t pending_replies;
	/** Length of the stored DNS header and question */
	uint16_t question_len;
	/** DNS header and question, used to build a SERVFAIL answer */
	uint8_t question[DNS_QUESTION_MAX_LEN];
	/** Queried name, used by the resolver until the end of the query */
	char name[DNS_MAX_NAME_SIZE + 1];
};

/* Allocated and freed by the OpenThread work queue only */
static struct query_context query_contexts[CONFIG_DNS_NUM_CONCUR_QUERIES];

static struct otInstance *ot_instance_ptr;

/* Contexts of the queries in progress (OpenThread work queue only) */
static sys_slist_t query_list = SYS_SLIST_STATIC_INIT(&query_list);

/* Contexts whose resolver query has ended, filled by dns_resolve_cb() */
static sys_slist_t done_list = SYS_SLIST_STATIC_INIT(&done_list);
static struct k_spinlock done_lock;

static void dns_pkt_recv_cb(struct net_buf *dns_data, size_t buf_len, void *user_data);
static void dns_upstream_resolver_handle_response(struct otbr_msg_ctx *msg_ctx_ptr);
static void dns_resolve_cb(enum dns_resolve_status status,
			   struct dns_addrinfo *info,
			   void *user_data);
static void dns_query_done_handler(struct k_work *work);
static struct query_context *alloc_query_ctx(void);
static void finish_query_ctx(struct query_context *ctx);
static struct query_context *get_query_by_ot_transaction(otPlatDnsUpstreamQuery *txn);
static void remove_query_ctx(struct query_context *ctx);
static void cancel_query_ctx(struct query_context *ctx);
static void answer_servfail(otInstance *aInstance, otPlatDnsUpstreamQuery *aTxn,
			    const uint8_t *query, uint16_t question_len);

static K_WORK_DEFINE(dns_query_done_work, dns_query_done_handler);

void otPlatDnsStartUpstreamQuery(otInstance *aInstance, otPlatDnsUpstreamQuery *aTxn,
				 const otMessage *aQuery)
{
	otError error = OT_ERROR_NONE;
	uint16_t length = otMessageGetLength(aQuery);
	uint8_t buffer[DNS_RESOLVER_MAX_BUF_SIZE] = {0};
	struct net_buf *result = NULL;
	enum dns_rr_type qtype;
	enum dns_class qclass;
	struct query_context *ctx = NULL;
	uint16_t question_len = DNS_MSG_HEADER_SIZE;
	bool have_query = false;
	int ret;

	/* OpenThread gives a transaction to a new query only once it is closed,
	 * but Server::Stop() closes them without cancelling the upstream queries:
	 * a context still open on this transaction belongs to a closed one.
	 */
	ctx = get_query_by_ot_transaction(aTxn);
	if (ctx != NULL) {
		cancel_query_ctx(ctx);
		ctx = NULL;
	}

	result = net_buf_alloc(&dns_qname_pool, K_FOREVER);
	VerifyOrExit(result != NULL, error = OT_ERROR_FAILED);

	(void)memset(result->data, 0, net_buf_tailroom(result));
	result->len = 0U;

	VerifyOrExit(length <= sizeof(buffer), error = OT_ERROR_FAILED);
	VerifyOrExit(otMessageRead(aQuery, 0, buffer, length) == length, error = OT_ERROR_FAILED);
	have_query = (length >= DNS_MSG_HEADER_SIZE);

	/* Parse the question here: dns_unpack_query() only accepts the record
	 * types known by the resolver, but every type has to be forwarded.
	 */
	{
		const uint8_t *end_of_label = NULL;

		VerifyOrExit(dns_unpack_name(buffer, length, buffer + DNS_MSG_HEADER_SIZE,
					     result, &end_of_label) > 0, error = OT_ERROR_FAILED);
		VerifyOrExit(length - (end_of_label - buffer) >= DNS_QTYPE_LEN + DNS_QCLASS_LEN,
			     error = OT_ERROR_FAILED);
		qtype = (enum dns_rr_type)dns_unpack_query_qtype(end_of_label);
		qclass = (enum dns_class)dns_unpack_query_qclass(end_of_label);
		VerifyOrExit((qclass & DNS_CLASS_IN) == DNS_CLASS_IN, error = OT_ERROR_FAILED);
		question_len = end_of_label + DNS_QTYPE_LEN + DNS_QCLASS_LEN - buffer;
	}

	VerifyOrExit(result->len < sizeof(ctx->name), error = OT_ERROR_FAILED);

	ctx = alloc_query_ctx();
	VerifyOrExit(ctx != NULL, error = OT_ERROR_FAILED);

	/* The resolver keeps a pointer to the name until the end of the query
	 * (next server, timeouts): it must not be on the stack.
	 */
	memcpy(ctx->name, result->data, result->len);

	ctx->transaction = aTxn;
	ctx->originated_query_id = dns_unpack_header_id(buffer);
	ctx->question_len = MIN(question_len, sizeof(ctx->question));
	memcpy(ctx->question, buffer, ctx->question_len);

	/* The resolver may end the query (and call dns_resolve_cb()) before it
	 * returns, e.g. for a name in numeric form: the context is then freed
	 * by dns_query_done_handler(), like for any other query.
	 */
	switch (qtype) {
	case DNS_RR_TYPE_A:
	case DNS_RR_TYPE_AAAA:
		ret = dns_get_addr_info(ctx->name, qtype, &ctx->resolve_query_id,
					dns_resolve_cb, (void *)ctx, DNS_TIMEOUT);
		break;
	case DNS_RR_TYPE_PTR:
		ret = dns_resolve_service(dns_resolve_get_default(), ctx->name,
					  &ctx->resolve_query_id,
					  dns_resolve_cb, (void *)ctx, DNS_TIMEOUT);
		break;
	default:
		/* Any other record type: the resolver accepts it as a packet
		 * forwarding callback is installed, and the raw upstream answer
		 * is relayed by dns_pkt_recv_cb(), so the resolver does not need
		 * to understand the answer records.
		 */
		ret = dns_resolve_name(dns_resolve_get_default(), ctx->name,
				       (enum dns_query_type)qtype,
				       &ctx->resolve_query_id,
				       dns_resolve_cb, (void *)ctx, DNS_TIMEOUT);
		break;
	}

	/* On failure the resolver does not call dns_resolve_cb() */
	VerifyOrExit(ret == 0, error = OT_ERROR_FAILED);

exit:
	if (result != NULL) {
		net_buf_unref(result);
	}
	if (error != OT_ERROR_NONE) {
		if (ctx != NULL) {
			remove_query_ctx(ctx);
		}
		/* Never leave the client without an answer */
		answer_servfail(aInstance, aTxn, have_query ? buffer : NULL, question_len);
	}
}

void otPlatDnsCancelUpstreamQuery(otInstance *aInstance, otPlatDnsUpstreamQuery *aTxn)
{
	struct query_context *ctx = get_query_by_ot_transaction(aTxn);

	if (ctx != NULL) {
		/* The transaction is closed below */
		cancel_query_ctx(ctx);
	}

	otPlatDnsUpstreamQueryDone(aInstance, aTxn, NULL);
}

bool otPlatDnsIsUpstreamQueryAvailable(otInstance *aInstance)
{
#if defined(CONFIG_DNS_RESOLVER)
	return true;
#else
	return false;
#endif /* CONFIG_DNS_RESOLVER */
}

otError dns_upstream_resolver_init(otInstance *ot_instance)
{
	ot_instance_ptr = ot_instance;
	dns_resolve_enable_packet_forwarding(dns_resolve_get_default(), dns_pkt_recv_cb);
	return OT_ERROR_NONE;
}

/* Resolver context: copy the reply and pass it to the OpenThread work queue */
static void dns_pkt_recv_cb(struct net_buf *dns_data, size_t buf_len, void *user_data)
{
	struct otbr_msg_ctx *req;

	/* The callback is installed for the whole default resolver context:
	 * ignore the replies to queries of other users.
	 */
	VerifyOrExit(IS_ARRAY_ELEMENT(query_contexts, user_data));
	VerifyOrExit(buf_len <= sizeof(req->buffer));
	VerifyOrExit(openthread_border_router_allocate_message((void **)&req) ==
		     OT_ERROR_NONE);

	(void)memcpy(req->buffer, dns_data->data, buf_len);
	req->length = buf_len;
	req->cb = dns_upstream_resolver_handle_response;
	req->user_data = user_data;

	/* Counted before the final status of the query, which is given after
	 * all its replies: the context is not freed while the reply waits.
	 */
	atomic_inc(&((struct query_context *)user_data)->pending_replies);
	openthread_border_router_post_message(req);

exit:
	/* If the reply is dropped, the client gets SERVFAIL at the end of the query */
	return;
}

/* OpenThread work queue: relay the first reply of a query still in progress */
static void dns_upstream_resolver_handle_response(struct otbr_msg_ctx *msg_ctx_ptr)
{
	otMessageSettings ot_message_settings = {true, OT_MESSAGE_PRIORITY_NORMAL};
	otMessage *ot_message = NULL;
	/* Still allocated: a context with pending replies is not freed */
	struct query_context *ctx = msg_ctx_ptr->user_data;

	/* Only the first reply is relayed, and nothing after a cancellation */
	if (ctx->answered || ctx->cancelled) {
		goto exit;
	}

	UNALIGNED_PUT(net_htons(ctx->originated_query_id), (uint16_t *)(msg_ctx_ptr->buffer));

	openthread_mutex_lock();

	ot_message = otUdpNewMessage(ot_instance_ptr, &ot_message_settings);
	if (ot_message != NULL &&
	    otMessageAppend(ot_message, msg_ctx_ptr->buffer,
			    msg_ctx_ptr->length) == OT_ERROR_NONE) {
		ctx->answered = true;
		otPlatDnsUpstreamQueryDone(ot_instance_ptr, ctx->transaction, ot_message);
		ot_message = NULL;
	}

	if (ot_message != NULL) {
		otMessageFree(ot_message);
	}

	openthread_mutex_unlock();

exit:
	if (atomic_dec(&ctx->pending_replies) == 1 && ctx->ended) {
		finish_query_ctx(ctx);
	}
}

/* Resolver context: queue the context once its query has ended */
static void dns_resolve_cb(enum dns_resolve_status status,
			   struct dns_addrinfo *info,
			   void *user_data)
{
	struct query_context *ctx = user_data;
	k_spinlock_key_t key;

	OT_UNUSED_VARIABLE(info);

	if (status == DNS_EAI_INPROGRESS) {
		return;
	}

	/* Final status: DNS_EAI_ALLDONE, an error, or DNS_EAI_CANCELED for a
	 * timeout or a cancellation. No reply follows it, and the replies
	 * posted before are handled first by the OpenThread work queue.
	 */
	atomic_set(&ctx->resolver_done, 1);

	key = k_spin_lock(&done_lock);
	sys_slist_append(&done_list, &ctx->done_node);
	k_spin_unlock(&done_lock, key);

	(void)k_work_submit_to_queue(openthread_work_q_get(), &dns_query_done_work);
}

/* OpenThread work queue: answer SERVFAIL if nothing was relayed, free the context */
static void dns_query_done_handler(struct k_work *work)
{
	struct query_context *ctx;
	sys_snode_t *node;
	k_spinlock_key_t key;

	ARG_UNUSED(work);

	while (true) {
		key = k_spin_lock(&done_lock);
		node = sys_slist_get(&done_list);
		k_spin_unlock(&done_lock, key);

		if (node == NULL) {
			break;
		}

		ctx = CONTAINER_OF(node, struct query_context, done_node);
		ctx->ended = true;

		/* The replies of the query may still wait behind this work */
		if (atomic_get(&ctx->pending_replies) == 0) {
			finish_query_ctx(ctx);
		}
	}
}

/* OpenThread work queue: the query has ended and all its replies are handled */
static void finish_query_ctx(struct query_context *ctx)
{
	if (!ctx->answered && !ctx->cancelled) {
		openthread_mutex_lock();
		answer_servfail(ot_instance_ptr, ctx->transaction, ctx->question,
				ctx->question_len);
		openthread_mutex_unlock();
	}

	remove_query_ctx(ctx);
}

static struct query_context *alloc_query_ctx(void)
{
	ARRAY_FOR_EACH_PTR(query_contexts, ctx) {
		if (!ctx->in_use) {
			(void)memset(ctx, 0, sizeof(*ctx));
			ctx->in_use = true;
			sys_slist_append(&query_list, &ctx->node);
			return ctx;
		}
	}

	return NULL;
}

/* Only a context whose transaction is still open matches: OpenThread can reuse
 * a closed transaction for a new query while the old context waits for the end
 * of its resolver query.
 */
static struct query_context *get_query_by_ot_transaction(otPlatDnsUpstreamQuery *txn)
{
	struct query_context *ctx;

	SYS_SLIST_FOR_EACH_CONTAINER(&query_list, ctx, node) {
		if (ctx->transaction == txn && !ctx->answered && !ctx->cancelled) {
			return ctx;
		}
	}

	return NULL;
}

static void remove_query_ctx(struct query_context *ctx)
{
	sys_slist_find_and_remove(&query_list, &ctx->node);
	ctx->in_use = false;
}

/* OpenThread work queue: the transaction of the context is closed, nothing must
 * be sent to it any more. The context is freed by dns_query_done_handler(),
 * either for the final status given by this cancellation or for the one
 * already queued if the query has just ended.
 */
static void cancel_query_ctx(struct query_context *ctx)
{
	ctx->cancelled = true;

	/* Once the query has ended, its resolver ID may be reused */
	if (atomic_get(&ctx->resolver_done) == 0) {
		(void)dns_cancel_addr_info(ctx->resolve_query_id);
	}
}

static uint16_t build_servfail(const uint8_t *query, uint16_t question_len, uint8_t *out)
{
	memcpy(out, query, question_len);

	/* QR = 1, keep OPCODE and RD, clear AA and TC */
	out[2] = (query[2] & 0x79) | 0x80;
	/* RA = 1, Z = 0, RCODE = SERVFAIL */
	out[3] = 0x80 | DNS_HEADER_SERVERFAILURE;
	/* ANCOUNT = NSCOUNT = ARCOUNT = 0 */
	(void)memset(&out[6], 0, 6);

	/* Only the first question is stored: a query with another number of
	 * questions (OpenThread can send SRV and TXT in one query) is answered
	 * with the header only, which the clients accept for an error.
	 */
	if (question_len <= DNS_MSG_HEADER_SIZE || dns_header_qdcount(out) != 1) {
		out[4] = 0;
		out[5] = 0;
		question_len = DNS_MSG_HEADER_SIZE;
	}

	return question_len;
}

static void answer_servfail(otInstance *aInstance, otPlatDnsUpstreamQuery *aTxn,
			    const uint8_t *query, uint16_t question_len)
{
	otMessageSettings settings = {true, OT_MESSAGE_PRIORITY_NORMAL};
	uint8_t reply[DNS_QUESTION_MAX_LEN];
	otMessage *message = NULL;

	if (query != NULL) {
		uint16_t len = build_servfail(query, MIN(question_len, sizeof(reply)), reply);

		message = otUdpNewMessage(aInstance, &settings);
		if (message != NULL && otMessageAppend(message, reply, len) != OT_ERROR_NONE) {
			otMessageFree(message);
			message = NULL;
		}
	}

	/* A NULL message closes the transaction without a response */
	otPlatDnsUpstreamQueryDone(aInstance, aTxn, message);
}
