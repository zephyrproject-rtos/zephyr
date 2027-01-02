/** @file
 * @brief DNS resolving library
 *
 * An API for applications to resolve a DNS name.
 */

/*
 * Copyright (c) 2017 Intel Corporation
 * Copyright 2025 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_NET_DNS_RESOLVE_H_
#define ZEPHYR_INCLUDE_NET_DNS_RESOLVE_H_

#include <zephyr/kernel.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/socket_poll.h>
#include <zephyr/net/net_core.h>
#include <zephyr/sys/atomic.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief DNS resolving library
 * @defgroup dns_resolve DNS Resolve Library
 * @since 1.8
 * @version 0.9.0
 * @ingroup networking
 * @{
 */

/**
 * DNS query type enum
 */
enum dns_query_type {
	/** IPv4 query */
	DNS_QUERY_TYPE_A = 1,
	/** Canonical name query */
	DNS_QUERY_TYPE_CNAME = 5,
	/** Pointer query */
	DNS_QUERY_TYPE_PTR = 12,
	/** Text query */
	DNS_QUERY_TYPE_TXT = 16,
	/** IPv6 query */
	DNS_QUERY_TYPE_AAAA = 28,
	/** Service location query */
	DNS_QUERY_TYPE_SRV = 33,
	/** Request all record types query */
	DNS_QUERY_TYPE_ANY = 255,
	/** Reserved query type value */
	DNS_QUERY_TYPE_RESERVED = 65535,
};


/** Private RR type range start (@rfc{6895}) */
#define DNS_RR_TYPE_PRIVATE_START_VALUE 65280
/** Private RR type range end (@rfc{6895}) */
#define DNS_RR_TYPE_PRIVATE_END_VALUE 65534

/**
 * @brief Check if query type is a private RR (@rfc{6895}: 65280-65534)
 *
 * @param type Query type to check
 * @return true if type is in private RR range, false otherwise
 */
static inline bool dns_query_type_is_private(enum dns_query_type type)
{
	unsigned int val = (unsigned int)type;

	return (val >= DNS_RR_TYPE_PRIVATE_START_VALUE &&
		val <= DNS_RR_TYPE_PRIVATE_END_VALUE);
}

/**
 * Entity that added the DNS server.
 */
enum dns_server_source {
	/** Source is unknown */
	DNS_SOURCE_UNKNOWN = 0,
	/** Server information is added manually, for example by an application */
	DNS_SOURCE_MANUAL,
	/** Server information is from DHCPv4 server */
	DNS_SOURCE_DHCPV4,
	/** Server information is from DHCPv6 server */
	DNS_SOURCE_DHCPV6,
	/** Server information is from IPv6 SLAAC (router advertisement) */
	DNS_SOURCE_IPV6_RA,
	/** Server information is from PPP */
	DNS_SOURCE_PPP,
};

/** Max size of the resolved name. */
#if defined(CONFIG_DNS_RESOLVER_MAX_NAME_LEN)
#define DNS_MAX_NAME_SIZE CONFIG_DNS_RESOLVER_MAX_NAME_LEN
#else
#define DNS_MAX_NAME_SIZE 20
#endif /* CONFIG_DNS_RESOLVER_MAX_NAME_LEN */

/** Max size of a name to resolve, including the terminating NUL. */
#if defined(CONFIG_DNS_RESOLVER_MAX_QUERY_LEN)
#define DNS_MAX_QUERY_SIZE CONFIG_DNS_RESOLVER_MAX_QUERY_LEN
#else
#define DNS_MAX_QUERY_SIZE 255
#endif /* CONFIG_DNS_RESOLVER_MAX_QUERY_LEN */

/** Max size of the resolved txt record. */
#if defined(CONFIG_DNS_RESOLVER_MAX_TEXT_LEN)
#define DNS_MAX_TEXT_SIZE CONFIG_DNS_RESOLVER_MAX_TEXT_LEN
#else
#define DNS_MAX_TEXT_SIZE 64
#endif /* CONFIG_DNS_RESOLVER_MAX_TEXT_LEN */

/** Max size of private RR data. */
#if defined(CONFIG_DNS_RESOLVER_MAX_PRIVATE_DATA_LEN)
#define DNS_MAX_PRIVATE_DATA_SIZE CONFIG_DNS_RESOLVER_MAX_PRIVATE_DATA_LEN
#else
#define DNS_MAX_PRIVATE_DATA_SIZE 128
#endif /* CONFIG_DNS_RESOLVER_MAX_PRIVATE_DATA_LEN */

/** @cond INTERNAL_HIDDEN */

#define DNS_BUF_TIMEOUT K_MSEC(500) /* ms */

/* This value is recommended by RFC 1035 */
#if defined(CONFIG_DNS_RESOLVER_MAX_ANSWER_SIZE)
#define DNS_RESOLVER_MAX_BUF_SIZE CONFIG_DNS_RESOLVER_MAX_ANSWER_SIZE
#else
#define DNS_RESOLVER_MAX_BUF_SIZE 512
#endif /* CONFIG_DNS_RESOLVER_MAX_ANSWER_SIZE */

/* Make sure that we can compile things even if CONFIG_DNS_RESOLVER
 * is not enabled.
 */
