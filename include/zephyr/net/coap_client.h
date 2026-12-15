/** @file
 * @brief CoAP client API
 *
 * An API for applications to do CoAP requests
 */

/*
 * Copyright (c) 2023 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef ZEPHYR_INCLUDE_NET_COAP_CLIENT_H_
#define ZEPHYR_INCLUDE_NET_COAP_CLIENT_H_

/**
 * @brief CoAP client API
 * @defgroup coap_client CoAP client API
 * @since 3.4
 * @version 0.1.0
 * @ingroup networking
 * @{
 */

#include <zephyr/net/coap.h>
#include <zephyr/kernel.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Maximum size of a CoAP message */
#define MAX_COAP_MSG_LEN (CONFIG_COAP_CLIENT_MESSAGE_HEADER_SIZE + \
			  CONFIG_COAP_CLIENT_MESSAGE_SIZE)
/** Maximum length in bytes for options specified in @ref coap_client_option */
#define MAX_COAP_CLIENT_OPTION_LEN (12)

/**
 * @brief Representation for CoAP client response data.
 */
struct coap_client_response_data {
	/**
	 * Result code of the response. Negative if there was a failure in send.
	 * @ref coap_response_code for positive.
	 */
	int16_t result_code;
	/** A pointer to the response CoAP packet. NULL for error result. */
	const struct coap_packet *packet;
	/** Payload offset from the beginning of a blockwise transfer. */
	size_t offset;
	/** Buffer containing the payload from the response. NULL for empty payload. */
	const uint8_t *payload;
	/** Size of the payload. */
	size_t payload_len;
	/** Indicates the last block of the response. */
	bool last_block;
#if defined(CONFIG_COAP_CLIENT_MULTICAST) || defined(__DOXYGEN__)
	/**
	 * Source address of the response.
	 * @kconfig_dep{CONFIG_COAP_CLIENT_MULTICAST}
	 */
	const struct net_sockaddr *source;

	/**
	 * Source address length of the response.
	 * @kconfig_dep{CONFIG_COAP_CLIENT_MULTICAST}
	 */
	net_socklen_t source_len;
#endif
};

/**
 * @typedef coap_client_response_cb_t
 * @brief Callback for CoAP request.
 *
 * This callback is called for responses to CoAP client requests.
 * It is used to indicate errors, response codes from server or to deliver payload.
 * Blockwise transfers cause this callback to be called sequentially with increasing payload offset
 * and only partial content in buffer pointed by payload parameter.
 *
 * For multicast requests the callback is invoked once per responding server with
 * @p source set to the unicast source address of that server. When the collection window
 * expires, the callback is invoked one final time with @p source set to @c NULL to
 * signal that no further responses will be delivered for this request.
 *
 * @param data The CoAP response data.
 * @param user_data User provided context.
 */
typedef void (*coap_client_response_cb_t)(const struct coap_client_response_data *data,
					  void *user_data);

/**
 * @typedef coap_client_payload_cb_t
 * @brief Callback for providing a payload for the CoAP request.
 *
 * An optional callback for providing a payload for CoAP client requests. If set in
 * @ref coap_client_request, the CoAP client library will call this callback when
 * preparing a PUT/POST request.
 *
 * When called, the library provides the application with the current payload offset
 * for the transfer and the payload block size. In return, the application sets the
 * payload pointer, payload size and information whether more data blocks are expected.
 * Setting the @p last_block parameter to false on the initial callback call triggers
 * a block transfer upload. The library will keep calling the callback until the
 * @p last_block parameter is set to true.
 *
 * @note If block transfer is used, the application is expected to provide full blocks of
 * payload. Only the final block (i.e. when @p last_block is set to true) can be shorter
 * than the requested block size.
 *
 * @param offset Payload offset from the beginning of a blockwise transfer.
 * @param payload A pointer for the buffer containing the payload block.
 * @param len Requested (maximum) block size on input. The actual payload length on output.
 * @param last_block A pointer to the flag indicating whether more payload blocks are expected.
 * @param user_data User provided context.
 *
 * @return Zero on success, a negative error code to abort upload.
 */
typedef int (*coap_client_payload_cb_t)(size_t offset, const uint8_t **payload,
					size_t *len, bool *last_block,
					void *user_data);

/**
 * @brief Representation of extra options for the CoAP client request
 */
struct coap_client_option {
	/** Option code */
	uint16_t code;
#if defined(CONFIG_COAP_EXTENDED_OPTIONS_LEN)
	/** Option len */
	uint16_t len;
	/** Buffer for the length */
	uint8_t value[CONFIG_COAP_EXTENDED_OPTIONS_LEN_VALUE];
#else
	/** Option len */
	uint8_t len;
	/** Buffer for the length */
	uint8_t value[MAX_COAP_CLIENT_OPTION_LEN];
#endif
};

