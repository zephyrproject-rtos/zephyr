/*
 * Copyright (c) 2020 Friedt Professional Engineering Services, Inc
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <ctype.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include <zephyr/net/net_context.h>
#include <zephyr/net/net_core.h>
#include <zephyr/net/net_log.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/dns_sd.h>
#include <zephyr/sys/util.h>
#include <zephyr/kernel.h>

#include "dns_pack.h"
#include "dns_sd.h"

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_dns_sd, CONFIG_DNS_SD_LOG_LEVEL);

const char dns_sd_empty_txt[1];
const uint16_t dns_sd_port_zero;

#ifndef CONFIG_NET_TEST

static size_t service_proto_size(const struct dns_sd_rec *inst);
static bool label_is_valid(const char *label, size_t label_size);
static int add_a_record(const struct dns_sd_rec *inst, uint32_t ttl,
			uint16_t host_offset, uint32_t addr,
			uint8_t *buf,
			uint16_t buf_offset, uint16_t buf_size);
static int add_ptr_record(const struct dns_sd_rec *inst, uint32_t ttl,
			  uint8_t *buf, uint16_t buf_offset,
			  uint16_t buf_size,
			  uint16_t *service_offset,
			  uint16_t *instance_offset,
			  uint16_t *domain_offset);
static int add_txt_record(const struct dns_sd_rec *inst, uint32_t ttl,
			  uint16_t instance_offset, uint8_t *buf,
			  uint16_t buf_offset, uint16_t buf_size);
static int add_aaaa_record(const struct dns_sd_rec *inst, uint32_t ttl,
			   uint16_t host_offset, const uint8_t addr[16],
			   uint8_t *buf, uint16_t buf_offset,
			   uint16_t buf_size);
static int add_srv_record(const struct dns_sd_rec *inst, uint32_t ttl,
			  uint16_t instance_offset,
			  uint16_t domain_offset,
			  uint8_t *buf, uint16_t buf_offset,
			  uint16_t buf_size,
			  uint16_t *host_offset);
static bool rec_is_valid(const struct dns_sd_rec *inst);

#endif /* CONFIG_NET_TEST */

/**
 * Calculate the size of a DNS-SD service
 *
 * This macro calculates the size of the DNS-SD service for a DNS
 * Resource Record (RR).
 *
 * For example, if there is a service called 'My Foo'._http._tcp.local.,
 * then the returned size is 18. That is broken down as shown below.
 *
 * - 1 byte for the size of "_http"
 * - 5 bytes for the value of "_http"
 * - 1 byte for the size of "_tcp"
 * - 4 bytes for the value of "_tcp"
 * - 1 byte for the size of "local"
 * - 5 bytes for the value of "local"
 * - 1 byte for the trailing NUL terminator '\0'
 *
 * @param ref the DNS-SD record
 * @return the size of the DNS-SD service for a DNS Resource Record
 */
size_t service_proto_size(const struct dns_sd_rec *ref)
{
	return 0
	       + DNS_LABEL_LEN_SIZE + strlen(ref->service)
	       + DNS_LABEL_LEN_SIZE + strlen(ref->proto)
	       + DNS_LABEL_LEN_SIZE + strlen(ref->domain)
	       + DNS_LABEL_LEN_SIZE
	;
}

/**
 * Check Label Validity according to RFC 1035, Section 3.5
 *
 * <label> ::= <letter> [ [ <ldh-str> ] <let-dig> ]
 * <ldh-str> ::= <let-dig-hyp> | <let-dig-hyp> <ldh-str>
 * <let-dig-hyp> ::= <let-dig> | -
 * <let-dig> ::= <letter> | <digit>
 * <letter> ::= [a-zA-Z]
 * <digit> ::= [0-9]
 */
bool label_is_valid(const char *label, size_t label_size)
{
	size_t i;

	if (label == NULL) {
		NET_DBG("label is NULL");
		return false;
	}

	if (label_size == 0) {
		/* automatically calculate the length of the string */
		label_size = strlen(label);
	}

	if (label_size < DNS_LABEL_MIN_SIZE ||
	    label_size > DNS_LABEL_MAX_SIZE) {
		NET_DBG("label invalid size (%zu, min: %u, max: %u)",
			 label_size,
			 DNS_LABEL_MIN_SIZE,
			 DNS_LABEL_MAX_SIZE);
		return false;
	}

	for (i = 0; i < label_size; ++i) {
		if (isalpha((int)label[i]) != 0) {
			continue;
		}

		if (i > 0) {
			if (isdigit((int)label[i]) != 0) {
				continue;
			}

			if ('-' == label[i]) {
				continue;
			}
		}

		NET_DBG("label '%s' contains illegal byte 0x%02x", label, label[i]);
		return false;
	}

	return true;
}

static bool instance_is_valid(const char *instance)
{
	size_t i;
	size_t instance_size;

	if (instance == NULL) {
		NET_DBG("instance is NULL");
		return false;
	}

	instance_size = strlen(instance);
	if (instance_size < DNS_SD_INSTANCE_MIN_SIZE) {
		NET_DBG("instance '%s' is too small (%zu, min: %u)",
			instance, instance_size,
			DNS_SD_INSTANCE_MIN_SIZE);
		return false;
	}

	if (instance_size > DNS_SD_INSTANCE_MAX_SIZE) {
		NET_DBG("instance '%s' is too big (%zu, max: %u)",
			instance, instance_size,
			DNS_SD_INSTANCE_MAX_SIZE);
		return false;
	}

	for (i = 0; i < instance_size; ++i) {
		/* RFC 6763 Section 4.1.1 */
		if (instance[i] <= 0x1f ||
		    instance[i] == 0x7f) {
			NET_DBG(
				"instance '%s' contains illegal byte 0x%02x",
				instance, instance[i]);
			return false;
		}
	}

	return instance_size;
}

static bool service_is_valid(const char *service)
{
	size_t service_size;

	if (service == NULL) {
		NET_DBG("service is NULL");
		return false;
	}

	service_size = strlen(service);
	if (service_size < DNS_SD_SERVICE_MIN_SIZE) {
		NET_DBG("service '%s' is too small (%zu, min: %u)",
			service, service_size, DNS_SD_SERVICE_MIN_SIZE);
		return false;
	}

	if (service_size > DNS_SD_SERVICE_MAX_SIZE) {
		NET_DBG("service '%s' is too big (%zu, max: %u)",
			service, service_size, DNS_SD_SERVICE_MAX_SIZE);
		return false;
	}

	if (service[0] != DNS_SD_SERVICE_PREFIX) {
		NET_DBG("service '%s' invalid (no leading underscore)",
			service);
		return false;
	}

	if (!label_is_valid(&service[1], service_size - 1)) {
		NET_DBG("service '%s' contains invalid characters",
			service);
		return false;
	}

	return service_size;
}

static bool proto_is_valid(const char *proto)
{
	size_t proto_size;

	if (proto == NULL) {
		NET_DBG("proto is NULL");
		return false;
	}

	proto_size = strlen(proto);
	if (proto_size != DNS_SD_PROTO_SIZE) {
		NET_DBG("proto '%s' wrong size (%zu, exp: %u)",
			proto, proto_size, DNS_SD_PROTO_SIZE);
		return false;
	}

	if (!(strncasecmp("_tcp", proto, DNS_SD_PROTO_SIZE) == 0 ||
	      strncasecmp("_udp", proto, DNS_SD_PROTO_SIZE) == 0)) {
		/* RFC 1034 Section 3.1 */
		NET_DBG("proto '%s' is invalid (not _tcp or _udp)",
			proto);
		return false;
	}

	return proto_size;
}

