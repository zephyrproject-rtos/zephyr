/*
 * Copyright 2025 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "openthread_border_router.h"
#include <zephyr/net/dns_resolve.h>
#include <zephyr/sys/slist.h>
#include "dns_pack.h"
#include <common/code_utils.hpp>
#include <openthread.h>
#include <openthread/platform/dns.h>
#include <openthread/dnssd_server.h>

#define DNS_TIMEOUT (2 * MSEC_PER_SEC)

NET_BUF_POOL_DEFINE(dns_qname_pool, 1,
		    CONFIG_DNS_RESOLVER_MAX_QUERY_LEN,
		    0, NULL);

static struct otInstance *ot_instance_ptr;
static void dns_pkt_recv_cb(struct net_buf *dns_data, size_t buf_len, void *user_data);
static void dns_upstream_resolver_handle_response(struct otbr_msg_ctx *msg_ctx_ptr);
static void dns_resolve_cb(enum dns_resolve_status status,
			   struct dns_addrinfo *info,
			   void *user_data);
static struct query_context *get_query_by_ot_transaction(otPlatDnsUpstreamQuery *txn);
static struct query_context *get_query_by_user_data(void *user_data);
static void remove_query_ctx(struct query_context *ctx);
static uint16_t build_servfail(const uint8_t *query, uint16_t question_len, uint8_t *out);
static void answer_servfail(otInstance *aInstance, otPlatDnsUpstreamQuery *aTxn,
			    const uint8_t *query, uint16_t question_len);

/* DNS header + QNAME + QTYPE + QCLASS */
#define DNS_QUESTION_MAX_LEN (DNS_MSG_HEADER_SIZE + CONFIG_DNS_RESOLVER_MAX_QUERY_LEN + \
			      DNS_QTYPE_LEN + DNS_QCLASS_LEN)

/* List used for storing concurrent transactions/queries */
static sys_slist_t query_list = SYS_SLIST_STATIC_INIT(&query_list);
struct query_context {
	/** Node structure variable used for list handling */
	sys_snode_t node;
	/** OpenThread upstream query data */
	otPlatDnsUpstreamQuery *transaction;
	/** DNS ID returned by dns resolver; needed for cancelling */
	uint16_t resolve_query_id;
	/**
	 * DNS query ID from OpenThread initial query.
	 * Required to be present in response message.
	 */
	int originated_query_id;
	/** Length of the stored DNS header and question */
	uint16_t question_len;
	/** DNS header and question, used to build a SERVFAIL answer */
	uint8_t question[DNS_QUESTION_MAX_LEN];
};

K_MEM_SLAB_DEFINE_STATIC_TYPE(query_slab, struct query_context,
			      CONFIG_DNS_NUM_CONCUR_QUERIES);