/** @cond INTERNAL_HIDDEN */
#define MAX_PATH_SIZE (CONFIG_COAP_CLIENT_MAX_PATH_LENGTH + 1)
#define MAX_EXTRA_OPTIONS CONFIG_COAP_CLIENT_MAX_EXTRA_OPTIONS
/** @endcond */

/**
 * @brief Representation of a CoAP client request.
 */
struct coap_client_request {
	enum coap_method method;                  /**< Method of the request */
	bool confirmable;                         /**< CoAP Confirmable/Non-confirmable message */
	char path[MAX_PATH_SIZE];                 /**< Path of the requested resource */
	enum coap_content_format fmt;             /**< Content format to be used */
	const uint8_t *payload;                   /**< User allocated buffer for send request */
	size_t len;                               /**< Length of the payload */
	coap_client_payload_cb_t payload_cb;      /**< Optional payload callback */
	coap_client_response_cb_t cb;             /**< Callback when response received */
	struct coap_client_option
		options[MAX_EXTRA_OPTIONS];       /**< Extra options to be added to request */
	uint8_t num_options;                      /**< Number of extra options */
	void *user_data;                          /**< User provided context */
	/**
	 * Starting byte offset for a Block2 response. Zero selects the beginning, unless
	 * a Block2 option specifies another offset. Must be aligned to the block size.
	 */
	uint32_t block2_start_offset;
	/**
	 * Requested Block2 size in bytes: a power of two from 16 to 1024.
	 * Zero uses the supplied Block2 option or the configured default.
	 * A nonzero field must agree with any application-supplied Block2 option.
	 */
	uint16_t block2_size;
#if defined(CONFIG_COAP_CLIENT_MULTICAST) || defined(__DOXYGEN__)
	/**
	 * Multicast response timeout in milliseconds. When > 0, indicates a multicast
	 * request that accepts multiple responses within the timeout period. After the
	 * timeout, a final callback with source=NULL signals completion, after which
	 * no further callbacks will be issued. Multicast requests are always
	 * non-confirmable (@rfc{7252}).
	 *
	 * @kconfig_dep{CONFIG_COAP_CLIENT_MULTICAST}
	 */
	uint32_t multicast_timeout_ms;
#endif
};

/** @cond INTERNAL_HIDDEN */
/* A received message as RFC 7252 section 4.5 identifies it, to recognize a
 * duplicate
 */
struct coap_client_dedup_entry {
	struct net_sockaddr_storage addr;
	/* When it is forgotten; a zeroed entry has expired */
	k_timepoint_t expires;
	uint16_t id;
	/* An Acknowledgment, whose message ID is one of this client */
	bool ack;
};

struct coap_client_internal_request {
	struct net_sockaddr_storage addr;
	net_socklen_t addrlen;

	uint8_t request_token[COAP_TOKEN_MAX_LEN];
	uint32_t offset;
	uint16_t last_id;
	uint8_t request_tkl;
	bool request_ongoing;
	atomic_t in_callback;
	int unreported_error;
	struct coap_block_context recv_blk_ctx;
	/* Block size asked for by the first request of the exchange, < 0 if it had no Block2 */
	int8_t block2_req_szx;
	uint8_t recv_etag[COAP_ETAG_MAX_LEN];
	uint8_t recv_etag_len;
	struct coap_block_context send_blk_ctx;
	struct coap_pending pending;
	/* Message ID of the separate response whose Echo option the request was
	 * last retried with, < 0 if none
	 */
	int32_t echo_challenge_id;
	struct coap_client_request coap_request;
	struct coap_packet request;
	uint8_t request_tag[COAP_TOKEN_MAX_LEN];
	uint8_t send_buf[MAX_COAP_MSG_LEN];

	/* A block-wise receive is in progress, so recv_blk_ctx is valid and
	 * further requests of this exchange are continuation retrievals.
	 */
	bool recv_blockwise;

	/* For GETs with observe option set */
	bool is_observe;
	/* Observe option value of the freshest accepted notification, < 0 if none */
	int last_observe_seq;
	/* Uptime at which the freshest notification was accepted */
	int64_t last_observe_at;
	uint8_t observe_token[COAP_TOKEN_MAX_LEN]; /* registration token snapshot */
	uint8_t observe_tkl;
#if defined(CONFIG_COAP_CLIENT_MULTICAST)
	bool is_mcast;
	k_timepoint_t mcast_timeout;
#endif
};
/** @endcond */

/**
 * @brief Representation of a CoAP client.
 */