#if defined(CONFIG_DNS_RESOLVER_MAX_SERVERS)
#define DNS_RESOLVER_MAX_SERVERS CONFIG_DNS_RESOLVER_MAX_SERVERS
#else
#define DNS_RESOLVER_MAX_SERVERS 0
#endif

#if defined(CONFIG_DNS_NUM_CONCUR_QUERIES)
#define DNS_NUM_CONCUR_QUERIES CONFIG_DNS_NUM_CONCUR_QUERIES
#else
#define DNS_NUM_CONCUR_QUERIES 1
#endif

#if defined(CONFIG_NET_IF_MAX_IPV6_COUNT)
#define MAX_IPV6_IFACE_COUNT CONFIG_NET_IF_MAX_IPV6_COUNT
#else
#define MAX_IPV6_IFACE_COUNT 1
#endif

#if defined(CONFIG_NET_IF_MAX_IPV4_COUNT)
#define MAX_IPV4_IFACE_COUNT CONFIG_NET_IF_MAX_IPV4_COUNT
#else
#define MAX_IPV4_IFACE_COUNT 1
#endif

/* If mDNS is enabled, then add some extra well known multicast servers to the
 * server list.
 */
#if defined(CONFIG_MDNS_RESOLVER)
#if defined(CONFIG_NET_IPV6) && defined(CONFIG_NET_IPV4)
#define MDNS_SERVER_COUNT 2
#else
#define MDNS_SERVER_COUNT 1
#endif /* CONFIG_NET_IPV6 && CONFIG_NET_IPV4 */
#else
#define MDNS_SERVER_COUNT 0
#endif /* CONFIG_MDNS_RESOLVER */

/* If LLMNR is enabled, then add some extra well known multicast servers to the
 * server list.
 */
#if defined(CONFIG_LLMNR_RESOLVER)
#if defined(CONFIG_NET_IPV6) && defined(CONFIG_NET_IPV4)
#define LLMNR_SERVER_COUNT 2
#else
#define LLMNR_SERVER_COUNT 1
#endif /* CONFIG_NET_IPV6 && CONFIG_NET_IPV4 */
#else
#define LLMNR_SERVER_COUNT 0
#endif /* CONFIG_MDNS_RESOLVER */

#define DNS_MAX_MCAST_SERVERS (MDNS_SERVER_COUNT + LLMNR_SERVER_COUNT)

#if defined(CONFIG_MDNS_RESPONDER)
#if defined(CONFIG_NET_IPV6)
#define MDNS_MAX_IPV6_IFACE_COUNT CONFIG_NET_IF_MAX_IPV6_COUNT
#else
#define MDNS_MAX_IPV6_IFACE_COUNT 0
#endif /* CONFIG_NET_IPV6 */

#if defined(CONFIG_NET_IPV4)
#define MDNS_MAX_IPV4_IFACE_COUNT CONFIG_NET_IF_MAX_IPV4_COUNT
#else
#define MDNS_MAX_IPV4_IFACE_COUNT 0
#endif /* CONFIG_NET_IPV4 */

#define MDNS_MAX_POLL (MDNS_MAX_IPV4_IFACE_COUNT + MDNS_MAX_IPV6_IFACE_COUNT)
#else
#define MDNS_MAX_POLL 0
#endif /* CONFIG_MDNS_RESPONDER */

#if defined(CONFIG_LLMNR_RESPONDER)
#if defined(CONFIG_NET_IPV6) && defined(CONFIG_NET_IPV4)
#define LLMNR_MAX_POLL 2
#else
#define LLMNR_MAX_POLL 1
#endif
#else
#define LLMNR_MAX_POLL 0
#endif /* CONFIG_LLMNR_RESPONDER */

#define DNS_RESOLVER_MAX_POLL (DNS_RESOLVER_MAX_SERVERS + DNS_MAX_MCAST_SERVERS)

/* Cap the max poll to 32 */
BUILD_ASSERT(DNS_RESOLVER_MAX_POLL <= 32,
	     "DNS_RESOLVER_MAX_POLL " STRINGIFY(DNS_RESOLVER_MAX_POLL)
	     " must be smaller or equal than " STRINGIFY(32));

/** How many sockets the dispatcher is able to poll. */
#define DNS_DISPATCHER_MAX_POLL (DNS_RESOLVER_MAX_POLL + MDNS_MAX_POLL + LLMNR_MAX_POLL)

#if defined(CONFIG_ZVFS_POLL_MAX)
BUILD_ASSERT(CONFIG_ZVFS_POLL_MAX >= DNS_DISPATCHER_MAX_POLL,
	     "CONFIG_ZVFS_POLL_MAX must be larger than " STRINGIFY(DNS_DISPATCHER_MAX_POLL));
#endif

/** @brief What is the type of the socket given to DNS socket dispatcher,
 * resolver or responder.
 */
enum dns_socket_type {
	DNS_SOCKET_RESOLVER = 1,  /**< Socket is used for resolving (client type) */
	DNS_SOCKET_RESPONDER = 2  /**< Socket is used for responding (server type) */
};

struct dns_resolve_context;
struct mdns_responder_context;
struct dns_socket_dispatcher;

