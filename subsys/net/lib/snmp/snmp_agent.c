/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_snmp, CONFIG_SNMP_LOG_LEVEL);

#include <errno.h>
#include <stdbool.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/net/snmp.h>
#include <zephyr/sys/util.h>

#include "snmp_agent.h"
#include "snmp_ber.h"
#include "snmp_notify.h"
#include "snmp_registry.h"
#include "snmp_vacm.h"
#include "snmp_varbind.h"

BUILD_ASSERT(IS_ENABLED(CONFIG_SNMP_V1) || IS_ENABLED(CONFIG_SNMP_V2C),
	     "Neither CONFIG_SNMP_V1 nor CONFIG_SNMP_V2C is enabled");

/* Outcome of processing: error status and the 1-based index it refers to. */
struct snmp_status {
	int32_t error_status;
	int32_t error_index;
};

struct snmp_counters snmp_stats;

/* The community table until the application sets one */
static const struct snmp_community kconfig_communities[] = {
	{.name = CONFIG_SNMP_COMMUNITY_WRITE, .security_name = SNMP_SECURITY_NAME_WRITE},
	{.name = CONFIG_SNMP_COMMUNITY_READ, .security_name = SNMP_SECURITY_NAME_READ},
};

static const struct snmp_community *community_table = kconfig_communities;
static size_t community_count = ARRAY_SIZE(kconfig_communities);

/*
 * The community table and the policy of view-based access control are
 * replaced with access_lock held. A request and a notification hold it only
 * to note what they begin with, which they use to their end: a request,
 * because a thread that sends a notification may hold a lock which a callback
 * of the request waits for, and a notification, because a request does not
 * wait for one that is being sent. Whoever replaced one of the two waits for
 * the request and the notification in progress, the users that are left.
 */
static K_MUTEX_DEFINE(access_lock);
static K_CONDVAR_DEFINE(request_done);

/* The thread that processes a request, NULL between requests, and how many
 * requests there were.
 */
static k_tid_t processing_thread;
static uint32_t request_count;

/* What the request in progress began with */
static const struct snmp_community *request_communities;
static size_t request_community_count;
static const struct snmp_vacm_config *request_policy;

/*
 * Identifiers of the request being processed: the name of the binding at hand
 * and, with it, either the instance that follows it or an OID value to set.
 * Requests are processed one at a time, so they are static rather than on the
 * stack of the agent's thread, which then does not grow with
 * CONFIG_SNMP_OID_MAX_LEN.
 */
static uint32_t request_name[CONFIG_SNMP_OID_MAX_LEN];
static uint32_t request_oid[CONFIG_SNMP_OID_MAX_LEN];

static bool prefix_valid(const struct snmp_address_prefix *prefix)
{
	if (IS_ENABLED(CONFIG_NET_IPV4) && prefix->family == NET_AF_INET) {
		return prefix->len <= 32U;
	}

	if (IS_ENABLED(CONFIG_NET_IPV6) && prefix->family == NET_AF_INET6) {
		return prefix->len <= 128U;
	}

	return false;
}

/* Called for a valid prefix only, whose family is IPv4 or IPv6 */
static bool address_unspecified(const struct snmp_address_prefix *prefix)
{
	if (prefix->family == NET_AF_INET) {
		return net_ipv4_is_addr_unspecified(&prefix->in);
	}

	return net_ipv6_is_addr_unspecified(&prefix->in6);
}

static bool community_valid(const struct snmp_community *entry)
{
	size_t len;

	if (entry->name == NULL || entry->security_name == NULL) {
		return false;
	}

	len = strlen(entry->security_name);
	if (len == 0U || len > SNMP_SECURITY_NAME_MAX_LEN) {
		return false;
	}

	/* Only NULL means any address, not an empty list */
	if ((entry->sources == NULL) != (entry->source_count == 0U)) {
		return false;
	}

	for (size_t i = 0U; i < entry->source_count; i++) {
		if (!prefix_valid(&entry->sources[i])) {
			return false;
		}

		/* A length left out must not let the address stand for every
		 * address; an entry for notifications only does not use it
		 */
		if (!entry->notify_only && entry->sources[i].len == 0U &&
		    !address_unspecified(&entry->sources[i])) {
			return false;
		}
	}

	return true;
}

int snmp_agent_set_communities(const struct snmp_community *communities, size_t count)
{
	const struct snmp_community *table = communities;
	size_t n = count;
	int ret;

	if (table == NULL) {
		if (n != 0U) {
			return -EINVAL;
		}

		table = kconfig_communities;
		n = ARRAY_SIZE(kconfig_communities);
	}

	for (size_t i = 0U; i < n; i++) {
		if (!community_valid(&table[i])) {
			return -EINVAL;
		}
	}

	ret = snmp_access_replace_begin();
	if (ret != 0) {
		return ret;
	}

	community_table = table;
	community_count = n;
	snmp_access_replace_end();

	return 0;
}

/* Whether an address is in a prefix or, when exact, is its address, at its
 * port if it has one.
 */
static bool prefix_contains(const struct snmp_address_prefix *prefix,
			    const struct net_sockaddr *addr, bool exact)
{
	const uint8_t *bytes;
	const uint8_t *prefix_bytes;
	uint16_t port;
	uint8_t len;

	if (addr->sa_family != prefix->family) {
		return false;
	}

	if (IS_ENABLED(CONFIG_NET_IPV4) && addr->sa_family == NET_AF_INET) {
		bytes = net_sin(addr)->sin_addr.s4_addr;
		prefix_bytes = prefix->in.s4_addr;
		port = net_ntohs(net_sin(addr)->sin_port);
		len = 32U;
	} else if (IS_ENABLED(CONFIG_NET_IPV6) && addr->sa_family == NET_AF_INET6) {
		bytes = net_sin6(addr)->sin6_addr.s6_addr;
		prefix_bytes = prefix->in6.s6_addr;
		port = net_ntohs(net_sin6(addr)->sin6_port);
		len = 128U;
	} else {
		return false;
	}

	if (exact && prefix->port != 0U && prefix->port != port) {
		return false;
	}

	/* It compares the leading bits of an address of either family */
	return net_ipv6_is_prefix(bytes, prefix_bytes, exact ? len : prefix->len);
}