struct coap_client {
	/** @cond INTERNAL_HIDDEN */
	int fd;
	struct k_mutex lock;
	uint8_t recv_buf[MAX_COAP_MSG_LEN];
	struct coap_client_internal_request requests[CONFIG_COAP_CLIENT_MAX_REQUESTS];
#if CONFIG_COAP_CLIENT_DEDUP_CACHE_SIZE > 0
	struct coap_client_dedup_entry dedup_cache[CONFIG_COAP_CLIENT_DEDUP_CACHE_SIZE];
	/* Entry of dedup_cache the next response replaces */
	uint8_t dedup_next;
#endif
	/* Echo option value kept for the next request to the endpoint it came from */
	struct {
		struct coap_option option;
		/* Socket and address of that endpoint, no address on a connected socket */
		int fd;
		struct net_sockaddr_storage addr;
		net_socklen_t addrlen;
		/* Whether a value is kept */
		bool pending;
	} echo;
	/** @endcond */
};

/**
 * @brief Initialize the CoAP client.
 *
 * @param[in] client Client instance.
 * @param[in] info Name for the receiving thread of the client. Setting this NULL will result as
 *                 default name of "coap_client".
 *
 * @return int Zero on success, otherwise a negative error code.
 */
int coap_client_init(struct coap_client *client, const char *info);

/**
 * @brief Send CoAP request
 *
 * Operation is handled asynchronously using a background thread.
 * If the socket isn't connected to a destination address, user must provide a destination address,
 * otherwise the address should be set as NULL.
 * Once the callback is called with last block set as true, socket can be closed or
 * used for another query.
 *
 * @note If block transfer is used, the @p payload pointer provided in @p req parameter has to
 * remain valid throughout the transaction (i.e. until the last block or an error is reported).
 * The library will need to access the payload pointer when sending consecutive payload blocks.
 *
 * @note The application must not register more than one observation for the same target
 * resource (@rfc{7641,section-3.1}). Use coap_client_reregister_observe() to refresh an
 * ongoing observation.
 *
 * @param client Client instance.
 * @param sock Open socket file descriptor.
 * @param addr the destination address of the request, NULL if socket is already connected.
 * @param req CoAP request structure
 * @param params Pointer to transmission parameters structure or NULL to use default values.
 *
 * @retval 0 Request started.
 * @retval -EINVAL Invalid argument or request.
 * @retval -EAGAIN No free request slot.
 * @retval -EALREADY A request is ongoing on another socket.
 * @retval -ENOTSUP Unsupported address family.
 * @retval <0 Other negative error code on failure to build or send the request.
 */

int coap_client_req(struct coap_client *client, int sock, const struct net_sockaddr *addr,
		    struct coap_client_request *req, struct coap_transmission_parameters *params);

/**
 * @brief Cancel all current requests.
 *
 * This is intended for canceling long-running requests (e.g. GETs with the OBSERVE option set)
 * which has gone stale for some reason.
 * The function should also be called before the corresponding client socket is closed,
 * to prevent the socket from being monitored by the internal polling thread. The responses
 * the client remembers to detect duplicates are forgotten as well, so that those of a socket
 * opened afterwards are not taken for duplicates. A response the server repeats afterwards
 * on the same socket is then rejected with a Reset message instead of acknowledged again.
 *
 * @param client Client instance.
 */
void coap_client_cancel_requests(struct coap_client *client);

/**
 * @brief Cancel matching requests.
 *
 * This function cancels all CoAP client request that matches the given request.
 * The request is matched based on the method, path, callback and user_data, if provided.
 * Any field set to NULL is considered a wildcard.
 *
 * (struct coap_client_request){0} cancels all requests.
 * (struct coap_client_request){.method = COAP_METHOD_GET} cancels all GET requests.
 *
 * @param client Pointer to the CoAP client instance.
 * @param req Pointer to the CoAP client request to be canceled.
 */
void coap_client_cancel_request(struct coap_client *client, struct coap_client_request *req);

/**
 * @brief Deregister matching CoAP observe subscriptions.
 *
 * Sends a GET with Observe option set to 1 (deregister) using the same token as the original
 * observe request, per @rfc{7641,section-3.6}. The CON/NON type mirrors the original request.
 *
 * For Confirmable requests the operation is asynchronous: retransmissions are handled by the
 * library and the response callback is invoked with the server's final response once the
 * deregistration is acknowledged.
 *
 * For Non-confirmable requests the deregister is sent once and the request is released
 * immediately; the response callback is invoked with @c -ECANCELED.
 *
 * The matching rules are the same as @ref coap_client_cancel_request.
 *
 * @param client Pointer to the CoAP client instance.
 * @param req Pointer to the CoAP client request to match for deregistration.
 *
 * @return 0 on success, a negative error code otherwise.
 */
