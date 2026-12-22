/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-FileCopyrightText: Copyright (c) 2026 Kirill Shypachov
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief STUN (Session Traversal Utilities for NAT, @rfc{8489}) message codec
 * @ingroup stun
 */

#ifndef ZEPHYR_INCLUDE_NET_STUN_H_
#define ZEPHYR_INCLUDE_NET_STUN_H_

/**
 * @brief Message codec for STUN (@rfc{8489}) with the attributes of ICE (@rfc{8445})
 * @defgroup stun STUN (Session Traversal Utilities for NAT)
 * @since 4.6
 * @version 0.1.0
 * @ingroup networking
 *
 * Parsing and building of STUN messages as @rfc{8489} defines them, with the
 * attributes of ICE (@rfc{8445}). The library does no I/O and keeps no state:
 * every function works on buffers of the caller. Message integrity is computed
 * through the PSA Crypto API, which the library initialises itself.
 * @{
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/net/net_ip.h>
#include <zephyr/sys/util.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Magic cookie, the second 32-bit word of every message (@rfc{8489,section-5}). */
#define STUN_MAGIC_COOKIE 0x2112A442UL
/** Size of the message header. */
#define STUN_HEADER_SIZE  20U
/** Size of the transaction id. */
#define STUN_TXID_SIZE    12U

/** Length of the MESSAGE-INTEGRITY value, an HMAC-SHA1. */
#define STUN_INTEGRITY_LEN            20U
/** Shortest MESSAGE-INTEGRITY-SHA256 value a STUN Usage may allow (@rfc{8489,section-14.6}). */
#define STUN_INTEGRITY_SHA256_MIN_LEN 16U
/** Length of a MESSAGE-INTEGRITY-SHA256 value that is not truncated. */
#define STUN_INTEGRITY_SHA256_MAX_LEN 32U
/** Length of the key of a long-term credential, an MD5 hash. */
#define STUN_LONG_TERM_KEY_LEN        16U
/** Length of the key of a long-term credential with the SHA-256 password algorithm. */
#define STUN_LONG_TERM_KEY_SHA256_LEN 32U
/** Length of USERHASH, a SHA-256 hash (@rfc{8489,section-14.4}). */
#define STUN_USERHASH_LEN             32U

/** Length of the FINGERPRINT value, a CRC-32 (@rfc{8489,section-14.7}). */
#define STUN_FINGERPRINT_LEN            4U
/** Length of the value of an address attribute with an IPv4 address (@rfc{8489,section-14.1}). */
#define STUN_ADDRESS_IPV4_LEN           8U
/** Length of the value of an address attribute with an IPv6 address (@rfc{8489,section-14.1}). */
#define STUN_ADDRESS_IPV6_LEN           20U
/**
 * Length of a PASSWORD-ALGORITHM value, and of an entry of PASSWORD-ALGORITHMS, for an
 * algorithm without parameters (@rfc{8489,section-14.11}, @rfc{8489,section-14.12}).
 */
#define STUN_PASSWORD_ALGORITHM_MIN_LEN 4U

/**
 * Longest USERNAME, SOFTWARE, REALM, NONCE or ERROR-CODE reason phrase the
 * parser accepts, in bytes (@rfc{8489,section-14.3}, @rfc{8489,section-14.8}).
 */
#define STUN_TEXT_MAX_LEN     763U
/** Longest USERNAME the builder sends, in bytes (@rfc{8489,section-14.3}). */
#define STUN_USERNAME_MAX_LEN 508U
/**
 * Longest SOFTWARE and ERROR-CODE reason phrase the builder sends, in UTF-8
 * characters (@rfc{8489,section-14.8}, @rfc{8489,section-14.14}).
 */
#define STUN_TEXT_MAX_CHARS   127U

/**
 * @brief Size an attribute takes in a message
 *
 * Its 4-byte header and its value padded to a multiple of 4 bytes
 * (@rfc{8489,section-14}).
 *
 * @param value_len Length of the value in bytes.
 */
#define STUN_ATTR_SIZE(value_len) (4U + ROUND_UP(value_len, 4U))

/**
 * @name Message types
 * @{
 */
/** Binding request. */
#define STUN_BINDING_REQUEST          0x0001U
/** Binding success response. */
#define STUN_BINDING_SUCCESS_RESPONSE 0x0101U
/** Binding error response. */
#define STUN_BINDING_ERROR_RESPONSE   0x0111U
/** @} */

/** Binding method (@rfc{8489,section-18.2}). */
#define STUN_METHOD_BINDING 0x001U

/** Message classes (@rfc{8489,section-5}). */
enum stun_class {
	/** Request. */
	STUN_CLASS_REQUEST = 0,
	/** Indication. */
	STUN_CLASS_INDICATION = 1,
	/** Success response. */
	STUN_CLASS_SUCCESS = 2,
	/** Error response. */
	STUN_CLASS_ERROR = 3,
};

/**
 * @name Attribute types the codec understands
 *
 * @rfc{8489,section-18.3} and @rfc{8445,section-20.1}.
 * @{
 */
/** MAPPED-ADDRESS. */
#define STUN_ATTR_MAPPED_ADDRESS           0x0001U
/** USERNAME. */
#define STUN_ATTR_USERNAME                 0x0006U
/** MESSAGE-INTEGRITY. */
#define STUN_ATTR_MESSAGE_INTEGRITY        0x0008U
/** ERROR-CODE. */
#define STUN_ATTR_ERROR_CODE               0x0009U
/** UNKNOWN-ATTRIBUTES. */
#define STUN_ATTR_UNKNOWN_ATTRIBUTES       0x000AU
/** REALM. */
#define STUN_ATTR_REALM                    0x0014U
/** NONCE. */
#define STUN_ATTR_NONCE                    0x0015U
/** MESSAGE-INTEGRITY-SHA256. */
#define STUN_ATTR_MESSAGE_INTEGRITY_SHA256 0x001CU
/** XOR-MAPPED-ADDRESS. */
#define STUN_ATTR_XOR_MAPPED_ADDRESS       0x0020U
/** PRIORITY (ICE). */
#define STUN_ATTR_PRIORITY                 0x0024U
/** USE-CANDIDATE (ICE). */
#define STUN_ATTR_USE_CANDIDATE            0x0025U
/** SOFTWARE. */
#define STUN_ATTR_SOFTWARE                 0x8022U
/** FINGERPRINT. */
#define STUN_ATTR_FINGERPRINT              0x8028U
/** ICE-CONTROLLED (ICE). */
#define STUN_ATTR_ICE_CONTROLLED           0x8029U
/** ICE-CONTROLLING (ICE). */
#define STUN_ATTR_ICE_CONTROLLING          0x802AU
/** @} */