/* Whether a request from an address, or a notification to it, may use the
 * entry. An entry without sources accepts every address, and an address that
 * is not known is in no source. A notification uses no prefix length, RFC 3584
 * section 5.3: the address must be that of a source, and so must the port of a
 * source that has one.
 */
static bool source_allowed(const struct snmp_community *entry, const struct net_sockaddr *addr,
			   bool notification)
{
	if (entry->source_count == 0U) {
		return true;
	}

	if (addr == NULL) {
		return false;
	}

	for (size_t i = 0U; i < entry->source_count; i++) {
		if (prefix_contains(&entry->sources[i], addr, notification)) {
			return true;
		}
	}

	return false;
}

/* The entry of the community table of the request in progress that selects
 * its principal, or NULL when there is none.
 */
static const struct snmp_community *community_select(const uint8_t *community, size_t len,
						     const struct net_sockaddr *src)
{
	/* An empty community matches no entry */
	if (len == 0U) {
		return NULL;
	}

	for (size_t i = 0U; i < request_community_count; i++) {
		const struct snmp_community *entry = &request_communities[i];

		/* The community of a source that is not allowed is not looked at */
		if (!entry->notify_only && source_allowed(entry, src, false) &&
		    strlen(entry->name) == len && memcmp(entry->name, community, len) == 0) {
			return entry;
		}
	}

	return NULL;
}

static void snmp_access_lock(void)
{
	(void)k_mutex_lock(&access_lock, K_FOREVER);
}

static void snmp_access_unlock(void)
{
	(void)k_mutex_unlock(&access_lock);
}

int snmp_access_replace_begin(void)
{
	snmp_access_lock();

	/* The request it processes would never end */
	if (processing_thread == k_current_get()) {
		snmp_access_unlock();
		return -EDEADLK;
	}

	return 0;
}

void snmp_access_replace_end(void)
{
	uint32_t request = request_count;

	/* The request in progress goes on with what it began with. A later
	 * one uses what replaced it.
	 */
	while (processing_thread != NULL && request_count == request) {
		(void)k_condvar_wait(&request_done, &access_lock, K_FOREVER);
	}

	snmp_access_unlock();

	/* So does the notification that is being sent */
	if (IS_ENABLED(CONFIG_SNMP_NOTIFICATIONS)) {
		snmp_notify_wait();
	}
}

void snmp_access_get(struct snmp_access *access)
{
	snmp_access_lock();
	access->communities = community_table;
	access->community_count = community_count;
	access->policy = snmp_vacm_policy();
	snmp_access_unlock();
}

/* Note what a request uses until request_leave(). */
static void request_enter(void)
{
	snmp_access_lock();
	request_communities = community_table;
	request_community_count = community_count;
	request_policy = snmp_vacm_policy();
	request_count++;
	processing_thread = k_current_get();
	snmp_access_unlock();
}

static void request_leave(void)
{
	snmp_access_lock();
	processing_thread = NULL;
	(void)k_condvar_broadcast(&request_done);
	snmp_access_unlock();
}

const char *snmp_community_for_notification(const struct snmp_access *access,
					    const char *security_name,
					    const struct net_sockaddr *dst)
{
	for (size_t i = 0U; i < access->community_count; i++) {
		const struct snmp_community *entry = &access->communities[i];

		if (entry->name[0] != '\0' && strcmp(entry->security_name, security_name) == 0 &&
		    source_allowed(entry, dst, true)) {
			return entry->name;
		}
	}

	return NULL;
}

/*
 * Check every binding before any of them is acted on: a request that does
 * not parse is discarded as a whole rather than answered up to the failure.
 * A name with more than CONFIG_SNMP_OID_MAX_LEN sub-identifiers is
 * well-formed as long as it has no more than SNMP allows. A version 1
 * request carrying a Counter64 value is ill-formed by RFC 3584 4.2.2.1.
 */
static int validate_varbinds(const struct snmp_request *req)
{
	struct snmp_ber_reader list = req->varbinds;

	while (!snmp_ber_reader_at_end(&list)) {
		struct snmp_ber_reader vb;
		uint32_t *name = request_name;
		size_t name_len;
		uint8_t tag;
		int ret;

		ret = snmp_ber_read_sequence(&list, SNMP_BER_TAG_SEQUENCE, &vb);
		if (ret != 0) {
			return ret;
		}

		ret = snmp_ber_read_oid(&vb, name, CONFIG_SNMP_OID_MAX_LEN, &name_len);
		if (ret != 0 && ret != -EMSGSIZE) {
			return -EBADMSG;
		}

		ret = snmp_ber_peek_tag(&vb, &tag);
		if (ret != 0) {
			return ret;
		}

		if (req->version == SNMP_VERSION_V1 && tag == SNMP_BER_TAG_COUNTER64) {
			return -EBADMSG;
		}

		ret = snmp_ber_skip(&vb);
		if (ret != 0) {
			return ret;
		}

		if (!snmp_ber_reader_at_end(&vb)) {
			return -EBADMSG;
		}
	}

	return 0;
}

/* The PDU types of RFC 3416, from GetRequest-PDU to Report-PDU, with the
 * Trap-PDU of RFC 1157 in its place. A message whose PDU has another tag is
 * an encoding error, which snmpInASNParseErrs of RFC 3418 counts.
 */
