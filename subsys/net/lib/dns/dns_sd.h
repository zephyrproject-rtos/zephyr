/*
 * Copyright (c) 2020 Friedt Professional Engineering Services, Inc
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef DNS_SD_H_
#define DNS_SD_H_

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/net/dns_sd.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/sys/iterable_sections.h>

#include "dns_pack.h"

/* TODO: Move these into Kconfig */
#define DNS_SD_PTR_TTL 4500u
#define DNS_SD_TXT_TTL 4500u
#define DNS_SD_SRV_TTL 120u
#define DNS_SD_A_TTL 120u
#define DNS_SD_AAAA_TTL 120u

#define DNS_SD_PTR_MASK (NS_CMPRSFLGS << 8)

/* RFC 6762 6.7: the time to live of every record in an answer to a legacy unicast query */
#define DNS_SD_LEGACY_TTL 10u

/* Upper bound on DNS-SD records batched into one legacy unicast response */
#ifdef CONFIG_MDNS_RESPONDER_LEGACY_MAX_RECORDS
#define DNS_SD_LEGACY_MAX_RECORDS CONFIG_MDNS_RESPONDER_LEGACY_MAX_RECORDS
#else
#define DNS_SD_LEGACY_MAX_RECORDS 16u
#endif

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief A legacy unicast query, which an answer repeats (RFC 6762 6.7)
 *
 * A query that does not come from port 5353 comes from a conventional resolver, which matches an
 * answer to its query by the identifier and the question. The caller writes the question right
 * after the header of the output buffer, and the answer's records follow it.
 */
struct dns_sd_legacy_query {
	/** Identifier of the query */
	uint16_t id;
	/** Length of the question that follows the header: name, type and class */
	uint16_t question_len;
};

#define DNS_SD_FOREACH(it) \
	STRUCT_SECTION_FOREACH(dns_sd_rec, it)

#define DNS_SD_COUNT(dst) \
	STRUCT_SECTION_COUNT(dns_sd_rec, dst)

#define DNS_SD_GET(i, dst) \
	STRUCT_SECTION_GET(dns_sd_rec, i, dst)

/**
 * @brief Extract labels from a DNS-SD PTR query name
 *
 * ```
 *            <sn>._tcp.<domain>.
 * <instance>.<sn>._tcp.<domain>.
 * ```
 *
 * Currently sub-types and service domains are unsupported and only the
 * "local" domain is supported. Specifically, that excludes the following:
 * ```
 * <sub>._sub.<sn>._tcp.<servicedomain>.<parentdomain>.
 * ```
 *
 * @param name a decompressed, dot-separated DNS name, as produced by dns_unpack_name()
 * @param name_len length of @p name in bytes, excluding the NUL terminator
 * @param[out] record the DNS-SD record to initialize and populate
 * @param label array of pointers to suitably sized buffers
 * @param size array of sizes for each buffer in @p label
 * @param[inout] n number of elements in @p label and @p size
 *
 * @return on success, @p name_len
 * @return on failure, a negative errno value
 *
 * @see <a href="https://datatracker.ietf.org/doc/html/rfc6763">RFC 6763</a>, Section 7.2.
 */
int dns_sd_query_extract(const char *name, size_t name_len, struct dns_sd_rec *record,
			 char **label, size_t *size, size_t *n);

/**
 * @brief See if the DNS SD @p filter matches the @p record
 *
 * The fields in @p filter should be populated with filter elements to
 * identify a possible match. If pointer fields are set to NULL, they
 * act as a wildcard in the matching process. I.e. they will match
 * anything. Similarly, the @ref dns_sd_rec.port field may be set to 0
 * to be used as a wildcard.
 *
 * The @ref dns_sd_rec.text and @ref dns_ds_rec.text_size fields
 * are not included in the matching process.
 *
 * For example, the filter below can be used to match any
 * "_http._tcp" records.
 *
 * @code{c}
 * const struct dns_sd_rec *it;
 * struct dns_sd_rec filter = {
 *     // match any instance
 *     .instance = NULL,
 *     // match records with service "_http"
 *     .service = "_http",
 *     // match records with protocol "_tcp"
 *     .proto = "_tcp",
 *     // match any domain
 *     .domain = NULL,
 *     // match any port
 *     .port = 0,
 * };
 *
 * DNS_SD_FOREACH(it) {
 *     if (dns_sd_rec_match(it, filter)) {
 *         // found a match!
 *     }
 * }
 * @endcode{c}
 *
 * @param record The reference DNS-SD record
 * @param filter The DNS-SD record filter
 *
 * @return true if the @p record matches the @p filter
 * @return false if @p record is not a match for @p filter
 * @return false if either @p record or @p filter are invalid
 */