/**
 * @name Long-term credential mechanism
 *
 * Attribute types (@rfc{8489,section-18.3}) and password algorithms
 * (@rfc{8489,section-18.5}) of the long-term credential mechanism
 * (@rfc{8489,section-9.2}). The codec does not process these attributes: a
 * caller that does lists PASSWORD-ALGORITHM and USERHASH, which are
 * comprehension-required, in the known types of stun_unknown_attrs().
 * @{
 */
/** PASSWORD-ALGORITHM. */
#define STUN_ATTR_PASSWORD_ALGORITHM   0x001DU
/** USERHASH. */
#define STUN_ATTR_USERHASH             0x001EU
/** PASSWORD-ALGORITHMS. */
#define STUN_ATTR_PASSWORD_ALGORITHMS  0x8002U
/** MD5 password algorithm. */
#define STUN_PASSWORD_ALGORITHM_MD5    0x0001U
/** SHA-256 password algorithm. */
#define STUN_PASSWORD_ALGORITHM_SHA256 0x0002U
/** @} */

/**
 * @name Error codes
 *
 * @rfc{8489,section-14.8}; Role Conflict is of @rfc{8445,section-7.3.1.1}.
 * @{
 */
/** Bad Request. */
#define STUN_ERROR_BAD_REQUEST     400U
/** Unauthenticated. */
#define STUN_ERROR_UNAUTHENTICATED 401U
/** Unknown Attribute. */
#define STUN_ERROR_UNKNOWN_ATTRIBUTE 420U
/** Stale Nonce. */
#define STUN_ERROR_STALE_NONCE     438U
/** Role Conflict. */
#define STUN_ERROR_ROLE_CONFLICT   487U
/** @} */

/**
 * @brief A parsed message
 *
 * The header fields and what the parser found of the attributes it
 * understands. Offsets and pointers refer to the buffer that was parsed, which
 * has to stay as it is for as long as the structure is used: the functions that
 * take the structure read the message from that buffer. After a failed
 * stun_parse() the structure holds no message, and they return -EINVAL.
 */
struct stun_msg {
	/** Message type: method and class. */
	uint16_t type;
	/** Header Length field: the size of the attributes. */
	uint16_t length;
	/** Transaction id. */
	uint8_t txid[STUN_TXID_SIZE];

	/**
	 * USERNAME value as received: not terminated and not validated, the
	 * parser checks its length, not its encoding; NULL if absent.
	 */
	const uint8_t *username;
	/** Length of the USERNAME value. */
	uint16_t username_len;

	/** MESSAGE-INTEGRITY is present. */
	bool has_integrity;

	/** MESSAGE-INTEGRITY-SHA256 is present. */
	bool has_integrity_sha256;

	/** FINGERPRINT is present. */
	bool has_fingerprint;

	/** PRIORITY is present. */
	bool has_priority;
	/** PRIORITY value. */
	uint32_t priority;

	/** USE-CANDIDATE is present. */
	bool has_use_candidate;

	/** ERROR-CODE is present. */
	bool has_error_code;
	/** Error code: class * 100 + number, 300 to 699. The reason phrase is not kept. */
	uint16_t error_code;

	/** ICE-CONTROLLING is present. */
	bool has_ice_controlling;
	/** ICE-CONTROLLED is present. */
	bool has_ice_controlled;
	/** Tie-breaker of whichever role attribute is present. */
	uint64_t ice_tiebreaker;

	/** @cond INTERNAL_HIDDEN */
	/** The parsed datagram; NULL after a failed stun_parse(). */
	const uint8_t *buf;
	/** Its length. */
	size_t len;
	/** Offset of the MESSAGE-INTEGRITY attribute. */
	size_t integrity_off;
	/** Offset of the MESSAGE-INTEGRITY-SHA256 attribute. */
	size_t integrity_sha256_off;
	/** Length of the MESSAGE-INTEGRITY-SHA256 value, 16 to 32. */
	uint16_t integrity_sha256_len;
	/** Offset of the FINGERPRINT attribute. */
	size_t fingerprint_off;
	/**
	 * Where the reported attributes end: the offset of the first
	 * MESSAGE-INTEGRITY or MESSAGE-INTEGRITY-SHA256, else the end of the
	 * message. What follows is not covered by the integrity check and is
	 * ignored, except FINGERPRINT and a MESSAGE-INTEGRITY-SHA256 that comes
	 * after MESSAGE-INTEGRITY (@rfc{8489,section-9}). A MESSAGE-INTEGRITY placed after
	 * MESSAGE-INTEGRITY-SHA256 is out of order and ignored like the rest.
	 */
	size_t attrs_end;
	/** @endcond */
};

/**
 * @brief Check that a datagram starts with a valid STUN header
 *
 * Applies the header checks of @rfc{8489,section-6.3} that need no state: at
 * least a header long, the two top bits zero, the magic cookie, and a Length
 * that is a multiple of 4 and accounts for the whole datagram. Meant for
 * telling STUN from other protocols on a shared port. The attributes are not
 * looked at: stun_parse() applies the same checks first and may still refuse
 * the message.
 *
 * @param buf Datagram; NULL has no valid header.
 * @param len Its length.
 *
 * @return true if the datagram has a valid STUN header.
 */
bool stun_has_valid_header(const uint8_t *buf, size_t len);

/**
 * @brief Check that a datagram is a response to a request
 *
 * True if @p buf has a valid STUN header (see stun_has_valid_header()) and is
 * a success or error response with the method and the transaction id of
 * @p req, which has a valid header and is a request. The attributes are not
 * parsed and the sender is not looked at.
 *
 * @param req The request as it was sent; NULL is no request.
 * @param req_len Length of the request message.
 * @param buf Datagram; NULL is no response.
 * @param len Its length.
 *
 * @return true if @p buf is a response to @p req.
 */
bool stun_is_response(const uint8_t *req, size_t req_len, const uint8_t *buf, size_t len);