/**
 * @typedef dns_socket_dispatcher_cb
 * @brief Callback used when the DNS socket dispatcher has found a handler for
 * this type of socket.
 *
 * @param ctx struct dns_socket_dispatcher context.
 * @param sock Socket which is seeing traffic.
 * @param addr Socket address of the peer that sent the DNS packet.
 * @param addrlen Length of the socket address.
 * @param buf Pointer to data buffer containing the DNS message.
 * @param data_len Length of the data in buffer chain.
 *
 * @return 0 if ok, <0 if error
 */
typedef int (*dns_socket_dispatcher_cb)(struct dns_socket_dispatcher *ctx, int sock,
					struct net_sockaddr *addr, size_t addrlen,
					struct net_buf *buf, size_t data_len);

/** @brief DNS socket dispatcher context. */
struct dns_socket_dispatcher {
	/** slist node for the different dispatcher contexts */
	sys_snode_t node;
	/** Socket service for this dispatcher instance */
	const struct net_socket_service_desc *svc;
	/** DNS resolver context that contains information needed by the
	 * resolver/responder handler, or mDNS responder context.
	 */
	union {
		void *ctx;
		struct dns_resolve_context *resolve_ctx;
		struct mdns_responder_context *mdns_ctx;
	};

	/** Type of the socket (resolver / responder) */
	enum dns_socket_type type;
	/** Local endpoint address storage */
	union {
		/** Local endpoint address (used when binding the socket) */
		struct net_sockaddr_storage local_addr_storage;
/** @cond INTERNAL_HIDDEN */
		/* Use the local_addr_storage instead of this one. */
		struct net_sockaddr local_addr;
/** @endcond */
	};
	/** DNS socket dispatcher callback is called for incoming traffic */
	dns_socket_dispatcher_cb cb;
	/** Socket descriptors to poll */
	struct zsock_pollfd *fds;
	/** Length of the poll array */
	int fds_len;
	/** Local socket to dispatch */
	int sock;
	/** Interface we are bound to */
	int ifindex;
	/** There can be two contexts to dispatch. This points to the other
	 * context if sharing the socket between resolver / responder.
	 */
	struct dns_socket_dispatcher *pair;
	/** Registered as the pair of another context, which delegates to
	 * this one and whose socket service delivers the traffic.
	 */
	bool paired;
	/** Mutex lock protecting access to this dispatcher context */
	struct k_mutex lock;
	/** Buffer allocation timeout */
	k_timeout_t buf_timeout;
};

/**
 * @brief Register a DNS dispatcher socket. Each code wanting to use
 * the dispatcher needs to create the dispatcher context and call
 * this function.
 *
 * @param ctx DNS socket dispatcher context.
 *
 * @return 0 if ok, <1 if error
 */
int dns_dispatcher_register(struct dns_socket_dispatcher *ctx);

/**
 * @brief Unregister a DNS dispatcher socket. Called when the
 * resolver/responder no longer needs to receive traffic for the
 * socket.
 *
 * @param ctx DNS socket dispatcher context.
 *
 * @return 0 if ok, <1 if error
 */
int dns_dispatcher_unregister(struct dns_socket_dispatcher *ctx);

/** @endcond */

/**
 * Enumerate the extensions that are available in the address info
 */
enum dns_resolve_extension {
	DNS_RESOLVE_NONE = 0, /**< No extension in use   */
	DNS_RESOLVE_TXT,      /**< TXT field is returned */
	DNS_RESOLVE_SRV,      /**< SRV field is returned */
	DNS_RESOLVE_PRIVATE,  /**< Private RR is returned */
};

/** TXT record information */
struct dns_resolve_txt {
	/** Length of the text field */
	size_t textlen;
	/** Text field (NULL terminated)*/
	char   text[DNS_MAX_TEXT_SIZE + 1];
};

/** SRV record information */
struct dns_resolve_srv {
	/** Priority of the server order, lower value means higher priority */
	uint16_t priority;
	/** Weight of the server for load balancing */
	uint16_t weight;
	/** Port number of the service */
	uint16_t port;
	/** Length of the target field */
	size_t   targetlen;
	/** Target field (NULL terminated) */
	char     target[DNS_MAX_NAME_SIZE + 1];
};

/** Private RR record information */
struct dns_resolve_private {
	/** RR type value (in private use range 65280-65534) */
	uint16_t type;
	/** Length of the data field */
	size_t datalen;
	/** Raw data from the private RR */
	uint8_t data[DNS_MAX_PRIVATE_DATA_SIZE];
};

/**
 * Address info struct is passed to callback that gets all the results.
 */
struct dns_addrinfo {
	/** Address family of the address information and discriminator */
	uint8_t ai_family;

	union {
		/** A or AAAA records */
		struct {
			/** Length of the ai_addr field or ai_canonname */
			net_socklen_t ai_addrlen;

			/** NET_AF_INET or NET_AF_INET6 address info */
			union {
				/** Socket address info storage */
				struct net_sockaddr_storage ai_addr_storage;
/** @cond INTERNAL_HIDDEN */
				/** Socket address info (use ai_addr_storage instead) */
				struct net_sockaddr ai_addr;
/** @endcond */
			};

			/** NET_AF_LOCAL Canonical name of the address */
			char ai_canonname[DNS_MAX_NAME_SIZE + 1];
		};

