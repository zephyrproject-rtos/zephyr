/*
 * Copyright (C) 2018 Linaro Ltd
 * Copyright (C) 2024 BayLibre SAS
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <zephyr/types.h>
#include <errno.h>

#include <zephyr/data/jwt.h>
#include <zephyr/data/json.h>

#include "jwt.h"

#if defined(CONFIG_JWT_SIGN_RSA_PSA)
#define JWT_SIGNATURE_LEN 256
#else /* CONFIG_JWT_SIGN_ECDSA_PSA */
#define JWT_SIGNATURE_LEN 64
#endif

/*
 * Base64URL encoding is typically done by lookup into a 64-byte static
 * array.  As an experiment, lets look at both code size and time for
 * one that does the character encoding computationally.  Like the
 * array version, this doesn't do bounds checking, and assumes the
 * passed value has been masked.
 *
 * On Cortex-M, this function is 34 bytes of code, which is only a
 * little more than half of the size of the lookup table.
 */
#if 1
static int base64_char(int value)
{
	if (value < 26) {
		return value + 'A';
	} else if (value < 52) {
		return value + 'a' - 26;
	} else if (value < 62) {
		return value + '0' - 52;
	} else if (value == 62) {
		return '-';
	} else {
		return '_';
	}
}
#else
static const char b64_table[] =
	"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
static inline int base64_char(int value)
{
	return b64_table[value];
}
#endif

/*
 * Add a single character to the jwt buffer.  Detects overflow, and
 * always keeps the buffer null terminated.
 */
static void base64_outch(struct jwt_builder *st, char ch)
{
	if (st->overflowed) {
		return;
	}

	if (st->len < 2) {
		st->overflowed = true;
		return;
	}

	*st->buf++ = ch;
	st->len--;
	*st->buf = 0;
}

/*
 * Flush any pending base64 character data out.  If we have all three
 * bytes are present, this will generate 4 characters, otherwise it
 * may generate fewer.
 */
static void base64_flush(struct jwt_builder *st)
{
	if (st->pending < 1) {
		return;
	}

	base64_outch(st, base64_char(st->wip[0] >> 2));
	base64_outch(st, base64_char(((st->wip[0] & 0x03) << 4) |
				(st->wip[1] >> 4)));

	if (st->pending >= 2) {
		base64_outch(st, base64_char(((st->wip[1] & 0x0f) << 2) |
				(st->wip[2] >> 6)));
	}
	if (st->pending >= 3) {
		base64_outch(st, base64_char(st->wip[2] & 0x3f));
	}

	st->pending = 0;
	memset(st->wip, 0, 3);
}

static void base64_addbyte(struct jwt_builder *st, uint8_t byte)
{
	st->wip[st->pending++] = byte;
	if (st->pending == 3) {
		base64_flush(st);
	}
}

static int base64_append_bytes(const char *bytes, size_t len,
			 void *data)
{
	struct jwt_builder *st = data;

	while (len-- > 0) {
		base64_addbyte(st, *bytes++);
	}

	return 0;
}

struct jwt_payload {
	int32_t exp;
	int32_t iat;
	const char *aud;
	const char *sub;
};

static const struct json_obj_descr jwt_payload_desc[] = {
	JSON_OBJ_DESCR_PRIM(struct jwt_payload, aud, JSON_TOK_STRING),
	JSON_OBJ_DESCR_PRIM(struct jwt_payload, exp, JSON_TOK_NUMBER),
	JSON_OBJ_DESCR_PRIM(struct jwt_payload, iat, JSON_TOK_NUMBER),
	JSON_OBJ_DESCR_PRIM(struct jwt_payload, sub, JSON_TOK_STRING),
};

/*
 * Add the JWT header to the buffer.
 */