/**
 * @brief Parse one datagram
 *
 * The parser applies these rules, from @rfc{8489} and, for ICE, @rfc{8445};
 * where an RFC leaves the choice open, it takes the stricter one:
 * - the message fills the datagram: Length is a multiple of 4 and equals
 *   @p len - 20 (@rfc{8489,section-5}, @rfc{8489,section-6.3});
 * - of each attribute type only the first occurrence is processed, later ones
 *   are skipped unexamined (@rfc{8489,section-14});
 * - attributes after MESSAGE-INTEGRITY are ignored, except
 *   MESSAGE-INTEGRITY-SHA256 and FINGERPRINT; without MESSAGE-INTEGRITY ahead of
 *   it, the boundary is MESSAGE-INTEGRITY-SHA256, and a MESSAGE-INTEGRITY after
 *   it is ignored like the rest (@rfc{8489,section-9});
 * - FINGERPRINT is the last attribute (@rfc{8489,section-14.7});
 * - an attribute the codec understands must be well-formed, or the whole
 *   message is malformed: it has the lengths and values the RFCs fix and at most
 *   @ref STUN_TEXT_MAX_LEN bytes of text, whose encoding is not checked;
 * - an address attribute of a family other than IPv4 and IPv6 is not judged:
 *   the getter reports it (@rfc{8489,section-6.3.3});
 * - ICE-CONTROLLING and ICE-CONTROLLED together are malformed: an agent sends
 *   the attribute of its one role (@rfc{8445,section-7.1.3}), never both.
 *
 * Attributes the codec does not understand are skipped; stun_unknown_attrs()
 * reports the comprehension-required ones.
 *
 * @param buf Datagram.
 * @param len Its length.
 * @param[out] out Result. On error it holds no message: the functions that take it
 *                 return -EINVAL, and the values of its fields are undefined.
 *
 * @retval 0 Success.
 * @retval -EINVAL NULL argument, or not STUN at all: shorter than a header,
 *         top bits set, wrong magic cookie.
 * @retval -EBADMSG Malformed message.
 */
int stun_parse(const uint8_t *buf, size_t len, struct stun_msg *out);

/**
 * @brief Compose a message type
 *
 * @param method Method, 12 bits.
 * @param msg_class Message class: request, indication, success or error response.
 *
 * @return The 14-bit message type (@rfc{8489,section-5}).
 */
uint16_t stun_msg_type_compose(uint16_t method, enum stun_class msg_class);

/**
 * @brief Get the method of a message type
 *
 * @param type Message type.
 *
 * @return The method.
 */
uint16_t stun_msg_type_get_method(uint16_t type);

/**
 * @brief Get the class of a message type
 *
 * @param type Message type.
 *
 * @return The class.
 */
enum stun_class stun_msg_type_get_class(uint16_t type);

/**
 * @brief Find an attribute by type
 *
 * Returns the first attribute of the type that stands ahead of the integrity
 * boundary (see stun_parse()): later occurrences, and anything after
 * the boundary, are ignored as the parser ignores them. MESSAGE-INTEGRITY,
 * MESSAGE-INTEGRITY-SHA256 and FINGERPRINT are found where the parser recorded
 * them. Meant for the attributes stun_msg does not carry; the value of a type
 * the codec does not know is not checked, only that it lies inside the message.
 *
 * @param msg Result of stun_parse().
 * @param attr_type Attribute type.
 * @param[out] value Receives a pointer to the value, inside the parsed buffer; written
 *              only on success.
 * @param[out] value_len Receives the length of the value, without padding; written
 *                  only on success.
 *
 * @retval 0 Success.
 * @retval -ENOENT No attribute of the type ahead of the integrity boundary.
 * @retval -EINVAL NULL argument, @p msg holds no message, or the attribute runs past
 *                 the end of the message because the buffer changed after stun_parse().
 */
int stun_find_attr(const struct stun_msg *msg, uint16_t attr_type, const uint8_t **value,
		   uint16_t *value_len);

/**
 * @brief List the comprehension-required attributes nobody understands
 *
 * Lists every attribute of the parsed message that must be understood
 * (comprehension-required, a type of 0x0000 to 0x7FFF) and that neither the
 * codec understands (MAPPED-ADDRESS, USERNAME, MESSAGE-INTEGRITY, ERROR-CODE,
 * UNKNOWN-ATTRIBUTES, REALM, NONCE, MESSAGE-INTEGRITY-SHA256,
 * XOR-MAPPED-ADDRESS, PRIORITY, USE-CANDIDATE) nor the caller, who lists the
 * further types it handles in @p known.
 *
 * If the list is not empty, the message cannot be processed
 * (@rfc{8489,section-6.3}): a request is answered with 420 (Unknown Attribute)
 * and UNKNOWN-ATTRIBUTES, any other message is discarded.
 *
 * @param msg Result of stun_parse().
 * @param known Further attribute types the caller understands; may be NULL if
 *        @p n_known is 0.
 * @param n_known Number of entries in @p known.
 * @param[out] out Receives the types, in order of appearance, each once; may be
 *        NULL if @p cap is 0.
 * @param cap Room in @p out. An unknown attribute is compared with up to @p cap
 *        collected types, and every attribute with the @p n_known types in @p known,
 *        so the work grows with both.
 *
 * @return The number of types written to @p out, or @p cap + 1 if there are more
 *         than fit: @p out then holds the first @p cap of them.
 * @retval -EINVAL NULL @p msg, @p msg holds no message, or a NULL list with a
 *         non-zero count.
 */
int stun_unknown_attrs(const struct stun_msg *msg, const uint16_t *known, size_t n_known,
		       uint16_t *out, size_t cap);

/**
 * @brief Verify MESSAGE-INTEGRITY
 *
 * Recomputes the HMAC-SHA1 of @rfc{8489,section-14.5} and compares it in constant time.
 * The key is the password for short-term credentials.
 *
 * @param msg Result of stun_parse().
 * @param key Key. For short-term credentials, the password processed with the
 *        OpaqueString profile (@rfc{8265}); ICE passwords are ASCII and need no
 *        processing.
 * @param key_len Its length, not 0.
 *
 * @retval 0 The message is authentic.
 * @retval -ENOENT No MESSAGE-INTEGRITY attribute.
 * @retval -EBADMSG The value does not match.
 * @retval -EINVAL NULL argument, empty key, or @p msg holds no message.
 * @retval -EIO The cryptographic backend failed.
 */
int stun_verify_integrity(const struct stun_msg *msg, const uint8_t *key, size_t key_len);

/**
 * @brief Verify MESSAGE-INTEGRITY-SHA256
 *
 * Recomputes the HMAC-SHA256 of @rfc{8489,section-14.6} and compares it in constant
 * time. The value has to be the full 32 bytes unless the STUN Usage allows
 * truncation, which the caller states with @p min_len.
 *
 * @param msg Result of stun_parse().
 * @param key Key. For short-term credentials, the password processed with the
 *        OpaqueString profile (@rfc{8265}); ICE passwords are ASCII and need no
 *        processing.
 * @param key_len Its length, not 0.
 * @param min_len Shortest value to accept: 32, or a multiple of 4 not below 16.
 *
 * @retval 0 The message is authentic.
 * @retval -ENOENT No MESSAGE-INTEGRITY-SHA256 attribute.
 * @retval -EBADMSG The value does not match, or is shorter than @p min_len.
 * @retval -EINVAL NULL argument, empty key, @p min_len out of range, or @p msg holds
 *                 no message.
 * @retval -EIO The cryptographic backend failed.
 */
int stun_verify_integrity_sha256(const struct stun_msg *msg, const uint8_t *key, size_t key_len,
				 size_t min_len);

