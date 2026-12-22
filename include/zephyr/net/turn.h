/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-FileCopyrightText: Copyright (c) 2026 Kirill Shypachov
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief TURN (Traversal Using Relays around NAT) client, @rfc{8656}
 *
 * The allocation of a relayed transport address on a TURN server over UDP and
 * the permissions of peers on it, authenticated with the long-term credential
 * mechanism of @rfc{8489,section-9.2}. The functions do no I/O: the caller
 * moves the datagrams and tells the time, as with the Binding transaction of
 * <zephyr/net/stun.h>.
 *
 * Data goes to and comes from the peers in Send and Data indications.
 */

#ifndef ZEPHYR_INCLUDE_NET_TURN_H_
#define ZEPHYR_INCLUDE_NET_TURN_H_

/**
 * @brief TURN client
 * @defgroup turn TURN client
 * @since 4.6
 * @version 0.1.0
 * @ingroup networking
 * @{
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/net/net_ip.h>
#include <zephyr/net/stun.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @name Methods
 * @rfc{8656,section-17}
 * @{
 */
/** Allocate. */
#define TURN_METHOD_ALLOCATE          0x003U
/** Refresh. */
#define TURN_METHOD_REFRESH           0x004U
/** Send. */
#define TURN_METHOD_SEND              0x006U
/** Data. */
#define TURN_METHOD_DATA              0x007U
/** CreatePermission. */
#define TURN_METHOD_CREATE_PERMISSION 0x008U
/** ChannelBind. */
#define TURN_METHOD_CHANNEL_BIND      0x009U
/** @} */

/**
 * @name Attribute types
 * @rfc{8656,section-18}
 * @{
 */
/** CHANNEL-NUMBER. */
#define TURN_ATTR_CHANNEL_NUMBER      0x000CU
/** LIFETIME. */
#define TURN_ATTR_LIFETIME            0x000DU
/** XOR-PEER-ADDRESS. */
#define TURN_ATTR_XOR_PEER_ADDRESS    0x0012U
/** DATA. */
#define TURN_ATTR_DATA                0x0013U
/** XOR-RELAYED-ADDRESS. */
#define TURN_ATTR_XOR_RELAYED_ADDRESS 0x0016U
/** REQUESTED-TRANSPORT. */
#define TURN_ATTR_REQUESTED_TRANSPORT 0x0019U
/** @} */

/**
 * @name Channels
 * @rfc{8656,section-12}
 * @{
 */
/** The lowest channel number. */
#define TURN_CHANNEL_NUMBER_MIN       0x4000U
/** The highest channel number. */
#define TURN_CHANNEL_NUMBER_MAX       0x4FFFU
/** Size of the header of a ChannelData message: the channel number and the length of the data. */
#define TURN_CHANNEL_DATA_HEADER_SIZE 4U
/** @} */

/** @cond INTERNAL_HIDDEN */
/* Room for the PASSWORD-ALGORITHMS value of a server: four algorithms without parameters. */
#define TURN_PASSWORD_ALGORITHMS_MAX_LEN 16U
/* Room for the SOFTWARE value of a request. */
#define TURN_SOFTWARE_MAX_LEN            96U
/* The value of CHANNEL-NUMBER (RFC 8656 section 18.1). */
#define TURN_CHANNEL_NUMBER_LEN          4U
/* The largest request: the header, SOFTWARE, the attributes of the method (REQUESTED-TRANSPORT,
 * LIFETIME, XOR-PEER-ADDRESS, or CHANNEL-NUMBER and XOR-PEER-ADDRESS, the largest with an IPv6
 * address of 20 bytes), USERNAME or USERHASH, REALM, NONCE, PASSWORD-ALGORITHMS,
 * PASSWORD-ALGORITHM, MESSAGE-INTEGRITY-SHA256 and FINGERPRINT.
 */
