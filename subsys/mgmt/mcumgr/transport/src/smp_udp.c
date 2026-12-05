/*
 * Copyright (c) 2019-2020, Prevas A/S
 * Copyright (c) 2022-2025 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief UDP transport for the mcumgr SMP protocol.
 */

#include <assert.h>
#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/net_if.h>
#include <zephyr/mgmt/mcumgr/mgmt/mgmt.h>
#include <zephyr/mgmt/mcumgr/smp/smp.h>
#include <zephyr/mgmt/mcumgr/transport/smp.h>
#include <zephyr/mgmt/mcumgr/transport/smp_udp.h>
#include <zephyr/mgmt/mcumgr/mgmt/handlers.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/net_event.h>
#include <zephyr/net/conn_mgr_monitor.h>
#include <errno.h>

#if defined(CONFIG_MCUMGR_TRANSPORT_UDP_DTLS)
#include <zephyr/net/tls_credentials.h>
#endif

#include <mgmt/mcumgr/transport/smp_internal.h>

#define LOG_LEVEL CONFIG_MCUMGR_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(smp_udp);

BUILD_ASSERT(CONFIG_MCUMGR_TRANSPORT_UDP_MTU != 0, "CONFIG_MCUMGR_TRANSPORT_UDP_MTU must be > 0");

#if !defined(CONFIG_MCUMGR_TRANSPORT_UDP_IPV4) && !defined(CONFIG_MCUMGR_TRANSPORT_UDP_IPV6)
BUILD_ASSERT(0, "Either IPv4 or IPv6 SMP must be enabled for the MCUmgr UDP SMP transport using "
		"CONFIG_MCUMGR_TRANSPORT_UDP_IPV4 or CONFIG_MCUMGR_TRANSPORT_UDP_IPV6");
#endif

BUILD_ASSERT(sizeof(struct net_sockaddr_storage) <= CONFIG_MCUMGR_TRANSPORT_NETBUF_USER_DATA_SIZE,
	     "CONFIG_MCUMGR_TRANSPORT_NETBUF_USER_DATA_SIZE must be >= sizeof(struct "
	     "net_sockaddr_storage)");

#define SMP_UDP_POLL_ERROR_DELAY     K_MSEC(100)
#define SMP_UDP_THREAD_LEAVE_TIMEOUT K_SECONDS(2)

enum proto_type {
	PROTOCOL_IPV4 = 0,
	PROTOCOL_IPV6,
};

struct config {
	int sock;
	bool stopping;
	enum proto_type proto;
	struct k_sem network_ready_sem;
	struct smp_transport smp_transport;
	char recv_buffer[CONFIG_MCUMGR_TRANSPORT_UDP_MTU];
	struct k_thread thread;
	K_KERNEL_STACK_MEMBER(stack, CONFIG_MCUMGR_TRANSPORT_UDP_STACK_SIZE);
};

struct configs {
#ifdef CONFIG_MCUMGR_TRANSPORT_UDP_IPV4
	struct config ipv4;
#ifdef CONFIG_SMP_CLIENT
	struct smp_client_transport_entry ipv4_transport;
#endif
#endif
#ifdef CONFIG_MCUMGR_TRANSPORT_UDP_IPV6
	struct config ipv6;
#ifdef CONFIG_SMP_CLIENT
	struct smp_client_transport_entry ipv6_transport;
#endif
#endif
};

static bool threads_created;

static struct configs smp_udp_configs;
static int smp_udp_stop_fds[2] = { -1, -1 };

static struct net_mgmt_event_callback smp_udp_mgmt_cb;

static const char *smp_udp_proto_to_name(enum proto_type proto)
{
#ifdef CONFIG_MCUMGR_TRANSPORT_UDP_IPV4
	if (proto == PROTOCOL_IPV4) {
		return "IPv4";
	}
#endif

#ifdef CONFIG_MCUMGR_TRANSPORT_UDP_IPV6
	if (proto == PROTOCOL_IPV6) {
		return "IPv6";
	}
#endif

	return "??";
}