/**
 * @brief Compute the key of a long-term credential
 *
 * The key is MD5(username ":" realm ":" password) (@rfc{8489,section-9.2.2}), the
 * one a server uses unless it names another password algorithm. It is the key of
 * stun_add_integrity(), stun_add_integrity_sha256(), stun_finish() and the
 * functions that verify. Takes @kconfig{CONFIG_PSA_WANT_ALG_MD5}.
 *
 * @param username User name, at most @ref STUN_USERNAME_MAX_LEN bytes, already
 *        processed with the OpaqueString profile (@rfc{8265}).
 * @param realm Realm the server gave in REALM, at most @ref STUN_TEXT_MAX_LEN
 *        bytes, processed the same way.
 * @param password Password, processed the same way.
 * @param[out] key The key.
 *
 * @retval 0 Success.
 * @retval -EINVAL NULL argument, or a string that is not well-formed UTF-8
 *         (@rfc{3629,section-4}) or is longer than its limit.
 * @retval -EIO The cryptographic backend failed, or has no MD5.
 */
int stun_long_term_key(const char *username, const char *realm, const char *password,
		       uint8_t key[STUN_LONG_TERM_KEY_LEN]);

/**
 * @brief Compute the key of a long-term credential with the SHA-256 password algorithm
 *
 * The key is SHA-256(username ":" realm ":" password) (@rfc{8489,section-18.5.1.2}),
 * the one to use when the server and the client agree on that algorithm with
 * PASSWORD-ALGORITHMS and PASSWORD-ALGORITHM (@rfc{8489,section-9.2}). It is used
 * as the key of stun_long_term_key() is.
 *
 * @param username User name, at most @ref STUN_USERNAME_MAX_LEN bytes, already
 *        processed with the OpaqueString profile (@rfc{8265}).
 * @param realm Realm the server gave in REALM, at most @ref STUN_TEXT_MAX_LEN
 *        bytes, processed the same way.
 * @param password Password, processed the same way.
 * @param[out] key The key.
 *
 * @retval 0 Success.
 * @retval -EINVAL NULL argument, or a string that is not well-formed UTF-8
 *         (@rfc{3629,section-4}) or is longer than its limit.
 * @retval -EIO The cryptographic backend failed, or has no SHA-256.
 */
int stun_long_term_key_sha256(const char *username, const char *realm, const char *password,
			      uint8_t key[STUN_LONG_TERM_KEY_SHA256_LEN]);

/**
 * @brief Compute USERHASH
 *
 * USERHASH is SHA-256(username ":" realm) (@rfc{8489,section-14.4}), sent in
 * place of USERNAME to a server whose nonce announces user name anonymity
 * (@rfc{8489,section-9.2}). Takes @kconfig{CONFIG_PSA_WANT_ALG_SHA_256}.
 *
 * @param username User name, at most @ref STUN_USERNAME_MAX_LEN bytes, already
 *        processed with the OpaqueString profile (@rfc{8265}).
 * @param realm Realm the server gave in REALM, at most @ref STUN_TEXT_MAX_LEN
 *        bytes, processed the same way.
 * @param[out] userhash The USERHASH value.
 *
 * @retval 0 Success.
 * @retval -EINVAL NULL argument, or a string that is not well-formed UTF-8
 *         (@rfc{3629,section-4}) or is longer than its limit.
 * @retval -EIO The cryptographic backend failed, or has no SHA-256.
 */
int stun_userhash(const char *username, const char *realm, uint8_t userhash[STUN_USERHASH_LEN]);

/**
 * @brief Verify FINGERPRINT
 *
 * Recomputes the CRC-32 of the message ahead of FINGERPRINT, XORs it with
 * 0x5354554E ("STUN" in ASCII) and compares the result with the value of the
 * attribute (@rfc{8489,section-14.7}). This is no authentication, as there is no
 * key: it tells STUN from other protocols on a shared port and catches a damaged
 * message.
 *
 * @param msg Result of stun_parse().
 *
 * @retval 0 The fingerprint is correct.
 * @retval -ENOENT No FINGERPRINT attribute.
 * @retval -EBADMSG The CRC-32 does not match: the message is damaged or not STUN.
 * @retval -EINVAL NULL @p msg, or @p msg holds no message.
 */
int stun_verify_fingerprint(const struct stun_msg *msg);

/**
 * @brief Decode an attribute in the XOR-MAPPED-ADDRESS format
 *
 * For XOR-MAPPED-ADDRESS itself use stun_get_xor_mapped_address(); this is for
 * the attributes of STUN extensions that share its format.
 *
 * @param msg Result of stun_parse().
 * @param attr_type Attribute type.
 * @param[out] addr Caller-allocated output address with space for a full
 *                  struct net_sockaddr, regardless of the address family.
 *                  Use struct net_sockaddr or struct net_sockaddr_storage.
 *                  Do not pass a smaller family-specific address structure.
 *
 * @retval 0 Success.
 * @retval -ENOENT No such attribute.
 * @retval -EBADMSG The attribute is malformed.
 * @retval -EAFNOSUPPORT A family other than IPv4 and IPv6, or an IPv6 address and the IPv6
 *                       stack is not enabled.
 * @retval -EINVAL NULL argument, @p msg holds no message, or the attribute runs past
 *                 the end of the message because the buffer changed after stun_parse().
 */
int stun_get_xor_address(const struct stun_msg *msg, uint16_t attr_type, struct net_sockaddr *addr);

/**
 * @brief Decode XOR-MAPPED-ADDRESS
 *
 * @param msg Result of stun_parse().
 * @param[out] addr Caller-allocated output address with space for a full
 *                  struct net_sockaddr, regardless of the address family.
 *                  Use struct net_sockaddr or struct net_sockaddr_storage.
 *                  Do not pass a smaller family-specific address structure.
 *
 * @retval 0 Success.
 * @retval -ENOENT No XOR-MAPPED-ADDRESS attribute.
 * @retval -EAFNOSUPPORT A family other than IPv4 and IPv6, or an IPv6 address and the IPv6
 *                       stack is not enabled.
 * @retval -EINVAL NULL argument, @p msg holds no message, or the attribute runs past
 *                 the end of the message because the buffer changed after stun_parse().
 */
int stun_get_xor_mapped_address(const struct stun_msg *msg, struct net_sockaddr *addr);

/**
 * @brief A message under construction
 *
 * Set up with stun_builder_init(). The header in the buffer is valid after
 * every attribute added, so the message can be sent as soon as
 * stun_builder_len() or one of the stun_finish functions has returned its
 * length.
 *
 * The functions that add to it return 0 or a negative errno. Running out of
 * room (-EMSGSIZE), a failure of the cryptographic backend (-EIO) and an
 * argument stun_builder_init() refused are remembered: every later call
 * returns the same error. The return values listed for each function do not
 * repeat an error remembered from stun_builder_init(). A refused argument of
 * any other call (-EINVAL, -EAFNOSUPPORT) or a call out of order (-EPERM)
 * leaves the message as it was and may be followed by further calls.
 */