#define TURN_REQUEST_SIZE                                                                          \
	(STUN_HEADER_SIZE +                                                                        \
	 STUN_ATTR_SIZE(TURN_SOFTWARE_MAX_LEN) +                                                   \
	 STUN_ATTR_SIZE(TURN_CHANNEL_NUMBER_LEN) +                                                 \
	 STUN_ATTR_SIZE(STUN_ADDRESS_IPV6_LEN) +                                                   \
	 STUN_ATTR_SIZE(CONFIG_TURN_USERNAME_MAX_LEN) +                                            \
	 STUN_ATTR_SIZE(CONFIG_TURN_REALM_MAX_LEN) +                                               \
	 STUN_ATTR_SIZE(CONFIG_TURN_NONCE_MAX_LEN) +                                               \
	 STUN_ATTR_SIZE(TURN_PASSWORD_ALGORITHMS_MAX_LEN) +                                        \
	 STUN_ATTR_SIZE(STUN_PASSWORD_ALGORITHM_MIN_LEN) +                                         \
	 STUN_ATTR_SIZE(STUN_INTEGRITY_SHA256_MAX_LEN) +                                           \
	 STUN_ATTR_SIZE(STUN_FINGERPRINT_LEN))
/** @endcond */

/** State of an allocation. */
enum turn_allocation_state {
	/** Not started. */
	TURN_ALLOCATION_IDLE = 0,
	/** Request sent, no answer yet. */
	TURN_ALLOCATION_IN_FLIGHT,
	/**
	 * The server asked for credentials, or for the request again with its new
	 * nonce: turn_allocation_authenticate() goes on.
	 */
	TURN_ALLOCATION_CHALLENGED,
	/** The server holds the allocation: turn_allocation::relayed is valid. */
	TURN_ALLOCATION_ALLOCATED,
	/** The allocation has been deleted with turn_refresh_start(). */
	TURN_ALLOCATION_RELEASED,
	/** Failed: see turn_allocation::fail. */
	TURN_ALLOCATION_FAILED,
};

/** Why the last transaction of an allocation failed. */
enum turn_allocation_fail {
	/** It has not failed. */
	TURN_ALLOCATION_FAIL_NONE = 0,
	/** The server did not answer. */
	TURN_ALLOCATION_FAIL_TIMEOUT,
	/** The server answered with an error response; see turn_allocation::error_code. */
	TURN_ALLOCATION_FAIL_ERROR_RESPONSE,
	/**
	 * The server's response cannot be used: it has a comprehension-required
	 * attribute nobody understands, lacks an attribute it has to have, or its
	 * nonce announces password algorithms it does not list.
	 */
	TURN_ALLOCATION_FAIL_BAD_RESPONSE,
	/**
	 * The server does not accept the credentials. An allocation the server
	 * holds cannot be refreshed or deleted after that: the server keeps it
	 * until its lifetime runs out.
	 */
	TURN_ALLOCATION_FAIL_UNAUTHENTICATED,
	/**
	 * Every answer to the request failed the integrity check
	 * (@rfc{8489,section-9.2.5}) or was a 438 error that changes more than
	 * the nonce.
	 */
	TURN_ALLOCATION_FAIL_INTEGRITY,
	/**
	 * The relayed address is of a family this build has no stack for. The
	 * server holds the allocation: delete it with turn_refresh_start().
	 */
	TURN_ALLOCATION_FAIL_ADDRESS_FAMILY,
	/** The realm, the nonce or the password algorithms of the server do not fit. */
	TURN_ALLOCATION_FAIL_NO_ROOM,
	/** The server lists no password algorithm this build has. */
	TURN_ALLOCATION_FAIL_UNSUPPORTED,
};

/** A permission of an allocation for the IP address of a peer (@rfc{8656,section-9}). */
struct turn_permission {
	/**
	 * The peer, as given to turn_create_permission_start(); the permission is for its IP
	 * address, whatever the port. NET_AF_UNSPEC in an entry that holds no permission.
	 */
	struct net_sockaddr_storage peer;
	/**
	 * When the permission runs out, on the caller's millisecond clock: 300 seconds after the
	 * start of the CreatePermission transaction that installed or refreshed it.
	 */
	uint32_t expires_ms;
};

/** A channel binding of an allocation (@rfc{8656,section-12}). */
struct turn_channel {
	/**
	 * The peer the channel is bound to, address and port, as given to
	 * turn_channel_bind_start(). NET_AF_UNSPEC in an entry that holds no binding.
	 */
	struct net_sockaddr_storage peer;
	/**
	 * When the binding runs out, on the caller's millisecond clock: 600 seconds after the
	 * start of the ChannelBind transaction that made or refreshed it.
	 */
	uint32_t expires_ms;
};