static bool domain_is_valid(const char *domain)
{
	size_t domain_size;

	if (domain == NULL) {
		NET_DBG("domain is NULL");
		return false;
	}

	domain_size = strlen(domain);
	if (domain_size < DNS_SD_DOMAIN_MIN_SIZE) {
		NET_DBG("domain '%s' is too small (%zu, min: %u)",
			domain, domain_size, DNS_SD_DOMAIN_MIN_SIZE);
		return false;
	}

	if (domain_size > DNS_SD_DOMAIN_MAX_SIZE) {
		NET_DBG("domain '%s' is too big (%zu, max: %u)",
			domain, domain_size, DNS_SD_DOMAIN_MAX_SIZE);
		return false;
	}

	if (!label_is_valid(domain, domain_size)) {
		NET_DBG("domain '%s' contains invalid characters",
			domain);
		return false;
	}

	return domain_size;
}

/**
 * Check DNS SD Record for validity
 *
 * Our records are in the form <Instance>.<Service>.<Proto>.<Domain>
 *
 * Currently, <Subdomain>.<Domain> services are not supported.
 */
bool rec_is_valid(const struct dns_sd_rec *inst)
{
	return true
	       && inst != NULL
	       && instance_is_valid(inst->instance)
	       && service_is_valid(inst->service)
	       && proto_is_valid(inst->proto)
	       && domain_is_valid(inst->domain)
	       && inst->text != NULL
	       && inst->port != NULL
	;
}

bool dns_sd_rec_is_valid(const struct dns_sd_rec *rec)
{
	return rec_is_valid(rec);
}

int add_a_record(const struct dns_sd_rec *inst, uint32_t ttl,
		 uint16_t host_offset, uint32_t addr, uint8_t *buf,
		 uint16_t buf_offset, uint16_t buf_size)
{
	uint16_t total_size;
	struct dns_rr *rr;
	struct dns_a_rdata *rdata;
	uint16_t inst_offs;
	uint16_t offset = buf_offset;

	if ((DNS_SD_PTR_MASK & host_offset) != 0) {
		NET_DBG("offset %u too big for message compression",
			host_offset);
		return -E2BIG;
	}

	/* First, calculate that there is enough space in the buffer */
	total_size =
		/* pointer to .<Instance>.local. */
		2 + sizeof(*rr) + sizeof(*rdata);

	if (offset > buf_size || total_size >= buf_size - offset) {
		NET_DBG("Buffer too small. required: %u available: %d",
			total_size, (int)buf_size - (int)offset);
		return -ENOSPC;
	}

	/* insert a pointer to the instance + service name */
	inst_offs = host_offset;
	inst_offs |= DNS_SD_PTR_MASK;
	inst_offs = net_htons(inst_offs);
	memcpy(&buf[offset], &inst_offs, sizeof(inst_offs));
	offset += sizeof(inst_offs);

	rr = (struct dns_rr *)&buf[offset];
	rr->type = net_htons(DNS_RR_TYPE_A);
	rr->class_ = net_htons(DNS_CLASS_IN | DNS_CLASS_FLUSH);
	rr->ttl = net_htonl(ttl);
	rr->rdlength = net_htons(sizeof(*rdata));
	offset += sizeof(*rr);

	rdata = (struct dns_a_rdata *)&buf[offset];
	rdata->address = net_htonl(addr);
	offset += sizeof(*rdata);

	__ASSERT_NO_MSG(total_size == offset - buf_offset);

	return offset - buf_offset;
}

int add_ptr_record(const struct dns_sd_rec *inst, uint32_t ttl,
		   uint8_t *buf, uint16_t buf_offset, uint16_t buf_size,
		   uint16_t *service_offset, uint16_t *instance_offset,
		   uint16_t *domain_offset)
{
	uint8_t i;
	int name_size;
	struct dns_rr *rr;
	uint16_t svc_offs;
	uint16_t inst_offs;
	uint16_t dom_offs;
	size_t label_size;
	uint16_t sp_size;
	uint16_t offset = buf_offset;
	const char *labels[] = {
		inst->instance,
		inst->service,
		inst->proto,
		inst->domain,
	};

	/* First, ensure that labels and full name are within spec */
	if (!rec_is_valid(inst)) {
		return -EINVAL;
	}

	sp_size = service_proto_size(inst);

	/*
	 * Next, calculate that there is enough space in the buffer.
	 *
	 * We require that this is the first time names will appear in the
	 * DNS message. Message Compression is used in subsequent
	 * calculations.
	 *
	 * That is the reason there is an output variable for
	 * service_offset and instance_offset.
	 *
	 * For more information on DNS Message Compression, see
	 * RFC 1035, Section 4.1.4.
	 */
	name_size =
		/* uncompressed. e.g. "._foo._tcp.local." */
		sp_size +
		sizeof(*rr)
		/* compressed e.g. .My Foo" followed by (DNS_SD_PTR_MASK | 0x0abc) */
		+ 1 + strlen(inst->instance) + 2;

	if (offset > buf_size || name_size >= buf_size - offset) {
		NET_DBG("Buffer too small. required: %u available: %d",
			name_size, (int)buf_size - (int)offset);
		return -ENOSPC;
	}

	svc_offs = offset;
	if ((svc_offs & DNS_SD_PTR_MASK) != 0) {
		NET_DBG("offset %u too big for message compression",
			svc_offs);
		return -E2BIG;
	}

	inst_offs = offset + sp_size + sizeof(*rr);
	if ((inst_offs & DNS_SD_PTR_MASK) != 0) {
		NET_DBG("offset %u too big for message compression",
			inst_offs);
		return -E2BIG;
	}

	dom_offs = offset + sp_size - 1 -
		   strlen(inst->domain) - 1;

	/* Finally, write output with confidence that doing so is safe */

	*service_offset = svc_offs;
	*instance_offset = inst_offs;
	*domain_offset = dom_offs;

	/* copy the service name. e.g. "._foo._tcp.local." */
	for (i = 1; i < ARRAY_SIZE(labels); ++i) {
		label_size = strlen(labels[i]);
		buf[offset++] = strlen(labels[i]);
		memcpy(&buf[offset], labels[i], label_size);
		offset += label_size;
		if (i == ARRAY_SIZE(labels) - 1) {
			/* terminator */
			buf[offset++] = '\0';
		}
	}

	__ASSERT_NO_MSG(svc_offs + sp_size == offset);

	rr = (struct dns_rr *)&buf[offset];
	rr->type = net_htons(DNS_RR_TYPE_PTR);
	rr->class_ = net_htons(DNS_CLASS_IN);
	rr->ttl = net_htonl(ttl);
	rr->rdlength = net_htons(
		DNS_LABEL_LEN_SIZE +
		strlen(inst->instance)
		+ DNS_POINTER_SIZE);
	offset += sizeof(*rr);

	__ASSERT_NO_MSG(inst_offs == offset);

	/* copy the instance size, value, and add a pointer */
	label_size = strlen(inst->instance);
	buf[offset++] = label_size;
	memcpy(&buf[offset], inst->instance, label_size);
	offset += label_size;

	svc_offs |= DNS_SD_PTR_MASK;
	svc_offs = net_htons(svc_offs);
	memcpy(&buf[offset], &svc_offs, sizeof(svc_offs));
	offset += sizeof(svc_offs);

	__ASSERT_NO_MSG(name_size == offset - buf_offset);

	return offset - buf_offset;
}