static bool pdu_type_known(uint8_t pdu_type)
{
	return pdu_type >= SNMP_BER_TAG_GET_REQUEST && pdu_type <= SNMP_BER_TAG_REPORT;
}

/* The PDU types the agent answers. Any other known type is dropped before
 * its body is looked at: it is not an encoding error but a PDU no
 * application handles, which snmpUnknownPDUHandlers of RFC 3412 counts. The
 * agent sends no requests, so no response it receives is awaited either.
 * GetBulkRequest-PDU is no PDU of RFC 1157, but a version 1 message that
 * carries one is counted the same way rather than as an encoding error, one
 * of the choices RFC 3412 section 7.2 step 7 leaves to the implementation.
 */
static bool pdu_type_answered(uint8_t pdu_type, int32_t version)
{
	switch (pdu_type) {
	case SNMP_BER_TAG_GET_REQUEST:
	case SNMP_BER_TAG_GET_NEXT_REQUEST:
	case SNMP_BER_TAG_SET_REQUEST:
		return true;
	case SNMP_BER_TAG_GET_BULK_REQUEST:
		return version != SNMP_VERSION_V1;
	default:
		return false;
	}
}

int snmp_pdu_parse(struct snmp_ber_reader *msg, struct snmp_request *req)
{
	struct snmp_ber_reader pdu;
	size_t pdu_len;
	int ret;

	ret = snmp_ber_read_header(msg, &req->pdu_type, &pdu_len);
	if (ret != 0) {
		return ret;
	}

	snmp_ber_reader_init(&pdu, &msg->data[msg->pos], pdu_len);
	msg->pos += pdu_len;

	/* Nothing follows the PDU in its message */
	if (!snmp_ber_reader_at_end(msg)) {
		return -EBADMSG;
	}

	if (!pdu_type_known(req->pdu_type)) {
		return -EBADMSG;
	}

	if (!pdu_type_answered(req->pdu_type, req->version)) {
		return -ENOTSUP;
	}

	ret = snmp_ber_read_int32(&pdu, &req->request_id);
	if (ret != 0) {
		return ret;
	}

	ret = snmp_ber_read_int32(&pdu, &req->error_status);
	if (ret != 0) {
		return ret;
	}

	ret = snmp_ber_read_int32(&pdu, &req->error_index);
	if (ret != 0) {
		return ret;
	}

	ret = snmp_ber_read_sequence(&pdu, SNMP_BER_TAG_SEQUENCE, &req->varbinds);
	if (ret != 0) {
		return ret;
	}

	/* Nor the bindings in the PDU */
	if (!snmp_ber_reader_at_end(&pdu)) {
		return -EBADMSG;
	}

	return validate_varbinds(req);
}

/*
 * Parse the next variable binding. The value is left to
 * snmp_varbind_decode_value() in *value unless that is NULL.
 *
 * A name with more than CONFIG_SNMP_OID_MAX_LEN sub-identifiers is cut to
 * that many, which *cut reports unless it is NULL. No instance has such a
 * name, and since none has one longer than the part that is kept, the
 * instance that follows that part is also the one that follows the whole
 * name.
 */
static int parse_varbind(struct snmp_ber_reader *list, uint32_t *name, size_t *name_len, bool *cut,
			 struct snmp_ber_reader *value)
{
	struct snmp_ber_reader vb;
	int ret;

	ret = snmp_ber_read_sequence(list, SNMP_BER_TAG_SEQUENCE, &vb);
	if (ret != 0) {
		return ret;
	}

	ret = snmp_ber_read_oid(&vb, name, CONFIG_SNMP_OID_MAX_LEN, name_len);
	if (ret != 0 && ret != -EMSGSIZE) {
		return -EBADMSG;
	}

	if (cut != NULL) {
		*cut = (ret == -EMSGSIZE);
	}

	if (value == NULL) {
		return snmp_ber_skip(&vb);
	}

	*value = vb;

	return 0;
}

/* Write a binding that carries an exception under the name of the binding at
 * the reader's position. The name is copied as it is encoded, so that one the
 * agent had to cut is returned whole.
 */
static int write_exception(struct snmp_ber_writer *w, const struct snmp_ber_reader *at,
			   uint8_t exception)
{
	struct snmp_ber_reader list = *at;
	struct snmp_ber_reader vb;
	size_t saved = w->pos;
	const uint8_t *name;
	size_t name_len;
	int ret;

	/* The binding was validated or written by the agent, so this cannot fail. */
	ret = snmp_ber_read_sequence(&list, SNMP_BER_TAG_SEQUENCE, &vb);
	if (ret == 0) {
		ret = snmp_ber_read_octets(&vb, SNMP_BER_TAG_OID, &name, &name_len);
	}

	if (ret != 0) {
		return -EINVAL;
	}

	ret = snmp_ber_write_header(w, SNMP_BER_TAG_SEQUENCE,
				    snmp_ber_sizeof_octets(name_len) + snmp_ber_sizeof_empty());
	if (ret == 0) {
		ret = snmp_ber_write_octets(w, SNMP_BER_TAG_OID, name, name_len);
	}

	if (ret == 0) {
		ret = snmp_ber_write_empty(w, exception);
	}

	if (ret != 0) {
		w->pos = saved;
	}

	return ret;
}

/* Resolve the name of a request binding. A name that was cut names no
 * instance, whatever the part that was kept resolves to.
 */
static enum snmp_lookup_result lookup_name(const uint32_t *name, size_t name_len, bool cut,
					   const struct snmp_object **obj, void **row)
{
	enum snmp_lookup_result result = snmp_registry_lookup(name, name_len, obj, row);

	return (cut && result == SNMP_LOOKUP_FOUND) ? SNMP_LOOKUP_NO_SUCH_INSTANCE : result;
}