/**
 * @brief An allocation on a TURN server
 *
 * Zero it before the first turn_allocate_start(). The members are for reading.
 *
 * The library keeps nothing of an allocation outside this structure, and it
 * keeps the key of the credentials in it, not the password.
 */
struct turn_allocation {
	/** State. */
	enum turn_allocation_state state;
	/**
	 * Why the last transaction failed: in @ref TURN_ALLOCATION_FAILED, and in
	 * @ref TURN_ALLOCATION_ALLOCATED after a CreatePermission or ChannelBind transaction
	 * that failed.
	 */
	enum turn_allocation_fail fail;
	/** Error code of the server's error response, 0 if it carried none. */
	uint16_t error_code;
	/** The relayed transport address, in @ref TURN_ALLOCATION_ALLOCATED. */
	struct net_sockaddr_storage relayed;
	/** The address the server sees this client at, in @ref TURN_ALLOCATION_ALLOCATED. */
	struct net_sockaddr_storage mapped;
	/** Seconds the server keeps the allocation for, counted from its last response. */
	uint32_t lifetime_s;
	/**
	 * When the allocation runs out, on the caller's millisecond clock, while it is in
	 * @ref TURN_ALLOCATION_ALLOCATED. That is turn_allocation::lifetime_s after the start of
	 * the Allocate or Refresh transaction that last succeeded, 2^31 - 1 milliseconds after it
	 * at most. The server keeps the allocation at least as long, unless a Refresh
	 * request that asked for less got no response: the time then stays as it was,
	 * while the server may have shortened or deleted the allocation.
	 */
	uint32_t expires_ms;
	/**
	 * Permissions of the allocation. The client counts one in force until its
	 * turn_permission::expires_ms; the server keeps it at least as long.
	 * None is in force once turn_allocation::expires_ms has passed.
	 */
	struct turn_permission permissions[CONFIG_TURN_MAX_PERMISSIONS];
	/**
	 * Channel bindings of the allocation: entry i is the channel of the number
	 * @ref TURN_CHANNEL_NUMBER_MIN + i. The client counts one in force until its
	 * turn_channel::expires_ms; an entry keeps its peer for 300 seconds more
	 * (@rfc{8656,section-12}).
	 */
	struct turn_channel channels[CONFIG_TURN_MAX_CHANNELS];

	/** @cond INTERNAL_HIDDEN */
	struct net_sockaddr_storage server;
	struct net_sockaddr_storage peer;
	struct stun_txn_timer timer;
	uint32_t start_ms;
	const char *software;
	uint8_t req[TURN_REQUEST_SIZE];
	size_t req_len;
	uint16_t method;
	uint16_t channel;
	uint32_t req_lifetime_s;
	uint8_t key[STUN_LONG_TERM_KEY_SHA256_LEN];
	size_t key_len;
	uint8_t user[CONFIG_TURN_USERNAME_MAX_LEN];
	size_t user_len;
	char realm[CONFIG_TURN_REALM_MAX_LEN + 1];
	uint8_t nonce[CONFIG_TURN_NONCE_MAX_LEN];
	size_t nonce_len;
	uint8_t algorithms[TURN_PASSWORD_ALGORITHMS_MAX_LEN];
	size_t algorithms_len;
	uint16_t algorithm;
	uint8_t stale_count;
	bool server_holds_allocation;
	bool anonymous;
	bool has_challenge;
	bool signed_request;
	bool integrity_failed;
	/** @endcond */
};