int add_txt_record(const struct dns_sd_rec *inst, uint32_t ttl,
		   uint16_t instance_offset, uint8_t *buf,
		   uint16_t buf_offset, uint16_t buf_size)
{
	uint16_t total_size;
	struct dns_rr *rr;
	uint16_t inst_offs;
	uint16_t offset = buf_offset;

	if ((DNS_SD_PTR_MASK & instance_offset) != 0) {
		NET_DBG("offset %u too big for message compression",
			instance_offset);
		return -E2BIG;
	}

	/* First, calculate that there is enough space in the buffer */
	total_size =
		/* pointer to .<Instance>.<Service>.<Protocol>.local. */
		DNS_POINTER_SIZE + sizeof(*rr) + dns_sd_txt_size(inst);

	if (offset > buf_size || total_size >= buf_size - offset) {
		NET_DBG("Buffer too small. required: %u available: %d",
			total_size, (int)buf_size - (int)offset);
		return -ENOSPC;
	}

	/* insert a pointer to the instance + service name */
	inst_offs = instance_offset;
	inst_offs |= DNS_SD_PTR_MASK;
	inst_offs = net_htons(inst_offs);
	memcpy(&buf[offset], &inst_offs, sizeof(inst_offs));
	offset += sizeof(inst_offs);

	rr = (struct dns_rr *)&buf[offset];
	rr->type = net_htons(DNS_RR_TYPE_TXT);
	rr->class_ = net_htons(DNS_CLASS_IN | DNS_CLASS_FLUSH);
	rr->ttl = net_htonl(ttl);
	rr->rdlength = net_htons(dns_sd_txt_size(inst));
	offset += sizeof(*rr);

	memcpy(&buf[offset], inst->text, dns_sd_txt_size(inst));
	offset += dns_sd_txt_size(inst);

	__ASSERT_NO_MSG(total_size == offset - buf_offset);

	return offset - buf_offset;
}

int add_aaaa_record(const struct dns_sd_rec *inst, uint32_t ttl,
		    uint16_t host_offset, const uint8_t addr[16],
		    uint8_t *buf, uint16_t buf_offset, uint16_t buf_size)
{
	uint16_t total_size;
	struct dns_rr *rr;
	struct dns_aaaa_rdata *rdata;
	uint16_t inst_offs;
	uint16_t offset = buf_offset;

	if ((DNS_SD_PTR_MASK & host_offset) != 0) {
		NET_DBG("offset %u too big for message compression",
			host_offset);
		return -E2BIG;
	}

	/* First, calculate that there is enough space in the buffer */
	total_size =
		/* pointer to .<Instance>.local. */
		DNS_POINTER_SIZE + sizeof(*rr) + sizeof(*rdata);

	if (offset > buf_size || total_size >= buf_size - offset) {
		NET_DBG("Buffer too small. required: %u available: %d",
			total_size, (int)buf_size - (int)offset);
		return -ENOSPC;
	}

	/* insert a pointer to the instance + service name */
	inst_offs = host_offset;
	inst_offs |= DNS_SD_PTR_MASK;
	inst_offs = net_htons(inst_offs);
	memcpy(&buf[offset], &inst_offs, sizeof(inst_offs));
	offset += sizeof(inst_offs);

	rr = (struct dns_rr *)&buf[offset];
	rr->type = net_htons(DNS_RR_TYPE_AAAA);
	rr->class_ = net_htons(DNS_CLASS_IN | DNS_CLASS_FLUSH);
	rr->ttl = net_htonl(ttl);
	rr->rdlength = net_htons(sizeof(*rdata));
	offset += sizeof(*rr);

	rdata = (struct dns_aaaa_rdata *)&buf[offset];
	memcpy(rdata->address, addr, sizeof(*rdata));
	offset += sizeof(*rdata);

	__ASSERT_NO_MSG(total_size == offset - buf_offset);

	return offset - buf_offset;
}

struct answer_addr_ctx {
	uint8_t *buf;
	uint16_t buf_offset;
	uint16_t buf_size;
	union {
		const struct net_in_addr *skip_addr4;
		const struct net_in6_addr *skip_addr6;
	};
	int answer_count;
	const struct dns_sd_rec *inst;
	uint16_t host_offset;
	enum dns_rr_type qtype;
};

static void answer_addr_cb(struct net_if *iface, struct net_if_addr *ifaddr,
			   void *user_data)
{
	struct answer_addr_ctx *ctx = (struct answer_addr_ctx *)user_data;
	int ret;

	if (ifaddr->addr_state != NET_ADDR_PREFERRED &&
	    ifaddr->addr_state != NET_ADDR_DEPRECATED) {
		return;
	}

	if (ctx->qtype == DNS_RR_TYPE_AAAA) {
		if (ctx->skip_addr6 != NULL &&
		    net_ipv6_addr_cmp(&ifaddr->address.in6_addr, ctx->skip_addr6)) {
			/* Already included */
			return;
		}

		ret = add_aaaa_record(ctx->inst, DNS_SD_AAAA_TTL, ctx->host_offset,
				      ifaddr->address.in6_addr.s6_addr,
				      ctx->buf, ctx->buf_offset, ctx->buf_size);
	} else {
		if (ctx->skip_addr4 != NULL &&
		    net_ipv4_addr_cmp(&ifaddr->address.in_addr, ctx->skip_addr4)) {
			/* Already included */
			return;
		}

		ret = add_a_record(ctx->inst, DNS_SD_A_TTL, ctx->host_offset,
				   net_htonl(ifaddr->address.in_addr.s_addr),
				   ctx->buf, ctx->buf_offset, ctx->buf_size);
	}

	if (ret > 0) {
		ctx->buf_offset += ret;
		ctx->answer_count++;
	} else {
		NET_DBG("Not enough buffer space to include additional A/AAAA record");
	}
}


int add_remaining_a_records(struct net_if *iface, const struct dns_sd_rec *inst,
			    uint16_t host_offset, const struct net_in_addr *addr4,
			    uint8_t *buf, uint16_t *buf_offset, uint16_t buf_size)
{
	struct answer_addr_ctx ctx = {
		.buf = buf,
		.buf_offset = *buf_offset,
		.buf_size = buf_size,
		.skip_addr4 = addr4,
		.answer_count = 0,
		.inst = inst,
		.host_offset = host_offset,
		.qtype = DNS_RR_TYPE_A,
	};

	if (iface == NULL) {
		return 0;
	}

	net_if_ipv4_addr_foreach(iface, answer_addr_cb, &ctx);

	*buf_offset = ctx.buf_offset;

	return ctx.answer_count;
}

int add_remaining_aaaa_records(struct net_if *iface, const struct dns_sd_rec *inst,
			       uint16_t host_offset, const struct net_in6_addr *addr6,
			       uint8_t *buf, uint16_t *buf_offset, uint16_t buf_size)
{
	struct answer_addr_ctx ctx = {
		.buf = buf,
		.buf_offset = *buf_offset,
		.buf_size = buf_size,
		.skip_addr6 = addr6,
		.answer_count = 0,
		.inst = inst,
		.host_offset = host_offset,
		.qtype = DNS_RR_TYPE_AAAA,
	};

	if (iface == NULL) {
		return 0;
	}

	net_if_ipv6_addr_foreach(iface, answer_addr_cb, &ctx);

	*buf_offset = ctx.buf_offset;

	return ctx.answer_count;
}

