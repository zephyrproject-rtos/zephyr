/*
 * Copyright (c) 2026 Martin Schröder <info@swedishembedded.com>
 * Copyright (c) 2026 Siemens AG
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SUBSYS_NET_LIB_COAP_OSCORE_INTERNAL_H_
#define ZEPHYR_SUBSYS_NET_LIB_COAP_OSCORE_INTERNAL_H_

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/net/coap.h>
#include <zephyr/net/coap_oscore.h>

#ifdef CONFIG_COAP_OSCORE

/* Opaque OSCORE security context. The public creation API lives in
 * <zephyr/net/coap_oscore.h>; the concrete definition (which wraps
 * uoscore's struct context) is private to coap_oscore.c.
 */
struct coap_oscore_context;

/**
 * @brief Check if a CoAP message has the OSCORE option
 *
 * @param cpkt CoAP packet to check
 * @return true if OSCORE option is present, false otherwise
 */
bool coap_oscore_msg_has_oscore(const struct coap_packet *cpkt);

/**
 * @brief Validate OSCORE message according to RFC 8613 Section 2
 *
 * @param cpkt CoAP packet to validate
 * @return 0 if valid, -EBADMSG if malformed
 */
int coap_oscore_validate_msg(const struct coap_packet *cpkt);

/**
 * @brief Protect a CoAP message with OSCORE (encrypt)
 *
 * @param coap_msg Input CoAP message buffer
 * @param coap_msg_len Length of input CoAP message
 * @param oscore_msg Output buffer for OSCORE-protected message
 * @param oscore_msg_len On input: size of output buffer; on output: length of protected message
 * @param ctx OSCORE security context
 * @return 0 on success, negative errno on error
 */
int coap_oscore_protect(uint8_t *coap_msg, uint32_t coap_msg_len, uint8_t *oscore_msg,
			uint32_t *oscore_msg_len, struct coap_oscore_context *ctx);

/**
 * @brief Verify and decrypt an OSCORE-protected message
 *
 * The Class E options of the unprotected message are removed from @p oscore_msg
 * before it is decrypted (RFC 8613 Section 8.2), so the buffer is modified. Its
 * CoAP header and token stay as they are. When @p request was parsed from the
 * same buffer, only its header and token are valid after this call.
 *
 * @param request Original CoAP request packet (for context)
 * @param oscore_msg OSCORE-protected message buffer, modified by this call
 * @param oscore_msg_len Length of input OSCORE message
 * @param coap_msg Output buffer for decrypted CoAP message
 * @param coap_msg_len On input: size of output buffer; on output: length of decrypted message
 * @param ctx On success, set to the matching OSCORE security context with its reference count
 * incremented; the caller must release it with coap_oscore_context_dec_refcount() once the request
 * has been fully processed. This held reference prevents the context from being removed while it is
 * in use. Set to NULL if no matching context is found
 * @param error_code If verification fails, this is set to the appropriate CoAP error code
 * @param needs_echo_challenge Optional; if non-NULL, set to true when the failure requires
 *        an Echo challenge response for replay window synchronization (RFC 8613 Appendix B.1.2)
 * @return 0 on success, negative errno on error
 */
int coap_oscore_verify(const struct coap_packet *request, uint8_t *oscore_msg,
		       uint32_t oscore_msg_len, uint8_t *coap_msg, uint32_t *coap_msg_len,
		       struct coap_oscore_context **ctx, uint8_t *error_code,
		       bool *needs_echo_challenge);

/**
 * @brief Find OSCORE exchange entry
 *
 * @param cache Pointer to the OSCORE exchange cache
 * @param addr Pointer to the client address
 * @param addr_len Length of the client address
 * @param token Pointer to the request token
 * @param tkl Length of the request token
 * @return Pointer to the found exchange entry, or NULL if not found
 */
struct coap_oscore_exchange *coap_oscore_exchange_find(struct coap_oscore_exchange *cache,
						       const struct net_sockaddr *addr,
						       net_socklen_t addr_len, const uint8_t *token,
						       uint8_t tkl);

/**
 * @brief Add or update OSCORE exchange entry
 *
 * @param cache Pointer to the OSCORE exchange cache
 * @param addr Pointer to the client address
 * @param addr_len Length of the client address
 * @param token Pointer to the request token
 * @param tkl Length of the request token
 * @param ctx OSCORE security context used for this exchange
 *
 * @return 0 on success, negative errno on error
 */
int coap_oscore_exchange_add(struct coap_oscore_exchange *cache, const struct net_sockaddr *addr,
			     net_socklen_t addr_len, const uint8_t *token, uint8_t tkl,
			     struct coap_oscore_context *ctx);

/**
 * @brief Remove OSCORE exchange entry
 *
 * @param cache Pointer to the OSCORE exchange cache
 * @param addr Pointer to the client address
 * @param addr_len Length of the client address
 * @param token Pointer to the request token
 * @param tkl Length of the request token
 */
void coap_oscore_exchange_remove(struct coap_oscore_exchange *cache,
				 const struct net_sockaddr *addr, net_socklen_t addr_len,
				 const uint8_t *token, uint8_t tkl);

/**
 * @brief Increment the reference count of an OSCORE context
 *
 * @param ctx OSCORE context
 *
 * @return 0 on success
 * @return -EINVAL if @p ctx is NULL or the context is stale (already removed)
 */
int coap_oscore_context_inc_refcount(struct coap_oscore_context *ctx);

/**
 * @brief Decrement the reference count of an OSCORE context
 *
 * @param ctx OSCORE context
 *
 * @return 0 on success
 * @return -EINVAL if @p ctx is NULL or the context is already not referenced
 */
int coap_oscore_context_dec_refcount(struct coap_oscore_context *ctx);

/**
 * @brief Add an OSCORE security context that expires when left unused
 *
 * Same as coap_oscore_context_add(), but the context stops matching incoming
 * requests @p lifetime_ms after it was added or last verified a request. An
 * expired context keeps serving holders of a reference (exchanges, observers).
 *
 * The context belongs to the pool and no handle is returned: it cannot be
 * removed explicitly. Its slot is reclaimed by a later add once it has expired
 * and no other reference remains.
 *
 * @param params Derivation parameters
 * @param lifetime_ms Idle lifetime in milliseconds, must be non-zero
 *
 * @return 0 on success
 * @return -EINVAL if @p lifetime_ms is 0 or the parameters are invalid
 * @return -ENOTSUP if context reuse is requested but not enabled
 * @return -ENOMEM if no free or reclaimable context slot is available
 */
int coap_oscore_context_add_expiring(const struct coap_oscore_init_params *params,
				     uint32_t lifetime_ms);

/**
 * @brief Check whether a live, unexpired context uses a Recipient ID
 *
 * @param recipient_id Recipient ID to look up
 * @param recipient_id_len Length of @p recipient_id
 *
 * @return true if a matching context exists, false otherwise
 */
bool coap_oscore_recipient_id_in_use(const uint8_t *recipient_id, uint8_t recipient_id_len);

#endif /* CONFIG_COAP_OSCORE */

#endif /* ZEPHYR_SUBSYS_NET_LIB_COAP_OSCORE_INTERNAL_H_ */
