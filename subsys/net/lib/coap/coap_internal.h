/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SUBSYS_NET_LIB_COAP_COAP_INTERNAL_H_
#define ZEPHYR_SUBSYS_NET_LIB_COAP_COAP_INTERNAL_H_

#include <zephyr/net/coap.h>

/* The Code field as received. coap_header_get_code() reports a code it does not
 * know as 0.00, which would make a code of a reserved class look like an Empty
 * message.
 */
uint8_t coap_header_get_raw_code(const struct coap_packet *cpkt);

#endif /* ZEPHYR_SUBSYS_NET_LIB_COAP_COAP_INTERNAL_H_ */