int add_srv_record(const struct dns_sd_rec *inst, uint32_t ttl,
		   uint16_t instance_offset, uint16_t domain_offset,
		   uint8_t *buf, uint16_t buf_offset, uint16_t buf_size,
		   uint16_t *host_offset)
{
	uint16_t total_size;
	struct dns_rr *rr;
	struct dns_srv_rdata *rdata;
	size_t label_size;
	uint16_t inst_offs;
	uint16_t offset = buf_offset;

	if ((DNS_SD_PTR_MASK & instance_offset) != 0) {
		NET_DBG("offset %u too big for message compression",
			instance_offset);
		return -E2BIG;
	}

	if ((DNS_SD_PTR_MASK & domain_offset) != 0) {
		NET_DBG("offset %u too big for message compression",
			domain_offset);
		return -E2BIG;
	}

	/* First, calculate that there is enough space in the buffer */
	total_size =
		/* pointer to .<Instance>.<Service>.<Protocol>.local. */
		DNS_POINTER_SIZE + sizeof(*rr)
		+ sizeof(*rdata)
		/* .<Instance> */
		+ DNS_LABEL_LEN_SIZE
		+ strlen(inst->instance)
		/* pointer to .local. */
		+ DNS_POINTER_SIZE;

	if (offset > buf_size || total_size >= buf_size - offset) {
		NET_DBG("Buffer too small. required: %u available: %d",
			total_size, (int)buf_size - (int)offset);
		return -ENOSPC;
	}

	/* insert a pointer to the instance + service name */
	inst_offs = instance_offset;
	inst_offs |= DNS_SD_PTR_MASK;
	inst_offs = net_htons(inst_offs);
	memcpy(&buf[offset], &inst_offs, sizeof(inst_offs));
	offset += sizeof(inst_offs);

	rr = (struct dns_rr *)&buf[offset];
	rr->type = net_htons(DNS_RR_TYPE_SRV);
	rr->class_ = net_htons(DNS_CLASS_IN | DNS_CLASS_FLUSH);
	rr->ttl = net_htonl(ttl);
	/* .<Instance>.local. */
	rr->rdlength = net_htons(sizeof(*rdata) + DNS_LABEL_LEN_SIZE
			     + strlen(inst->instance) +
			     DNS_POINTER_SIZE);
	offset += sizeof(*rr);

	rdata = (struct dns_srv_rdata *)&buf[offset];
	rdata->priority = 0;
	rdata->weight = 0;
	rdata->port = *(inst->port);
	offset += sizeof(*rdata);

	*host_offset = offset;

	label_size = strlen(inst->instance);
	buf[offset++] = label_size;
	memcpy(&buf[offset], inst->instance, label_size);
	offset += label_size;

	domain_offset |= DNS_SD_PTR_MASK;
	domain_offset = net_htons(domain_offset);
	memcpy(&buf[offset], &domain_offset, sizeof(domain_offset));
	offset += sizeof(domain_offset);

	__ASSERT_NO_MSG(total_size == offset - buf_offset);

	return offset - buf_offset;
}

#ifndef CONFIG_NET_TEST
static bool port_in_use_sockaddr(uint16_t proto, uint16_t port,
	const struct net_sockaddr *addr)
{
	const struct net_sockaddr_in any = {
		.sin_family = NET_AF_INET,
		.sin_addr.s_addr = NET_INADDR_ANY,
	};
	const struct net_sockaddr_in6 any6 = {
		.sin6_family = NET_AF_INET6,
		.sin6_addr = net_in6addr_any,
	};
	const struct net_sockaddr *anyp =
		(addr->sa_family == NET_AF_INET)
		? (const struct net_sockaddr *) &any
		: (const struct net_sockaddr *) &any6;

	return net_socket_port_in_use(proto, port, addr) ||
	       net_socket_port_in_use(proto, port, anyp);
}

static bool port_in_use(uint16_t proto, uint16_t port,
			const struct net_in_addr *addr4,
			const struct net_in6_addr *addr6)
{
	bool ret = false;

	if (addr4 != NULL) {
		struct net_sockaddr_in sa = { 0 };

		sa.sin_family = NET_AF_INET;
		sa.sin_addr = *addr4;

		ret = port_in_use_sockaddr(proto, port,
					   (struct net_sockaddr *)&sa);
		if (ret) {
			goto out;
		}
	}

	if (addr6 != NULL) {
		struct net_sockaddr_in6 sa = { 0 };

		sa.sin6_family = NET_AF_INET6;
		sa.sin6_addr = *addr6;

		ret = port_in_use_sockaddr(proto, port,
					   (struct net_sockaddr *)&sa);
		if (ret) {
			goto out;
		}
	}

out:
	return ret;
}
#else /* CONFIG_NET_TEST */
static inline bool port_in_use(uint16_t proto, uint16_t port, const struct net_in_addr *addr4,
	const struct net_in6_addr *addr6)
{
	ARG_UNUSED(port);
	ARG_UNUSED(addr4);
	ARG_UNUSED(addr6);
	return true;
}
#endif /* CONFIG_NET_TEST */

/* Where the records of an answer start: right after the header, or after the
 * question that the caller wrote there for a legacy unicast query.
 */
static uint16_t records_offset(const struct dns_sd_legacy_query *legacy)
{
	return sizeof(struct dns_header) + (legacy != NULL ? legacy->question_len : 0U);
}

/* RFC 6762 6.7 and 10.2: a legacy querier would read the cache flush bit as
 * part of the class, and keeps what it caches for as long as the record says,
 * since it hears no announcement that would correct it. Each of the count
 * records between offset and end gets a plain class and a time to live of at
 * most DNS_SD_LEGACY_TTL seconds.
 */
static void make_records_legacy(uint8_t *buf, uint16_t offset, uint16_t end, uint16_t count)
{
	struct dns_rr *rr;
	uint8_t label;

	while (count-- > 0U) {
		/* The owner name: labels up to the root label, or up to a pointer */
		do {
			if (offset >= end) {
				return;
			}

			label = buf[offset];
			if ((label & NS_CMPRSFLGS) == NS_CMPRSFLGS) {
				offset += DNS_POINTER_SIZE;
				break;
			}

			offset += DNS_LABEL_LEN_SIZE + label;
		} while (label != 0U);

		if (offset > end || end - offset < sizeof(*rr)) {
			return;
		}

		rr = (struct dns_rr *)&buf[offset];
		rr->class_ = net_htons(net_ntohs(rr->class_) & ~DNS_CLASS_FLUSH);
		if (net_ntohl(rr->ttl) > DNS_SD_LEGACY_TTL) {
			rr->ttl = net_htonl(DNS_SD_LEGACY_TTL);
		}

		offset += sizeof(*rr) + net_ntohs(rr->rdlength);
	}
}

/* Gives an answer whose header and records are written, up to end, the form of
 * the query it answers. A multicast answer keeps identifier zero and no
 * question, RFC 6762 18.1. An answer to a legacy unicast query repeats its
 * identifier and the question the caller wrote, and its records take the form
 * make_records_legacy() gives them.
 */
static void finish_answer(uint8_t *buf, uint16_t end, const struct dns_sd_legacy_query *legacy)
{
	struct dns_header *rsp = (struct dns_header *)buf;

	if (legacy == NULL) {
		return;
	}

	rsp->id = net_htons(legacy->id);
	rsp->qdcount = net_htons(1U);

	make_records_legacy(buf, records_offset(legacy), end,
			    net_ntohs(rsp->ancount) + net_ntohs(rsp->arcount));
}

bool dns_sd_same_four_tuple(const struct dns_sd_rec *a, const struct dns_sd_rec *b)
{
	return strcasecmp(a->instance, b->instance) == 0 &&
	       strcasecmp(a->service, b->service) == 0 &&
	       strcasecmp(a->proto, b->proto) == 0 &&
	       strcasecmp(a->domain, b->domain) == 0;
}

bool dns_sd_same_service_type(const struct dns_sd_rec *a, const struct dns_sd_rec *b)
{
	return strcasecmp(a->service, b->service) == 0 &&
	       strcasecmp(a->proto, b->proto) == 0 &&
	       strcasecmp(a->domain, b->domain) == 0;
}