		/** SRV or TXT records (NET_AF_UNSPEC extension) */
		struct {
			/** What kind of extension is returned */
			enum dns_resolve_extension ai_extension;

			union {
				/** TXT record info */
				struct dns_resolve_txt ai_txt;
				/** SRV record info */
				struct dns_resolve_srv ai_srv;
#if defined(CONFIG_DNS_RESOLVER_PRIVATE_RR_SUPPORT) || defined(__DOXYGEN__)
				/** Private RR info */
				struct dns_resolve_private ai_private;
#endif /* CONFIG_DNS_RESOLVER_PRIVATE_RR_SUPPORT */
			};
		};
	};
};

/**
 * Status values for the callback.
 */
enum dns_resolve_status {
	/** Invalid value for `ai_flags` field */
	DNS_EAI_BADFLAGS    = -1,
	/** NAME or SERVICE is unknown */
	DNS_EAI_NONAME      = -2,
	/** Temporary failure in name resolution */
	DNS_EAI_AGAIN       = -3,
	/** Non-recoverable failure in name res */
	DNS_EAI_FAIL        = -4,
	/** No address associated with NAME */
	DNS_EAI_NODATA      = -5,
	/** `ai_family` not supported */
	DNS_EAI_FAMILY      = -6,
	/** `ai_socktype` not supported */
	DNS_EAI_SOCKTYPE    = -7,
	/** SRV not supported for `ai_socktype` */
	DNS_EAI_SERVICE     = -8,
	/** Address family for NAME not supported */
	DNS_EAI_ADDRFAMILY  = -9,
	/** Memory allocation failure */
	DNS_EAI_MEMORY      = -10,
	/** System error returned in `errno` */
	DNS_EAI_SYSTEM      = -11,
	/** Argument buffer overflow */
	DNS_EAI_OVERFLOW    = -12,
	/** Processing request in progress */
	DNS_EAI_INPROGRESS  = -100,
	/** Request canceled */
	DNS_EAI_CANCELED    = -101,
	/** Request not canceled */
	DNS_EAI_NOTCANCELED = -102,
	/** All requests done */
	DNS_EAI_ALLDONE     = -103,
	/** IDN encoding failed */
	DNS_EAI_IDN_ENCODE  = -105,
};

/**
 * @typedef dns_resolve_cb_t
 * @brief DNS resolve callback
 *
 * @details The DNS resolve callback is called after a successful
 * DNS resolving. The resolver can call this callback multiple times, one
 * for each resolved address.
 *
 * The callback is called from the thread that receives the DNS responses. For
 * a query that times out, or whose query could not be sent, it is called from
 * the networking work queue, or from the system work queue if
 * CONFIG_NET_DEDICATED_WORKQUEUE is disabled. Cached and numeric results and
 * canceled queries call it from the calling thread.
 *
 * @param status The status of the query:
 *  DNS_EAI_INPROGRESS returned for each resolved address
 *  DNS_EAI_ALLDONE    mark end of the resolving, info is set to NULL in
 *                     this case
 *  DNS_EAI_CANCELED   if the query was canceled manually or timeout happened
 *  DNS_EAI_FAIL       if the name cannot be resolved by the server
 *  DNS_EAI_NODATA     if there is no such name
 *  DNS_EAI_SYSTEM     if the query could not be sent to any server
 *  other values means that an error happened.
 * @param info Query results are stored here.
 * @param user_data The user data given in dns_resolve_name() call.
 */
typedef void (*dns_resolve_cb_t)(enum dns_resolve_status status,
				 struct dns_addrinfo *info,
				 void *user_data);

/**
 * @typedef dns_resolve_pkt_fw_cb_t
 * @brief DNS resolve callback which passes the received packet from DNS server to application
 *
 * @details The DNS resolve packet forwarding callback is called after a successful
 * DNS resolving.
 *
 * @param dns_data Pointer to data buffer containing the DNS message.
 * @param buf_len Length of the data.
 * @param user_data User data passed in dns_resolve function call.
 */
typedef void (*dns_resolve_pkt_fw_cb_t)(struct net_buf *dns_data, size_t buf_len, void *user_data);

/** @cond INTERNAL_HIDDEN */

enum dns_resolve_context_state {
	DNS_RESOLVE_CONTEXT_UNINITIALIZED = 0,
	DNS_RESOLVE_CONTEXT_ACTIVE,
	DNS_RESOLVE_CONTEXT_DEACTIVATING,
	DNS_RESOLVE_CONTEXT_INACTIVE,
};

/** @endcond */

/**
 * DNS resolve context structure.
 */
struct dns_resolve_context {
	/** Information about one configured DNS server */
	struct dns_server_info {
		/** DNS server address storage */
		union {
			/** DNS server information */
			struct net_sockaddr_storage dns_server_addr;
/** @cond INTERNAL_HIDDEN */
			struct net_sockaddr dns_server;
/** @endcond */
		};

		/** Connection to the DNS server */
		int sock;

		/** Network interface index if the DNS resolving should be done
		 * via this interface. Value 0 indicates any interface can be used.
		 */
		int if_index;

		/** Source of the DNS server, e.g., manual, DHCPv4/6, etc. */
		enum dns_server_source source;

