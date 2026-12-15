/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Basalte bv
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * EAP peer after RFC 3748, with the packet handling of the peer state machine of RFC 4137.
 */

#include <ctype.h>
#include <string.h>

#include <zephyr/logging/log.h>
#include <zephyr/net/eap_peer.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(net_eap_peer, CONFIG_EAP_PEER_LOG_LEVEL);

static void method_release(struct net_eap_peer *peer)
{
	if (peer->method != NULL && peer->method->deinit != NULL) {
		peer->method->deinit(peer, peer->method_data);
	}

	peer->method = NULL;
	peer->method_data = NULL;
}

void net_eap_peer_init(struct net_eap_peer *peer, const struct net_eap_peer_config *cfg)
{
	*peer = (struct net_eap_peer){
		.cfg = cfg,
		.method_state = NET_EAP_PEER_METHOD_NONE,
		.decision = NET_EAP_PEER_DECISION_FAIL,
	};
}

void net_eap_peer_reset(struct net_eap_peer *peer)
{
	method_release(peer);

	peer->method_state = NET_EAP_PEER_METHOD_NONE;
	peer->decision = NET_EAP_PEER_DECISION_FAIL;
	peer->last_id_valid = false;
	peer->done = false;
}

/* End the conversation. The method state is not needed any longer. */
static enum net_eap_peer_result conversation_end(struct net_eap_peer *peer,
						 enum net_eap_peer_result result)
{
	method_release(peer);
	peer->done = true;

	return result;
}

/* The response under construction: the buffer of the caller, with the Type-Data behind
 * the room for the header.
 */
struct response {
	uint8_t *buf;
	/* Room for the Type-Data */
	size_t data_size;
	size_t *len;
};

static uint8_t *response_data(const struct response *resp)
{
	return &resp->buf[NET_EAP_TYPE_HDR_LEN];
}

/* Complete the response with data_len octets of Type-Data and remember the request it
 * answers.
 */
static enum net_eap_peer_result response_finish(struct net_eap_peer *peer, uint8_t id, uint8_t type,
						const struct response *resp, size_t data_len)
{
	resp->buf[0] = NET_EAP_CODE_RESPONSE;
	resp->buf[1] = id;
	sys_put_be16(NET_EAP_TYPE_HDR_LEN + data_len, &resp->buf[2]);
	resp->buf[4] = type;

	*resp->len = NET_EAP_TYPE_HDR_LEN + data_len;

	peer->last_id = id;
	peer->last_id_valid = true;

	return NET_EAP_PEER_RESPONSE;
}

static enum net_eap_peer_result identity_response(struct net_eap_peer *peer, uint8_t id,
						  const struct response *resp)
{
	const char *identity = peer->cfg->identity != NULL ? peer->cfg->identity : "";
	size_t len = strlen(identity);

	if (len > resp->data_size) {
		LOG_ERR("Identity does not fit in the response");
		return NET_EAP_PEER_IGNORE;
	}

	memcpy(response_data(resp), identity, len);

	return response_finish(peer, id, NET_EAP_TYPE_IDENTITY, resp, len);
}

/* Refuse the proposed method and list the ones that are acceptable instead. */
static enum net_eap_peer_result nak_response(struct net_eap_peer *peer, uint8_t id,
					     const struct net_eap_peer_method *refused,
					     const struct response *resp)
{
	uint8_t *types = response_data(resp);
	size_t count = 0U;

	STRUCT_SECTION_FOREACH(net_eap_peer_method, method) {
		if (method == refused) {
			continue;
		}

		if (count == resp->data_size) {
			break;
		}

		types[count++] = method->type;
	}

	if (count == 0U) {
		/* No alternative to offer */
		types[count++] = 0U;
	}

	return response_finish(peer, id, NET_EAP_TYPE_NAK, resp, count);
}

static const struct net_eap_peer_method *method_find(uint8_t type)
{
	STRUCT_SECTION_FOREACH(net_eap_peer_method, method) {
		if (method->type == type) {
			return method;
		}
	}

	return NULL;
}

static enum net_eap_peer_result method_request(struct net_eap_peer *peer, uint8_t id,
					       const uint8_t *data, size_t len,
					       const struct response *resp)
{
	struct net_eap_peer_method_result result = {
		.state = peer->method_state,
		.decision = peer->decision,
	};

	peer->method->process(peer, peer->method_data, data, len, response_data(resp),
			      resp->data_size, &result);
	if (result.ignore || result.resp_len > resp->data_size) {
		return NET_EAP_PEER_IGNORE;
	}

	peer->method_state = result.state;
	peer->decision = result.decision;

	if (result.state == NET_EAP_PEER_METHOD_DONE &&
	    result.decision == NET_EAP_PEER_DECISION_FAIL && result.resp_len == 0U) {
		LOG_DBG("Method %s failed", peer->method->name);

		return conversation_end(peer, NET_EAP_PEER_FAILURE);
	}

	return response_finish(peer, id, peer->method->type, resp, result.resp_len);
}

/* The message of a Notification request is not terminated, and whoever is on the link can
 * send one.
 */