/**
 * @brief Start an Allocate transaction
 *
 * Builds an Allocate request for a UDP relayed address
 * (@rfc{8656,section-7.1}) without credentials, as the first request to a
 * server has to be (@rfc{8489,section-9.2.3.1}), and gives it to send. A
 * server that asks for credentials brings the allocation to
 * @ref TURN_ALLOCATION_CHALLENGED.
 *
 * @param[in,out] a Allocation, zeroed or one that is not in flight.
 * @param server Address of the TURN server.
 * @param txid Transaction id, cryptographically random (@rfc{8489,section-5}).
 * @param software SOFTWARE of the requests of this allocation, well-formed UTF-8
 *        (@rfc{3629,section-4}) of at most 96 bytes, or NULL for none. The string is not copied
 *        and has to stay as it is for as long as the allocation is used.
 * @param now_ms The caller's millisecond clock.
 * @param[out] step The first step: send the request.
 *
 * @retval 0 Success.
 * @retval -EINVAL NULL argument, a server address without a port or address, or a
 *         @p software that is longer than 96 bytes or is not well-formed UTF-8.
 * @retval -EAFNOSUPPORT The server address is of a family this build has no stack for.
 * @retval -EALREADY A request of the allocation is in flight.
 * @retval -EMSGSIZE The request does not fit.
 */
int turn_allocate_start(struct turn_allocation *a, const struct net_sockaddr *server,
			const uint8_t txid[STUN_TXID_SIZE], const char *software, uint32_t now_ms,
			struct stun_txn_step *step);

/**
 * @brief Send the challenged request again, with credentials
 *
 * Computes the key of the long-term credential for the realm of the server
 * and builds the request again with a new transaction id, the credentials and
 * the message integrity. The password algorithm of the key is SHA-256 if the
 * server lists SHA-256 and MD5 and this build has both (@rfc{8656,section-6}),
 * else the first algorithm of the server this build has, or MD5 if the server
 * lists none (@rfc{8489,section-9.2.5}). The password is not kept.
 *
 * After a 438 error the allocation has its key, and the request is signed with
 * it again if @p username and @p password are both NULL.
 *
 * @param[in,out] a Allocation in @ref TURN_ALLOCATION_CHALLENGED.
 * @param username User name, at most CONFIG_TURN_USERNAME_MAX_LEN bytes,
 *        already processed with the OpaqueString profile (@rfc{8265}), or NULL
 *        together with @p password after a 438 error.
 * @param password Password, processed the same way, or NULL together with
 *        @p username after a 438 error.
 * @param txid A new transaction id, cryptographically random.
 * @param now_ms The caller's millisecond clock.
 * @param[out] step The next step: send the request.
 *
 * @retval 0 Success.
 * @retval -EINVAL NULL argument, but for @p username and @p password NULL together
 *         after a 438 error, or a string that is not well-formed UTF-8 or is too long.
 * @retval -EPERM The allocation is not in @ref TURN_ALLOCATION_CHALLENGED.
 * @retval -EMSGSIZE The request does not fit.
 * @retval -EIO The cryptographic backend failed, or lacks the hash of the key.
 */
int turn_allocation_authenticate(struct turn_allocation *a, const char *username,
				 const char *password, const uint8_t txid[STUN_TXID_SIZE],
				 uint32_t now_ms, struct stun_txn_step *step);

/**
 * @brief Start a Refresh transaction
 *
 * Builds a Refresh request with the lifetime asked for and the credentials the
 * allocation was made with (@rfc{8656,section-8.1}). A lifetime of 0 deletes
 * the allocation and ends in @ref TURN_ALLOCATION_RELEASED; any other one ends
 * in @ref TURN_ALLOCATION_ALLOCATED with turn_allocation::lifetime_s set by
 * the server.
 *
 * @param[in,out] a Allocation in @ref TURN_ALLOCATION_ALLOCATED, or one that
 *        failed with @ref TURN_ALLOCATION_FAIL_ADDRESS_FAMILY.
 * @param lifetime_s Lifetime to ask for in seconds, 0 to delete the allocation.
 * @param txid A new transaction id, cryptographically random.
 * @param now_ms The caller's millisecond clock.
 * @param[out] step The first step: send the request.
 *
 * @retval 0 Success.
 * @retval -EINVAL NULL argument.
 * @retval -EALREADY A request of the allocation is in flight.
 * @retval -EPERM The server holds no allocation to refresh, the allocation is in
 *         @ref TURN_ALLOCATION_CHALLENGED, or its relayed address is not known and
 *         @p lifetime_s is not 0.
 * @retval -EMSGSIZE The request does not fit.
 * @retval -EIO The cryptographic backend failed.
 */
int turn_refresh_start(struct turn_allocation *a, uint32_t lifetime_s,
		       const uint8_t txid[STUN_TXID_SIZE], uint32_t now_ms,
		       struct stun_txn_step *step);