		/** Is this server mDNS one */
		uint8_t is_mdns : 1;

		/** Is this server LLMNR one */
		uint8_t is_llmnr : 1;

/** @cond INTERNAL_HIDDEN */
		/** Dispatch DNS data between resolver and responder */
		struct dns_socket_dispatcher dispatcher;

		/** A reply from this server is being dispatched */
		bool in_dispatch;

		/** The server is being closed, its slot is not free yet */
		bool removing;
/** @endcond */
	} servers[DNS_RESOLVER_MAX_POLL]; /**< List of configured DNS servers */

/** @cond INTERNAL_HIDDEN */
	/** Socket polling for each server connection */
	struct zsock_pollfd fds[DNS_RESOLVER_MAX_POLL];
/** @endcond */

	/** Prevent concurrent access */
	struct k_mutex lock;

	/** This timeout is also used when a buffer is required from the
	 * buffer pools.
	 */
	k_timeout_t buf_timeout;

	/** Result callbacks. We have multiple callbacks here so that it is
	 * possible to do multiple queries at the same time.
	 *
	 * Contents of this structure can be inspected and changed only when
	 * the lock is held.
	 */
	struct dns_pending_query {
		/** Timeout timer */
		struct k_work_delayable timer;

		/** Back pointer to ctx, needed in timeout handler */
		struct dns_resolve_context *ctx;

		/** Result callback.
		 *
		 * A null value indicates the slot is not in use.
		 */
		dns_resolve_cb_t cb;

		/** User data */
		void *user_data;

		/** The name to resolve, like www.example.com
		 *
		 * This points at @ref name while the query is active; the
		 * caller's string is not used once the query is started.
		 *
		 * If the query completed at a point where the work item was
		 * still pending the pointer is cleared to indicate that the
		 * query is complete, but release of the query slot will be
		 * deferred until a request for a slot determines that the
		 * work item has been released.
		 */
		const char *query;

		/** Copy of the name to resolve, which the queries are packed from */
		char name[DNS_MAX_QUERY_SIZE];

		/** Query type */
		enum dns_query_type query_type;

		/** DNS id of this query */
		uint16_t id;

		/** Hash of the DNS name + query type we are querying.
		 * This hash is calculated so we can match the response that
		 * we are receiving. This is needed mainly for mDNS which is
		 * setting the DNS id to 0, which means that the id alone
		 * cannot be used to find correct pending query.
		 */
		uint16_t query_hash;

		/** Hash of the original DNS name + query type as requested by
		 * the caller. Unlike @ref query_hash, this remains constant
		 * even as the query follows CNAME aliases.
		 */
		uint16_t orig_query_hash;

		/* Number of additional queries sent to resolve CNAME record
		 * name aliases.
		 */
		uint8_t additional_queries;

		/** Flag to indicate that the callback has been called at least once. */
		bool cb_called;

		/** Query deadline used to keep server fallback within the original timeout. */
		k_timepoint_t deadline;

		/** Per-query state for configured DNS servers. */
		struct {
			/** Bitset of servers that have already been queried. */
			atomic_t sent;

			/** Bitset of servers currently awaiting a reply. */
			atomic_t pending;

			/** Bitset of servers that already failed this query. */
			atomic_t failed;
		} servers;

		/** Most recent terminal status reported by an attempted server. */
		enum dns_resolve_status last_status;
	} queries[DNS_NUM_CONCUR_QUERIES];

	/** Is this context in use */
	enum dns_resolve_context_state state;

#if defined(CONFIG_DNS_RESOLVER_PACKET_FORWARDING) || defined(__DOXYGEN__)
	/** DNS packet forwarding callback. */
	dns_resolve_pkt_fw_cb_t pkt_fw_cb;
#endif /* CONFIG_DNS_RESOLVER_PACKET_FORWARDING */

/** @cond INTERNAL_HIDDEN */
	/** How many times the DNS context init been called. */
	int init_called;
/** @endcond */
};

/** @cond INTERNAL_HIDDEN */

struct mdns_probe_user_data {
	struct mdns_responder_context *ctx;
	char query[DNS_MAX_NAME_SIZE + 1];
	uint16_t dns_id;
};

struct mdns_responder_context {
	struct net_sockaddr_storage server_addr;
	struct dns_socket_dispatcher dispatcher;
	struct zsock_pollfd fds[1];
	int sock;
	struct net_if *iface;
#if defined(CONFIG_MDNS_RESPONDER_PROBE)
	struct k_work_delayable probe_timer;
	struct dns_resolve_context probe_ctx;
	struct mdns_probe_user_data probe_data;
#endif
};

/** @endcond */