/* Copy the request's variable bindings unchanged, as SNMPv1 errors and SET
 * responses require.
 */
static int write_request_varbinds(struct snmp_ber_writer *w, const struct snmp_request *req)
{
	if (w->size - w->pos < req->varbinds.len) {
		return -EMSGSIZE;
	}

	memcpy(&w->buf[w->pos], req->varbinds.data, req->varbinds.len);
	w->pos += req->varbinds.len;

	return 0;
}

/* Map an SNMPv2c error status to the SNMPv1 one, RFC 3584 section 4.4. */
static int32_t v1_error_status(int32_t status)
{
	switch (status) {
	case SNMP_ERR_WRONG_VALUE:
	case SNMP_ERR_WRONG_ENCODING:
	case SNMP_ERR_WRONG_TYPE:
	case SNMP_ERR_WRONG_LENGTH:
	case SNMP_ERR_INCONSISTENT_VALUE:
		return SNMP_ERR_BAD_VALUE;
	case SNMP_ERR_NO_ACCESS:
	case SNMP_ERR_NO_CREATION:
	case SNMP_ERR_NOT_WRITABLE:
	case SNMP_ERR_AUTHORIZATION_ERROR:
	case SNMP_ERR_INCONSISTENT_NAME:
		return SNMP_ERR_NO_SUCH_NAME;
	case SNMP_ERR_RESOURCE_UNAVAILABLE:
	case SNMP_ERR_COMMIT_FAILED:
	case SNMP_ERR_UNDO_FAILED:
		return SNMP_ERR_GEN_ERR;
	default:
		return status;
	}
}

/* Error status for a getter that failed. */
static int32_t get_error_status(int ret)
{
	return (ret == -ENOENT) ? SNMP_ERR_NO_SUCH_NAME : SNMP_ERR_GEN_ERR;
}

/* Error status for a setter that failed its check phase. */
static int32_t check_error_status(int ret)
{
	switch (ret) {
	case -EMSGSIZE:
		return SNMP_ERR_WRONG_LENGTH;
	case -ERANGE:
		return SNMP_ERR_WRONG_VALUE;
	case -EACCES:
		return SNMP_ERR_NOT_WRITABLE;
	case -ENOENT:
		return SNMP_ERR_NO_CREATION;
	case -EBUSY:
		return SNMP_ERR_INCONSISTENT_VALUE;
	default:
		return SNMP_ERR_GEN_ERR;
	}
}

/* Status for a binding whose commit failed. Nothing is rolled back, so after
 * another binding was committed the failure is undoFailed. The index is that
 * of the binding here as well: the response of the version that has an
 * undoFailed leaves it out.
 */
static struct snmp_status commit_failure(int ret, int32_t index)
{
	if (index > 1) {
		return (struct snmp_status){SNMP_ERR_UNDO_FAILED, index};
	}

	return (struct snmp_status){(ret == -EIO) ? SNMP_ERR_COMMIT_FAILED : SNMP_ERR_GEN_ERR,
				    index};
}

/* Read an instance: the getter fills in a value of the object's type. */
static int get_value(const struct snmp_object *obj, void *row, struct snmp_value *val)
{
	val->type = obj->syntax;

	return obj->get(obj, row, val);
}

/*
 * Find the instance after oid that the filter does not leave out and whose
 * getter succeeds, and leave it in oid. An instance whose getter reports
 * -ENOENT vanished between enumeration and access and is skipped.
 *
 * Returns 0, -ENOENT at the end of the view, or the getter's error.
 */
static int fetch_next(uint32_t *oid, size_t *oid_len, struct snmp_value *val,
		      const struct snmp_registry_filter *filter)
{
	uint32_t *next = request_oid;
	size_t next_len;

	while (true) {
		const struct snmp_object *obj;
		void *row;
		int ret;

		obj = snmp_registry_next(oid, *oid_len, filter, next, &next_len, &row);
		if (obj == NULL) {
			return -ENOENT;
		}

		memcpy(oid, next, next_len * sizeof(uint32_t));
		*oid_len = next_len;

		/* An instance that vanished is passed over */
		ret = get_value(obj, row, val);
		if (ret != -ENOENT) {
			return ret;
		}
	}
}

/* Whether a view contains a potential instance of an object, which RFC 3416
 * 4.2.1 step (2) asks: instance 0 of a scalar, or any identifier below a
 * column. Neither rows nor getters are looked at.
 */
static bool object_in_view(const struct snmp_view *view, const struct snmp_object *obj)
{
	/* A GET does not use request_oid otherwise */
	uint32_t *instance = request_oid;

	if (obj->table != NULL) {
		return snmp_view_subtree(view, obj->oid, obj->oid_len) != SNMP_VIEW_NONE;
	}

	/* No request names an instance that long */
	if (obj->oid_len >= CONFIG_SNMP_OID_MAX_LEN) {
		return false;
	}

	memcpy(instance, obj->oid, obj->oid_len * sizeof(uint32_t));
	instance[obj->oid_len] = 0U;

	return snmp_view_contains(view, instance, obj->oid_len + 1U);
}

static struct snmp_status process_get(const struct snmp_request *req, const struct snmp_view *view,
				      struct snmp_ber_writer *w)
{
	struct snmp_ber_reader list = req->varbinds;
	bool v1 = (req->version == SNMP_VERSION_V1);
	bool too_big = false;
	int32_t index = 0;