static void notification_log(const uint8_t *data, size_t len)
{
	char msg[64];

	if (!IS_ENABLED(CONFIG_EAP_PEER_LOG_LEVEL_DBG)) {
		return;
	}

	len = MIN(len, sizeof(msg) - 1U);

	for (size_t i = 0; i < len; i++) {
		msg[i] = isprint(data[i]) != 0 ? (char)data[i] : '_';
	}

	msg[len] = '\0';

	LOG_DBG("Notification: %s", msg);
}

static enum net_eap_peer_result request_input(struct net_eap_peer *peer, uint8_t id, uint8_t type,
					      const uint8_t *data, size_t len,
					      const struct response *resp)
{
	const struct net_eap_peer_method *method;
	enum net_eap_peer_result result;

	if (peer->last_id_valid && id == peer->last_id) {
		LOG_DBG("Request %u repeated, the response is to be sent again", id);
		return NET_EAP_PEER_REPEAT;
	}

	/* The buffer of the caller may still hold the previous response, which has to be
	 * sent again when its request is repeated. Nothing is written to it before this
	 * request is known to be answered.
	 */
	if (type == NET_EAP_TYPE_NOTIFICATION) {
		notification_log(data, len);
		return response_finish(peer, id, NET_EAP_TYPE_NOTIFICATION, resp, 0U);
	}

	if (peer->method != NULL) {
		if (type != peer->method->type) {
			LOG_DBG("Request of type %u while method %s is in use", type,
				peer->method->name);
			return NET_EAP_PEER_IGNORE;
		}

		return method_request(peer, id, data, len, resp);
	}

	if (type == NET_EAP_TYPE_IDENTITY) {
		return identity_response(peer, id, resp);
	}

	method = method_find(type);
	if (method == NULL || method->init(peer, &peer->method_data) != 0) {
		LOG_DBG("Method type %u refused", type);
		peer->method_data = NULL;
		return nak_response(peer, id, method, resp);
	}

	LOG_DBG("Method %s selected", method->name);
	peer->method = method;
	peer->method_state = NET_EAP_PEER_METHOD_INIT;

	result = method_request(peer, id, data, len, resp);
	if (result == NET_EAP_PEER_IGNORE) {
		/* A method that does not take up its first request is not kept, the
		 * authenticator is free to propose anything next.
		 */
		method_release(peer);
		peer->method_state = NET_EAP_PEER_METHOD_NONE;
	}

	return result;
}

static enum net_eap_peer_result outcome_input(struct net_eap_peer *peer, uint8_t id, bool success)
{
	if (peer->done) {
		/* The outcome stands */
		return NET_EAP_PEER_IGNORE;
	}

	if (!peer->last_id_valid || id != peer->last_id) {
		LOG_DBG("%s with unexpected identifier %u", success ? "Success" : "Failure", id);
		return NET_EAP_PEER_IGNORE;
	}

	if (success && peer->decision != NET_EAP_PEER_DECISION_FAIL) {
		return conversation_end(peer, NET_EAP_PEER_SUCCESS);
	}

	if (peer->method_state != NET_EAP_PEER_METHOD_CONT &&
	    (success || peer->decision != NET_EAP_PEER_DECISION_UNCOND_SUCC)) {
		/* A Success the method did not agree to is a failure as well */
		return conversation_end(peer, NET_EAP_PEER_FAILURE);
	}

	return NET_EAP_PEER_IGNORE;
}

enum net_eap_peer_result net_eap_peer_input(struct net_eap_peer *peer, const uint8_t *pkt,
					    size_t len, uint8_t *resp, size_t resp_size,
					    size_t *resp_len)
{
	struct response out;
	uint16_t pkt_len;

	if (len < NET_EAP_HDR_LEN) {
		return NET_EAP_PEER_IGNORE;
	}

	pkt_len = sys_get_be16(&pkt[2]);
	if (pkt_len < NET_EAP_HDR_LEN || pkt_len > len) {
		LOG_DBG("Invalid length %u in a packet of %zu octets", pkt_len, len);
		return NET_EAP_PEER_IGNORE;
	}

	switch (pkt[0]) {
	case NET_EAP_CODE_REQUEST:
		break;
	case NET_EAP_CODE_SUCCESS:
		return outcome_input(peer, pkt[1], true);
	case NET_EAP_CODE_FAILURE:
		return outcome_input(peer, pkt[1], false);
	default:
		return NET_EAP_PEER_IGNORE;
	}

	if (pkt_len < NET_EAP_TYPE_HDR_LEN || resp_size <= NET_EAP_TYPE_HDR_LEN) {
		return NET_EAP_PEER_IGNORE;
	}

	if (peer->done) {
		/* The authenticator starts a new conversation */
		net_eap_peer_reset(peer);
	}

	out.buf = resp;
	/* The Length field of the response has 16 bits */
	out.data_size = MIN(resp_size, UINT16_MAX) - NET_EAP_TYPE_HDR_LEN;
	out.len = resp_len;

	return request_input(peer, pkt[1], pkt[4], &pkt[NET_EAP_TYPE_HDR_LEN],
			     pkt_len - NET_EAP_TYPE_HDR_LEN, &out);
}
