/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SUBSYS_NET_LIB_SNMP_SNMP_AGENT_H_
#define ZEPHYR_SUBSYS_NET_LIB_SNMP_SNMP_AGENT_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/net/net_ip.h>
#include <zephyr/net/snmp.h>

#include "snmp_ber.h"

/* Error status values of the response PDU, RFC 3416 section 3. */
#define SNMP_ERR_NO_ERROR             0
#define SNMP_ERR_TOO_BIG              1
#define SNMP_ERR_NO_SUCH_NAME         2
#define SNMP_ERR_BAD_VALUE            3
#define SNMP_ERR_READ_ONLY            4
#define SNMP_ERR_GEN_ERR              5
#define SNMP_ERR_NO_ACCESS            6
#define SNMP_ERR_WRONG_TYPE           7
#define SNMP_ERR_WRONG_LENGTH         8
#define SNMP_ERR_WRONG_ENCODING       9
#define SNMP_ERR_WRONG_VALUE          10
#define SNMP_ERR_NO_CREATION          11
#define SNMP_ERR_INCONSISTENT_VALUE   12
#define SNMP_ERR_RESOURCE_UNAVAILABLE 13
#define SNMP_ERR_COMMIT_FAILED        14
#define SNMP_ERR_UNDO_FAILED          15
#define SNMP_ERR_AUTHORIZATION_ERROR  16
#define SNMP_ERR_NOT_WRITABLE         17
#define SNMP_ERR_INCONSISTENT_NAME    18

/*
 * On whose behalf a request is processed, the principal of RFC 3411. Its
 * securityModel and the securityName that the community table maps the
 * request to decide what the request may access.
 */
struct snmp_principal {
	enum snmp_security_model security_model;
	const char *security_name;
};

/* Fields of a parsed request PDU; the varbinds reader spans the list content. */
struct snmp_request {
	int32_t version;
	uint8_t pdu_type;
	int32_t request_id;
	int32_t error_status; /* non-repeaters for GETBULK */
	int32_t error_index;  /* max-repetitions for GETBULK */
	struct snmp_ber_reader varbinds;
};

/*
 * Parse the PDU at the reader's position, which nothing may follow, and
 * check each of its bindings.
 * req->version is set by the caller, which decoded the message around the
 * PDU. Returns 0, -ENOTSUP for a PDU type the agent does not answer, whose
 * body is not parsed, or another error for a PDU to discard as malformed.
 */
int snmp_pdu_parse(struct snmp_ber_reader *msg, struct snmp_request *req);

/*
 * Space the headers of the response PDU take in front of its bindings: every
 * content is bounded by the output buffer, the error status by its largest
 * value and the error index by the number of bindings in the request.
 */
size_t snmp_pdu_head_size(const struct snmp_request *req, size_t out_size);

/*
 * Process a request on behalf of a principal and encode the response PDU.
 * The bindings are written from out[head] on, or earlier by what the error
 * index takes less than snmp_pdu_head_size() has room for, and the PDU's
 * headers are prepended to them, so head leaves room for
 * snmp_pdu_head_size() and for whatever the caller wraps the PDU in. Returns
 * 0 with the PDU in out[*start] to out[*end - 1], -EMSGSIZE when no response
 * fits, or -ENOTSUP for a PDU type that snmp_pdu_parse() does not accept.
 * Called only while snmp_process_message() processes the request: the policy
 * of view-based access control is the one that the request began with.
 */
int snmp_pdu_respond(const struct snmp_request *req, const struct snmp_principal *principal,
		     uint8_t *out, size_t out_size, size_t head, size_t *start, size_t *end);

/*
 * Process one received message and build the response in out. src is the
 * address the message came from, a struct net_sockaddr_in or
 * net_sockaddr_in6 by its family, or NULL when it is not known. Returns the
 * length of the response, which starts at out[*out_start], or 0 when the
 * message is dropped: malformed, unsupported version, unknown community, a
 * PDU type the agent does not answer or a response that cannot fit. Not
 * reentrant: the identifiers of the request being processed are kept in
 * static memory.
 */
size_t snmp_process_message(const struct net_sockaddr *src, const uint8_t *in, size_t in_len,
			    uint8_t *out, size_t out_size, size_t *out_start);

/*
 * Replace the community table or the policy: the caller does so between the
 * two calls. snmp_access_replace_end() returns once the request and the
 * notification in progress, which go on with what they began with, have
 * ended. snmp_access_replace_begin() returns 0, or -EDEADLK, with nothing to
 * replace, when this thread processes a request.
 */
int snmp_access_replace_begin(void);
void snmp_access_replace_end(void);

/* The community table and the policy of view-based access control, NULL for
 * none, that a notification uses.
 */
struct snmp_access {
	const struct snmp_community *communities;
	size_t community_count;
	const struct snmp_vacm_config *policy;
};

/*
 * Note the community table and the policy for the notification that is
 * being sent: neither is released before snmp_notify_wait() has returned to
 * whoever replaces it. It waits neither for a request nor for that.
 */
void snmp_access_get(struct snmp_access *access);

/*
 * The community string of a notification of a security name to dst, RFC 3584
 * section 5.2.3: that of the first entry of the community table with the
 * security name that has no sources or a source whose address is dst, or NULL
 * when there is none.
 */
const char *snmp_community_for_notification(const struct snmp_access *access,
					    const char *security_name,
					    const struct net_sockaddr *dst);

/*
 * Counters of the snmp group of RFC 3418 and of the SNMP-MPD-MIB of RFC 3412,
 * maintained by the message processing and read by the MIB objects, both
 * from the agent's context.
 */
struct snmp_counters {
	uint32_t in_pkts;
	uint32_t in_bad_versions;
	uint32_t in_bad_community_names;
	uint32_t in_bad_community_uses;
	uint32_t in_asn_parse_errs;
	uint32_t silent_drops;
	uint32_t unknown_pdu_handlers;
};

extern struct snmp_counters snmp_stats;

#endif /* ZEPHYR_SUBSYS_NET_LIB_SNMP_SNMP_AGENT_H_ */
