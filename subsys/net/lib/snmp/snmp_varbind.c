/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* Variable bindings and their values in BER, RFC 3416 section 3. */

#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/net/snmp.h>

#include "snmp_ber.h"
#include "snmp_varbind.h"

int snmp_varbind_decode_value(struct snmp_ber_reader *vb, struct snmp_value *val, uint32_t *oid_buf)
{
	uint8_t tag;
	int ret;

	if (snmp_ber_peek_tag(vb, &tag) != 0) {
		return -ENOTSUP;
	}

	switch (tag) {
	case SNMP_BER_TAG_INTEGER:
		val->type = SNMP_TYPE_INTEGER;
		return snmp_ber_read_int32(vb, &val->i32);
	case SNMP_BER_TAG_OCTET_STRING:
		val->type = SNMP_TYPE_OCTET_STRING;
		return snmp_ber_read_octets(vb, tag, &val->octets.data, &val->octets.len);
	case SNMP_BER_TAG_NULL:
		val->type = SNMP_TYPE_NULL;
		return snmp_ber_read_empty(vb, tag);
	case SNMP_BER_TAG_OID:
		val->type = SNMP_TYPE_OID;
		val->oid.arcs = oid_buf;
		/* -EMSGSIZE: more sub-identifiers than the agent holds */
		return snmp_ber_read_oid(vb, oid_buf, CONFIG_SNMP_OID_MAX_LEN, &val->oid.len);
	case SNMP_BER_TAG_IPADDRESS:
		val->type = SNMP_TYPE_IPADDRESS;
		ret = snmp_ber_read_octets(vb, tag, &val->octets.data, &val->octets.len);
		if (ret == 0 && val->octets.len != 4U) {
			return -EMSGSIZE;
		}
		return ret;
	case SNMP_BER_TAG_COUNTER32:
		val->type = SNMP_TYPE_COUNTER32;
		return snmp_ber_read_uint32(vb, tag, &val->u32);
	case SNMP_BER_TAG_GAUGE32:
		val->type = SNMP_TYPE_GAUGE32;
		return snmp_ber_read_uint32(vb, tag, &val->u32);
	case SNMP_BER_TAG_TIMETICKS:
		val->type = SNMP_TYPE_TIMETICKS;
		return snmp_ber_read_uint32(vb, tag, &val->u32);
	case SNMP_BER_TAG_COUNTER64:
		val->type = SNMP_TYPE_COUNTER64;
		return snmp_ber_read_uint64(vb, tag, &val->u64);
	default:
		return -ENOTSUP;
	}
}

static size_t value_size(const struct snmp_value *val)
{
	switch (val->type) {
	case SNMP_TYPE_INTEGER:
		return snmp_ber_sizeof_int32(val->i32);
	case SNMP_TYPE_OCTET_STRING:
	case SNMP_TYPE_IPADDRESS:
		return snmp_ber_sizeof_octets(val->octets.len);
	case SNMP_TYPE_NULL:
		return snmp_ber_sizeof_empty();
	case SNMP_TYPE_OID:
		return snmp_ber_sizeof_oid(val->oid.arcs, val->oid.len);
	case SNMP_TYPE_COUNTER32:
	case SNMP_TYPE_GAUGE32:
	case SNMP_TYPE_TIMETICKS:
		return snmp_ber_sizeof_uint32(val->u32);
	case SNMP_TYPE_COUNTER64:
		return snmp_ber_sizeof_uint64(val->u64);
	default:
		return 0U;
	}
}

static int write_value(struct snmp_ber_writer *w, const struct snmp_value *val)
{
	switch (val->type) {
	case SNMP_TYPE_INTEGER:
		return snmp_ber_write_int32(w, val->i32);
	case SNMP_TYPE_OCTET_STRING:
		return snmp_ber_write_octets(w, SNMP_BER_TAG_OCTET_STRING, val->octets.data,
					     val->octets.len);
	case SNMP_TYPE_IPADDRESS:
		return snmp_ber_write_octets(w, SNMP_BER_TAG_IPADDRESS, val->octets.data,
					     val->octets.len);
	case SNMP_TYPE_NULL:
		return snmp_ber_write_empty(w, SNMP_BER_TAG_NULL);
	case SNMP_TYPE_OID:
		return snmp_ber_write_oid(w, val->oid.arcs, val->oid.len);
	case SNMP_TYPE_COUNTER32:
		return snmp_ber_write_uint32(w, SNMP_BER_TAG_COUNTER32, val->u32);
	case SNMP_TYPE_GAUGE32:
		return snmp_ber_write_uint32(w, SNMP_BER_TAG_GAUGE32, val->u32);
	case SNMP_TYPE_TIMETICKS:
		return snmp_ber_write_uint32(w, SNMP_BER_TAG_TIMETICKS, val->u32);
	case SNMP_TYPE_COUNTER64:
		return snmp_ber_write_uint64(w, SNMP_BER_TAG_COUNTER64, val->u64);
	default:
		return -EINVAL;
	}
}

size_t snmp_varbind_size(const uint32_t *name, size_t name_len, const struct snmp_value *val)
{
	size_t name_size = snmp_ber_sizeof_oid(name, name_len);
	size_t val_size = value_size(val);

	if (name_size == 0U || val_size == 0U) {
		return 0U;
	}

	return snmp_ber_sizeof_element(name_size + val_size);
}

int snmp_varbind_write(struct snmp_ber_writer *w, const uint32_t *name, size_t name_len,
		       const struct snmp_value *val)
{
	size_t saved = w->pos;
	size_t name_size = snmp_ber_sizeof_oid(name, name_len);
	size_t val_size = value_size(val);
	int ret;

	if (name_size == 0U || val_size == 0U) {
		return -EINVAL;
	}

	ret = snmp_ber_write_header(w, SNMP_BER_TAG_SEQUENCE, name_size + val_size);
	if (ret == 0) {
		ret = snmp_ber_write_oid(w, name, name_len);
	}

	if (ret == 0) {
		ret = write_value(w, val);
	}

	if (ret != 0) {
		w->pos = saved;
	}

	return ret;
}