static int jwt_add_header(struct jwt_builder *builder)
{
	/*
	 * Pre-computed JWT header
	 * Use https://www.base64encode.org/ for update
	 */
	const char jwt_header[] =
#if defined(CONFIG_JWT_SIGN_RSA_PSA)
		/* {"alg":"RS256","typ":"JWT"} */
		"eyJhbGciOiJSUzI1NiIsInR5cCI6IkpXVCJ9";
#else /* CONFIG_JWT_SIGN_ECDSA_PSA */
		/* {"alg":"ES256","typ":"JWT"} */
		"eyJhbGciOiJFUzI1NiIsInR5cCI6IkpXVCJ9";
#endif
	int jwt_header_len = ARRAY_SIZE(jwt_header);

	if (jwt_header_len > builder->len) {
		builder->overflowed = true;
		return -ENOSPC;
	}
	strcpy(builder->buf, jwt_header);
	builder->buf += jwt_header_len - 1;
	builder->len -= jwt_header_len - 1;
	return 0;
}

int jwt_add_payload_claims(struct jwt_builder *builder, const struct jwt_claims *claims)
{
	struct jwt_payload payload = {
		.exp = claims->expiration_time,
		.iat = claims->issued_at,
		.aud = claims->audience,
		.sub = claims->subject,
	};
	struct json_obj_descr descr[ARRAY_SIZE(jwt_payload_desc)];
	size_t count = 0;
	int res;

	/* Encode only the selected claims, in the order of jwt_payload_desc. */
	if (claims->audience != NULL) {
		descr[count] = jwt_payload_desc[0];
		count++;
	}
	if ((claims->flags & JWT_CLAIM_EXP) != 0U) {
		descr[count] = jwt_payload_desc[1];
		count++;
	}
	if ((claims->flags & JWT_CLAIM_IAT) != 0U) {
		descr[count] = jwt_payload_desc[2];
		count++;
	}
	if (claims->subject != NULL) {
		descr[count] = jwt_payload_desc[3];
		count++;
	}

	base64_outch(builder, '.');
	res = json_obj_encode(descr, count, &payload, base64_append_bytes, builder);

	base64_flush(builder);

	if (res == 0 && builder->overflowed) {
		res = -ENOMEM;
	}

	return res;
}

int jwt_add_payload(struct jwt_builder *builder,
		     int32_t exp,
		     int32_t iat,
		     const char *aud)
{
	const struct jwt_claims claims = {
		.audience = aud,
		.expiration_time = exp,
		.issued_at = iat,
		.flags = JWT_CLAIM_EXP | JWT_CLAIM_IAT,
	};

	return jwt_add_payload_claims(builder, &claims);
}

static int jwt_append_signature(struct jwt_builder *builder, const unsigned char *sig,
				size_t sig_len)
{
	base64_outch(builder, '.');
	base64_append_bytes((const char *)sig, sig_len, builder);
	base64_flush(builder);

	return builder->overflowed ? -ENOMEM : 0;
}

int jwt_sign(struct jwt_builder *builder,
	     const char *key,
	     size_t key_len)
{
	int ret;
	unsigned char sig[JWT_SIGNATURE_LEN];

	ret = jwt_sign_impl(builder, key, key_len, sig, sizeof(sig));
	if (ret < 0) {
		return ret;
	}

	return jwt_append_signature(builder, sig, sizeof(sig));
}

int jwt_sign_psa_key(struct jwt_builder *builder, psa_key_id_t key_id)
{
	int ret;
	unsigned char sig[JWT_SIGNATURE_LEN];

	ret = jwt_sign_key_id_impl(builder, key_id, sig, sizeof(sig));
	if (ret < 0) {
		return ret;
	}

	return jwt_append_signature(builder, sig, sizeof(sig));
}

int jwt_init_builder(struct jwt_builder *builder,
		     char *buffer,
		     size_t buffer_size)
{
	builder->base = buffer;
	builder->buf = buffer;
	builder->len = buffer_size;
	builder->overflowed = false;
	builder->pending = 0;
	memset(builder->wip, 0, ARRAY_SIZE(builder->wip));

	return jwt_add_header(builder);
}
