/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Basalte bv
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Extensible Authentication Protocol (EAP) peer
 */

#ifndef ZEPHYR_INCLUDE_NET_EAP_PEER_H_
#define ZEPHYR_INCLUDE_NET_EAP_PEER_H_

/**
 * @brief Peer side of the Extensible Authentication Protocol (@rfc{3748})
 * @defgroup eap_peer EAP peer
 * @since 4.6
 * @version 0.1.0
 * @ingroup networking
 * @{
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/net/tls_credentials.h>
#include <zephyr/sys/iterable_sections.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Length of the EAP header: Code, Identifier and Length. */
#define NET_EAP_HDR_LEN 4U

/** Length of the header of an EAP Request or Response: the EAP header and the Type. */
#define NET_EAP_TYPE_HDR_LEN 5U

/** EAP packet codes (@rfc{3748,section-4}). */
enum net_eap_code {
	/** Request */
	NET_EAP_CODE_REQUEST = 1,
	/** Response */
	NET_EAP_CODE_RESPONSE = 2,
	/** Success */
	NET_EAP_CODE_SUCCESS = 3,
	/** Failure */
	NET_EAP_CODE_FAILURE = 4,
};

/** EAP Request and Response types (@rfc{3748,section-5}). */
enum net_eap_type {
	/** Identity */
	NET_EAP_TYPE_IDENTITY = 1,
	/** Notification */
	NET_EAP_TYPE_NOTIFICATION = 2,
	/** Legacy Nak, Response only */
	NET_EAP_TYPE_NAK = 3,
	/** EAP-TLS (@rfc{5216}) */
	NET_EAP_TYPE_TLS = 13,
	/** Expanded types */
	NET_EAP_TYPE_EXPANDED = 254,
	/** Experimental use */
	NET_EAP_TYPE_EXPERIMENTAL = 255,
};

/** Outcome of handing a received EAP packet to the peer. */
enum net_eap_peer_result {
	/** The packet was discarded, there is nothing to send. */
	NET_EAP_PEER_IGNORE,
	/** The response buffer holds the EAP Response to send. */
	NET_EAP_PEER_RESPONSE,
	/** The last answered request was repeated, the last EAP Response is to be sent again. */
	NET_EAP_PEER_REPEAT,
	/** The authentication succeeded. */
	NET_EAP_PEER_SUCCESS,
	/** The authentication failed. */
	NET_EAP_PEER_FAILURE,
};

/** State of an EAP method (methodState of @rfc{4137,section-4.1.1}). */
enum net_eap_peer_method_state {
	/** No method was selected yet. */
	NET_EAP_PEER_METHOD_NONE,
	/** The method was selected and has not processed a request yet. */
	NET_EAP_PEER_METHOD_INIT,
	/** The method expects further requests. */
	NET_EAP_PEER_METHOD_CONT,
	/** The method may be complete, the authenticator decides whether it goes on. */
	NET_EAP_PEER_METHOD_MAY_CONT,
	/** The method is complete. */
	NET_EAP_PEER_METHOD_DONE,
};

/** What an EAP method concluded so far (decision of @rfc{4137,section-4.1.1}). */
enum net_eap_peer_decision {
	/** An EAP Success is not acceptable. */
	NET_EAP_PEER_DECISION_FAIL,
	/** The peer accepts an EAP Success, the authenticator has not confirmed yet. */
	NET_EAP_PEER_DECISION_COND_SUCC,
	/** Both sides completed the method successfully. */
	NET_EAP_PEER_DECISION_UNCOND_SUCC,
};

/** EAP peer configuration. */
struct net_eap_peer_config {
	/** Identity sent in the EAP Identity Response, a NUL-terminated string. */
	const char *identity;
	/**
	 * Security tags of the TLS credentials used by methods that run a TLS handshake:
	 * the CA certificate of the authentication server, and the certificate and the
	 * private key of the peer.
	 */
	const sec_tag_t *sec_tags;
	/** Number of entries in @ref sec_tags. */
	size_t sec_tag_count;
	/**
	 * Name the certificate of the authentication server has to be issued for, or NULL
	 * to accept any certificate that chains to a configured CA certificate.
	 */
	const char *server_name;
};

struct net_eap_peer_method;

/**
 * @brief EAP peer instance.
 *
 * Allocated by the user and set up with net_eap_peer_init(). The members are private to the
 * EAP peer and to the selected method.
 */
struct net_eap_peer {
	/** @cond INTERNAL_HIDDEN */
	/** Configuration given to net_eap_peer_init(). */
	const struct net_eap_peer_config *cfg;
	/** Selected method, NULL before one is selected. */
	const struct net_eap_peer_method *method;
	/** State the selected method keeps for this peer. */
	void *method_data;
	/** State of the selected method. */
	enum net_eap_peer_method_state method_state;
	/** Decision of the selected method. */
	enum net_eap_peer_decision decision;
	/** Identifier of the last request a response was sent for. */
	uint8_t last_id;
	/** Whether @ref last_id is set. */
	bool last_id_valid;
	/** Whether the conversation reached success or failure. */
	bool done;
	/** @endcond */
};