static int add_ptr_record_compressed(const struct dns_sd_rec *inst, uint32_t ttl,
				     uint16_t service_offset, uint8_t *buf,
				     uint16_t buf_offset, uint16_t buf_size,
				     uint16_t *instance_offset)
{
	struct dns_rr *rr;
	uint16_t svc_ptr;
	uint16_t inst_offs;
	size_t inst_len;
	size_t needed;
	uint16_t offset = buf_offset;

	if (!rec_is_valid(inst)) {
		return -EINVAL;
	}

	if ((DNS_SD_PTR_MASK & service_offset) != 0U) {
		NET_DBG("offset %u too big for message compression", service_offset);
		return -E2BIG;
	}

	inst_len = strlen(inst->instance);
	needed = DNS_POINTER_SIZE + sizeof(*rr) + DNS_LABEL_LEN_SIZE + inst_len + DNS_POINTER_SIZE;

	if (offset > buf_size || needed > buf_size - offset) {
		NET_DBG("Buffer too small. required: %zu available: %d",
			needed, (int)buf_size - (int)offset);
		return -ENOSPC;
	}

	inst_offs = offset + DNS_POINTER_SIZE + sizeof(*rr);
	if ((DNS_SD_PTR_MASK & inst_offs) != 0U) {
		NET_DBG("offset %u too big for message compression", inst_offs);
		return -E2BIG;
	}

	*instance_offset = inst_offs;

	svc_ptr = net_htons(service_offset | DNS_SD_PTR_MASK);
	memcpy(&buf[offset], &svc_ptr, sizeof(svc_ptr));
	offset += sizeof(svc_ptr);

	rr = (struct dns_rr *)&buf[offset];
	rr->type = net_htons(DNS_RR_TYPE_PTR);
	rr->class_ = net_htons(DNS_CLASS_IN);
	rr->ttl = net_htonl(ttl);
	rr->rdlength = net_htons(DNS_LABEL_LEN_SIZE + inst_len + DNS_POINTER_SIZE);
	offset += sizeof(*rr);

	buf[offset++] = inst_len;
	memcpy(&buf[offset], inst->instance, inst_len);
	offset += inst_len;

	memcpy(&buf[offset], &svc_ptr, sizeof(svc_ptr));
	offset += sizeof(svc_ptr);

	return offset - buf_offset;
}

/*
 * RFC 6763 Section 12.1
 *
 * When including a DNS-SD Service Instance Enumeration or Selective
 * Instance Enumeration (subtype) PTR record in a response packet, the
 * server/responder SHOULD include the following additional records:
 *
 * o  The SRV record(s) named in the PTR rdata.
 * o  The TXT record(s) named in the PTR rdata.
 * o  All address records (type "A" and "AAAA") named in the SRV rdata.
 */
static int add_ptr_additionals(struct net_if *iface, const struct dns_sd_rec *inst,
			       uint16_t instance_offset, uint16_t domain_offset,
			       const struct net_in_addr *addr4,
			       const struct net_in6_addr *addr6, uint8_t *buf,
			       uint16_t *offset, uint16_t buf_size, uint16_t *extra_count)
{
	uint16_t host_offset = 0U;
	uint32_t tmp;
	int r;

	r = add_txt_record(inst, DNS_SD_TXT_TTL, instance_offset, buf, *offset, buf_size);
	if (r < 0) {
		return r;
	}
	(*extra_count)++;
	*offset += r;

	r = add_srv_record(inst, DNS_SD_SRV_TTL, instance_offset, domain_offset,
			   buf, *offset, buf_size, &host_offset);
	if (r < 0) {
		return r;
	}
	(*extra_count)++;
	*offset += r;

	if (addr6 != NULL && !net_ipv6_is_addr_unspecified(addr6)) {
		r = add_aaaa_record(inst, DNS_SD_AAAA_TTL, host_offset,
				    addr6->s6_addr, buf, *offset, buf_size);
		if (r < 0) {
			return r;
		}
		(*extra_count)++;
		*offset += r;
	}

	if (addr4 != NULL && !net_ipv4_is_addr_unspecified(addr4)) {
		tmp = net_htonl(*(addr4->s4_addr32));
		r = add_a_record(inst, DNS_SD_A_TTL, host_offset, tmp,
				 buf, *offset, buf_size);
		if (r < 0) {
			return r;
		}
		(*extra_count)++;
		*offset += r;
	}

	if (IS_ENABLED(CONFIG_NET_IPV6)) {
		/* Best effort here, include AAAA records for the remaining IPv6
		 * addresses if they fit.
		 */
		r = add_remaining_aaaa_records(iface, inst, host_offset, addr6,
					       buf, offset, buf_size);
		/* offset was updated inside the function */
		*extra_count += r;
	}

	if (IS_ENABLED(CONFIG_NET_IPV4)) {
		/* Best effort here, include A records for the remaining IPv4
		 * addresses if they fit.
		 */
		r = add_remaining_a_records(iface, inst, host_offset, addr4,
					    buf, offset, buf_size);
		/* offset was updated inside the function */
		*extra_count += r;
	}

	return 0;
}

static __noinline int dns_sd_handle_ptr_query_multi(struct net_if *iface,
						    const struct dns_sd_rec *const *records,
						    size_t count,
						    const struct net_in_addr *addr4,
						    const struct net_in6_addr *addr6,
						    uint8_t *buf, uint16_t buf_size,
						    const struct dns_sd_legacy_query *legacy,
						    bool truncated)
{
	uint16_t inst_off[DNS_SD_LEGACY_MAX_RECORDS];
	uint16_t emitted_idx[DNS_SD_LEGACY_MAX_RECORDS];
	uint16_t service_offset = 0U;
	uint16_t domain_offset = 0U;
	uint16_t offset = records_offset(legacy);
	struct dns_header *rsp = (struct dns_header *)buf;
	uint16_t emitted = 0U;
	uint16_t extra_count = 0U;
	bool tc = false;
	int last_err = -EHOSTDOWN;
	int r;

	memset(rsp, 0, sizeof(*rsp));

	/* Pass 1: encode all matching Answer PTR records */
	for (size_t i = 0U; i < count; i++) {
		const struct dns_sd_rec *inst = records[i];
		uint16_t instance_offset;
		bool duplicate = false;

		r = dns_sd_service_is_available(inst, addr4, addr6);
		if (r < 0) {
			last_err = r;
			continue;
		}

		for (uint16_t j = 0U; j < emitted; j++) {
			if (dns_sd_same_four_tuple(records[emitted_idx[j]], inst)) {
				duplicate = true;
				break;
			}
		}
		if (duplicate) {
			continue;
		}

		if (emitted == 0U) {
			r = add_ptr_record(inst, DNS_SD_PTR_TTL, buf, offset, buf_size,
					   &service_offset, &instance_offset, &domain_offset);
			if (r < 0) {
				if (r == -ENOSPC || r == -E2BIG) {
					return r;
				}
				last_err = r;
				continue;
			}
		} else {
			if (emitted >= DNS_SD_LEGACY_MAX_RECORDS) {
				tc = true;
				break;
			}

			r = add_ptr_record_compressed(inst, DNS_SD_PTR_TTL, service_offset,
						      buf, offset, buf_size, &instance_offset);
			if (r < 0) {
				if (r == -ENOSPC || r == -E2BIG) {
					tc = true;
					break;
				}
				last_err = r;
				continue;
			}
		}

		inst_off[emitted] = instance_offset;
		emitted_idx[emitted] = (uint16_t)i;
		emitted++;
		offset += r;
	}

	if (emitted == 0U) {
		return last_err;
	}

	/* Pass 2: encode per-instance [TXT, SRV, A/AAAA] Additionals */
	if (!tc) {
		for (uint16_t k = 0U; k < emitted; k++) {
			const struct dns_sd_rec *inst = records[emitted_idx[k]];

			r = add_ptr_additionals(iface, inst, inst_off[k], domain_offset,
						addr4, addr6, buf, &offset,
						buf_size, &extra_count);
			if (r < 0) {
				break;
			}
		}
	}

	rsp->ancount = net_htons(emitted);
	rsp->arcount = net_htons(extra_count);
	rsp->flags = net_htons(BIT(15) | BIT(10) | ((tc || truncated) ? BIT(9) : 0U));

	finish_answer(buf, offset, legacy);

	return offset;
}