struct stun_builder {
	/** @cond INTERNAL_HIDDEN */
	uint8_t *buf;
	size_t buf_size;
	size_t msg_len;
	int err;
	uint8_t stage;
	/** @endcond */
};

/**
 * @brief Start a message
 *
 * Writes the message header into @p buf. An error is returned and remembered in
 * the builder: every later call on it returns the same error.
 *
 * @param[out] builder Builder.
 * @param[out] buf Buffer for the message.
 * @param buf_size Its size, at least @ref STUN_HEADER_SIZE.
 * @param msg_type Message type, 14 bits: the two top bits are zero
 *        (@rfc{8489,section-5}).
 * @param transaction_id Transaction id. For a request it has to come from a
 *        cryptographically secure random generator (@rfc{8489,section-5}).
 *
 * @retval 0 Success.
 * @retval -EINVAL @p builder, @p buf or @p transaction_id is NULL, or @p msg_type has one of
 *         its two top bits set.
 * @retval -EMSGSIZE @p buf_size is below @ref STUN_HEADER_SIZE.
 */
int stun_builder_init(struct stun_builder *builder, uint8_t *buf, size_t buf_size,
		      uint16_t msg_type, const uint8_t transaction_id[STUN_TXID_SIZE]);

/**
 * @brief Add an attribute by type and value
 *
 * For the attributes of STUN extensions. MESSAGE-INTEGRITY,
 * MESSAGE-INTEGRITY-SHA256 and FINGERPRINT have functions of their own and are
 * refused here.
 *
 * @param[in,out] builder Builder.
 * @param attr_type Attribute type.
 * @param value Value; may be NULL if @p value_len is 0.
 * @param value_len Its length, at most 65535.
 *
 * @retval 0 Success.
 * @retval -EINVAL @p builder is NULL, @p value_len is over 65535, @p value is NULL while
 *         @p value_len is not 0, or @p attr_type is one of the closing attributes.
 * @retval -EPERM A closing attribute has been added already.
 * @retval -EMSGSIZE The attribute does not fit, or an earlier call ran out of room.
 * @retval -EIO An earlier HMAC failed in the PSA backend.
 */
int stun_add_attr(struct stun_builder *builder, uint16_t attr_type, const uint8_t *value,
		  size_t value_len);

/**
 * @brief Add SOFTWARE
 *
 * @param[in,out] builder Builder.
 * @param sw Description of the software, at most @ref STUN_TEXT_MAX_CHARS
 *        UTF-8 characters.
 *
 * @retval 0 Success.
 * @retval -EINVAL @p builder or @p sw is NULL, or @p sw is not well-formed UTF-8
 *         (@rfc{3629,section-4}) or is longer than @ref STUN_TEXT_MAX_CHARS characters.
 * @retval -EPERM A closing attribute has been added already.
 * @retval -EMSGSIZE The attribute does not fit, or an earlier call ran out of room.
 * @retval -EIO An earlier HMAC failed in the PSA backend.
 */
int stun_add_software(struct stun_builder *builder, const char *sw);

/**
 * @brief Add USERNAME
 *
 * @param[in,out] builder Builder.
 * @param username User name, at most @ref STUN_USERNAME_MAX_LEN bytes, already
 *        processed with the OpaqueString profile (@rfc{8265}).
 *
 * @retval 0 Success.
 * @retval -EINVAL @p builder or @p username is NULL, or @p username is not well-formed UTF-8
 *         (@rfc{3629,section-4}) or is longer than @ref STUN_USERNAME_MAX_LEN bytes.
 * @retval -EPERM A closing attribute has been added already.
 * @retval -EMSGSIZE The attribute does not fit, or an earlier call ran out of room.
 * @retval -EIO An earlier HMAC failed in the PSA backend.
 */
int stun_add_username(struct stun_builder *builder, const char *username);

/**
 * @brief Add an attribute in the XOR-MAPPED-ADDRESS format
 *
 * @param[in,out] builder Builder.
 * @param attr_type Attribute type.
 * @param addr IPv4 or IPv6 address and port.
 *
 * @retval 0 Success.
 * @retval -EINVAL @p builder or @p addr is NULL, or @p attr_type is one of the closing
 *         attributes.
 * @retval -EPERM A closing attribute has been added already.
 * @retval -EAFNOSUPPORT The family of @p addr is neither IPv4 nor IPv6, or it is IPv6 and
 *         @kconfig{CONFIG_NET_IPV6} is not enabled.
 * @retval -EMSGSIZE The attribute does not fit, or an earlier call ran out of room.
 * @retval -EIO An earlier HMAC failed in the PSA backend.
 */
int stun_add_xor_address(struct stun_builder *builder, uint16_t attr_type,
			 const struct net_sockaddr *addr);

/**
 * @brief Add XOR-MAPPED-ADDRESS
 *
 * @param[in,out] builder Builder.
 * @param addr IPv4 or IPv6 address and port.
 *
 * @retval 0 Success.
 * @retval -EINVAL @p builder or @p addr is NULL.
 * @retval -EPERM A closing attribute has been added already.
 * @retval -EAFNOSUPPORT The family of @p addr is neither IPv4 nor IPv6, or it is IPv6 and
 *         @kconfig{CONFIG_NET_IPV6} is not enabled.
 * @retval -EMSGSIZE The attribute does not fit, or an earlier call ran out of room.
 * @retval -EIO An earlier HMAC failed in the PSA backend.
 */
int stun_add_xor_mapped_address(struct stun_builder *builder, const struct net_sockaddr *addr);

/**
 * @brief Add PRIORITY
 *
 * @param[in,out] builder Builder.
 * @param priority Priority of the candidate (@rfc{8445,section-7.1.1}).
 *
 * @retval 0 Success.
 * @retval -EINVAL @p builder is NULL.
 * @retval -EPERM A closing attribute has been added already.
 * @retval -EMSGSIZE The attribute does not fit, or an earlier call ran out of room.
 * @retval -EIO An earlier HMAC failed in the PSA backend.
 */
int stun_add_priority(struct stun_builder *builder, uint32_t priority);

/**
 * @brief Add USE-CANDIDATE
 *
 * @param[in,out] builder Builder.
 *
 * @retval 0 Success.
 * @retval -EINVAL @p builder is NULL.
 * @retval -EPERM A closing attribute has been added already.
 * @retval -EMSGSIZE The attribute does not fit, or an earlier call ran out of room.
 * @retval -EIO An earlier HMAC failed in the PSA backend.
 */