	while (!snmp_ber_reader_at_end(&list)) {
		struct snmp_ber_reader binding = list;
		const struct snmp_object *obj;
		enum snmp_lookup_result found;
		uint32_t *name = request_name;
		size_t name_len;
		struct snmp_value val;
		uint8_t exception = 0U;
		void *row;
		bool cut;
		int ret;

		index++;

		if (parse_varbind(&list, name, &name_len, &cut, NULL) != 0) {
			return (struct snmp_status){SNMP_ERR_GEN_ERR, index};
		}

		/* A name outside the view is not looked up */
		if (snmp_view_contains(view, name, name_len)) {
			found = lookup_name(name, name_len, cut, &obj, &row);
		} else {
			found = SNMP_LOOKUP_NO_SUCH_INSTANCE;
			obj = snmp_registry_object(name, name_len);
		}

		/* RFC 3416 4.2.1 steps (2) and (3): no instance when the view has
		 * a potential instance of the object, else no object.
		 */
		if (found == SNMP_LOOKUP_NO_SUCH_INSTANCE && view != NULL &&
		    (obj == NULL || !object_in_view(view, obj))) {
			found = SNMP_LOOKUP_NO_SUCH_OBJECT;
		}

		switch (found) {
		case SNMP_LOOKUP_FOUND:
			/* Counter64 is not in view for version 1, RFC 3584 4.2.2.1. */
			if (v1 && obj->syntax == SNMP_TYPE_COUNTER64) {
				return (struct snmp_status){SNMP_ERR_NO_SUCH_NAME, index};
			}

			ret = get_value(obj, row, &val);
			if (ret == 0) {
				break;
			}

			if (v1 || ret != -ENOENT) {
				return (struct snmp_status){get_error_status(ret), index};
			}

			exception = SNMP_BER_TAG_NO_SUCH_INSTANCE;
			break;
		case SNMP_LOOKUP_NO_SUCH_OBJECT:
			if (v1) {
				return (struct snmp_status){SNMP_ERR_NO_SUCH_NAME, index};
			}

			exception = SNMP_BER_TAG_NO_SUCH_OBJECT;
			break;
		case SNMP_LOOKUP_NO_SUCH_INSTANCE:
		default:
			if (v1) {
				return (struct snmp_status){SNMP_ERR_NO_SUCH_NAME, index};
			}

			exception = SNMP_BER_TAG_NO_SUCH_INSTANCE;
			break;
		}

		if (exception != 0U) {
			ret = write_exception(w, &binding, exception);
		} else {
			ret = snmp_varbind_write(w, name, name_len, &val);
		}

		/* RFC 3416 4.2.1: the error of a later binding comes before
		 * tooBig, so the remaining ones are still looked at.
		 */
		if (ret == -EMSGSIZE) {
			too_big = true;
		} else if (ret == 0) {
			/* Answered */
		} else {
			return (struct snmp_status){SNMP_ERR_GEN_ERR, index};
		}
	}

	return (struct snmp_status){too_big ? SNMP_ERR_TOO_BIG : SNMP_ERR_NO_ERROR, 0};
}

/*
 * Answer the binding at the reader's position, which is moved past it, with
 * the instance that follows its name. Without one, the name is answered with
 * endOfMibView, which *end reports, unless the request is a version 1 one.
 *
 * Returns 0, -ENOENT at the end of the view of a version 1 request,
 * -EMSGSIZE when the response has no room for the binding, or -EIO.
 */
static int write_next(struct snmp_ber_writer *w, struct snmp_ber_reader *list, bool v1,
		      const struct snmp_registry_filter *filter, bool *end)
{
	struct snmp_ber_reader binding = *list;
	uint32_t *name = request_name;
	size_t name_len;
	struct snmp_value val;
	int ret;

	if (parse_varbind(list, name, &name_len, NULL, NULL) != 0) {
		return -EIO;
	}

	ret = fetch_next(name, &name_len, &val, filter);
	if (ret != 0 && ret != -ENOENT) {
		return -EIO;
	}

	*end = (ret == -ENOENT);
	if (!*end) {
		return snmp_varbind_write(w, name, name_len, &val);
	}

	return v1 ? -ENOENT : write_exception(w, &binding, SNMP_BER_TAG_END_OF_MIB_VIEW);
}

static struct snmp_status process_getnext(const struct snmp_request *req,
					  const struct snmp_view *view, struct snmp_ber_writer *w)
{
	struct snmp_ber_reader list = req->varbinds;
	bool v1 = (req->version == SNMP_VERSION_V1);
	const struct snmp_registry_filter filter = {.no_counter64 = v1, .view = view};
	bool too_big = false;
	int32_t index = 0;

	while (!snmp_ber_reader_at_end(&list)) {
		bool end;
		int ret;

		index++;

		/* As for GET, the error of a later binding comes before tooBig. */
		ret = write_next(w, &list, v1, &filter, &end);
		if (ret == -EMSGSIZE) {
			too_big = true;
		} else if (ret == 0) {
			/* Answered */
		} else {
			return (struct snmp_status){
				(ret == -ENOENT) ? SNMP_ERR_NO_SUCH_NAME : SNMP_ERR_GEN_ERR, index};
		}
	}

	return (struct snmp_status){too_big ? SNMP_ERR_TOO_BIG : SNMP_ERR_NO_ERROR, 0};
}

/* Whether the binding at the reader's position, one of a response, is an endOfMibView. */
static bool is_end_of_view(const struct snmp_ber_reader *at)
{
	struct snmp_ber_reader list = *at;
	struct snmp_ber_reader vb;
	uint8_t tag;

	return snmp_ber_read_sequence(&list, SNMP_BER_TAG_SEQUENCE, &vb) == 0 &&
	       snmp_ber_skip(&vb) == 0 && snmp_ber_peek_tag(&vb, &tag) == 0 &&
	       tag == SNMP_BER_TAG_END_OF_MIB_VIEW;
}