/**
 * @brief Init DNS resolving context.
 *
 * @details This function sets the DNS server address and initializes the
 * DNS context that is used by the actual resolver. DNS server addresses
 * can be specified either in textual form, or as struct net_sockaddr (or both).
 * Note that the recommended way to resolve DNS names is to use
 * the dns_get_addr_info() API. In that case user does not need to
 * call dns_resolve_init() as the DNS servers are already setup by the system.
 *
 * @param ctx DNS context. If the context variable is allocated from
 * the stack, then the variable needs to be valid for the whole duration of
 * the resolving. Caller does not need to fill the variable beforehand or
 * edit the context afterwards.
 * @param dns_servers_str DNS server addresses using textual strings. The
 * array is NULL terminated. The port number can be given in the string.
 * Syntax for the server addresses with or without port numbers:
 *    IPv4        : 10.0.9.1
 *    IPv4 + port : 10.0.9.1:5353
 *    IPv6        : 2001:db8::22:42
 *    IPv6 + port : [2001:db8::22:42]:5353
 * @param dns_servers_sa DNS server addresses as struct net_sockaddr. The array
 * is NULL terminated. Port numbers are optional in struct net_sockaddr, the
 * default will be used if set to 0.
 *
 * @return 0 if ok, <0 if error. -EBUSY if another thread is still removing a
 * server from the context, which is not open. The caller can then try again
 * later.
 */
int dns_resolve_init(struct dns_resolve_context *ctx,
		     const char *dns_servers_str[],
		     const struct net_sockaddr *dns_servers_sa[]);

/**
 * @brief Init DNS resolving context with default Kconfig options.
 *
 * @param ctx DNS context.
 *
 * @return 0 if ok, <0 if error. With CONFIG_DNS_SERVER_IP_ADDRESSES, see
 * dns_resolve_init() for -EBUSY.
 */
int dns_resolve_init_default(struct dns_resolve_context *ctx);

/**
 * @brief Close DNS resolving context.
 *
 * @details This releases DNS resolving context and marks the context unusable.
 * Caller must call the dns_resolve_init() again to make context usable.
 * This function does not wait for another thread that is removing servers from
 * the context. The context variable must stay valid until that thread is done.
 *
 * @param ctx DNS context
 *
 * @return 0 if ok, <0 if error.
 */
int dns_resolve_close(struct dns_resolve_context *ctx);

/**
 * @brief Check if DNS resolving context is active.
 *
 * @details A context becomes active when it is initialized with at least one
 * DNS server, and inactive when it is closed. The state says nothing about
 * the servers themselves, for example whether they can be reached.
 *
 * @param ctx DNS context that dns_resolve_init() has been called on, or NULL.
 *
 * @retval true The context is active.
 * @retval false The context is not active, or ctx is NULL.
 */
bool dns_resolve_is_active(struct dns_resolve_context *ctx);

/**
 * @brief Get the address families of the unicast DNS servers of a context.
 *
 * @param ctx DNS context that dns_resolve_init() has been called on, or NULL.
 * @param if_index Interface index the servers are bound to, or 0 for servers
 *                 not bound to an interface.
 *
 * @return Bitmask of BIT(NET_AF_INET) and BIT(NET_AF_INET6), 0 if the context
 *         is not active or ctx is NULL.
 */
uint32_t dns_resolve_get_server_families(struct dns_resolve_context *ctx, int if_index);

/**
 * @brief Reconfigure DNS resolving context.
 *
 * @details Reconfigures DNS context with new server list.
 *
 * @param ctx DNS context
 * @param servers_str DNS server addresses using textual strings. The
 * array is NULL terminated. The port number can be given in the string.
 * Syntax for the server addresses with or without port numbers:
 *    IPv4        : 10.0.9.1
 *    IPv4 + port : 10.0.9.1:5353
 *    IPv6        : 2001:db8::22:42
 *    IPv6 + port : [2001:db8::22:42]:5353
 * @param servers_sa DNS server addresses as struct net_sockaddr. The array
 * is NULL terminated. Port numbers are optional in struct net_sockaddr, the
 * default will be used if set to 0.
 * @param source Source of the DNS servers, e.g., manual, DHCPv4/6, etc.
 *
 * @return 0 if ok, <0 if error.
 */
int dns_resolve_reconfigure(struct dns_resolve_context *ctx,
			    const char *servers_str[],
			    const struct net_sockaddr *servers_sa[],
			    enum dns_server_source source);

/**
 * @brief Reconfigure DNS resolving context with new server list and
 *        allowing servers to be specified to a specific network interface.
 *
 * @param ctx DNS context
 * @param servers_str DNS server addresses using textual strings. The
 *        array is NULL terminated. The port number can be given in the string.
 *        Syntax for the server addresses with or without port numbers:
 *           IPv4        : 10.0.9.1
 *           IPv4 + port : 10.0.9.1:5353
 *           IPv6        : 2001:db8::22:42
 *           IPv6 + port : [2001:db8::22:42]:5353
 * @param servers_sa DNS server addresses as struct net_sockaddr. The array
 *        is NULL terminated. Port numbers are optional in struct net_sockaddr, the
 *        default will be used if set to 0.
 * @param interfaces Network interfaces to which the DNS servers are bound.
 *        This is an array of network interface indices. The array must be
 *        the same length as the servers_str and servers_sa arrays.
 * @param source Source of the DNS servers, e.g., manual, DHCPv4/6, etc.
 *
 * @return 0 if ok, <0 if error.
 */
int dns_resolve_reconfigure_with_interfaces(struct dns_resolve_context *ctx,
					    const char *servers_str[],
					    const struct net_sockaddr *servers_sa[],
					    int interfaces[],
					    enum dns_server_source source);

/**
 * @brief Remove servers from the DNS resolving context.
 *
 * @param ctx DNS context
 * @param if_index Network interface from which the DNS servers are removed.
 *
 * @return 0 if ok, <0 if error.
 */