int dns_sd_handle_ptr_query_batch(struct net_if *iface,
				  const struct dns_sd_rec *const *records,
				  size_t count,
				  const struct net_in_addr *addr4,
				  const struct net_in6_addr *addr6,
				  uint8_t *buf, uint16_t buf_size,
				  bool announce,
				  const struct dns_sd_legacy_query *legacy,
				  bool truncated)
{
	uint16_t instance_offset;
	uint16_t service_offset;
	uint16_t domain_offset;
	uint16_t offset = records_offset(legacy);
	struct dns_header *rsp = (struct dns_header *)buf;
	uint16_t extra_count = 0U;
	int r;

	if (records == NULL || count == 0U || count > UINT16_MAX ||
	    (count > 1U && (legacy == NULL || announce))) {
		return -EINVAL;
	}

	if (buf_size < sizeof(*rsp)) {
		return -ENOSPC;
	}

	if (count > 1U) {
		return dns_sd_handle_ptr_query_multi(iface, records, count, addr4, addr6,
						     buf, buf_size, legacy, truncated);
	}

	/* Single-record fast path: no batch arrays on the stack (important for
	 * multicast on constrained 1536-byte socket service stacks).
	 */
	memset(rsp, 0, sizeof(*rsp));

	r = dns_sd_service_is_available(records[0], addr4, addr6);
	if (r < 0) {
		return r;
	}

	r = add_ptr_record(records[0], DNS_SD_PTR_TTL, buf, offset, buf_size,
			   &service_offset, &instance_offset, &domain_offset);
	if (r < 0) {
		return r;
	}
	offset += r;

	r = add_ptr_additionals(iface, records[0], instance_offset, domain_offset,
				addr4, addr6, buf, &offset, buf_size, &extra_count);
	if (r < 0 && legacy == NULL) {
		return r;
	}

	/*
	 * RFC 6762 Section 8.3
	 *
	 * Unlike a response to an explicit query, an unsolicited announcement
	 * MUST place every record being announced in the Answer Section, not
	 * the Additional Record Section. When @p announce is true, the SRV,
	 * TXT and address records above are counted towards ancount instead
	 * of arcount to reflect this.
	 */
	if (announce) {
		rsp->ancount = net_htons(1U + extra_count);
	} else {
		rsp->ancount = net_htons(1U);
		rsp->arcount = net_htons(extra_count);
	}

	rsp->flags = net_htons(BIT(15) | BIT(10) |
			       (truncated && legacy != NULL ? BIT(9) : 0U));

	finish_answer(buf, offset, legacy);

	return offset;
}

int dns_sd_handle_ptr_query(struct net_if *iface, const struct dns_sd_rec *inst,
			    const struct net_in_addr *addr4, const struct net_in6_addr *addr6,
			    uint8_t *buf, uint16_t buf_size, bool announce,
			    const struct dns_sd_legacy_query *legacy)
{
	return dns_sd_handle_ptr_query_batch(iface, &inst, 1U, addr4, addr6,
					     buf, buf_size, announce, legacy, false);
}

int dns_sd_handle_service_type_enum_batch(const struct dns_sd_rec *const *records,
					  size_t count,
					  const struct net_in_addr *addr4,
					  const struct net_in6_addr *addr6,
					  uint8_t *buf, uint16_t buf_size,
					  const struct dns_sd_legacy_query *legacy,
					  bool truncated)
{
	static const char query[] = { "\x09_services\x07_dns-sd\x04_udp\x05local" };
	uint16_t emitted_idx[DNS_SD_LEGACY_MAX_RECORDS];
	uint16_t offset = records_offset(legacy);
	uint16_t owner_offset = 0U;
	uint16_t domain_offset = 0U;
	uint16_t emitted = 0U;
	bool tc = false;
	int last_err = -EHOSTDOWN;
	const bool strict = (count == 1U);
	struct dns_header *const rsp = (struct dns_header *)buf;

	if (records == NULL || count == 0U || count > UINT16_MAX ||
	    (count > 1U && legacy == NULL)) {
		return -EINVAL;
	}

	if (buf_size < sizeof(*rsp)) {
		return -ENOSPC;
	}

	memset(rsp, 0, sizeof(*rsp));

	for (size_t i = 0U; i < count; i++) {
		const struct dns_sd_rec *inst = records[i];
		uint16_t service_size;
		size_t owner_len;
		size_t rdata_len;
		size_t record_size;
		struct dns_rr *rr;
		uint16_t dom_ptr;
		int r;

		r = dns_sd_service_is_available(inst, addr4, addr6);
		if (r < 0) {
			if (strict) {
				return r;
			}
			last_err = r;
			continue;
		}

		if (!strict) {
			bool duplicate = false;

			for (uint16_t j = 0U; j < emitted; j++) {
				if (dns_sd_same_service_type(records[emitted_idx[j]], inst)) {
					duplicate = true;
					break;
				}
			}
			if (duplicate) {
				continue;
			}
		}

		if (emitted >= DNS_SD_LEGACY_MAX_RECORDS) {
			tc = true;
			break;
		}

		service_size = strlen(inst->service);
		owner_len = (emitted == 0U) ? sizeof(query) : DNS_POINTER_SIZE;
		rdata_len = DNS_LABEL_LEN_SIZE + service_size +
			    DNS_LABEL_LEN_SIZE + DNS_SD_PROTO_SIZE +
			    DNS_POINTER_SIZE;
		record_size = owner_len + sizeof(*rr) + rdata_len;

		if (offset > buf_size || record_size > buf_size - offset) {
			NET_DBG("Buffer too small. required: %zu available: %d",
				record_size, (int)buf_size - (int)offset);
			if (emitted == 0U) {
				return -ENOSPC;
			}
			tc = true;
			break;
		}

		if (emitted == 0U) {
			if ((offset & DNS_SD_PTR_MASK) != 0U ||
			    ((offset + sizeof(query) - sizeof("\x05local")) &
			     DNS_SD_PTR_MASK) != 0U) {
				return -E2BIG;
			}
			owner_offset = offset;
			domain_offset = DNS_SD_PTR_MASK |
					(offset + sizeof(query) - sizeof("\x05local"));
			memcpy(&buf[offset], query, sizeof(query));
			offset += sizeof(query);
		} else {
			uint16_t owner_ptr = net_htons(owner_offset | DNS_SD_PTR_MASK);

			memcpy(&buf[offset], &owner_ptr, sizeof(owner_ptr));
			offset += sizeof(owner_ptr);
		}

		rr = (struct dns_rr *)&buf[offset];
		rr->type = net_htons(DNS_RR_TYPE_PTR);
		rr->class_ = net_htons(DNS_CLASS_IN);
		rr->ttl = net_htonl(DNS_SD_PTR_TTL);
		rr->rdlength = net_htons(rdata_len);
		offset += sizeof(*rr);

		buf[offset++] = service_size;
		memcpy(&buf[offset], inst->service, service_size);
		offset += service_size;
		buf[offset++] = DNS_SD_PROTO_SIZE;
		memcpy(&buf[offset], inst->proto, DNS_SD_PROTO_SIZE);
		offset += DNS_SD_PROTO_SIZE;
		dom_ptr = net_htons(domain_offset);
		memcpy(&buf[offset], &dom_ptr, sizeof(dom_ptr));
		offset += sizeof(dom_ptr);

		emitted_idx[emitted++] = (uint16_t)i;
	}

	if (emitted == 0U) {
		return last_err;
	}

	/* Set the Response and AA bits, plus TC on legacy Answer truncation */
	rsp->flags = net_htons(BIT(15) | BIT(10) |
			       ((tc || truncated) && legacy != NULL ? BIT(9) : 0U));
	rsp->ancount = net_htons(emitted);

	finish_answer(buf, offset, legacy);

	return offset;
}

