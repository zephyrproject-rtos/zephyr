/*
 * Copyright The Zephyr Project Contributors
 * Copyright (c) 2026 Siemens AG
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/** @file
 * @brief EDHOC over CoAP transport at /.well-known/edhoc (RFC 9528 App A.2).
 */

#ifndef ZEPHYR_SUBSYS_NET_LIB_COAP_COAP_EDHOC_TRANSPORT_H_
#define ZEPHYR_SUBSYS_NET_LIB_COAP_COAP_EDHOC_TRANSPORT_H_

#include <zephyr/net/coap.h>
#include <zephyr/net/coap_service.h>
#include <zephyr/net/socket.h>

#ifdef __cplusplus
extern "C" {
#endif

/** URI path of the EDHOC resource (RFC 9528 Appendix A.2). */
#define COAP_WELL_KNOWN_EDHOC_PATH z_coap_edhoc_resource_path

/**
 * @brief Check whether the service serves the built-in EDHOC resource.
 *
 * @param service CoAP service.
 *
 * @retval true The service has the built-in resource.
 * @retval false The service does not have the built-in resource.
 */
bool coap_edhoc_transport_is_served(const struct coap_service *service);

/**
 * @brief Handle a request to the /.well-known/edhoc resource.
 *
 * Implements the RFC 9528 Appendix A.2 forward message flow (message_1 and
 * message_3 from the initiator, message_2 in the response to message_1,
 * no message_4). On completion of message_3 the derived OSCORE context is added
 * to the OSCORE context pool, where it expires after
 * CONFIG_COAP_EDHOC_OSCORE_CTX_LIFETIME_MS without veriied requests.
 *
 * The request must be a POST to the EDHOC resource.
 *
 * A response (2.04 Changed or an EDHOC/CoAP error) is sent internally.
 *
 * @param service  Owning CoAP service.
 * @param request  Parsed incoming request.
 * @param addr     Client address.
 * @param addr_len Client address length.
 *
 * @return 0 on success (response sent), negative errno on internal failure.
 */
int coap_edhoc_transport_handle_request(const struct coap_service *service,
					struct coap_packet *request,
					const struct net_sockaddr *addr, net_socklen_t addr_len);

/**
 * @brief Send an EDHOC transport response without OSCORE protection.
 *
 * EDHOC messages are not OSCORE protected (RFC 9528 Appendix A.2), so the
 * response is sent even on a service that requires OSCORE. Implemented by the
 * CoAP server.
 *
 * @param service  Owning CoAP service.
 * @param cpkt     Response to send.
 * @param addr     Client address.
 * @param addr_len Client address length.
 *
 * @return 0 on success, negative errno on failure.
 */
int coap_edhoc_transport_send(const struct coap_service *service, const struct coap_packet *cpkt,
			      const struct net_sockaddr *addr, net_socklen_t addr_len);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_SUBSYS_NET_LIB_COAP_COAP_EDHOC_TRANSPORT_H_ */