int stun_add_use_candidate(struct stun_builder *builder);

/**
 * @brief Add ERROR-CODE: an error code and its reason phrase
 *
 * @param[in,out] builder Builder.
 * @param code Error code, 300 to 699.
 * @param reason Reason phrase, at most @ref STUN_TEXT_MAX_CHARS UTF-8
 *        characters; NULL for none.
 *
 * @retval 0 Success.
 * @retval -EINVAL @p builder is NULL, @p code is outside 300 to 699, or @p reason is not
 *         well-formed UTF-8 (@rfc{3629,section-4}) or is longer than
 *         @ref STUN_TEXT_MAX_CHARS characters.
 * @retval -EPERM A closing attribute has been added already.
 * @retval -EMSGSIZE The attribute does not fit, or an earlier call ran out of room.
 * @retval -EIO An earlier HMAC failed in the PSA backend.
 */
int stun_add_error_code(struct stun_builder *builder, uint16_t code, const char *reason);

/**
 * @brief Add UNKNOWN-ATTRIBUTES
 *
 * The attribute a 420 error response carries (@rfc{8489,section-6.3.1}); the list is
 * what stun_unknown_attrs() returned for the request.
 *
 * @param[in,out] builder Builder.
 * @param types Attribute types; may be NULL if @p n_types is 0.
 * @param n_types Number of types.
 *
 * @retval 0 Success.
 * @retval -EINVAL @p builder is NULL, @p types is NULL while @p n_types is not 0, or @p n_types
 *         is over 32767.
 * @retval -EPERM A closing attribute has been added already.
 * @retval -EMSGSIZE The attribute does not fit, or an earlier call ran out of room.
 * @retval -EIO An earlier HMAC failed in the PSA backend.
 */
int stun_add_unknown_attributes(struct stun_builder *builder, const uint16_t *types,
				size_t n_types);

/**
 * @brief Add ICE-CONTROLLING
 *
 * @param[in,out] builder Builder.
 * @param tiebreaker Tie-breaker of the agent (@rfc{8445,section-7.1.3}).
 *
 * @retval 0 Success.
 * @retval -EINVAL @p builder is NULL.
 * @retval -EPERM A closing attribute has been added already.
 * @retval -EMSGSIZE The attribute does not fit, or an earlier call ran out of room.
 * @retval -EIO An earlier HMAC failed in the PSA backend.
 */
int stun_add_ice_controlling(struct stun_builder *builder, uint64_t tiebreaker);

/**
 * @brief Add ICE-CONTROLLED
 *
 * @param[in,out] builder Builder.
 * @param tiebreaker Tie-breaker of the agent (@rfc{8445,section-7.1.3}).
 *
 * @retval 0 Success.
 * @retval -EINVAL @p builder is NULL.
 * @retval -EPERM A closing attribute has been added already.
 * @retval -EMSGSIZE The attribute does not fit, or an earlier call ran out of room.
 * @retval -EIO An earlier HMAC failed in the PSA backend.
 */
int stun_add_ice_controlled(struct stun_builder *builder, uint64_t tiebreaker);

/**
 * @brief Add MESSAGE-INTEGRITY
 *
 * Signs what the message holds so far with HMAC-SHA1 (@rfc{8489,section-14.5}). After
 * it only MESSAGE-INTEGRITY-SHA256 and FINGERPRINT can be added.
 *
 * @param[in,out] builder Builder.
 * @param key Key. For short-term credentials, the password processed with the
 *        OpaqueString profile (@rfc{8265}); ICE passwords are ASCII and need no
 *        processing.
 * @param key_len Its length, not 0.
 *
 * @retval 0 Success.
 * @retval -EINVAL @p builder or @p key is NULL, or @p key_len is 0.
 * @retval -EPERM MESSAGE-INTEGRITY or a later closing attribute has been added already.
 * @retval -EMSGSIZE The attribute does not fit, or an earlier call ran out of room.
 * @retval -EIO The PSA backend failed to compute the HMAC, now or in an earlier call.
 */
int stun_add_integrity(struct stun_builder *builder, const uint8_t *key, size_t key_len);

/**
 * @brief Add MESSAGE-INTEGRITY-SHA256
 *
 * Signs what the message holds so far with HMAC-SHA256, not truncated
 * (@rfc{8489,section-14.6}). After it only FINGERPRINT can be added.
 * @rfc{8489,section-9.1.2}: a request or an indication carries both integrity
 * attributes unless the two agents know by other means which one they share, as
 * ICE agents do.
 *
 * @param[in,out] builder Builder.
 * @param key Key. For short-term credentials, the password processed with the
 *        OpaqueString profile (@rfc{8265}); ICE passwords are ASCII and need no
 *        processing.
 * @param key_len Its length, not 0.
 *
 * @retval 0 Success.
 * @retval -EINVAL @p builder or @p key is NULL, or @p key_len is 0.
 * @retval -EPERM MESSAGE-INTEGRITY-SHA256 or FINGERPRINT has been added already.
 * @retval -EMSGSIZE The attribute does not fit, or an earlier call ran out of room.
 * @retval -EIO The PSA backend failed to compute the HMAC, now or in an earlier call.
 */
int stun_add_integrity_sha256(struct stun_builder *builder, const uint8_t *key, size_t key_len);

/**
 * @brief Add FINGERPRINT
 *
 * The last attribute of a message (@rfc{8489,section-14.7}): nothing can be added after
 * it.
 *
 * @param[in,out] builder Builder.
 *
 * @retval 0 Success.
 * @retval -EINVAL @p builder is NULL.
 * @retval -EPERM FINGERPRINT has been added already.
 * @retval -EMSGSIZE The attribute does not fit, or an earlier call ran out of room.
 * @retval -EIO An earlier HMAC failed in the PSA backend.
 */
int stun_add_fingerprint(struct stun_builder *builder);

/**
 * @brief Get the length of the message built so far
 *
 * @param builder Builder.
 *
 * @return The length of the message in bytes, if no call has failed.
 * @retval -EINVAL @p builder is NULL.
 * @retval -EMSGSIZE An earlier call ran out of room.
 * @retval -EIO An earlier HMAC failed in the PSA backend.
 */
int stun_builder_len(const struct stun_builder *builder);