bool dns_sd_rec_match(const struct dns_sd_rec *record,
	const struct dns_sd_rec *filter);

/**
 * @brief Handle a DNS PTR Query with DNS Service Discovery
 *
 * This function should be called once for each DNS-SD record that
 * matches a particular DNS PTR query.
 *
 * If there is no IPv4 address to advertise, then @p addr4 should be
 * NULL.
 *
 * If there is no IPv6 address to advertise, then @p addr6 should be
 * NULL.
 *
 * @param iface the network interface the query was received on, may be NULL, in
 *              which case the bind check is always performed
 * @param inst the DNS-SD record to advertise
 * @param addr4 pointer to the IPv4 address
 * @param addr6 pointer to the IPv6 address
 * @param buf output buffer
 * @param buf_size size of the output buffer
 * @param announce if true, place the SRV/TXT/A/AAAA records in the Answer
 *        section instead of the Additional Records section, as required by
 *        RFC 6762 Section 8.3 for unsolicited announcements
 * @param legacy the legacy unicast query to answer, or NULL for a multicast answer. With
 *        one, the answer repeats its identifier and the question written in @p buf after
 *        the header, and its records carry no cache flush bit and live at most
 *        @ref DNS_SD_LEGACY_TTL seconds.
 *
 * @return on success, number of bytes written to @p buf
 * @return on failure, a negative errno value
 */
int dns_sd_handle_ptr_query(struct net_if *iface, const struct dns_sd_rec *inst,
	const struct net_in_addr *addr4, const struct net_in6_addr *addr6,
	uint8_t *buf, uint16_t buf_size, bool announce,
	const struct dns_sd_legacy_query *legacy);

/**
 * @brief Handle a DNS SRV Query with DNS Service Discovery
 *
 * The response contains the SRV record in the Answer section and the
 * corresponding A and AAAA records in the Additional section.
 *
 * @param iface the network interface the query was received on
 * @param inst the DNS-SD record to advertise
 * @param addr4 pointer to the IPv4 address, or NULL
 * @param addr6 pointer to the IPv6 address, or NULL
 * @param buf output buffer
 * @param buf_size size of the output buffer
 * @param legacy the legacy unicast query to answer, or NULL for a multicast answer. With
 *        one, the answer repeats its identifier and the question written in @p buf after
 *        the header, and its records carry no cache flush bit and live at most
 *        @ref DNS_SD_LEGACY_TTL seconds.
 *
 * @return on success, number of bytes written to @p buf
 * @return on failure, a negative errno value
 */
int dns_sd_handle_srv_query(struct net_if *iface, const struct dns_sd_rec *inst,
	const struct net_in_addr *addr4, const struct net_in6_addr *addr6,
	uint8_t *buf, uint16_t buf_size, const struct dns_sd_legacy_query *legacy);

/**
 * @brief Handle a DNS TXT Query with DNS Service Discovery
 *
 * The response contains the TXT record in the Answer section.
 *
 * @param inst the DNS-SD record to advertise
 * @param addr4 pointer to the IPv4 address, or NULL
 * @param addr6 pointer to the IPv6 address, or NULL
 * @param buf output buffer
 * @param buf_size size of the output buffer
 * @param legacy the legacy unicast query to answer, or NULL for a multicast answer. With
 *        one, the answer repeats its identifier and the question written in @p buf after
 *        the header, and its records carry no cache flush bit and live at most
 *        @ref DNS_SD_LEGACY_TTL seconds.
 *
 * @return on success, number of bytes written to @p buf
 * @return on failure, a negative errno value
 */
int dns_sd_handle_txt_query(const struct dns_sd_rec *inst,
	const struct net_in_addr *addr4, const struct net_in6_addr *addr6,
	uint8_t *buf, uint16_t buf_size, const struct dns_sd_legacy_query *legacy);