int dns_sd_handle_service_type_enum(const struct dns_sd_rec *inst, const struct net_in_addr *addr4,
				    const struct net_in6_addr *addr6, uint8_t *buf,
				    uint16_t buf_size, const struct dns_sd_legacy_query *legacy)
{
	return dns_sd_handle_service_type_enum_batch(&inst, 1U, addr4, addr6,
						     buf, buf_size, legacy, false);
}

int dns_sd_service_is_available(const struct dns_sd_rec *inst,
				const struct net_in_addr *addr4,
				const struct net_in6_addr *addr6)
{
	uint16_t proto;

	if (!rec_is_valid(inst)) {
		return -EINVAL;
	}

	if (*(inst->port) == 0U) {
		return -EHOSTDOWN;
	}

	if (strncmp("_tcp", inst->proto, DNS_SD_PROTO_SIZE) == 0) {
		proto = NET_IPPROTO_TCP;
	} else if (strncmp("_udp", inst->proto, DNS_SD_PROTO_SIZE) == 0) {
		proto = NET_IPPROTO_UDP;
	} else {
		return -EINVAL;
	}

	if (!port_in_use(proto, net_ntohs(*(inst->port)), addr4, addr6)) {
		return -EHOSTDOWN;
	}

	return 0;
}

static int add_instance_name(const struct dns_sd_rec *inst, uint8_t *buf,
			     uint16_t buf_offset, uint16_t buf_size,
			     uint16_t *domain_offset)
{
	const char *const labels[] = {
		inst->instance,
		inst->service,
		inst->proto,
		inst->domain,
	};
	size_t name_size = 1U;
	uint16_t offset = buf_offset;

	ARRAY_FOR_EACH(labels, i) {
		name_size += DNS_LABEL_LEN_SIZE + strlen(labels[i]);
	}

	if (offset > buf_size || name_size > buf_size - offset) {
		return -ENOSPC;
	}

	ARRAY_FOR_EACH(labels, i) {
		size_t label_size = strlen(labels[i]);

		if (domain_offset != NULL && i == ARRAY_SIZE(labels) - 1U) {
			*domain_offset = offset;
		}

		buf[offset++] = label_size;
		memcpy(&buf[offset], labels[i], label_size);
		offset += label_size;
	}

	buf[offset++] = '\0';

	return offset - buf_offset;
}

int dns_sd_handle_srv_query(struct net_if *iface, const struct dns_sd_rec *inst,
			    const struct net_in_addr *addr4,
			    const struct net_in6_addr *addr6,
			    uint8_t *buf, uint16_t buf_size,
			    const struct dns_sd_legacy_query *legacy)
{
	struct dns_header *rsp = (struct dns_header *)buf;
	struct dns_srv_rdata *rdata;
	struct dns_rr *rr;
	uint16_t domain_offset;
	uint16_t host_offset;
	uint16_t offset = records_offset(legacy);
	uint16_t additional_count = 0U;
	uint16_t compressed_domain;
	size_t instance_size;
	size_t record_size;
	uint32_t tmp;
	int ret;

	ret = dns_sd_service_is_available(inst, addr4, addr6);
	if (ret < 0) {
		return ret;
	}

	memset(rsp, 0, sizeof(*rsp));

	ret = add_instance_name(inst, buf, offset, buf_size, &domain_offset);
	if (ret < 0) {
		return ret;
	}
	offset += ret;

	instance_size = strlen(inst->instance);
	record_size = sizeof(*rr) + sizeof(*rdata) + DNS_LABEL_LEN_SIZE +
		      instance_size + DNS_POINTER_SIZE;
	if (offset > buf_size || record_size > buf_size - offset) {
		return -ENOSPC;
	}

	rr = (struct dns_rr *)&buf[offset];
	rr->type = net_htons(DNS_RR_TYPE_SRV);
	rr->class_ = net_htons(DNS_CLASS_IN | DNS_CLASS_FLUSH);
	rr->ttl = net_htonl(DNS_SD_SRV_TTL);
	rr->rdlength = net_htons(sizeof(*rdata) + DNS_LABEL_LEN_SIZE +
				 instance_size + DNS_POINTER_SIZE);
	offset += sizeof(*rr);

	rdata = (struct dns_srv_rdata *)&buf[offset];
	rdata->priority = 0U;
	rdata->weight = 0U;
	rdata->port = *(inst->port);
	offset += sizeof(*rdata);

	host_offset = offset;
	buf[offset++] = instance_size;
	memcpy(&buf[offset], inst->instance, instance_size);
	offset += instance_size;

	compressed_domain = net_htons(domain_offset | DNS_SD_PTR_MASK);
	memcpy(&buf[offset], &compressed_domain, sizeof(compressed_domain));
	offset += sizeof(compressed_domain);

	if (addr6 != NULL && !net_ipv6_is_addr_unspecified(addr6)) {
		ret = add_aaaa_record(inst, DNS_SD_AAAA_TTL, host_offset, addr6->s6_addr,
				      buf, offset, buf_size);
		if (ret < 0) {
			return ret;
		}

		additional_count++;
		offset += ret;
	}

	if (addr4 != NULL && !net_ipv4_is_addr_unspecified(addr4)) {
		tmp = net_htonl(*(addr4->s4_addr32));
		ret = add_a_record(inst, DNS_SD_A_TTL, host_offset, tmp, buf, offset,
				   buf_size);
		if (ret < 0) {
			return ret;
		}

		additional_count++;
		offset += ret;
	}

	if (IS_ENABLED(CONFIG_NET_IPV6)) {
		ret = add_remaining_aaaa_records(iface, inst, host_offset, addr6,
					       buf, &offset, buf_size);
		additional_count += ret;
	}

	if (IS_ENABLED(CONFIG_NET_IPV4)) {
		ret = add_remaining_a_records(iface, inst, host_offset, addr4,
					    buf, &offset, buf_size);
		additional_count += ret;
	}

	rsp->flags = net_htons(BIT(15) | BIT(10));
	rsp->ancount = net_htons(1U);
	rsp->arcount = net_htons(additional_count);

	finish_answer(buf, offset, legacy);

	return offset;
}

int dns_sd_handle_txt_query(const struct dns_sd_rec *inst,
			    const struct net_in_addr *addr4,
			    const struct net_in6_addr *addr6,
			    uint8_t *buf, uint16_t buf_size,
			    const struct dns_sd_legacy_query *legacy)
{
	struct dns_header *rsp = (struct dns_header *)buf;
	struct dns_rr *rr;
	uint16_t offset = records_offset(legacy);
	size_t record_size;
	int ret;

	ret = dns_sd_service_is_available(inst, addr4, addr6);
	if (ret < 0) {
		return ret;
	}

	memset(rsp, 0, sizeof(*rsp));

	ret = add_instance_name(inst, buf, offset, buf_size, NULL);
	if (ret < 0) {
		return ret;
	}
	offset += ret;

	record_size = sizeof(*rr) + dns_sd_txt_size(inst);
	if (offset > buf_size || record_size > buf_size - offset) {
		return -ENOSPC;
	}

	rr = (struct dns_rr *)&buf[offset];
	rr->type = net_htons(DNS_RR_TYPE_TXT);
	rr->class_ = net_htons(DNS_CLASS_IN | DNS_CLASS_FLUSH);
	rr->ttl = net_htonl(DNS_SD_TXT_TTL);
	rr->rdlength = net_htons(dns_sd_txt_size(inst));
	offset += sizeof(*rr);

	memcpy(&buf[offset], inst->text, dns_sd_txt_size(inst));
	offset += dns_sd_txt_size(inst);

	rsp->flags = net_htons(BIT(15) | BIT(10));
	rsp->ancount = net_htons(1U);

	finish_answer(buf, offset, legacy);

	return offset;
}