int coap_client_deregister_observe(struct coap_client *client, struct coap_client_request *req);

/**
 * @brief Refresh (re-register) an ongoing CoAP observation.
 *
 * Re-sends the observation's GET with the Observe Option set to 0 (register),
 * the same token and the same options as the original request (RFC 7641
 * re-registration). This refreshes the server's observation entry - e.g.
 * before a Max-Age or a server-side idle timeout expires - without creating a
 * second observation. The server answers with the current resource state,
 * delivered on the existing observe callback. The observation continues,
 * unless the answer is not a 2.xx response with an Observe Option, which ends
 * it (RFC 7641, sections 3.2 and 4.1).
 *
 * A failure to build or send the refresh leaves the observation intact (a
 * later refresh may still succeed), the error is returned and the callback is
 * not invoked. A confirmable refresh that the server does not acknowledge is
 * retransmitted like any other confirmable request and, once the retries are
 * exhausted, ends the observation with -ETIMEDOUT reported to the callback.
 *
 * @param client Pointer to the client instance.
 * @param req Pointer identifying the observation, matched on the same fields
 *            (method, path, cb, user_data) as the registering coap_client_req().
 *
 * @retval 0 Success.
 * @retval -ENOENT No ongoing observation matches @p req, for instance because
 *                 it already ended with a timeout, a Reset from the server or
 *                 a server response that ended it.
 * @retval -EBUSY A request is still awaiting its response on the observation,
 *                such as the registration itself, an earlier confirmable
 *                refresh or a blockwise notification being retrieved, or the
 *                function was called from the observation's response callback.
 *                Retry later.
 * @retval <0 Other negative error code on failure to build or send the request.
 */
int coap_client_reregister_observe(struct coap_client *client, struct coap_client_request *req);

/**
 * @brief Refresh an ongoing CoAP observation, validating with an ETag.
 *
 * As coap_client_reregister_observe(), except that this refresh carries
 * @p etag as its ETag Option in place of the registration's ETag Options,
 * which a re-registration may change (@rfc{7641,section-3.3.1}). An
 * application that holds the representation tagged @p etag then gets a
 * 2.03 (Valid) without payload instead of the body when the resource did
 * not change.
 *
 * The client does not keep the ETag: later refreshes and the deregister do
 * not repeat it, and the client never sets one by itself, as only the
 * application knows which representation it holds. The server does keep
 * it, until the next refresh: when the resource changes back to the tagged
 * representation it may notify with a 2.03 (Valid) naming this ETag in
 * place of the body (@rfc{7641,section-3.3.2}). An application that no
 * longer holds that representation by then refreshes without an ETag
 * (@p etag_len 0) to get the body.
 *
 * @param client Pointer to the client instance.
 * @param req Pointer identifying the observation, as for
 *            coap_client_reregister_observe().
 * @param etag ETag of the representation the application holds; may be NULL
 *             when @p etag_len is 0.
 * @param etag_len Length of @p etag, at most 8 bytes (@rfc{7252,section-5.10.6}).
 *                 With 0 the refresh carries no ETag Option, not those of the
 *                 registration either.
 *
 * @retval 0 Success.
 * @retval -EINVAL @p etag_len is longer than an ETag, or @p etag is NULL
 *                 with a length.
 * @retval <0 Any other error of coap_client_reregister_observe().
 */
int coap_client_reregister_observe_etag(struct coap_client *client, struct coap_client_request *req,
					const uint8_t *etag, size_t etag_len);

/**
 * @brief Initialise a Block2 option to be added to a request
 *
 * If the application expects a request to require a blockwise transfer, it may preemptively
 * suggest a maximum block size to the server - see @rfc{7959} Figure 3: Block-Wise GET with Early
 * Negotiation.
 *
 * This helper function returns a Block2 option to send with the initial request.
 *
 * @return CoAP client initial Block2 option structure
 */
struct coap_client_option coap_client_option_initial_block2(void);

/**
 * @brief Check if client has ongoing exchange.
 *
 * @note Function not only considers ongoing requests, but also lifetime of completed requests
 * (which provides graceful duplicates handling).
 *
 * @note For socket handling.
 * Function does no consider a socket POLL that has started before this call,
 * therefore it is recommended to wait out POLL timeout before closing socket
 * (e.g. call coap_client_cancel_requests() which applies delay for timeout).
 *
 * @param client Pointer to the CoAP client instance.
 *
 * @return true if there is an ongoing exchange, false otherwise.
 */
bool coap_client_has_ongoing_exchange(struct coap_client *client);

#ifdef __cplusplus
}
#endif

/**
 * @}
 */

#endif /* ZEPHYR_INCLUDE_NET_COAP_CLIENT_H_ */