/**
 * @brief Close a message with MESSAGE-INTEGRITY and FINGERPRINT
 *
 * Signs the message with HMAC-SHA1 over @p key, adds FINGERPRINT and returns the
 * length of the finished message, ready to be sent; nothing can be added to it
 * afterwards. The same as stun_add_integrity() followed by stun_finish_plain().
 * This is what an ICE agent ends its connectivity checks and their responses
 * with: a check must be signed with the short-term credential
 * (@rfc{8445,section-7.2.2}) and carry FINGERPRINT (@rfc{8445,section-7.2.4}),
 * and so must the response (@rfc{8445,section-7.3}).
 *
 * The key is required. A message that is not to be signed is closed with
 * stun_finish_plain() instead. The two are kept apart, rather than one function
 * taking a NULL key for "no signature", so that a missing key fails here with
 * -EINVAL instead of quietly producing a message without MESSAGE-INTEGRITY,
 * which a peer that expects one would discard.
 *
 * @param[in,out] builder Builder.
 * @param key Key. For short-term credentials, the password processed with the
 *        OpaqueString profile (@rfc{8265}); ICE passwords are ASCII and need no
 *        processing.
 * @param key_len Its length, not 0.
 *
 * @return The length of the message in bytes.
 * @retval -EINVAL @p builder or @p key is NULL, or @p key_len is 0.
 * @retval -EPERM MESSAGE-INTEGRITY or a later closing attribute has been added already.
 * @retval -EMSGSIZE The closing attributes do not fit, or an earlier call ran out of room.
 * @retval -EIO The PSA backend failed to compute the HMAC, now or in an earlier call.
 */
int stun_finish(struct stun_builder *builder, const uint8_t *key, size_t key_len);

/**
 * @brief Close a message with FINGERPRINT alone
 *
 * Adds FINGERPRINT and returns the length of the finished message, ready to be
 * sent; nothing can be added to it afterwards. The same as
 * stun_add_fingerprint() followed by stun_builder_len().
 *
 * For a message that carries no integrity attribute, such as a Binding request
 * to a public STUN server, which has no credential to check. It also closes a
 * message the caller has signed itself, for example with both
 * stun_add_integrity() and stun_add_integrity_sha256() as
 * @rfc{8489,section-9.1.2} asks of a request or an indication when the agents do
 * not know which algorithm they share; stun_finish() adds MESSAGE-INTEGRITY
 * alone.
 *
 * Unlike stun_finish() it takes no key, so choosing it is choosing not to sign
 * here; see stun_finish() for why the two are separate.
 *
 * @param[in,out] builder Builder.
 *
 * @return The length of the message in bytes.
 * @retval -EINVAL @p builder is NULL.
 * @retval -EPERM FINGERPRINT has been added already.
 * @retval -EMSGSIZE FINGERPRINT does not fit, or an earlier call ran out of room.
 * @retval -EIO An earlier HMAC failed in the PSA backend.
 */
int stun_finish_plain(struct stun_builder *builder);

/**
 * @name Binding transaction
 *
 * One Binding request to a STUN server and its response, which tells the
 * transport address the server sees the request come from (@rfc{8489,section-6},
 * @rfc{8489,section-12}). The transaction does no I/O and reads no clock: the
 * caller sends what it is told to send, feeds in what it receives, and says what
 * time it is. Available with @kconfig{CONFIG_STUN_CLIENT}.
 * @{
 */

/** Size of the buffer a transaction keeps its request in. */
#define STUN_BINDING_REQUEST_SIZE 128U

/** What the caller of a transaction has to do next. */
enum stun_txn_action {
	/** Nothing: the call was refused. */
	STUN_TXN_NONE = 0,
	/** Send stun_txn_step::tx to the server, then call stun_binding_next_step() again. */
	STUN_TXN_SEND,
	/** Nothing to do before stun_txn_step::wait_until_ms. */
	STUN_TXN_WAIT,
	/** The transaction has succeeded. */
	STUN_TXN_DONE,
	/** The transaction has failed. */
	STUN_TXN_FAILED,
};

/** One step of a transaction, filled in for the caller. */
struct stun_txn_step {
	/** What to do. */
	enum stun_txn_action action;
	/** The datagram to send, owned by the transaction; set with @ref STUN_TXN_SEND. */
	const uint8_t *tx;
	/** Its length. */
	size_t tx_len;
	/** When to call again, on the caller's millisecond clock; set with @ref STUN_TXN_WAIT. */
	uint32_t wait_until_ms;
};

/** State of a Binding transaction. */
enum stun_binding_state {
	/** Not started. */
	STUN_BINDING_IDLE = 0,
	/** Request sent, no answer yet. */
	STUN_BINDING_IN_FLIGHT,
	/** Answered: stun_binding::mapped is valid. */
	STUN_BINDING_DONE,
	/** Failed: see stun_binding::fail. */
	STUN_BINDING_FAILED,
};

/** Why a Binding transaction failed. */
enum stun_binding_fail {
	/** It has not failed. */
	STUN_BINDING_FAIL_NONE = 0,
	/** The server did not answer. */
	STUN_BINDING_FAIL_TIMEOUT,
	/** The server answered with an error response; see stun_binding::error_code. */
	STUN_BINDING_FAIL_ERROR_RESPONSE,
	/**
	 * The server's response cannot be used: it has a comprehension-required
	 * attribute nobody understands, or no address this build can represent.
	 */
	STUN_BINDING_FAIL_BAD_RESPONSE,
};

/**
 * @brief Retransmission timer of a request
 *
 * The schedule of @rfc{8489,section-6.2.1} for a request sent over UDP: the
 * transmissions made and the time of the next one. For a transaction the
 * caller runs itself, such as a request built with the codec; the Binding
 * transaction has one inside. The members are for reading.
 */
struct stun_txn_timer {
	/**
	 * When to call stun_txn_timer_refresh() again, on the caller's millisecond clock.
	 * Meaningless once stun_txn_timer_refresh() has returned @ref STUN_TXN_TIMER_TIMEOUT.
	 */
	uint32_t deadline_ms;
	/** Initial retransmission timeout of the request, in milliseconds. */
	uint32_t rto_ms;
	/** Transmissions made so far, the first one included. */
	uint8_t attempt;
	/** Rc: the number of times the request is sent. */
	uint8_t max_transmits;
	/** Rm: the wait after the last transmission, in initial timeouts. */
	uint8_t final_wait_rto;
};

/** Retransmission parameters of one request (@rfc{8489,section-6.2.1}). */
struct stun_txn_timer_params {
	/** Initial retransmission timeout in milliseconds, 500 to 60000. */
	uint32_t rto_ms;
	/** Rc: the number of times the request is sent, 1 to 16. */
	uint8_t max_transmits;
	/** Rm: the wait after the last transmission, in initial timeouts, 1 to 255. */
	uint8_t final_wait_rto;
};

/** What stun_txn_timer_refresh() tells the caller to do. */
enum stun_txn_timer_event {
	/** Wait until stun_txn_timer::deadline_ms. */
	STUN_TXN_TIMER_WAIT = 0,
	/** Send the request again. */
	STUN_TXN_TIMER_RETRANSMIT,
	/** Give up: the wait after the last transmission is over. */
	STUN_TXN_TIMER_TIMEOUT,
};