static struct snmp_status process_getbulk(const struct snmp_request *req,
					  const struct snmp_view *view, struct snmp_ber_writer *w)
{
	const struct snmp_registry_filter filter = {.view = view};
	struct snmp_ber_reader list = req->varbinds;
	int32_t non_repeaters = MAX(req->error_status, 0);
	int32_t max_repetitions = MAX(req->error_index, 0);
	bool all_ended = false;
	bool too_big = false;
	size_t fit = 0;
	int32_t index = 0;
	bool end;
	int ret;

	/* The non-repeaters are answered like a GETNEXT request. The error of
	 * one behind those that fit is reported like any other, so they are
	 * all resolved.
	 */
	while (!snmp_ber_reader_at_end(&list) && index < non_repeaters) {
		index++;

		ret = write_next(w, &list, false, &filter, &end);
		if (ret == -EMSGSIZE) {
			if (!too_big) {
				too_big = true;
				fit = w->pos;
			}
		} else if (ret == 0) {
			/* Answered */
		} else {
			return (struct snmp_status){SNMP_ERR_GEN_ERR, index};
		}
	}

	if (too_big) {
		/* A partial answer is still a valid one. It ends where the
		 * first binding is missing.
		 */
		w->pos = fit;

		return (struct snmp_status){SNMP_ERR_NO_ERROR, 0};
	}

	/*
	 * The first repetition answers the rest of the request's bindings and
	 * each further one those of the repetition before it, which it reads
	 * back from the response: no state is kept per repeater.
	 */
	for (int32_t rep = 0; rep < max_repetitions && !all_ended; rep++) {
		size_t start = w->pos;

		all_ended = true;
		index = non_repeaters;

		while (!snmp_ber_reader_at_end(&list)) {
			index++;

			if (rep > 0 && is_end_of_view(&list)) {
				/* RFC 3416 4.2.3: the name stays that of the last successor. */
				end = true;
				ret = write_exception(w, &list, SNMP_BER_TAG_END_OF_MIB_VIEW);
				(void)snmp_ber_skip(&list);
			} else {
				ret = write_next(w, &list, false, &filter, &end);
			}

			if (ret == -EMSGSIZE) {
				return (struct snmp_status){SNMP_ERR_NO_ERROR, 0};
			}

			if (ret != 0) {
				return (struct snmp_status){SNMP_ERR_GEN_ERR, index};
			}

			all_ended = all_ended && end;
		}

		snmp_ber_reader_init(&list, &w->buf[start], w->pos - start);
	}

	return (struct snmp_status){SNMP_ERR_NO_ERROR, 0};
}

/*
 * SET runs in two phases over the request, RFC 3416 4.2.5: every binding is
 * resolved, type checked and validated by its setter first, and only then are
 * the values committed in order. Nothing is rolled back: a commit that fails
 * after another binding was committed is reported as undoFailed.
 *
 * A binding is checked in the order of that section, whose steps the comments
 * number.
 */
static struct snmp_status process_set(const struct snmp_request *req, const struct snmp_view *view,
				      struct snmp_ber_writer *w)
{
	bool v1 = (req->version == SNMP_VERSION_V1);

	/* The response repeats the request's bindings; RFC 3416 4.2.5 asks for
	 * this to be checked before anything is changed.
	 */
	if (w->size - w->pos < req->varbinds.len) {
		return (struct snmp_status){SNMP_ERR_TOO_BIG, 0};
	}

	for (enum snmp_set_phase phase = SNMP_SET_CHECK; phase <= SNMP_SET_COMMIT; phase++) {
		struct snmp_ber_reader list = req->varbinds;
		int32_t index = 0;

		while (!snmp_ber_reader_at_end(&list)) {
			const struct snmp_object *obj;
			enum snmp_lookup_result found;
			struct snmp_ber_reader value;
			uint32_t *name = request_name;
			size_t name_len;
			struct snmp_value val;
			void *row;
			bool cut;
			int ret;

			index++;

			if (parse_varbind(&list, name, &name_len, &cut, &value) != 0) {
				return (struct snmp_status){SNMP_ERR_GEN_ERR, index};
			}

			/* (1): the name is outside the write view. */
			if (!snmp_view_contains(view, name, name_len)) {
				return (struct snmp_status){SNMP_ERR_NO_ACCESS, index};
			}

			/* (2): nothing of this name can be written, whatever the
			 * value.
			 */
			found = lookup_name(name, name_len, cut, &obj, &row);
			if (found == SNMP_LOOKUP_NO_SUCH_OBJECT || obj->set == NULL) {
				return (struct snmp_status){SNMP_ERR_NOT_WRITABLE, index};
			}

			/* Counter64 is not in view for version 1, RFC 3584 4.2.2.1. */
			if (v1 && obj->syntax == SNMP_TYPE_COUNTER64) {
				return (struct snmp_status){SNMP_ERR_NO_SUCH_NAME, index};
			}

			/* (3): not a value of the object's type. */
			ret = snmp_varbind_decode_value(&value, &val, request_oid);
			if (ret == -ENOTSUP || val.type != obj->syntax) {
				return (struct snmp_status){SNMP_ERR_WRONG_TYPE, index};
			}

			/* (4): a length no value of the type has. */
			if (ret == -EMSGSIZE) {
				return (struct snmp_status){SNMP_ERR_WRONG_LENGTH, index};
			}

			/* (5): the value does not decode as its tag demands, such
			 * as an INTEGER without content.
			 */
			if (ret != 0) {
				return (struct snmp_status){SNMP_ERR_WRONG_ENCODING, index};
			}

			/* (7): a row can never be created here. One that was
			 * there for the check and is gone for the commit is a
			 * commit that failed.
			 */
			if (found != SNMP_LOOKUP_FOUND) {
				if (phase == SNMP_SET_COMMIT) {
					return commit_failure(-EIO, index);
				}

				return (struct snmp_status){SNMP_ERR_NO_CREATION, index};
			}

			if (phase == SNMP_SET_CHECK) {
				ret = obj->set(obj, row, &val, SNMP_SET_CHECK);
				if (ret != 0) {
					return (struct snmp_status){check_error_status(ret), index};
				}

				continue;
			}

			ret = obj->set(obj, row, &val, SNMP_SET_COMMIT);
			if (ret != 0) {
				return commit_failure(ret, index);
			}
		}
	}