int dns_resolve_remove(struct dns_resolve_context *ctx, int if_index);

/**
 * @brief Remove servers from the DNS resolving context that were added by
 *        a specific source.
 *
 * @param ctx DNS context
 * @param if_index Network interface from which the DNS servers are removed.
 * @param source Source of the DNS servers, e.g., manual, DHCPv4/6, etc.
 *
 * @return 0 if ok, <0 if error.
 */
int dns_resolve_remove_source(struct dns_resolve_context *ctx, int if_index,
			      enum dns_server_source source);

/**
 * @brief Remove servers from the DNS resolving context that have a specific IP address.
 *
 * @param ctx DNS context
 * @param servers_sa DNS server addresses as struct net_sockaddr. The array
 *        is NULL terminated. Port numbers are optional in struct net_sockaddr, the
 *        default will be used if set to 0.
 * @param interfaces Network interfaces to which the DNS servers are bound.
 *        This is an array of network interface indices. The array must be
 *        the same length as the servers_sa array.
 *
 * @return 0 if ok, <0 if error.
 */
int dns_resolve_remove_server_addresses(struct dns_resolve_context *ctx,
					const struct net_sockaddr *servers_sa[],
					int interfaces[]);

/**
 * @brief Cancel a pending DNS query.
 *
 * @details This releases DNS resources used by a pending query.
 *
 * @param ctx DNS context
 * @param dns_id DNS id of the pending query
 *
 * @return 0 if ok, <0 if error.
 */
int dns_resolve_cancel(struct dns_resolve_context *ctx,
		       uint16_t dns_id);

/**
 * @brief Cancel a pending DNS query using id, name and type.
 *
 * @details This releases DNS resources used by a pending query.
 *
 * @param ctx DNS context
 * @param dns_id DNS id of the pending query
 * @param query_name Name of the resource we are trying to query (hostname)
 * @param query_type Type of the query (A or AAAA)
 *
 * @return 0 if ok, <0 if error.
 */
int dns_resolve_cancel_with_name(struct dns_resolve_context *ctx,
				 uint16_t dns_id,
				 const char *query_name,
				 enum dns_query_type query_type);

/**
 * @brief Cancel the pending DNS query started with this callback data.
 *
 * @details Every mDNS query has id 0, so two pending queries of one name
 * share the id and the name, and neither tells them apart. This function
 * finds the query by its callback data instead. The caller must give each
 * of its pending queries its own @p user_data: if several pending queries
 * have this id and this @p user_data (for example NULL), only the first one
 * found is cancelled.
 *
 * @param ctx DNS context
 * @param dns_id DNS id of the pending query
 * @param user_data The user_data given to dns_resolve_name() for the query
 *
 * @return 0 if the query was cancelled or the context is being closed,
 *         -ENOENT if no pending query has this id and this @p user_data.
 */
int dns_resolve_cancel_with_user_data(struct dns_resolve_context *ctx,
				      uint16_t dns_id,
				      const void *user_data);

/**
 * @brief Resolve DNS name.
 *
 * @details This function can be used to resolve e.g., IPv4 or IPv6 address.
 * Note that this is asynchronous call, the function will return immediately
 * and system will call the callback after resolving has finished or timeout
 * has occurred.
 * The resolver may query multiple configured servers. Depending on the
 * configuration it will either send the request to all of them in parallel
 * or advance through them one-by-one until one succeeds. Only the first
 * successful response is reported to the caller.
 *
 * When a packet forwarding callback is installed, any query type is accepted.
 * For a type the resolver cannot parse, the first reply is only passed to the
 * forwarding callback, and the query then ends with DNS_EAI_ALLDONE.
 *
 * @param ctx DNS context
 * @param query What the caller wants to resolve.
 * @param type What kind of data the caller wants to get.
 * @param dns_id DNS id is returned to the caller. This is needed if one
 * wishes to cancel the query. This can be set to NULL if there is no need
 * to cancel the query.
 * @param cb Callback to call after the resolving has finished or timeout
 * has happened.
 * @param user_data The user data.
 * @param timeout The timeout value for the query. Possible values:
 * SYS_FOREVER_MS: the query is tried forever, user needs to cancel it
 *            manually if it takes too long time to finish
 * >0: start the query and let the system timeout it after specified ms
 *
 * @return 0 if resolving was started ok, < 0 otherwise
 */
int dns_resolve_name(struct dns_resolve_context *ctx,
		     const char *query,
		     enum dns_query_type type,
		     uint16_t *dns_id,
		     dns_resolve_cb_t cb,
		     void *user_data,
		     int32_t timeout);

/**
 * @brief Resolve DNS service.
 *
 * @details This function can be used to resolve service records needed in
 * DNS-SD service discovery.
 * Note that this is an asynchronous call, the function will return immediately
 * and the system will call the callback after resolving has finished or a timeout
 * has occurred.
 * The callback is called for each response received. The query needs to be either cancelled
 * manually, or by the timeout.
 *
 * @param ctx DNS context
 * @param query What the caller wants to resolve.
 * @param dns_id DNS id is returned to the caller. This is needed if one
 * wishes to cancel the query. This can be set to NULL if there is no need
 * to cancel the query.
 * @param cb Callback to call after the resolving has finished or timeout
 * has happened.
 * @param user_data The user data.
 * @param timeout The timeout value for the query. Possible values:
 * SYS_FOREVER_MS: the query is tried forever, user needs to cancel it
 *            manually if it takes too long time to finish
 * >0: start the query and let the system timeout it after specified ms
 *
 * @return 0 if resolving was started ok, < 0 otherwise
 */