/**
 * @brief Handle a Service Type Enumeration with DNS Service Discovery
 *
 * This function should be called once for each type of advertised service.
 *
 * @param service the DNS-SD service to advertise
 * @param addr4 pointer to the IPv4 address
 * @param addr6 pointer to the IPv6 address
 * @param buf output buffer
 * @param buf_size size of the output buffer
 * @param legacy the legacy unicast query to answer, or NULL for a multicast answer. With
 *        one, the answer repeats its identifier and the question written in @p buf after
 *        the header, and its records carry no cache flush bit and live at most
 *        @ref DNS_SD_LEGACY_TTL seconds.
 *
 * @return on success, number of bytes written to @p buf
 * @return on failure, a negative errno value
 */
int dns_sd_handle_service_type_enum(const struct dns_sd_rec *service,
				    const struct net_in_addr *addr4,
				    const struct net_in6_addr *addr6, uint8_t *buf,
				    uint16_t buf_size, const struct dns_sd_legacy_query *legacy);

/**
 * @brief Check if DNS-SD record is a valid one.
 *
 * @param rec the record to check
 */
bool dns_sd_rec_is_valid(const struct dns_sd_rec *rec);

/**
 * @brief Check whether a DNS-SD record is valid and currently bound to a port.
 *
 * @param inst the DNS-SD record to check
 * @param addr4 pointer to the IPv4 address, or NULL
 * @param addr6 pointer to the IPv6 address, or NULL
 *
 * @return 0 if the service is valid and available, or a negative errno value
 */
int dns_sd_service_is_available(const struct dns_sd_rec *inst,
				const struct net_in_addr *addr4,
				const struct net_in6_addr *addr6);

/**
 * @brief Compare two DNS-SD records by instance, service, proto, and domain.
 *
 * @param a first DNS-SD record
 * @param b second DNS-SD record
 *
 * @return true if all four tuple fields match case-insensitively
 */
bool dns_sd_same_four_tuple(const struct dns_sd_rec *a, const struct dns_sd_rec *b);

/**
 * @brief Compare two DNS-SD records by service, proto, and domain.
 *
 * @param a first DNS-SD record
 * @param b second DNS-SD record
 *
 * @return true if service, proto, and domain match case-insensitively
 */
bool dns_sd_same_service_type(const struct dns_sd_rec *a, const struct dns_sd_rec *b);

/**
 * @brief Handle a DNS PTR Query matching one or more DNS-SD records.
 *
 * Encodes all available, non-duplicate matching PTR records into the Answer
 * section first, followed by per-instance TXT, SRV, and A/AAAA records in
 * the Additional section.
 *
 * @param iface the network interface the query was received on, may be NULL
 * @param records array of pointers to matching DNS-SD records
 * @param count number of elements in @p records
 * @param addr4 pointer to the IPv4 address, or NULL
 * @param addr6 pointer to the IPv6 address, or NULL
 * @param buf output buffer
 * @param buf_size size of the output buffer
 * @param announce if true (valid only when @p count == 1), place extra records
 *        in the Answer section per RFC 6762 Section 8.3
 * @param legacy legacy unicast query metadata (required when @p count > 1)
 * @param truncated true if the caller already omitted additional matching records
 *
 * @return on success, number of bytes written to @p buf
 * @return on failure, a negative errno value
 */
int dns_sd_handle_ptr_query_batch(struct net_if *iface,
				  const struct dns_sd_rec *const *records,
				  size_t count,
				  const struct net_in_addr *addr4,
				  const struct net_in6_addr *addr6,
				  uint8_t *buf, uint16_t buf_size,
				  bool announce,
				  const struct dns_sd_legacy_query *legacy,
				  bool truncated);

/**
 * @brief Handle a Service Type Enumeration query matching one or more records.
 *
 * Encodes all available, deduplicated service type PTR records into a single
 * DNS response message.
 *
 * @param records array of pointers to matching DNS-SD records
 * @param count number of elements in @p records
 * @param addr4 pointer to the IPv4 address, or NULL
 * @param addr6 pointer to the IPv6 address, or NULL
 * @param buf output buffer
 * @param buf_size size of the output buffer
 * @param legacy legacy unicast query metadata (required when @p count > 1)
 * @param truncated true if the caller already omitted additional matching records
 *
 * @return on success, number of bytes written to @p buf
 * @return on failure, a negative errno value
 */
int dns_sd_handle_service_type_enum_batch(const struct dns_sd_rec *const *records,
					  size_t count,
					  const struct net_in_addr *addr4,
					  const struct net_in6_addr *addr6,
					  uint8_t *buf, uint16_t buf_size,
					  const struct dns_sd_legacy_query *legacy,
					  bool truncated);

#ifdef __cplusplus
};
#endif

#endif /* DNS_SD_H_ */