#ifdef CONFIG_MCUMGR_TRANSPORT_UDP_IPV4
static int smp_udp4_tx(struct net_buf *nb)
{
	int ret;
	struct net_sockaddr *addr = net_buf_user_data(nb);

	/* The reply goes to the IPv4 peer with the length of its address: a DTLS
	 * server socket matches the session by the exact address length, and
	 * sizeof(struct net_sockaddr) is larger than an IPv4 address.
	 */
	ret = zsock_sendto(smp_udp_configs.ipv4.sock, nb->data, nb->len, 0, addr,
			   sizeof(struct net_sockaddr_in));

	if (ret < 0) {
		if (errno == ENOMEM) {
			ret = MGMT_ERR_EMSGSIZE;
		} else {
			ret = MGMT_ERR_EINVAL;
		}
	} else {
		ret = MGMT_ERR_EOK;
	}

	smp_packet_free(nb);

	return ret;
}
#endif

#ifdef CONFIG_MCUMGR_TRANSPORT_UDP_IPV6
static int smp_udp6_tx(struct net_buf *nb)
{
	int ret;
	struct net_sockaddr *addr = net_buf_user_data(nb);

	ret = zsock_sendto(smp_udp_configs.ipv6.sock, nb->data, nb->len, 0, addr,
			   sizeof(struct net_sockaddr_in6));

	if (ret < 0) {
		if (errno == ENOMEM) {
			ret = MGMT_ERR_EMSGSIZE;
		} else {
			ret = MGMT_ERR_EINVAL;
		}
	} else {
		ret = MGMT_ERR_EOK;
	}

	smp_packet_free(nb);

	return ret;
}
#endif

static uint16_t smp_udp_get_mtu(const struct net_buf *nb)
{
	ARG_UNUSED(nb);

	return CONFIG_MCUMGR_TRANSPORT_UDP_MTU;
}

static int smp_udp_ud_copy(struct net_buf *dst, const struct net_buf *src)
{
	const struct net_sockaddr_storage *src_ud = net_buf_user_data(src);
	struct net_sockaddr_storage *dst_ud = net_buf_user_data(dst);

	memcpy(dst_ud, src_ud, sizeof(*dst_ud));

	return MGMT_ERR_EOK;
}

static void smp_udp_ud_init(struct net_buf *nb, void *priv)
{
	struct net_sockaddr_storage *ud = net_buf_user_data(nb);
	const struct net_sockaddr *addr = priv;

	if (addr != NULL) {
		/* The address may be smaller than the storage, copy its family's size */
		memcpy(ud, addr, MIN(net_family2size(addr->sa_family), sizeof(*ud)));
	}
}