/**
 * @brief Start a CreatePermission transaction
 *
 * Builds a CreatePermission request for the IP address of a peer with the credentials the
 * allocation was made with (@rfc{8656,section-10.1}). On success the server relays between
 * the relayed address and that IP address, whatever the port, for 300 seconds
 * (@rfc{8656,section-9}), and turn_allocation::permissions holds the peer; a permission in
 * force is refreshed the same way. A 438 error brings the allocation to
 * @ref TURN_ALLOCATION_CHALLENGED, as with the other requests. Once the transaction has ended
 * the allocation is in @ref TURN_ALLOCATION_ALLOCATED whether it succeeded or failed, unless
 * the server answered that it holds no allocation: turn_allocation_next_step() tells which.
 *
 * @param[in,out] a Allocation in @ref TURN_ALLOCATION_ALLOCATED.
 * @param peer Address of the peer, of the family of turn_allocation::relayed
 *        (@rfc{8656,section-10.1}). Its port goes into the request; the server ignores it.
 * @param txid A new transaction id, cryptographically random.
 * @param now_ms The caller's millisecond clock.
 * @param[out] step The first step: send the request.
 *
 * @retval 0 Success.
 * @retval -EINVAL NULL argument, or @p peer is not of the family of the relayed address.
 * @retval -EALREADY A request of the allocation is in flight.
 * @retval -EPERM The allocation is not in @ref TURN_ALLOCATION_ALLOCATED.
 * @retval -ENOSPC Every entry of turn_allocation::permissions holds a permission in force for
 *         another IP address.
 * @retval -EMSGSIZE The request does not fit.
 * @retval -EIO The cryptographic backend failed.
 */
int turn_create_permission_start(struct turn_allocation *a, const struct net_sockaddr *peer,
				 const uint8_t txid[STUN_TXID_SIZE], uint32_t now_ms,
				 struct stun_txn_step *step);

/**
 * @brief Start a ChannelBind transaction
 *
 * Builds a ChannelBind request that binds a channel to the address and port of a peer, with
 * the credentials the allocation was made with (@rfc{8656,section-12.1}). The client takes the
 * number of the channel: the one of the entry of turn_allocation::channels that holds the peer,
 * else of an empty one. On success the binding lasts 600 seconds, and the permission for the IP
 * address of the peer is installed or refreshed as by turn_create_permission_start(); a binding
 * is refreshed the same way. The transaction ends as a CreatePermission transaction does.
 *
 * An entry keeps its peer for 300 seconds after its binding has run out, and no other peer
 * gets its channel in that time (@rfc{8656,section-12}); both times count from the start of
 * the transaction. A transaction that the server does not answer leaves the entries as they
 * were, although the server may have made or refreshed the binding: a 400 error to a later
 * ChannelBind request says that the two no longer agree, and the allocation is best deleted
 * and made again (@rfc{8656,section-12.3}).
 *
 * @param[in,out] a Allocation in @ref TURN_ALLOCATION_ALLOCATED.
 * @param peer Address and port of the peer, of the family of turn_allocation::relayed
 *        (@rfc{8656,section-12.1}).
 * @param txid A new transaction id, cryptographically random.
 * @param now_ms The caller's millisecond clock.
 * @param[out] step The first step: send the request.
 *
 * @retval 0 Success.
 * @retval -EINVAL NULL argument, or @p peer is not of the family of the relayed address.
 * @retval -EALREADY A request of the allocation is in flight.
 * @retval -EPERM The allocation is not in @ref TURN_ALLOCATION_ALLOCATED.
 * @retval -ENOSPC Every entry of turn_allocation::channels holds another peer, or every entry
 *         of turn_allocation::permissions holds a permission in force for another IP address.
 * @retval -EMSGSIZE The request does not fit.
 * @retval -EIO The cryptographic backend failed.
 */
int turn_channel_bind_start(struct turn_allocation *a, const struct net_sockaddr *peer,
			    const uint8_t txid[STUN_TXID_SIZE], uint32_t now_ms,
			    struct stun_txn_step *step);

