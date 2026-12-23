/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief VM sockets (AF_VSOCK)
 */

#ifndef ZEPHYR_INCLUDE_NET_VSOCK_H_
#define ZEPHYR_INCLUDE_NET_VSOCK_H_

#include <stddef.h>
#include <stdint.h>
#include <zephyr/kernel.h>
#include <zephyr/net/net_ip.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief VM sockets
 * @defgroup vsock VM sockets
 * @since 4.6
 * @version 0.1.0
 * @ingroup networking
 * @{
 */

/** Bind to any local CID, or connect to any port */
#define NET_VMADDR_CID_ANY        UINT32_MAX
/** Bind to any port */
#define NET_VMADDR_PORT_ANY       UINT32_MAX
/** CID of the hypervisor */
#define NET_VMADDR_CID_HYPERVISOR 0U
/** CID for local communication */
#define NET_VMADDR_CID_LOCAL      1U
/** CID of the host */
#define NET_VMADDR_CID_HOST       2U

/** @cond INTERNAL_HIDDEN */

#if defined(CONFIG_NET_NAMESPACE_COMPAT_MODE)
#define VMADDR_CID_ANY        NET_VMADDR_CID_ANY
#define VMADDR_PORT_ANY       NET_VMADDR_PORT_ANY
#define VMADDR_CID_HYPERVISOR NET_VMADDR_CID_HYPERVISOR
#define VMADDR_CID_LOCAL      NET_VMADDR_CID_LOCAL
#define VMADDR_CID_HOST       NET_VMADDR_CID_HOST
#endif

/* Packet header of the virtio socket device, fields are little endian */
struct vsock_pkt_hdr {
	uint64_t src_cid;
	uint64_t dst_cid;
	uint32_t src_port;
	uint32_t dst_port;
	uint32_t len;
	uint16_t type;
	uint16_t op;
	uint32_t flags;
	uint32_t buf_alloc;
	uint32_t fwd_cnt;
} __packed;

#define VSOCK_TYPE_STREAM 1U

enum vsock_op {
	VSOCK_OP_INVALID,
	VSOCK_OP_REQUEST,
	VSOCK_OP_RESPONSE,
	VSOCK_OP_RST,
	VSOCK_OP_SHUTDOWN,
	VSOCK_OP_RW,
	VSOCK_OP_CREDIT_UPDATE,
	VSOCK_OP_CREDIT_REQUEST,
};

#define VSOCK_SHUTDOWN_RCV  BIT(0)
#define VSOCK_SHUTDOWN_SEND BIT(1)

/* Device side of the socket layer */
struct vsock_transport {
	/* Queue a packet, copying the header and payload; hdr->len is len */
	int (*send)(const struct device *dev, const struct vsock_pkt_hdr *hdr, const void *payload,
		    size_t len, k_timeout_t timeout);
	/* Return the CID of this guest */
	uint32_t (*get_local_cid)(const struct device *dev);
	/* Largest payload of one packet */
	size_t max_payload;
};

/* Called by the transport driver once it can carry packets */
void vsock_transport_register(const struct device *dev, const struct vsock_transport *transport);

/* Called by the transport driver, from a thread, for every received packet */
void vsock_transport_recv(const struct vsock_pkt_hdr *hdr, const void *payload, size_t len);

/* Called by the transport driver when the device dropped all connections */
void vsock_transport_reset(void);

/** @endcond */

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_NET_VSOCK_H_ */