static int create_socket(enum proto_type proto, int *sock)
{
	int tmp_sock;
	int err;
	struct net_sockaddr_storage addr_storage;
	struct net_sockaddr *addr = (struct net_sockaddr *)&addr_storage;
	net_socklen_t addr_len = 0;

#if defined(CONFIG_MCUMGR_TRANSPORT_UDP_DTLS)
	int socket_role = ZSOCK_TLS_DTLS_ROLE_SERVER;
#endif

	if (IS_ENABLED(CONFIG_MCUMGR_TRANSPORT_UDP_IPV4) &&
	    proto == PROTOCOL_IPV4) {
		struct net_sockaddr_in *addr4 = (struct net_sockaddr_in *)addr;

		addr_len = sizeof(*addr4);
		memset(addr4, 0, sizeof(*addr4));
		addr4->sin_family = NET_AF_INET;
		addr4->sin_port = net_htons(CONFIG_MCUMGR_TRANSPORT_UDP_PORT);
		addr4->sin_addr.s_addr = net_htonl(NET_INADDR_ANY);
	} else if (IS_ENABLED(CONFIG_MCUMGR_TRANSPORT_UDP_IPV6) &&
		   proto == PROTOCOL_IPV6) {
		struct net_sockaddr_in6 *addr6 = (struct net_sockaddr_in6 *)addr;

		addr_len = sizeof(*addr6);
		memset(addr6, 0, sizeof(*addr6));
		addr6->sin6_family = NET_AF_INET6;
		addr6->sin6_port = net_htons(CONFIG_MCUMGR_TRANSPORT_UDP_PORT);
		addr6->sin6_addr = net_in6addr_any;
	}

#if defined(CONFIG_MCUMGR_TRANSPORT_UDP_DTLS)
	tmp_sock = zsock_socket(addr->sa_family, NET_SOCK_DGRAM, NET_IPPROTO_DTLS_1_2);
#else
	tmp_sock = zsock_socket(addr->sa_family, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
#endif
	err = errno;

	if (tmp_sock < 0) {
		LOG_ERR("Could not open receive socket (%s), err: %i",
			smp_udp_proto_to_name(proto), err);

		return -err;
	}

#if defined(CONFIG_MCUMGR_TRANSPORT_UDP_DTLS)
	sec_tag_t sec_tag_list[] = {
		CONFIG_MCUMGR_TRANSPORT_UDP_DTLS_TLS_TAG,
	};

	err = zsock_setsockopt(tmp_sock, ZSOCK_SOL_TLS, ZSOCK_TLS_SEC_TAG_LIST, sec_tag_list,
			       sizeof(sec_tag_list));

	if (err < 0) {
		LOG_ERR("Failed to set UDP secure option: %d", errno);
		return err;
	}

	/* Set role to DTLS server */
	err = zsock_setsockopt(tmp_sock, ZSOCK_SOL_TLS, ZSOCK_TLS_DTLS_ROLE, &socket_role,
			       sizeof(socket_role));

	if (err < 0) {
		LOG_ERR("Failed to set DTLS role secure option: %d", errno);
		return err;
	}

	if (IS_ENABLED(CONFIG_MCUMGR_TRANSPORT_UDP_DTLS_CLIENT_AUTH)) {
		int peer_verify = ZSOCK_TLS_PEER_VERIFY_REQUIRED;

		err = zsock_setsockopt(tmp_sock, ZSOCK_SOL_TLS, ZSOCK_TLS_PEER_VERIFY, &peer_verify,
				       sizeof(peer_verify));

		if (err < 0) {
			LOG_ERR("Failed to set DTLS peer verify secure option: %d", errno);
			return err;
		}
	}
#endif

	if (zsock_bind(tmp_sock, addr, addr_len) < 0) {
		err = errno;
		LOG_ERR("Could not bind to receive socket (%s), err: %i",
			smp_udp_proto_to_name(proto), err);

		zsock_close(tmp_sock);

		return -err;
	}

	*sock = tmp_sock;
	return 0;
}

static void close_socket(struct config *conf)
{
	int sock = conf->sock;

	conf->sock = -1;

	if (sock >= 0) {
		(void)zsock_close(sock);
	}
}

static int open_stop_fds(void)
{
	int err;

	if (IS_ENABLED(CONFIG_MCUMGR_TRANSPORT_UDP_DTLS) && (smp_udp_stop_fds[0] < 0) &&
	    (zsock_socketpair(NET_AF_UNIX, NET_SOCK_STREAM, 0, smp_udp_stop_fds) < 0)) {
		err = errno;
		LOG_ERR("Could not create stop socket pair, err: %i", err);
		return -err;
	}

	return 0;
}

static void close_stop_fds(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(smp_udp_stop_fds); i++) {
		if (smp_udp_stop_fds[i] >= 0) {
			(void)zsock_close(smp_udp_stop_fds[i]);
			smp_udp_stop_fds[i] = -1;
		}
	}
}