/**
 * @brief Start the retransmission timer of a request
 *
 * Counts the first transmission, made at @p now_ms, and sets the deadline of
 * the next one. The timer keeps a copy of the parameters. A call that fails
 * leaves the timer as it was.
 *
 * @param[out] timer Timer, not NULL.
 * @param now_ms The caller's millisecond clock; it may wrap around.
 * @param params Initial timeout, number of transmissions and wait after the last
 *        one; NULL for those of @kconfig{CONFIG_STUN_RTO_MS},
 *        @kconfig{CONFIG_STUN_MAX_TRANSMITS} and @kconfig{CONFIG_STUN_FINAL_WAIT_RTO}.
 *
 * @retval 0 Success.
 * @retval -EINVAL A member of @p params is out of its range.
 */
int stun_txn_timer_start(struct stun_txn_timer *timer, uint32_t now_ms,
			 const struct stun_txn_timer_params *params);

/**
 * @brief Ask the retransmission timer what to do now
 *
 * Before the deadline nothing changes. At or after it the timer counts one
 * more transmission, made at @p now_ms, and moves the deadline: a caller that
 * comes late moves the rest of the schedule with it. Once the wait after the
 * last transmission is over, the call returns @ref STUN_TXN_TIMER_TIMEOUT and
 * the timer is finished: start it again with stun_txn_timer_start() before the
 * next call.
 *
 * @param[in,out] timer Timer started with stun_txn_timer_start(), not NULL.
 * @param now_ms The caller's millisecond clock.
 *
 * @retval STUN_TXN_TIMER_WAIT Nothing to do before stun_txn_timer::deadline_ms.
 * @retval STUN_TXN_TIMER_RETRANSMIT Send the request again.
 * @retval STUN_TXN_TIMER_TIMEOUT The request got no answer, or the timer was
 *         not started.
 */
enum stun_txn_timer_event stun_txn_timer_refresh(struct stun_txn_timer *timer, uint32_t now_ms);

/**
 * @brief A Binding transaction
 *
 * Zero it before the first stun_binding_start(). The members are for reading.
 *
 * The library keeps nothing of a transaction outside this structure. Zeroing
 * it abandons a transaction that is in flight and makes the structure ready for
 * stun_binding_start() again.
 */
struct stun_binding {
	/** State. */
	enum stun_binding_state state;
	/** Why it failed, in @ref STUN_BINDING_FAILED. */
	enum stun_binding_fail fail;
	/** Error code of the server's error response, 0 if it carried none. */
	uint16_t error_code;
	/** The address the server sees, in @ref STUN_BINDING_DONE. */
	struct net_sockaddr_storage mapped;

	/** @cond INTERNAL_HIDDEN */
	struct net_sockaddr_storage server;
	uint8_t req[STUN_BINDING_REQUEST_SIZE];
	size_t req_len;
	struct stun_txn_timer timer;
	/** @endcond */
};

/**
 * @brief Start a Binding transaction
 *
 * Builds the request, with SOFTWARE if asked for and with FINGERPRINT, and
 * returns its first transmission in @p step.
 *
 * @param[in,out] b Transaction; not one that is in flight.
 * @param server Address and port of the STUN server.
 * @param txid Transaction id, from a cryptographically secure random
 *        generator (@rfc{8489,section-5}).
 * @param software Value of the SOFTWARE attribute, which a request should
 *        carry (@rfc{8489,section-6.1}); NULL to send none.
 * @param now_ms Current time on a millisecond clock of the caller's choice,
 *        which may wrap around.
 * @param[out] step Receives the first step, @ref STUN_TXN_SEND.
 *
 * @retval 0 Success.
 * @retval -EINVAL NULL argument, a server without a port or with the unspecified
 *         address, or a @p software the SOFTWARE attribute cannot carry.
 * @retval -EAFNOSUPPORT The server address is neither IPv4 nor IPv6, or the
 *         stack of its family is not enabled.
 * @retval -EMSGSIZE @p software does not fit the request buffer.
 * @retval -EALREADY The transaction is in flight.
 */
int stun_binding_start(struct stun_binding *b, const struct net_sockaddr *server,
		       const uint8_t txid[STUN_TXID_SIZE], const char *software, uint32_t now_ms,
		       struct stun_txn_step *step);

/**
 * @brief Let time pass in a Binding transaction
 *
 * Call it after sending what a step asked for, and when the time a
 * @ref STUN_TXN_WAIT step named has come. Retransmissions follow the schedule
 * of @rfc{8489,section-6.2.1}; each interval is counted from the transmission
 * before it, so a call that comes late moves the rest of the schedule with it.
 *
 * @param[in,out] b Transaction.
 * @param now_ms Current time, on the clock given to stun_binding_start().
 * @param[out] step Receives the next step.
 *
 * @retval 0 Success.
 * @retval -EINVAL NULL argument.
 * @retval -EPERM The transaction was never started.
 */
int stun_binding_next_step(struct stun_binding *b, uint32_t now_ms, struct stun_txn_step *step);

/**
 * @brief Tell whether a datagram answers a Binding transaction
 *
 * A cheap check for routing on a socket shared with other traffic: a STUN
 * message that is a Binding response and carries the transaction id.
 *
 * @param b Transaction.
 * @param buf Datagram.
 * @param len Its length.
 *
 * @return true if the datagram is a response to this transaction's request.
 */
bool stun_binding_is_response(const struct stun_binding *b, const uint8_t *buf, size_t len);

/**
 * @brief Offer a received datagram to a Binding transaction
 *
 * The datagram is taken for the server's answer only if it is a Binding
 * response with the transaction id, comes from the server's address and port,
 * is well-formed, and has a correct FINGERPRINT if it has one. Anything else
 * is ignored and the transaction goes on waiting: a datagram from elsewhere can
 * neither end it nor plant an address.
 *
 * The server's answer ends the transaction, in @ref STUN_BINDING_DONE or in
 * @ref STUN_BINDING_FAILED (@rfc{8489,section-6.3.3}, @rfc{8489,section-6.3.4}).
 *
 * @param[in,out] b Transaction.
 * @param from Where the datagram came from.
 * @param buf Datagram.
 * @param len Its length.
 *
 * @retval 0 The datagram was the server's answer; see stun_binding::state.
 * @retval -ENOENT Not a response to this transaction.
 * @retval -EACCES Not from the server.
 * @retval -EBADMSG Malformed, or its FINGERPRINT is wrong.
 * @retval -EALREADY The transaction is not in flight.
 * @retval -EINVAL NULL argument.
 */
int stun_binding_on_datagram(struct stun_binding *b, const struct net_sockaddr *from,
			     const uint8_t *buf, size_t len);

/** @} */

#ifdef __cplusplus
}
#endif

/** @} */

#endif /* ZEPHYR_INCLUDE_NET_STUN_H_ */