	if (write_request_varbinds(w, req) != 0) {
		return (struct snmp_status){SNMP_ERR_TOO_BIG, 0};
	}

	return (struct snmp_status){SNMP_ERR_NO_ERROR, 0};
}

static bool version_supported(int32_t version)
{
	switch (version) {
	case SNMP_VERSION_V1:
		return IS_ENABLED(CONFIG_SNMP_V1);
	case SNMP_VERSION_V2C:
		return IS_ENABLED(CONFIG_SNMP_V2C);
	default:
		return false;
	}
}

static size_t count_varbinds(const struct snmp_request *req)
{
	struct snmp_ber_reader list = req->varbinds;
	size_t count = 0U;

	while (!snmp_ber_reader_at_end(&list) && snmp_ber_skip(&list) == 0) {
		count++;
	}

	return count;
}

size_t snmp_pdu_head_size(const struct snmp_request *req, size_t out_size)
{
	return 2U * snmp_ber_sizeof_header(out_size) + snmp_ber_sizeof_int32(req->request_id) +
	       snmp_ber_sizeof_int32(SNMP_ERR_INCONSISTENT_NAME) +
	       snmp_ber_sizeof_int32((int32_t)count_varbinds(req));
}

/* Where the bindings of a response with this error index start. The head has
 * room for the index of the request's last binding; a shorter one leaves the
 * bindings that much more of the buffer.
 */
static size_t bindings_start(const struct snmp_request *req, size_t head, int32_t error_index)
{
	size_t room = snmp_ber_sizeof_int32((int32_t)count_varbinds(req));
	size_t used = snmp_ber_sizeof_int32(error_index);

	return (room > used) ? head - (room - used) : head;
}

int snmp_pdu_respond(const struct snmp_request *req, const struct snmp_principal *principal,
		     uint8_t *out, size_t out_size, size_t head, size_t *start, size_t *end)
{
	/* The view is checked for each binding, RFC 3413 3.2 step 5, so a
	 * request without bindings needs none.
	 */
	bool no_bindings = snmp_ber_reader_at_end(&req->varbinds);
	const struct snmp_view *view;
	struct snmp_status status;
	struct snmp_ber_writer w;
	bool allowed;
	size_t s;
	int ret;

	switch (req->pdu_type) {
	case SNMP_BER_TAG_GET_REQUEST:
	case SNMP_BER_TAG_GET_NEXT_REQUEST:
	case SNMP_BER_TAG_GET_BULK_REQUEST:
		allowed = snmp_access_view(request_policy, principal, SNMP_VIEW_READ, &view) ||
			  no_bindings;
		break;
	case SNMP_BER_TAG_SET_REQUEST:
		allowed = (snmp_access_view(request_policy, principal, SNMP_VIEW_WRITE, &view) ||
			   no_bindings) &&
			  IS_ENABLED(CONFIG_SNMP_SET_ENABLE);
		break;
	default:
		/* snmp_pdu_parse() lets no other type through. */
		return -ENOTSUP;
	}

	/* A response without an error has index zero. A SET is checked for
	 * the largest index instead: once its values are committed, the
	 * response has to fit whatever the commit reports.
	 */
	s = (req->pdu_type == SNMP_BER_TAG_SET_REQUEST) ? head : bindings_start(req, head, 0);
	snmp_ber_writer_init(&w, out, out_size);
	w.pos = s;

	if (!allowed) {
		/* RFC 3413 3.2 step 5: the principal has no view for the
		 * operation.
		 */
		snmp_stats.in_bad_community_uses++;
		status = (struct snmp_status){SNMP_ERR_AUTHORIZATION_ERROR, 0};
		if (req->version == SNMP_VERSION_V1 && !no_bindings) {
			/* RFC 3584 4.2.2.3 to 4.2.2.5: version 1 names the
			 * binding that caused the error, the first one
			 */
			status.error_index = 1;
		}
	} else if (req->pdu_type == SNMP_BER_TAG_GET_REQUEST) {
		status = process_get(req, view, &w);
	} else if (req->pdu_type == SNMP_BER_TAG_GET_NEXT_REQUEST) {
		status = process_getnext(req, view, &w);
	} else if (req->pdu_type == SNMP_BER_TAG_GET_BULK_REQUEST) {
		status = process_getbulk(req, view, &w);
	} else {
		status = process_set(req, view, &w);

		/* An instance outside the write view: the principal may not
		 * make this SET either
		 */
		if (status.error_status == SNMP_ERR_NO_ACCESS) {
			snmp_stats.in_bad_community_uses++;
		}
	}

	if (status.error_status != SNMP_ERR_NO_ERROR) {
		if (req->version == SNMP_VERSION_V1) {
			/* RFC 3584 4.2.2.5: with the index of the binding */
			status.error_status = v1_error_status(status.error_status);
		} else if (status.error_status == SNMP_ERR_UNDO_FAILED) {
			/* RFC 3416 4.2.5 */
			status.error_index = 0;
		} else {
			/* The status stands */
		}

		/* An error response repeats the request's bindings, except a
		 * tooBig of a later version, which carries none and also
		 * takes the place of an error response that does not fit.
		 * Version 1 has no response without the bindings, and a
		 * GETBULK is never answered with tooBig, RFC 3416 4.2.3.
		 */
		s = bindings_start(req, head, status.error_index);
		w.pos = s;
		if (status.error_status == SNMP_ERR_TOO_BIG && req->version != SNMP_VERSION_V1) {
			/* No bindings */
		} else if (write_request_varbinds(&w, req) == 0) {
			/* The bindings are written */
		} else if (req->version != SNMP_VERSION_V1 &&
			   req->pdu_type != SNMP_BER_TAG_GET_BULK_REQUEST) {
			status = (struct snmp_status){SNMP_ERR_TOO_BIG, 0};
		} else {
			snmp_stats.silent_drops++;
			LOG_DBG("Dropping request whose bindings do not fit");
			return -EMSGSIZE;
		}
	}

	ret = snmp_ber_prepend_header(out, &s, SNMP_BER_TAG_SEQUENCE, w.pos - s);
	if (ret == 0) {
		ret = snmp_ber_prepend_int32(out, &s, status.error_index);
	}

	if (ret == 0) {
		ret = snmp_ber_prepend_int32(out, &s, status.error_status);
	}

	if (ret == 0) {
		ret = snmp_ber_prepend_int32(out, &s, req->request_id);
	}

	if (ret == 0) {
		ret = snmp_ber_prepend_header(out, &s, SNMP_BER_TAG_RESPONSE, w.pos - s);
	}

	if (ret != 0) {
		/* The head was sized for these headers. */
		LOG_ERR("Response header does not fit");
		return -EMSGSIZE;
	}

	*start = s;
	*end = w.pos;

	return 0;
}