static void smp_udp_receive_thread(void *p1, void *p2, void *p3)
{
	struct config *conf = (struct config *)p1;
	int rc;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	(void)k_sem_take(&conf->network_ready_sem, K_FOREVER);

	if (conf->stopping) {
		return;
	}

	rc = create_socket(conf->proto, &conf->sock);

	if (rc < 0) {
		return;
	}

	__ASSERT(rc >= 0, "Socket is invalid");
	LOG_INF("Started (%s)", smp_udp_proto_to_name(conf->proto));

	while (!conf->stopping) {
		struct net_sockaddr_storage addr = { 0 };
		net_socklen_t addr_len = sizeof(addr);
		int flags = 0;
		int len;

		if (IS_ENABLED(CONFIG_MCUMGR_TRANSPORT_UDP_DTLS)) {
			struct zsock_pollfd pfd[] = {
				{
					.fd = conf->sock,
					.events = ZSOCK_POLLIN,
				},
				{
					.fd = (conf->proto == PROTOCOL_IPV4) ? smp_udp_stop_fds[0]
									     : smp_udp_stop_fds[1],
					.events = ZSOCK_POLLIN,
				},
			};

			rc = zsock_poll(pfd, ARRAY_SIZE(pfd), -1);

			if (conf->stopping) {
				continue;
			}

			if (rc < 0) {
				LOG_ERR("poll error (%s): %i", smp_udp_proto_to_name(conf->proto),
					errno);
				(void)k_sleep(SMP_UDP_POLL_ERROR_DELAY);
			}

			flags = ZSOCK_MSG_DONTWAIT;
		}

		len = zsock_recvfrom(conf->sock, conf->recv_buffer, CONFIG_MCUMGR_TRANSPORT_UDP_MTU,
				     flags, net_sad(&addr), &addr_len);

		if (len > 0) {
			struct net_sockaddr_storage *ud;
			struct net_buf *nb;

			/* Store sender address in user data for reply */
			nb = smp_packet_alloc();
			if (!nb) {
				LOG_ERR("Failed to allocate mcumgr buffer");
				/* No free space, drop SMP frame */
				continue;
			}

			if (net_buf_tailroom(nb) < (size_t)len) {
				LOG_ERR("SMP frame (%d) exceeds mcumgr buffer (%zu)", len,
					net_buf_tailroom(nb));
				smp_packet_free(nb);
				continue;
			}

			net_buf_add_mem(nb, conf->recv_buffer, len);
			ud = net_buf_user_data(nb);
			memcpy(ud, &addr, sizeof(addr));

			smp_rx_req(&conf->smp_transport, nb);
		} else if ((len < 0) && !conf->stopping && (errno != EAGAIN)) {
			LOG_ERR("recvfrom error (%s): %i, %d", smp_udp_proto_to_name(conf->proto),
				errno, len);
		}
	}
}

static void smp_udp_open_iface(struct net_if *iface, void *user_data)
{
	ARG_UNUSED(user_data);

	if (net_if_is_up(iface)) {
#ifdef CONFIG_MCUMGR_TRANSPORT_UDP_IPV4
		if (net_if_flag_is_set(iface, NET_IF_IPV4) &&
		    k_thread_join(&smp_udp_configs.ipv4.thread, K_NO_WAIT) == -EBUSY) {
			k_sem_give(&smp_udp_configs.ipv4.network_ready_sem);
		}
#endif

#ifdef CONFIG_MCUMGR_TRANSPORT_UDP_IPV6
		if (net_if_flag_is_set(iface, NET_IF_IPV6) &&
		    k_thread_join(&smp_udp_configs.ipv6.thread, K_NO_WAIT) == -EBUSY) {
			k_sem_give(&smp_udp_configs.ipv6.network_ready_sem);
		}
#endif
	}
}

static void smp_udp_net_event_handler(struct net_mgmt_event_callback *cb, uint64_t mgmt_event,
				      struct net_if *iface)
{
	ARG_UNUSED(cb);

	if (mgmt_event == NET_EVENT_IF_UP) {
		smp_udp_open_iface(iface, NULL);
	}
}

static void create_thread(struct config *conf, const char *name)
{
	k_thread_create(&(conf->thread), conf->stack,
			K_KERNEL_STACK_SIZEOF(conf->stack),
			smp_udp_receive_thread, conf, NULL, NULL,
			CONFIG_MCUMGR_TRANSPORT_UDP_THREAD_PRIO, 0, K_FOREVER);

	k_thread_name_set(&(conf->thread), name);
	k_thread_start(&(conf->thread));
}

static void stop_thread(struct config *conf)
{
	conf->stopping = true;
	k_sem_give(&conf->network_ready_sem);

	if (IS_ENABLED(CONFIG_MCUMGR_TRANSPORT_UDP_DTLS)) {
		const uint8_t wake = 1U;
		int peer = (conf->proto == PROTOCOL_IPV4) ? smp_udp_stop_fds[1]
							   : smp_udp_stop_fds[0];

		if (zsock_send(peer, &wake, sizeof(wake), ZSOCK_MSG_DONTWAIT) < 0) {
			LOG_WRN("Could not wake receive thread (%s), err: %i",
				smp_udp_proto_to_name(conf->proto), errno);
		}
	}

	close_socket(conf);

	if (k_thread_join(&conf->thread, SMP_UDP_THREAD_LEAVE_TIMEOUT) != 0) {
		k_thread_abort(&conf->thread);
	}

	close_socket(conf);
}