/** Result of processing one request in an EAP method. */
struct net_eap_peer_method_result {
	/** State of the method after the request. */
	enum net_eap_peer_method_state state;
	/** Decision of the method after the request. */
	enum net_eap_peer_decision decision;
	/** Length of the Type-Data the method wrote to its response buffer. */
	size_t resp_len;
	/** The request is to be discarded. The response buffer must be left untouched. */
	bool ignore;
};

/** EAP method implementation. */
struct net_eap_peer_method {
	/** Method type, see @ref net_eap_type. */
	uint8_t type;
	/** Method name, used in log messages. */
	const char *name;

	/**
	 * @brief Start the method for a peer.
	 *
	 * Called when the authenticator proposes the method. When it fails, the peer
	 * answers the proposal with a Nak.
	 *
	 * @param peer EAP peer instance.
	 * @param data Set to the state the method keeps for this peer.
	 *
	 * @retval 0 The method can be used.
	 * @retval -errno The method cannot be used for this peer.
	 */
	int (*init)(struct net_eap_peer *peer, void **data);

	/**
	 * @brief Release the state of the method for a peer.
	 *
	 * @param peer EAP peer instance.
	 * @param data State set by @ref init.
	 */
	void (*deinit)(struct net_eap_peer *peer, void *data);

	/**
	 * @brief Process the Type-Data of one request.
	 *
	 * The method writes the Type-Data of its response to @p resp and sets
	 * @ref net_eap_peer_method_result.resp_len to its length. The EAP peer adds the
	 * header. A method that ends in failure without anything to send writes nothing
	 * and reports @ref NET_EAP_PEER_METHOD_DONE with @ref NET_EAP_PEER_DECISION_FAIL.
	 *
	 * @param peer EAP peer instance.
	 * @param data State set by @ref init.
	 * @param req Type-Data of the request.
	 * @param req_len Length of @p req.
	 * @param resp Buffer for the Type-Data of the response.
	 * @param resp_size Size of @p resp.
	 * @param result Holds the current state and decision and a response length of
	 *               zero on entry, updated by the method.
	 */
	void (*process)(struct net_eap_peer *peer, void *data, const uint8_t *req, size_t req_len,
			uint8_t *resp, size_t resp_size, struct net_eap_peer_method_result *result);
};

/**
 * @brief Register an EAP method.
 *
 * @kconfig_dep{CONFIG_EAP_PEER}
 *
 * @param _name Name of the method instance, a C identifier.
 * @param _type Method type, see @ref net_eap_type.
 * @param _init Function for @ref net_eap_peer_method.init.
 * @param _deinit Function for @ref net_eap_peer_method.deinit.
 * @param _process Function for @ref net_eap_peer_method.process.
 */
#define NET_EAP_PEER_METHOD_DEFINE(_name, _type, _init, _deinit, _process)                         \
	static const STRUCT_SECTION_ITERABLE(net_eap_peer_method, _name) = {                       \
		.type = (_type),                                                                   \
		.name = STRINGIFY(_name),                                                          \
		.init = (_init),                                                                   \
		.deinit = (_deinit),                                                               \
		.process = (_process),                                                             \
	}

/**
 * @brief Set up an EAP peer.
 *
 * @kconfig_dep{CONFIG_EAP_PEER}
 *
 * @param peer EAP peer instance.
 * @param cfg Configuration. It must stay valid while the peer is in use.
 */
void net_eap_peer_init(struct net_eap_peer *peer, const struct net_eap_peer_config *cfg);

/**
 * @brief Return an EAP peer to its initial state.
 *
 * Releases the selected method. To be called when the conversation with the authenticator
 * starts over, such as when the link comes up.
 *
 * @kconfig_dep{CONFIG_EAP_PEER}
 *
 * @param peer EAP peer instance.
 */
void net_eap_peer_reset(struct net_eap_peer *peer);

/**
 * @brief Process a received EAP packet.
 *
 * @p resp and @p resp_len are only written when @ref NET_EAP_PEER_RESPONSE is returned. The
 * caller keeps that response until the next one, as it has to send it again when
 * @ref NET_EAP_PEER_REPEAT is returned.
 *
 * After @ref NET_EAP_PEER_SUCCESS or @ref NET_EAP_PEER_FAILURE the conversation is over. A
 * request that arrives then starts a new conversation, every other packet is discarded.
 *
 * @kconfig_dep{CONFIG_EAP_PEER}
 *
 * @param peer EAP peer instance.
 * @param pkt EAP packet, starting at the Code field.
 * @param len Length of @p pkt. Octets beyond the Length field of the packet are ignored.
 * @param resp Buffer for the response.
 * @param resp_size Size of @p resp, which limits the length of the responses.
 * @param resp_len Set to the length of the response in @p resp.
 *
 * @retval NET_EAP_PEER_IGNORE The packet was discarded.
 * @retval NET_EAP_PEER_RESPONSE @p resp holds the response to send.
 * @retval NET_EAP_PEER_REPEAT The last response is to be sent again.
 * @retval NET_EAP_PEER_SUCCESS The authentication succeeded.
 * @retval NET_EAP_PEER_FAILURE The authentication failed.
 */
enum net_eap_peer_result net_eap_peer_input(struct net_eap_peer *peer, const uint8_t *pkt,
					    size_t len, uint8_t *resp, size_t resp_size,
					    size_t *resp_len);

#ifdef __cplusplus
}
#endif

/**
 * @}
 */

#endif /* ZEPHYR_INCLUDE_NET_EAP_PEER_H_ */