/**
 * @brief Get the next step of the transaction in flight
 *
 * Call it after sending what a step asked for, and when the time a
 * @ref STUN_TXN_WAIT step named has come. The step is @ref STUN_TXN_SEND to
 * send the request again, or @ref STUN_TXN_WAIT. Once the transaction has
 * ended it is @ref STUN_TXN_FAILED if turn_allocation::fail tells why it
 * failed, and @ref STUN_TXN_DONE otherwise. A request that got no answer in the
 * schedule of @rfc{8489,section-6.2.1} fails in this call.
 *
 * @param[in,out] a Allocation.
 * @param now_ms The caller's millisecond clock.
 * @param[out] step What to do: send the request again, wait, or stop because
 *        the transaction has ended.
 *
 * @retval 0 Success.
 * @retval -EINVAL NULL argument.
 * @retval -EPERM No transaction has been started.
 * @retval -EACCES The allocation is in the @ref TURN_ALLOCATION_CHALLENGED
 *         state: call turn_allocation_authenticate().
 */
int turn_allocation_next_step(struct turn_allocation *a, uint32_t now_ms,
			      struct stun_txn_step *step);

/**
 * @brief Give a received datagram to the transaction in flight
 *
 * Takes the response of the server to the request in flight. A response to a
 * request that carried credentials is taken only if it passes the integrity
 * check with their key; one that does not is dropped and the transaction goes
 * on (@rfc{8489,section-9.2.5}). So is a 438 error to such a request that has
 * another realm, another password algorithm or another user name anonymity
 * than the challenge the credentials answered.
 *
 * @param[in,out] a Allocation.
 * @param from Where the datagram came from.
 * @param buf Datagram.
 * @param len Its length.
 *
 * @retval 0 The datagram was the response; turn_allocation::state and turn_allocation::fail
 *         tell the outcome.
 * @retval -EINVAL NULL argument.
 * @retval -EALREADY No transaction is in flight.
 * @retval -ENOENT Not a response to the request in flight.
 * @retval -EACCES Not from the server.
 * @retval -EBADMSG Malformed, it failed the FINGERPRINT or the integrity check, its
 *         nonce announces password algorithms it does not list, or it is a 438 error
 *         that changes more than the nonce.
 */
int turn_allocation_on_datagram(struct turn_allocation *a, const struct net_sockaddr *from,
				const uint8_t *buf, size_t len);

/**
 * @brief Build a Send indication
 *
 * Writes into @p buf a Send indication that asks the server to relay @p data from the relayed
 * address to @p peer (@rfc{8656,section-11.1}): XOR-PEER-ADDRESS, DATA and FINGERPRINT. An
 * indication is not answered and not sent again. It can be built in any state of the
 * allocation, a transaction in flight included.
 *
 * @param a Allocation with a permission in force for the IP address of @p peer.
 * @param peer Address and port of the peer.
 * @param data Data; may be NULL if @p data_len is 0.
 * @param data_len Its length.
 * @param txid A new transaction id, cryptographically random (@rfc{8489,section-5}).
 * @param now_ms The caller's millisecond clock.
 * @param[out] buf Buffer for the indication.
 * @param buf_size Its size.
 *
 * @return The length of the indication in bytes.
 * @retval -EINVAL NULL argument, @p data is NULL while @p data_len is not 0, or @p data_len is
 *         over 65535.
 * @retval -EPERM No permission in force for the IP address of @p peer
 *         (@rfc{8656,section-11.1}).
 * @retval -EMSGSIZE The indication does not fit into @p buf, or its attributes take more than
 *         the 65535 bytes the Length of a STUN header counts (@rfc{8489,section-5}).
 */
int turn_send_build(const struct turn_allocation *a, const struct net_sockaddr *peer,
		    const uint8_t *data, size_t data_len, const uint8_t txid[STUN_TXID_SIZE],
		    uint32_t now_ms, uint8_t *buf, size_t buf_size);