int smp_udp_open(void)
{
	bool started = false;
	int rc;

#if defined(CONFIG_MCUMGR_TRANSPORT_UDP_DTLS)
	size_t len = 0;

	rc = tls_credential_get(CONFIG_MCUMGR_TRANSPORT_UDP_DTLS_TLS_TAG,
				TLS_CREDENTIAL_PUBLIC_CERTIFICATE, NULL, &len);

	if (rc == -ENOENT) {
		LOG_ERR("Missing DTLS public certificate credential");
		return rc;
	}

	len = 0;
	rc = tls_credential_get(CONFIG_MCUMGR_TRANSPORT_UDP_DTLS_TLS_TAG,
				TLS_CREDENTIAL_PRIVATE_KEY, NULL, &len);

	if (rc == -ENOENT) {
		LOG_ERR("Missing DTLS private key credential");
		return rc;
	}

	if (IS_ENABLED(CONFIG_MCUMGR_TRANSPORT_UDP_DTLS_CLIENT_AUTH)) {
		len = 0;
		rc = tls_credential_get(CONFIG_MCUMGR_TRANSPORT_UDP_DTLS_TLS_TAG,
					TLS_CREDENTIAL_CA_CERTIFICATE, NULL, &len);

		if (rc == -ENOENT) {
			LOG_ERR("Missing DTLS CA certificate credential");
			return rc;
		}
	}
#endif

	rc = open_stop_fds();

	if (rc < 0) {
		return rc;
	}

#ifdef CONFIG_MCUMGR_TRANSPORT_UDP_IPV4
	if (k_thread_join(&smp_udp_configs.ipv4.thread, K_NO_WAIT) == 0 ||
	    threads_created == false) {
		(void)k_sem_reset(&smp_udp_configs.ipv4.network_ready_sem);
		smp_udp_configs.ipv4.stopping = false;
		create_thread(&smp_udp_configs.ipv4, "smp_udp4");
		started = true;
	} else {
		LOG_ERR("IPv4 UDP MCUmgr thread is already running");
	}
#endif

#ifdef CONFIG_MCUMGR_TRANSPORT_UDP_IPV6
	if (k_thread_join(&smp_udp_configs.ipv6.thread, K_NO_WAIT) == 0 ||
	    threads_created == false) {
		(void)k_sem_reset(&smp_udp_configs.ipv6.network_ready_sem);
		smp_udp_configs.ipv6.stopping = false;
		create_thread(&smp_udp_configs.ipv6, "smp_udp6");
		started = true;
	} else {
		LOG_ERR("IPv6 UDP MCUmgr thread is already running");
	}
#endif

	if (started) {
		/* One or more threads were started, check existing interfaces */
		threads_created = true;
		net_if_foreach(smp_udp_open_iface, NULL);
	}

	return 0;
}

int smp_udp_close(void)
{
#ifdef CONFIG_MCUMGR_TRANSPORT_UDP_IPV4
	if (k_thread_join(&smp_udp_configs.ipv4.thread, K_NO_WAIT) == -EBUSY) {
		stop_thread(&smp_udp_configs.ipv4);
	} else {
		LOG_ERR("IPv4 UDP MCUmgr thread is not running");
	}
#endif

#ifdef CONFIG_MCUMGR_TRANSPORT_UDP_IPV6
	if (k_thread_join(&smp_udp_configs.ipv6.thread, K_NO_WAIT) == -EBUSY) {
		stop_thread(&smp_udp_configs.ipv6);
	} else {
		LOG_ERR("IPv6 UDP MCUmgr thread is not running");
	}
#endif

	close_stop_fds();

	return 0;
}