void otPlatDnsStartUpstreamQuery(otInstance *aInstance, otPlatDnsUpstreamQuery *aTxn,
				 const otMessage *aQuery)
{
	otError error = OT_ERROR_NONE;
	uint16_t length = otMessageGetLength(aQuery);
	uint8_t buffer[DNS_RESOLVER_MAX_BUF_SIZE] = {0};
	struct dns_msg_t msg = {0};
	struct net_buf *result = NULL;
	enum dns_rr_type qtype;
	enum dns_class qclass;
	char name[DNS_MAX_NAME_SIZE + 1] = {0};
	struct query_context *ctx = NULL;
	uint16_t question_len = DNS_MSG_HEADER_SIZE;
	bool have_query = false;

	result = net_buf_alloc(&dns_qname_pool, K_FOREVER);
	VerifyOrExit(result != NULL, error = OT_ERROR_FAILED);

	(void)memset(result->data, 0, net_buf_tailroom(result));
	result->len = 0U;

	VerifyOrExit(length <= sizeof(buffer), error = OT_ERROR_FAILED);
	VerifyOrExit(otMessageRead(aQuery, 0, buffer, length) == length, error = OT_ERROR_FAILED);
	have_query = (length >= DNS_MSG_HEADER_SIZE);
	msg.msg = buffer;
	msg.msg_size = length;
	msg.query_offset = DNS_MSG_HEADER_SIZE;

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

	VerifyOrExit(result->len <= sizeof(name), error = OT_ERROR_FAILED);
	memcpy(name, result->data, result->len);

	VerifyOrExit(k_mem_slab_alloc(&query_slab, (void **)&ctx, K_NO_WAIT) == 0,
		     error = OT_ERROR_FAILED);

	ctx->transaction = aTxn;
	ctx->originated_query_id = dns_unpack_header_id(buffer);
	ctx->question_len = MIN(question_len, sizeof(ctx->question));
	memcpy(ctx->question, buffer, ctx->question_len);

	sys_slist_append(&query_list, &ctx->node);

	switch (qtype) {
	case DNS_RR_TYPE_A:
	case DNS_RR_TYPE_AAAA:
		VerifyOrExit(dns_get_addr_info(name, qtype, &ctx->resolve_query_id,
					       dns_resolve_cb, (void *)ctx, DNS_TIMEOUT) == 0,
			     error = OT_ERROR_FAILED);
		break;
	case DNS_RR_TYPE_PTR:
		VerifyOrExit(dns_resolve_service(dns_resolve_get_default(), name,
						 &ctx->resolve_query_id,
						 dns_resolve_cb, (void *)ctx, DNS_TIMEOUT) == 0,
			     error = OT_ERROR_FAILED);
		break;
	case DNS_RR_TYPE_SRV:
		VerifyOrExit(dns_resolve_name(dns_resolve_get_default(), name, DNS_QUERY_TYPE_SRV,
					      &ctx->resolve_query_id,
					      dns_resolve_cb, (void *)ctx, DNS_TIMEOUT) == 0,
			     error = OT_ERROR_FAILED);
		break;
	default:
		/* Any other record type (ANY, TXT, CNAME, ...): the raw upstream
		 * answer is relayed by dns_pkt_recv_cb(), so the resolver does not
		 * need to understand the answer records.
		 */
		VerifyOrExit(dns_resolve_name(dns_resolve_get_default(), name,
					      (enum dns_query_type)qtype,
					      &ctx->resolve_query_id,
					      dns_resolve_cb, (void *)ctx, DNS_TIMEOUT) == 0,
			     error = OT_ERROR_FAILED);
		break;
	}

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
	OT_UNUSED_VARIABLE(aInstance);
	struct query_context *ctx = get_query_by_ot_transaction(aTxn);

	if (ctx != NULL) {
		uint16_t resolve_query_id = ctx->resolve_query_id;

		/* Remove the context first so that dns_resolve_cb() ignores the cancellation */
		remove_query_ctx(ctx);
		dns_cancel_addr_info(resolve_query_id);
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

static void dns_pkt_recv_cb(struct net_buf *dns_data, size_t buf_len, void *user_data)
{
	struct otbr_msg_ctx *req;
	struct query_context *ctx;

	ctx = get_query_by_user_data(user_data);
	VerifyOrExit(ctx != NULL);

	VerifyOrExit(buf_len <= sizeof(req->buffer));
	VerifyOrExit(openthread_border_router_allocate_message((void **)&req) ==
		     OT_ERROR_NONE);

	(void)memcpy(req->buffer, dns_data->data, buf_len);
	UNALIGNED_PUT(net_htons(ctx->originated_query_id), (uint16_t *)(req->buffer));
	req->length = buf_len;
	req->cb = dns_upstream_resolver_handle_response;
	/* ctx is freed below: pass the OpenThread transaction itself */
	req->user_data = ctx->transaction;

	openthread_border_router_post_message(req);
	remove_query_ctx(ctx);

exit:
	return;
}

static void dns_upstream_resolver_handle_response(struct otbr_msg_ctx *msg_ctx_ptr)
{
	otMessageSettings ot_message_settings = {true, OT_MESSAGE_PRIORITY_NORMAL};
	otMessage *ot_message = NULL;
	otPlatDnsUpstreamQuery *txn = (otPlatDnsUpstreamQuery *)msg_ctx_ptr->user_data;

	ot_message = otUdpNewMessage(ot_instance_ptr, &ot_message_settings);
	VerifyOrExit(ot_message != NULL);
	VerifyOrExit(otMessageAppend(ot_message, msg_ctx_ptr->buffer,
				     msg_ctx_ptr->length) == OT_ERROR_NONE);
	otPlatDnsUpstreamQueryDone(ot_instance_ptr, txn, ot_message);
	ot_message = NULL;
exit:
	if (ot_message != NULL) {
		otMessageFree(ot_message);
	}
}

static void dns_resolve_cb(enum dns_resolve_status status,
			   struct dns_addrinfo *info,
			   void *user_data)
{
	struct otbr_msg_ctx *req;
	struct query_context *ctx = (struct query_context *)user_data;
	struct query_context *it = NULL;

	OT_UNUSED_VARIABLE(info);

	/* Answers are relayed by dns_pkt_recv_cb(), only failures are handled here */
	if (status == DNS_EAI_INPROGRESS || status == DNS_EAI_ALLDONE) {
		return;
	}

	/* The query failed before any answer was relayed (timeout, no reachable
	 * server, ...). The context is freed as soon as an answer has been
	 * forwarded, so only use it if it is still pending.
	 */
	SYS_SLIST_FOR_EACH_CONTAINER(&query_list, it, node) {
		if (ctx == it) {
			break;
		}
	}

	VerifyOrExit(it != NULL);
	VerifyOrExit(openthread_border_router_allocate_message((void **)&req) == OT_ERROR_NONE);

	req->length = build_servfail(it->question, it->question_len, req->buffer);
	req->cb = dns_upstream_resolver_handle_response;
	req->user_data = it->transaction;

	openthread_border_router_post_message(req);
	remove_query_ctx(it);

exit:
	return;
}

static struct query_context *get_query_by_ot_transaction(otPlatDnsUpstreamQuery *txn)
{
	struct query_context *ctx = NULL;

	SYS_SLIST_FOR_EACH_CONTAINER(&query_list, ctx, node) {
		if (ctx->transaction == txn) {
			return ctx;
		}
	}

	return ctx;
}

static struct query_context *get_query_by_user_data(void *user_data)
{
	otPlatDnsUpstreamQuery *query = ((struct query_context *)user_data)->transaction;
	struct query_context *ctx = get_query_by_ot_transaction(query);

	return ctx;
}

static void remove_query_ctx(struct query_context *ctx)
{
	sys_slist_find_and_remove(&query_list, &ctx->node);
	k_mem_slab_free(&query_slab, (void *)ctx);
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
	if (question_len <= DNS_MSG_HEADER_SIZE) {
		/* No question section: QDCOUNT = 0 */
		out[4] = 0;
		out[5] = 0;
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