static inline int dns_resolve_service(struct dns_resolve_context *ctx,
				      const char *query,
				      uint16_t *dns_id,
				      dns_resolve_cb_t cb,
				      void *user_data,
				      int32_t timeout)
{
	return dns_resolve_name(ctx, query, DNS_QUERY_TYPE_PTR,
				dns_id, cb, user_data, timeout);
}

/**
 * @brief Get default DNS context.
 *
 * @details The system level DNS context uses DNS servers that are
 * defined in project config file. If no DNS servers are defined by the
 * user, then resolving DNS names using default DNS context will do nothing.
 * The configuration options are described in subsys/net/lib/dns/Kconfig file.
 *
 * @return Default DNS context.
 */
struct dns_resolve_context *dns_resolve_get_default(void);

#if defined(CONFIG_DNS_RESOLVER_PACKET_FORWARDING) || defined(__DOXYGEN__)
/**
 * @brief Installs the packet forwarding callback to the DNS resolving context.
 *
 * @details When this callback is installed, a received message from DNS server
 * will be passed to callback.
 *
 * @param ctx Pointer to DNS resolver context.
 * If the application wants to use the default DNS context, pointer to default dns
 * context can be obtained by calling dns_resolve_get_default() function.
 * @param cb Callback to call when received DNS message is required by application.
 */
static inline void dns_resolve_enable_packet_forwarding(struct dns_resolve_context *ctx,
							dns_resolve_pkt_fw_cb_t cb)
{
	ctx->pkt_fw_cb = cb;
}
#endif /* CONFIG_DNS_RESOLVER_PACKET_FORWARDING */

/**
 * @brief Get IP address info from DNS.
 *
 * @details This function can be used to resolve e.g., IPv4 or IPv6 address.
 * Note that this is asynchronous call, the function will return immediately
 * and system will call the callback after resolving has finished or timeout
 * has occurred.
 * The resolver may query multiple configured servers. Depending on the
 * configuration it will either send the request to all of them in parallel
 * or advance through them one-by-one until one succeeds. Only the first
 * successful response is reported to the caller.
 * This variant uses system wide DNS servers.
 *
 * @param query What the caller wants to resolve.
 * @param type What kind of data the caller wants to get.
 * @param dns_id DNS id is returned to the caller. This is needed if one
 * wishes to cancel the query. This can be set to NULL if there is no need
 * to cancel the query.
 * @param cb Callback to call after the resolving has finished or timeout
 * has happened.
 * @param user_data The user data.
 * @param timeout The timeout value for the connection. Possible values:
 * SYS_FOREVER_MS: the query is tried forever, user needs to cancel it
 *            manually if it takes too long time to finish
 * >0: start the query and let the system timeout it after specified ms
 *
 * @return 0 if resolving was started ok, < 0 otherwise
 */
static inline int dns_get_addr_info(const char *query,
				    enum dns_query_type type,
				    uint16_t *dns_id,
				    dns_resolve_cb_t cb,
				    void *user_data,
				    int32_t timeout)
{
	return dns_resolve_name(dns_resolve_get_default(),
				query,
				type,
				dns_id,
				cb,
				user_data,
				timeout);
}

/**
 * @brief Cancel a pending DNS query.
 *
 * @details This releases DNS resources used by a pending query.
 *
 * @param dns_id DNS id of the pending query
 *
 * @return 0 if ok, <0 if error.
 */
static inline int dns_cancel_addr_info(uint16_t dns_id)
{
	return dns_resolve_cancel(dns_resolve_get_default(), dns_id);
}

/**
 * @brief Cancel a pending DNS query using id, name and type.
 *
 * @details This releases DNS resources used by a pending query.
 *
 * @param query_name Name of the resource we are trying to query (hostname)
 * @param query_type Type of the query (A or AAAA)
 * @param dns_id DNS id of the pending query
 *
 * @return 0 if ok, <0 if error.
 */
static inline int dns_cancel_addr_info_with_name(const char *query_name,
					enum dns_query_type query_type,
					uint16_t dns_id)
{
	return dns_resolve_cancel_with_name(dns_resolve_get_default(),
				dns_id,
				query_name,
				query_type);
}

/**
 * @}
 */

/** @cond INTERNAL_HIDDEN */

/**
 * @brief Get string representation of the DNS server source.
 *
 * @param source Source of the DNS server.
 *
 * @return String representation of the DNS server source.
 */
const char *dns_get_source_str(enum dns_server_source source);

/**
 * @brief Initialize DNS subsystem.
 */
#if defined(CONFIG_DNS_RESOLVER_AUTO_INIT)
void dns_init_resolver(void);

#else
#define dns_init_resolver(...)
#endif /* CONFIG_DNS_RESOLVER_AUTO_INIT */

/** @endcond */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_NET_DNS_RESOLVE_H_ */