bool dns_sd_rec_match(const struct dns_sd_rec *record,
		      const struct dns_sd_rec *filter)
{
	size_t i;
	const char *rec_label;
	const char *filt_label;

	static bool (*checkers[])(const char *) = {
		instance_is_valid,
		service_is_valid,
		proto_is_valid,
		domain_is_valid,
	};

	static const char *names[] = {
		"instance",
		"service",
		"protocol",
		"domain",
	};

	if (!rec_is_valid(record)) {
		LOG_DBG("DNS SD record at %p is invalid", record);
		return false;
	}

	if (filter == NULL) {
		return false;
	}

	/* Deref only after it is deemed safe to do so */
	const char *const pairs[] = {
		record->instance, filter->instance,
		record->service, filter->service,
		record->proto, filter->proto,
		record->domain, filter->domain,
	};

	BUILD_ASSERT(ARRAY_SIZE(pairs) == 2 * ARRAY_SIZE(checkers));
	BUILD_ASSERT(ARRAY_SIZE(names) == ARRAY_SIZE(checkers));

	for (i = 0; i < ARRAY_SIZE(checkers); ++i) {
		rec_label = pairs[2 * i];
		filt_label = pairs[2 * i + 1];

		/* check for the "wildcard" pointer */
		if (filt_label != NULL) {
			if (!checkers[i](rec_label)) {
				LOG_WRN("invalid %s label: '%s'",
					names[i], rec_label);
				return false;
			}

			if (strncasecmp(rec_label, filt_label,
					DNS_LABEL_MAX_SIZE) != 0) {
				return false;
			}
		}
	}

	/* check for the "wildcard" port */
	if (filter->port != NULL && *(filter->port) != 0) {
		if (*(record->port) != *(filter->port)) {
			return false;
		}
	}

	return true;
}

/* Validates the label count against the two supported DNS-SD name shapes and
 * assigns label[] into the matching record fields.
 */
static int dns_sd_validate_and_assign(size_t qlabels, size_t label_capacity, char **label,
				      struct dns_sd_rec *record)
{
	if (qlabels > label_capacity) {
		NET_DBG("too few buffers to extract query: qlabels: %zu, label_capacity: %zu",
			qlabels, label_capacity);
		return -ENOBUFS;
	}

	if (qlabels < DNS_SD_MIN_LABELS) {
		NET_DBG("too few labels in query %zu, DNS_SD_MIN_LABELS: %d", qlabels,
			DNS_SD_MIN_LABELS);
		return -EINVAL;
	}

	if (qlabels == DNS_SD_MIN_LABELS) {
		/* e.g. _zephyr._tcp.local */
		record->service = label[0];
		record->proto = label[1];
		record->domain = label[2];

		if (!service_is_valid(record->service)) {
			NET_DBG("service '%s' is invalid", record->service);
			return -EINVAL;
		}

		if (!proto_is_valid(record->proto)) {
			NET_DBG("proto '%s' is invalid", record->proto);
			return -EINVAL;
		}

		if (!domain_is_valid(record->domain)) {
			NET_DBG("domain '%s' is invalid", record->domain);
			return -EINVAL;
		}

		return 0;
	}

	if ((qlabels > DNS_SD_MIN_LABELS && qlabels < DNS_SD_MAX_LABELS) ||
	    qlabels > DNS_SD_MAX_LABELS) {
		NET_DBG("unsupported number of labels %zu", qlabels);
		return -EINVAL;
	}

	/* e.g.
	 * "Zephyr 42"._zephyr._tcp.local, or
	 * _domains._dns-sd._udp.local
	 */
	record->instance = label[0];
	record->service = label[1];
	record->proto = label[2];
	record->domain = label[3];

	if (!instance_is_valid(record->instance)) {
		NET_DBG("instance '%s' is invalid", record->instance);
		return -EINVAL;
	}

	if (!service_is_valid(record->service)) {
		NET_DBG("service '%s' is invalid", record->service);
		return -EINVAL;
	}

	if (!proto_is_valid(record->proto)) {
		NET_DBG("proto '%s' is invalid", record->proto);
		return -EINVAL;
	}

	if (!domain_is_valid(record->domain)) {
		NET_DBG("domain '%s' is invalid", record->domain);
		return -EINVAL;
	}

	return 0;
}

int dns_sd_query_extract(const char *name, size_t name_len, struct dns_sd_rec *record,
			 char **label, size_t *size, size_t *n)
{
	size_t i = 0;
	size_t qlabels = 0;
	size_t seg_start = 0;
	size_t seg_len;
	const size_t label_capacity = n ? *n : 0;
	int ret;

	/*
	 * See RFC 6763, 7.2. Service Name Length Limits
	 *
	 *            <sn>._tcp.<servicedomain>.<parentdomain>.
	 * <Instance>.<sn>._tcp.<servicedomain>.<parentdomain>.
	 * <sub>._sub.<sn>._tcp.<servicedomain>.<parentdomain>.
	 */
	__ASSERT(DNS_SD_MIN_LABELS <= label_capacity, "invalid number of labels %zu",
		 label_capacity);
	__ASSERT(!(name == NULL || label == NULL || size == NULL || n == NULL),
		 "one or more required arguments are NULL");

	dns_sd_create_wildcard_filter(record);
	/* valid record must have non-NULL port */
	record->port = &dns_sd_port_zero;

	for (size_t pos = 0; pos <= name_len; ++pos) {
		if (pos != name_len && name[pos] != '.') {
			continue;
		}

		seg_len = pos - seg_start;
		if (seg_len == 0) {
			NET_DBG("empty label in query '%.*s'", (int)name_len, name);
			return -EINVAL;
		}

		++qlabels;
		if (i < label_capacity) {
			if (seg_len >= size[i]) {
				NET_DBG("label len %zu >= size[%zu] %zu", seg_len, i, size[i]);
				return -ENOBUFS;
			}
			memcpy(label[i], &name[seg_start], seg_len);
			label[i][seg_len] = '\0';
			size[i] = seg_len;
			++i;
		}
		seg_start = pos + 1;
	}

	for (*n = i; i < label_capacity; ++i) {
		label[i] = NULL;
		size[i] = 0;
	}

	ret = dns_sd_validate_and_assign(qlabels, label_capacity, label, record);
	if (ret < 0) {
		return ret;
	}

	return (int)name_len;
}

bool dns_sd_is_service_type_enumeration(const struct dns_sd_rec *rec)
{
	static const struct dns_sd_rec filter = {
		.instance = "_services",
		.service = "_dns-sd",
		.proto = "_udp",
		.domain = "local",
	};

	return dns_sd_rec_match(rec, &filter);
}

void dns_sd_create_wildcard_filter(struct dns_sd_rec *filter)
{
	if (filter != NULL) {
		memset(filter, 0, sizeof(*filter));
		filter->text = dns_sd_empty_txt;
		filter->text_size = sizeof(dns_sd_empty_txt);
	}
}