/**
 * @brief Read the data of a Data indication
 *
 * Takes a Data indication of the server: data a peer sent to the relayed address
 * (@rfc{8656,section-11.4}). The indication is not authenticated. Data from an IP address
 * without a permission in force is refused, and so is data that arrives before the
 * CreatePermission transaction of its peer has succeeded.
 *
 * Give each datagram from the server to this function before turn_allocation_on_datagram(),
 * and one it returns -ENOENT for to that function, which returns -EALREADY whenever no
 * transaction is in flight, whatever the datagram.
 *
 * @param a Allocation.
 * @param from Where the datagram came from.
 * @param buf Datagram.
 * @param len Its length.
 * @param now_ms The caller's millisecond clock.
 * @param[out] peer Address and port of the peer that sent the data, set on success.
 * @param[out] data The data, inside @p buf, set on success.
 * @param[out] data_len Its length, possibly 0, set on success.
 *
 * @retval 0 Success.
 * @retval -EINVAL NULL argument.
 * @retval -ENOENT Not a Data indication.
 * @retval -EACCES Not from the server.
 * @retval -EBADMSG Malformed, it failed the FINGERPRINT check, it has a comprehension-required
 *         attribute nobody understands (@rfc{8489,section-6.3.2}), or it lacks a valid
 *         XOR-PEER-ADDRESS or DATA; an indication that reports an ICMP packet instead of data
 *         is one of these.
 * @retval -EPERM No permission in force for the IP address of the peer.
 */
int turn_data_parse(const struct turn_allocation *a, const struct net_sockaddr *from,
		    const uint8_t *buf, size_t len, uint32_t now_ms,
		    struct net_sockaddr_storage *peer, const uint8_t **data, size_t *data_len);

/**
 * @brief Build a ChannelData message
 *
 * Writes into @p buf a ChannelData message that asks the server to relay @p data from the
 * relayed address to @p peer (@rfc{8656,section-12.5}): the header and the data, without
 * padding. It is not answered and not sent again. It can be built in any state of the
 * allocation, a transaction in flight included.
 *
 * @param a Allocation with a channel binding in force for @p peer.
 * @param peer Address and port of the peer.
 * @param data Data; may be NULL if @p data_len is 0.
 * @param data_len Its length.
 * @param now_ms The caller's millisecond clock.
 * @param[out] buf Buffer for the message.
 * @param buf_size Its size.
 *
 * @return The length of the message in bytes: @ref TURN_CHANNEL_DATA_HEADER_SIZE and
 *         @p data_len.
 * @retval -EINVAL NULL argument, @p data is NULL while @p data_len is not 0, or @p data_len is
 *         over 65535.
 * @retval -EPERM No channel binding in force for @p peer, or no permission in force for its IP
 *         address.
 * @retval -EMSGSIZE The message does not fit into @p buf.
 */
int turn_channel_data_build(const struct turn_allocation *a, const struct net_sockaddr *peer,
			    const uint8_t *data, size_t data_len, uint32_t now_ms, uint8_t *buf,
			    size_t buf_size);

/**
 * @brief Read the data of a ChannelData message
 *
 * Takes a ChannelData message of the server: data the peer of a channel sent to the relayed
 * address (@rfc{8656,section-12.6}). The message is not authenticated. Data on a channel
 * without a binding in force is refused, and so is data that arrives before the ChannelBind
 * transaction of its channel has succeeded.
 *
 * A datagram this function returns -ENOENT for goes to turn_data_parse().
 *
 * @param a Allocation.
 * @param from Where the datagram came from.
 * @param buf Datagram.
 * @param len Its length.
 * @param now_ms The caller's millisecond clock.
 * @param[out] peer Address and port of the peer the channel is bound to, set on success.
 * @param[out] data The data, inside @p buf, set on success.
 * @param[out] data_len Its length, possibly 0, set on success.
 *
 * @retval 0 Success.
 * @retval -EINVAL NULL argument.
 * @retval -ENOENT Not a ChannelData message: its first byte is not one of a channel number.
 * @retval -EACCES Not from the server.
 * @retval -EBADMSG Shorter than its header and the length of the data the header gives.
 * @retval -EPERM No channel binding in force for the channel, or no permission in force for the
 *         IP address of its peer.
 */
int turn_channel_data_parse(const struct turn_allocation *a, const struct net_sockaddr *from,
			    const uint8_t *buf, size_t len, uint32_t now_ms,
			    struct net_sockaddr_storage *peer, const uint8_t **data,
			    size_t *data_len);

#ifdef __cplusplus
}
#endif

/**
 * @}
 */

#endif /* ZEPHYR_INCLUDE_NET_TURN_H_ */