/* A version 1 or 2c message: the community string and the source address
 * select the principal. Between request_enter() and request_leave().
 */
static size_t process_community_message(struct snmp_ber_reader *msg, int32_t version,
					const struct net_sockaddr *src, uint8_t *out,
					size_t out_size, size_t *out_start)
{
	struct snmp_request req = {.version = version};
	const struct snmp_community *entry;
	struct snmp_principal principal;
	const uint8_t *community;
	size_t community_len;
	size_t head, start, end;
	int ret;

	if (snmp_ber_read_octets(msg, SNMP_BER_TAG_OCTET_STRING, &community, &community_len) != 0) {
		snmp_stats.in_asn_parse_errs++;
		LOG_DBG("Dropping malformed message");
		return 0U;
	}

	/* RFC 1157 section 4.1: the community is checked before the PDU is
	 * parsed, so nothing a sender without one supplies is decoded further.
	 */
	entry = community_select(community, community_len, src);
	if (entry == NULL) {
		snmp_stats.in_bad_community_names++;
		LOG_DBG("Dropping message with unknown community");
		if (IS_ENABLED(CONFIG_SNMP_NOTIFICATIONS)) {
			snmp_notify_authentication_failure();
		}
		return 0U;
	}

	ret = snmp_pdu_parse(msg, &req);
	if (ret == -ENOTSUP) {
		snmp_stats.unknown_pdu_handlers++;
		LOG_DBG("Dropping PDU type 0x%02x of a version %d message", req.pdu_type, version);
		return 0U;
	}

	if (ret != 0) {
		snmp_stats.in_asn_parse_errs++;
		LOG_DBG("Dropping malformed message");
		return 0U;
	}

	/* Space in front of the variable bindings for the headers that are
	 * prepended once their content length is known.
	 */
	head = snmp_ber_sizeof_header(out_size) + snmp_ber_sizeof_int32(version) +
	       snmp_ber_sizeof_octets(community_len) + snmp_pdu_head_size(&req, out_size);
	if (head >= out_size) {
		snmp_stats.silent_drops++;
		return 0U;
	}

	principal.security_model =
		(version == SNMP_VERSION_V1) ? SNMP_SECURITY_MODEL_V1 : SNMP_SECURITY_MODEL_V2C;
	principal.security_name = entry->security_name;
	if (snmp_pdu_respond(&req, &principal, out, out_size, head, &start, &end) != 0) {
		return 0U;
	}

	ret = snmp_ber_prepend_octets(out, &start, SNMP_BER_TAG_OCTET_STRING, community,
				      community_len);
	if (ret == 0) {
		ret = snmp_ber_prepend_int32(out, &start, version);
	}

	if (ret == 0) {
		ret = snmp_ber_prepend_header(out, &start, SNMP_BER_TAG_SEQUENCE, end - start);
	}

	if (ret != 0) {
		LOG_ERR("Response header does not fit");
		return 0U;
	}

	*out_start = start;

	return end - start;
}

size_t snmp_process_message(const struct net_sockaddr *src, const uint8_t *in, size_t in_len,
			    uint8_t *out, size_t out_size, size_t *out_start)
{
	struct snmp_ber_reader outer, msg;
	int32_t version;
	size_t len;

	snmp_stats.in_pkts++;

	snmp_ber_reader_init(&outer, in, in_len);

	/* The message is all that was received */
	if (snmp_ber_read_sequence(&outer, SNMP_BER_TAG_SEQUENCE, &msg) != 0 ||
	    !snmp_ber_reader_at_end(&outer) || snmp_ber_read_int32(&msg, &version) != 0) {
		snmp_stats.in_asn_parse_errs++;
		LOG_DBG("Dropping malformed message");
		return 0U;
	}

	if (!version_supported(version)) {
		snmp_stats.in_bad_versions++;
		LOG_DBG("Dropping version %d message", version);
		return 0U;
	}

	request_enter();

	len = process_community_message(&msg, version, src, out, out_size, out_start);

	request_leave();

	return len;
}