static void smp_udp_start(void)
{
	int rc;

	threads_created = false;

#ifdef CONFIG_MCUMGR_TRANSPORT_UDP_IPV4
	smp_udp_configs.ipv4.proto = PROTOCOL_IPV4;
	smp_udp_configs.ipv4.sock = -1;

	k_sem_init(&smp_udp_configs.ipv4.network_ready_sem, 0, 1);
	smp_udp_configs.ipv4.smp_transport.functions.output = smp_udp4_tx;
	TOOLCHAIN_DISABLE_WARNING(TOOLCHAIN_WARNING_DEPRECATED_DECLARATIONS);
	smp_udp_configs.ipv4.smp_transport.functions.get_mtu = smp_udp_get_mtu;
	TOOLCHAIN_ENABLE_WARNING(TOOLCHAIN_WARNING_DEPRECATED_DECLARATIONS);
	smp_udp_configs.ipv4.smp_transport.functions.ud_copy = smp_udp_ud_copy;
	smp_udp_configs.ipv4.smp_transport.functions.ud_init = smp_udp_ud_init;

	rc = smp_transport_init(&smp_udp_configs.ipv4.smp_transport);
#ifdef CONFIG_SMP_CLIENT
	if (rc == 0) {
		smp_udp_configs.ipv4_transport.smpt = &smp_udp_configs.ipv4.smp_transport;
		smp_udp_configs.ipv4_transport.smpt_type = SMP_UDP_IPV4_TRANSPORT;
		smp_client_transport_register(&smp_udp_configs.ipv4_transport);
	}
#endif
	if (rc) {
		LOG_ERR("Failed to register IPv4 UDP MCUmgr SMP transport: %d", rc);
	}
#endif

#ifdef CONFIG_MCUMGR_TRANSPORT_UDP_IPV6
	smp_udp_configs.ipv6.proto = PROTOCOL_IPV6;
	smp_udp_configs.ipv6.sock = -1;

	k_sem_init(&smp_udp_configs.ipv6.network_ready_sem, 0, 1);
	smp_udp_configs.ipv6.smp_transport.functions.output = smp_udp6_tx;
	TOOLCHAIN_DISABLE_WARNING(TOOLCHAIN_WARNING_DEPRECATED_DECLARATIONS);
	smp_udp_configs.ipv6.smp_transport.functions.get_mtu = smp_udp_get_mtu;
	TOOLCHAIN_ENABLE_WARNING(TOOLCHAIN_WARNING_DEPRECATED_DECLARATIONS);
	smp_udp_configs.ipv6.smp_transport.functions.ud_copy = smp_udp_ud_copy;
	smp_udp_configs.ipv6.smp_transport.functions.ud_init = smp_udp_ud_init;

	rc = smp_transport_init(&smp_udp_configs.ipv6.smp_transport);
#ifdef CONFIG_SMP_CLIENT
	if (rc == 0) {
		smp_udp_configs.ipv6_transport.smpt = &smp_udp_configs.ipv6.smp_transport;
		smp_udp_configs.ipv6_transport.smpt_type = SMP_UDP_IPV6_TRANSPORT;
		smp_client_transport_register(&smp_udp_configs.ipv6_transport);
	}
#endif

	if (rc) {
		LOG_ERR("Failed to register IPv6 UDP MCUmgr SMP transport: %d", rc);
	}
#endif

	net_mgmt_init_event_callback(&smp_udp_mgmt_cb, smp_udp_net_event_handler, NET_EVENT_IF_UP);
	net_mgmt_add_event_callback(&smp_udp_mgmt_cb);

#ifdef CONFIG_MCUMGR_TRANSPORT_UDP_AUTOMATIC_INIT
	smp_udp_open();
#endif
}

#ifdef CONFIG_SMP_CLIENT
int smp_client_udp_set_host_addr(struct smp_client_object *obj, struct net_sockaddr *addr)
{
#ifdef CONFIG_MCUMGR_TRANSPORT_UDP_IPV4
	if (obj->smpt == smp_udp_configs.ipv4_transport.smpt && addr->sa_family == NET_AF_INET) {
		smp_client_object_set_data(obj, addr);
		return 0;
	}
#endif
#ifdef CONFIG_MCUMGR_TRANSPORT_UDP_IPV6
	if (obj->smpt == smp_udp_configs.ipv6_transport.smpt && addr->sa_family == NET_AF_INET6) {
		smp_client_object_set_data(obj, addr);
		return 0;
	}
#endif

	return -EINVAL;
}
#endif

MCUMGR_HANDLER_DEFINE(smp_udp, smp_udp_start);
