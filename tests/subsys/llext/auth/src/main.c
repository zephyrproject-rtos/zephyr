/*
 * Copyright (c) 2026 Dhruv Menon <dhruvmenon1104@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <psa/crypto.h>
#include <psa/internal_trusted_storage.h>
#include <zephyr/llext/auth.h>
#include <zephyr/llext/buf_loader.h>
#include <zephyr/llext/llext.h>
#include <zephyr/psa/its_ids.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/ztest.h>

#include "auth_priv.h"
#include "its_store.h"

/* MCUboot TLV type the parser does not support */
#define TLV_ED25519 0x24U
/* DER tag and short-form length */
#define DER_HDR_LEN 2U

static const bool permissive = IS_ENABLED(CONFIG_LLEXT_AUTH_PERMISSIVE);

/* uuid5(NAMESPACE_DNS, "vendor.example") and the cid of floored_3 */
static const struct llext_auth_identity floored_id = {
	.vid = {0xbcU, 0xc1U, 0x69U, 0x65U, 0x6fU, 0x3aU, 0x53U, 0x38U, 0x9dU, 0x83U, 0xd8U, 0xb5U,
		0x65U, 0xc6U, 0x3bU, 0xc7U},
	.cid = {0x00U, 0x11U, 0x22U, 0x33U, 0x44U, 0x55U, 0x66U, 0x77U, 0x88U, 0x99U, 0xaaU, 0xbbU,
		0xccU, 0xddU, 0xeeU, 0xffU},
};

static const uint8_t answer_ok[] = {
#include "answer_ok.inc"
};
static const uint8_t consumer_ok[] = {
#include "consumer_ok.inc"
};

/* RAM copy of the image under test, so tests can damage it */
static uint8_t img[CONFIG_LLEXT_AUTH_MAX_HDR_SIZE + CONFIG_LLEXT_AUTH_MAX_PAYLOAD_SIZE +
		   2U * CONFIG_LLEXT_AUTH_MAX_TLV_SIZE] __aligned(8);
static size_t img_len;

static struct {
	struct llext_auth_event evt;
	struct llext_auth_info info;
	uint8_t keyhash[LLEXT_AUTH_MAX_DIGEST_LEN];
	unsigned int count;
} last;

static void on_event(const struct llext_auth_event *evt)
{
	last.evt = *evt;
	last.count++;
	if (evt->info != NULL) {
		last.info = *evt->info;
	}
	if (evt->keyhash != NULL) {
		memcpy(last.keyhash, evt->keyhash, sizeof(last.keyhash));
	}
}

LLEXT_AUTH_EVENT_HANDLER_DEFINE(test_handler, on_event);

/* Loader that changes a payload byte once pass 1 has read the protected TLVs */
struct flip_loader {
	struct llext_loader loader;
	struct llext_buf_loader *inner;
	size_t prot_pos;
	size_t flip_pos;
	bool armed;
	bool flipped;
};

static int flip_read(struct llext_loader *ldr, void *buf, size_t len)
{
	struct flip_loader *f = CONTAINER_OF(ldr, struct flip_loader, loader);

	if (f->armed && !f->flipped && f->inner->pos < f->prot_pos) {
		img[f->flip_pos] ^= 0x01U;
		f->flipped = true;
	}

	if (f->inner->pos == f->prot_pos) {
		f->armed = true;
	}

	return f->inner->loader.read(&f->inner->loader, buf, len);
}

static int flip_seek(struct llext_loader *ldr, size_t pos)
{
	struct flip_loader *f = CONTAINER_OF(ldr, struct flip_loader, loader);

	return f->inner->loader.seek(&f->inner->loader, pos);
}

static size_t hdr_size(void)
{
	return sys_get_le16(&img[LLEXT_AUTH_HDR_SIZE_OFF]);
}

static size_t prot_size(void)
{
	return sys_get_le16(&img[LLEXT_AUTH_PROT_SIZE_OFF]);
}

static size_t payload_size(void)
{
	return sys_get_le32(&img[LLEXT_AUTH_IMG_SIZE_OFF]);
}

static size_t unprot_pos(void)
{
	return hdr_size() + payload_size() + prot_size();
}

static void use_image(const uint8_t *src, size_t len)
{
	zassert_true(len <= sizeof(img));
	memcpy(img, src, len);
	img_len = len;
}

static int load_ldr(struct llext_loader *ldr, const char *name,
		    const struct llext_load_param *param, struct llext **ext,
		    enum llext_auth_outcome *outcome)
{
	int ret;

	*ext = NULL;
	memset(&last, 0, sizeof(last));
	ret = llext_load(ldr, name, ext, param);
	*outcome = last.evt.outcome;

	return ret;
}

static int load_img(const char *name, struct llext **ext, enum llext_auth_outcome *outcome)
{
	struct llext_buf_loader buf_loader = LLEXT_TEMPORARY_BUF_LOADER(img, img_len);
	struct llext_load_param param = LLEXT_LOAD_PARAM_DEFAULT;

	return load_ldr(&buf_loader.loader, name, &param, ext, outcome);
}

static int load(const uint8_t *src, size_t len, const char *name, struct llext **ext,
		enum llext_auth_outcome *outcome)
{
	use_image(src, len);

	return load_img(name, ext, outcome);
}

static int count_one(struct llext *ext, void *arg)
{
	ARG_UNUSED(ext);
	(*(unsigned int *)arg)++;

	return 0;
}

static unsigned int loaded_count(void)
{
	unsigned int n = 0U;

	(void)llext_iterate(count_one, &n);

	return n;
}

static struct llext *expect_accept(const uint8_t *src, size_t len, const char *name)
{
	enum llext_auth_outcome outcome;
	struct llext *ext;
	struct llext_auth_info info;
	int ret = load(src, len, name, &ext, &outcome);

	zassert_equal(ret, 0, "%s: load returned %d", name, ret);
	zassert_equal(outcome, LLEXT_AUTH_ACCEPTED, "%s: outcome %s", name,
		      llext_auth_outcome_str(outcome));
	zassert_equal(last.count, 1U);
	zassert_equal(last.evt.outcome, LLEXT_AUTH_ACCEPTED);
	zassert_true(last.evt.verified);
	zassert_not_null(ext);
	zassert_ok(llext_auth_info_get(ext, &info));
	zassert_equal(info.trust, LLEXT_AUTH_VERIFIED);

	return ext;
}

/* Errno of a rejection, as documented */
static int reject_errno(enum llext_auth_outcome outcome)
{
	switch (outcome) {
	case LLEXT_AUTH_TOO_LARGE:
		return -EFBIG;
	case LLEXT_AUTH_IO:
	case LLEXT_AUTH_CRYPTO:
	case LLEXT_AUTH_STORAGE:
		return -EIO;
	case LLEXT_AUTH_RESERVED_FIELD:
	case LLEXT_AUTH_NAMESPACE:
	case LLEXT_AUTH_BELOW_FLOOR:
	case LLEXT_AUTH_NAME_BOUND:
	case LLEXT_AUTH_NAME_DENIED:
	case LLEXT_AUTH_IDENTITY_LOADED:
	case LLEXT_AUTH_IMPORT_DENIED:
		return -EACCES;
	case LLEXT_AUTH_ABI:
	case LLEXT_AUTH_LINK_AMBIGUOUS:
	case LLEXT_AUTH_LINK:
		return -ENOEXEC;
	case LLEXT_AUTH_NO_MEM:
		return -ENOMEM;
	default:
		return -EBADMSG;
	}
}

/* Rejected without leaving anything behind */
static void check_reject(int ret, struct llext *ext, enum llext_auth_outcome outcome,
			 enum llext_auth_outcome expected, const char *name, unsigned int before)
{
	zassert_equal(outcome, expected, "%s: outcome %s, expected %s", name,
		      llext_auth_outcome_str(outcome), llext_auth_outcome_str(expected));
	zassert_equal(ret, reject_errno(expected), "%s: load returned %d", name, ret);
	zassert_equal(last.count, 1U, "%s: %u events", name, last.count);
	zassert_equal(last.evt.outcome, expected);
	zassert_is_null(ext);
	zassert_equal(loaded_count(), before, "%s: extension left loaded", name);
}

static void expect_reject_img(const char *name, enum llext_auth_outcome expected)
{
	unsigned int before = loaded_count();
	enum llext_auth_outcome outcome;
	struct llext *ext;
	int ret = load_img(name, &ext, &outcome);

	if (ret >= 0 && ext != NULL) {
		llext_unload(&ext);
	}

	check_reject(ret, ext, outcome, expected, name, before);
}

static void expect_reject(const uint8_t *src, size_t len, const char *name,
			  enum llext_auth_outcome expected)
{
	use_image(src, len);
	expect_reject_img(name, expected);
}

/*
 * A trust check failure is rejected when enforcing, and loaded UNVERIFIED with
 * the check recorded as overridden in Permissive Mode.
 */
static void expect_trust_fail_img(const char *name, enum llext_auth_outcome expected)
{
	enum llext_auth_outcome outcome;
	struct llext_auth_info info;
	struct llext *ext;
	int ret;

	if (!permissive) {
		expect_reject_img(name, expected);
		return;
	}

	ret = load_img(name, &ext, &outcome);
	zassert_equal(ret, 0, "%s: load returned %d", name, ret);
	zassert_equal(outcome, LLEXT_AUTH_PERMISSIVE_ACCEPT, "%s: outcome %s", name,
		      llext_auth_outcome_str(outcome));
	zassert_equal(last.evt.overridden, expected, "%s: overridden %s", name,
		      llext_auth_outcome_str(last.evt.overridden));
	/* The signature is checked unless no usable anchor was found */
	zassert_equal(last.evt.verified,
		      expected != LLEXT_AUTH_NO_ANCHOR && expected != LLEXT_AUTH_ALG_MISMATCH);
	zassert_ok(llext_auth_info_get(ext, &info));
	zassert_equal(info.trust, LLEXT_AUTH_UNVERIFIED);
	zassert_is_null(llext_by_identity(&info.id));
	zassert_equal(llext_auth_commit(ext), -EPERM);
	llext_unload(&ext);
}

static void expect_trust_fail(const uint8_t *src, size_t len, const char *name,
			      enum llext_auth_outcome expected)
{
	use_image(src, len);
	expect_trust_fail_img(name, expected);
}

static int call_int(struct llext *ext, const char *sym)
{
	int (*fn)(void);

	fn = llext_find_sym(&ext->exp_tab, sym);
	zassert_not_null(fn, "%s not exported", sym);

	return fn();
}

/* Offset of the first TLV of a type in the TLV area at area */
static size_t find_tlv(size_t area, uint16_t type)
{
	size_t end = area + sys_get_le16(&img[area + LLEXT_AUTH_TLV_LEN_OFF]);

	for (size_t off = area + LLEXT_AUTH_TLV_INFO_LEN; off + LLEXT_AUTH_TLV_HDR_LEN <= end;
	     off += LLEXT_AUTH_TLV_HDR_LEN + sys_get_le16(&img[off + LLEXT_AUTH_TLV_LEN_OFF])) {
		if (sys_get_le16(&img[off]) == type) {
			return off;
		}
	}

	zassert_unreachable("TLV 0x%x not found", type);

	return 0;
}

/* Replace len bytes at pos with n bytes of src, resizing the TLV area at area */
static void splice(size_t area, size_t pos, size_t len, const uint8_t *src, size_t n)
{
	zassert_true(img_len - len + n <= sizeof(img));
	memmove(&img[pos + n], &img[pos + len], img_len - pos - len);
	memcpy(&img[pos], src, n);
	img_len = img_len - len + n;
	sys_put_le16(sys_get_le16(&img[area + LLEXT_AUTH_TLV_LEN_OFF]) - len + n,
		     &img[area + LLEXT_AUTH_TLV_LEN_OFF]);
}

/* Grow the value of the TLV at tlv by n zero bytes */
static void grow_tlv(size_t area, size_t tlv, size_t n)
{
	/* Largest growth, to an RSA-2048 signature */
	static const uint8_t zeros[PSA_BITS_TO_BYTES(2048U)];
	size_t len = sys_get_le16(&img[tlv + LLEXT_AUTH_TLV_LEN_OFF]);

	zassert_true(n <= sizeof(zeros));
	splice(area, tlv + LLEXT_AUTH_TLV_HDR_LEN + len, 0U, zeros, n);
	sys_put_le16(len + n, &img[tlv + LLEXT_AUTH_TLV_LEN_OFF]);
}

static void bad_flags(void)
{
	img[LLEXT_AUTH_FLAGS_OFF] |= 0x01U;
}

static void bootable(void)
{
	img[LLEXT_AUTH_FLAGS_OFF] &= ~LLEXT_AUTH_F_NON_BOOTABLE;
}

static void unknown_tlv(void)
{
	static const uint8_t tlv[] = {TLV_ED25519, 0x00U, 0x00U, 0x00U};

	splice(unprot_pos(), img_len, 0U, tlv, sizeof(tlv));
}

static void dup_counter(void)
{
	static const uint8_t tlv[] = {LLEXT_AUTH_TLV_SEC_CNT, 0x00U, 0x04U, 0x00U,
				      0x03U, 0x00U, 0x00U, 0x00U};
	size_t pos = unprot_pos();

	splice(hdr_size() + payload_size(), pos, 0U, tlv, sizeof(tlv));
	sys_put_le16(prot_size() + sizeof(tlv), &img[LLEXT_AUTH_PROT_SIZE_OFF]);
}

static void der_nonminimal(void)
{
	size_t area = unprot_pos();
	size_t sig = find_tlv(area, LLEXT_AUTH_TLV_ECDSA_SIG);
	size_t seq = sig + LLEXT_AUTH_TLV_HDR_LEN;
	size_t r = seq + DER_HDR_LEN;
	size_t s = r + DER_HDR_LEN + img[r + 1U];
	size_t i = img[r + DER_HDR_LEN] != 0U ? r : s;
	uint8_t zero = 0U;

	if (img[i + DER_HDR_LEN] != 0U) {
		/* Redundant leading zero */
		img[seq + 1U]++;
		img[i + 1U]++;
		splice(area, i + DER_HDR_LEN, 0U, &zero, 1U);
		sys_put_le16(sys_get_le16(&img[sig + LLEXT_AUTH_TLV_LEN_OFF]) + 1U,
			     &img[sig + LLEXT_AUTH_TLV_LEN_OFF]);
	} else {
		/* Both have a sign byte, dropping one leaves s negative */
		img[seq + 1U]--;
		img[i + 1U]--;
		splice(area, i + DER_HDR_LEN, 1U, &zero, 0U);
		sys_put_le16(sys_get_le16(&img[sig + LLEXT_AUTH_TLV_LEN_OFF]) - 1U,
			     &img[sig + LLEXT_AUTH_TLV_LEN_OFF]);
	}
}

static void hash_sha384(void)
{
	size_t area = unprot_pos();
	size_t tlv = find_tlv(area, LLEXT_AUTH_TLV_SHA256);
	size_t grow = PSA_HASH_LENGTH(PSA_ALG_SHA_384) - PSA_HASH_LENGTH(PSA_ALG_SHA_256);

	img[tlv] = LLEXT_AUTH_TLV_SHA384;
	grow_tlv(area, tlv, grow);
	grow_tlv(area, find_tlv(area, LLEXT_AUTH_TLV_KEYHASH), grow);
}

static void sig_rsa2048(void)
{
	size_t area = unprot_pos();
	size_t tlv = find_tlv(area, LLEXT_AUTH_TLV_ECDSA_SIG);

	img[tlv] = LLEXT_AUTH_TLV_RSA2048_PSS;
	grow_tlv(area, tlv,
		 PSA_BITS_TO_BYTES(2048U) - sys_get_le16(&img[tlv + LLEXT_AUTH_TLV_LEN_OFF]));
}

ZTEST(llext_auth, test_accept)
{
	struct llext_auth_info info;
	struct llext *ext = expect_accept(answer_ok, sizeof(answer_ok), "answer");

	zassert_equal(call_int(ext, "answer"), 42);
	zassert_ok(llext_auth_info_get(ext, &info));
	zassert_equal(info.counter, 3U);
	zassert_equal(info.abi_major, 1U);
	zassert_equal(info.abi_minor, 0U);
	zassert_equal(info.digest_len, PSA_HASH_LENGTH(PSA_ALG_SHA_256));
	zassert_str_equal(llext_auth_anchor_name(info.anchor), "vendor");
	zassert_equal(llext_by_identity(&info.id), ext);
	zassert_mem_equal(last.info.digest, info.digest, info.digest_len);
	zassert_is_null(last.evt.keyhash);
	llext_unload(&ext);
	zassert_is_null(llext_by_identity(&info.id));
}

ZTEST(llext_auth, test_find_section)
{
	struct llext_buf_loader buf_loader = LLEXT_TEMPORARY_BUF_LOADER(img, sizeof(answer_ok));
	struct llext_load_param param = LLEXT_LOAD_PARAM_DEFAULT;
	enum llext_auth_outcome outcome;
	struct llext *ext;

	use_image(answer_ok, sizeof(answer_ok));
	zassert_ok(load_ldr(&buf_loader.loader, "answer", &param, &ext, &outcome));
	zassert_equal(llext_find_section(&buf_loader.loader, ".text"), -ENOTSUP);
	llext_unload(&ext);
}

ZTEST(llext_auth, test_load_params)
{
	static const struct llext_load_param params[] = {
		{.relocate_local = true, .pre_located = true},
		{.relocate_local = false},
	};
	struct llext *ext;
	enum llext_auth_outcome outcome;
	int ret;

	for (size_t i = 0; i < ARRAY_SIZE(params); i++) {
		struct llext_buf_loader buf_loader =
			LLEXT_TEMPORARY_BUF_LOADER(img, sizeof(answer_ok));

		use_image(answer_ok, sizeof(answer_ok));
		ret = load_ldr(&buf_loader.loader, "answer", &params[i], &ext, &outcome);
		zassert_equal(ret, -ENOTSUP, "params %zu: load returned %d", i, ret);
		zassert_equal(outcome, LLEXT_AUTH_FORMAT);
		zassert_equal(last.count, 1U);
		zassert_is_null(ext);
		zassert_equal(loaded_count(), 0U);
	}

	/* NULL selects the defaults */
	{
		struct llext_buf_loader buf_loader = LLEXT_TEMPORARY_BUF_LOADER(img, img_len);

		zassert_ok(load_ldr(&buf_loader.loader, "answer", NULL, &ext, &outcome));
	}
	zassert_equal(outcome, LLEXT_AUTH_ACCEPTED);
	zassert_equal(call_int(ext, "answer"), 42);
	llext_unload(&ext);
}

ZTEST(llext_auth, test_same_image_shared)
{
	enum llext_auth_outcome outcome;
	struct llext *ext = expect_accept(answer_ok, sizeof(answer_ok), "answer");
	struct llext *again;
	int ret = load(answer_ok, sizeof(answer_ok), "answer", &again, &outcome);

	zassert_true(ret >= 0, "load returned %d", ret);
	zassert_equal(outcome, LLEXT_AUTH_ACCEPTED);
	zassert_equal(again, ext);
	zassert_equal(loaded_count(), 1U);
	llext_unload(&again);
	llext_unload(&ext);
}

ZTEST(llext_auth, test_name_bound)
{
	static const uint8_t answer_v4[] = {
#include "answer_v4.inc"
	};
	struct llext *ext = expect_accept(answer_ok, sizeof(answer_ok), "answer");

	expect_reject(answer_v4, sizeof(answer_v4), "answer", LLEXT_AUTH_NAME_BOUND);
	zassert_equal(llext_by_name("answer"), ext);
	llext_unload(&ext);
}

ZTEST(llext_auth, test_identity_loaded)
{
	struct llext *ext = expect_accept(answer_ok, sizeof(answer_ok), "answer");

	expect_reject(answer_ok, sizeof(answer_ok), "answer2", LLEXT_AUTH_IDENTITY_LOADED);
	llext_unload(&ext);
}

ZTEST(llext_auth, test_rsa3072)
{
	static const uint8_t answer_rsa[] = {
#include "answer_rsa.inc"
	};
	struct llext_auth_info info;
	struct llext *ext = expect_accept(answer_rsa, sizeof(answer_rsa), "answer");

	zassert_equal(call_int(ext, "answer"), 42);
	zassert_ok(llext_auth_info_get(ext, &info));
	zassert_str_equal(llext_auth_anchor_name(info.anchor), "rsa");
	llext_unload(&ext);
}

ZTEST(llext_auth, test_unknown_key)
{
	static const uint8_t answer_unknown[] = {
#include "answer_unknown.inc"
	};

	expect_trust_fail(answer_unknown, sizeof(answer_unknown), "answer", LLEXT_AUTH_NO_ANCHOR);
	zassert_not_null(last.evt.keyhash);
}

ZTEST(llext_auth, test_policy_checks)
{
	static const uint8_t answer_ns[] = {
#include "answer_ns.inc"
	};
	static const uint8_t answer_low[] = {
#include "answer_low.inc"
	};
	static const uint8_t answer_noabi[] = {
#include "answer_noabi.inc"
	};
	static const uint8_t answer_abi2[] = {
#include "answer_abi2.inc"
	};
	static const uint8_t answer_minor[] = {
#include "answer_minor.inc"
	};
	static const uint8_t answer_rsv[] = {
#include "answer_rsv.inc"
	};

	expect_trust_fail(answer_ns, sizeof(answer_ns), "answer", LLEXT_AUTH_NAMESPACE);
	expect_trust_fail(answer_low, sizeof(answer_low), "answer", LLEXT_AUTH_BELOW_FLOOR);
	expect_trust_fail(answer_noabi, sizeof(answer_noabi), "answer", LLEXT_AUTH_ABI);
	expect_trust_fail(answer_abi2, sizeof(answer_abi2), "answer", LLEXT_AUTH_ABI);
	expect_trust_fail(answer_minor, sizeof(answer_minor), "answer", LLEXT_AUTH_ABI);
	expect_trust_fail(answer_rsv, sizeof(answer_rsv), "answer", LLEXT_AUTH_RESERVED_FIELD);
}

ZTEST(llext_auth, test_names)
{
	static const uint8_t answer_restricted[] = {
#include "answer_restricted.inc"
	};
	static const uint8_t pinned_ok[] = {
#include "pinned_ok.inc"
	};
	struct llext *ext = expect_accept(pinned_ok, sizeof(pinned_ok), "pinned");

	llext_unload(&ext);
	expect_trust_fail(answer_ok, sizeof(answer_ok), "pinned", LLEXT_AUTH_NAME_DENIED);
	expect_trust_fail(answer_restricted, sizeof(answer_restricted), "restricted",
			  LLEXT_AUTH_NAME_DENIED);
	/* Longer than LLEXT_MAX_NAME_LEN */
	expect_reject(answer_ok, sizeof(answer_ok), "answer_too_long_", LLEXT_AUTH_NAME_DENIED);
}

ZTEST(llext_auth, test_import_groups)
{
	static const uint8_t printer_vendor[] = {
#include "printer_vendor.inc"
	};
	static const uint8_t printer_partner[] = {
#include "printer_partner.inc"
	};
	struct llext *ext = expect_accept(printer_vendor, sizeof(printer_vendor), "printer");
	void (*fn)(void);

	fn = llext_find_sym(&ext->exp_tab, "printer");
	zassert_not_null(fn);
	fn();
	llext_unload(&ext);
	expect_trust_fail(printer_partner, sizeof(printer_partner), "printer",
			  LLEXT_AUTH_IMPORT_DENIED);
}

ZTEST(llext_auth, test_abs_symbol)
{
	static const uint8_t abs_ok[] = {
#include "abs_ok.inc"
	};

	/* An absolute address can reach any built-in, whatever its import group */
	expect_trust_fail(abs_ok, sizeof(abs_ok), "abs", LLEXT_AUTH_IMPORT_DENIED);
}

ZTEST(llext_auth, test_providers)
{
	static const uint8_t provider_a[] = {
#include "provider_a.inc"
	};
	static const uint8_t provider_b[] = {
#include "provider_b.inc"
	};
	static const uint8_t provider_partner[] = {
#include "provider_partner.inc"
	};
	struct llext *pa = expect_accept(provider_a, sizeof(provider_a), "provider_a");
	struct llext *pb;
	struct llext *pp;
	struct llext *c = expect_accept(consumer_ok, sizeof(consumer_ok), "consumer");

	zassert_equal(call_int(c, "consume"), 8);
	llext_unload(&c);

	pb = expect_accept(provider_b, sizeof(provider_b), "provider_b");
	expect_reject(consumer_ok, sizeof(consumer_ok), "consumer", LLEXT_AUTH_LINK_AMBIGUOUS);
	llext_unload(&pb);
	llext_unload(&pa);

	/* Verified, but not a linkable provider of the vendor anchor */
	pp = expect_accept(provider_partner, sizeof(provider_partner), "provider_p");
	expect_reject(consumer_ok, sizeof(consumer_ok), "consumer", LLEXT_AUTH_LINK);
	zassert_equal(llext_auth_commit(pp), -ENOTSUP);
	llext_unload(&pp);
}

ZTEST(llext_auth, test_unverified_provider)
{
	static const uint8_t provider_unknown[] = {
#include "provider_unknown.inc"
	};
	enum llext_auth_outcome outcome;
	struct llext *p;

	if (!permissive) {
		ztest_test_skip();
	}

	zassert_ok(load(provider_unknown, sizeof(provider_unknown), "provider_u", &p, &outcome));
	zassert_equal(outcome, LLEXT_AUTH_PERMISSIVE_ACCEPT);
	/* A VERIFIED consumer links against VERIFIED providers only */
	expect_reject(consumer_ok, sizeof(consumer_ok), "consumer", LLEXT_AUTH_LINK);
	llext_unload(&p);
}

ZTEST(llext_auth, test_damaged)
{
	use_image(answer_ok, sizeof(answer_ok));
	img[0] ^= 0x01U;
	expect_reject_img("answer", LLEXT_AUTH_FORMAT);

	use_image(answer_ok, sizeof(answer_ok));
	img[hdr_size() + 0x20] ^= 0x01U;
	expect_reject_img("answer", LLEXT_AUTH_BAD_HASH);

	use_image(answer_ok, sizeof(answer_ok));
	img[unprot_pos() - 1] ^= 0x01U;
	expect_reject_img("answer", LLEXT_AUTH_BAD_HASH);

	use_image(answer_ok, sizeof(answer_ok));
	img[img_len - 1] ^= 0x01U;
	expect_reject_img("answer", LLEXT_AUTH_BAD_SIG);

	use_image(answer_ok, sizeof(answer_ok));
	sys_put_le32(CONFIG_LLEXT_AUTH_MAX_PAYLOAD_SIZE + 1, &img[LLEXT_AUTH_IMG_SIZE_OFF]);
	expect_reject_img("answer", LLEXT_AUTH_TOO_LARGE);

	use_image(answer_ok, sizeof(answer_ok));
	sys_put_le16(sys_get_le16(&img[unprot_pos() + LLEXT_AUTH_TLV_LEN_OFF]) - 1U,
		     &img[unprot_pos() + LLEXT_AUTH_TLV_LEN_OFF]);
	img_len--;
	expect_reject_img("answer", LLEXT_AUTH_FORMAT);
}

ZTEST(llext_auth, test_malformed)
{
	static const struct {
		const char *what;
		void (*edit)(void);
		enum llext_auth_outcome expected;
		bool trust;
	} cases[] = {
		/* Load names, so at most LLEXT_MAX_NAME_LEN */
		{"hdr_flags", bad_flags, LLEXT_AUTH_FORMAT, false},
		{"bootable", bootable, LLEXT_AUTH_FORMAT, false},
		{"unknown_tlv", unknown_tlv, LLEXT_AUTH_FORMAT, false},
		{"dup_counter", dup_counter, LLEXT_AUTH_FORMAT, false},
		{"der_nonminimal", der_nonminimal, LLEXT_AUTH_FORMAT, false},
		/* No enabled algorithm computes SHA-384 */
		{"sha384", hash_sha384, LLEXT_AUTH_ALG_MISMATCH, false},
		{"rsa2048", sig_rsa2048, LLEXT_AUTH_ALG_MISMATCH, true},
	};

	for (size_t i = 0; i < ARRAY_SIZE(cases); i++) {
		use_image(answer_ok, sizeof(answer_ok));
		cases[i].edit();
		if (cases[i].trust) {
			expect_trust_fail_img(cases[i].what, cases[i].expected);
		} else {
			expect_reject_img(cases[i].what, cases[i].expected);
		}
	}
}

ZTEST(llext_auth, test_chunk_mismatch)
{
	struct llext_load_param param = LLEXT_LOAD_PARAM_DEFAULT;
	unsigned int before = loaded_count();

	/* A byte of the first chunk, then the last byte of the last chunk */
	for (unsigned int i = 0U; i < 2U; i++) {
		struct llext_buf_loader inner;
		struct flip_loader f;
		enum llext_auth_outcome outcome;
		struct llext *ext;
		int ret;

		use_image(answer_ok, sizeof(answer_ok));
		inner = (struct llext_buf_loader)LLEXT_TEMPORARY_BUF_LOADER(img, img_len);
		f = (struct flip_loader){
			.loader = {
				.read = flip_read,
				.seek = flip_seek,
				.storage = LLEXT_STORAGE_TEMPORARY,
			},
			.inner = &inner,
			.prot_pos = hdr_size() + payload_size(),
			.flip_pos = i == 0U ? hdr_size() + 0x20 : hdr_size() + payload_size() - 1U,
		};

		ret = load_ldr(&f.loader, "answer", &param, &ext, &outcome);
		zassert_true(f.flipped);
		check_reject(ret, ext, outcome, LLEXT_AUTH_CHUNK_MISMATCH, "answer", before);
	}
}

ZTEST(llext_auth, test_unsigned)
{
	static const uint8_t answer_elf[] = {
#include "answer_elf.inc"
	};
	enum llext_auth_outcome outcome;
	struct llext_auth_info info;
	struct llext *ext;
	int ret;

	if (!permissive) {
		expect_reject(answer_elf, sizeof(answer_elf), "answer", LLEXT_AUTH_FORMAT);
		return;
	}

	ret = load(answer_elf, sizeof(answer_elf), "answer", &ext, &outcome);
	zassert_equal(ret, 0);
	zassert_equal(outcome, LLEXT_AUTH_UNSIGNED);
	zassert_equal(last.evt.outcome, LLEXT_AUTH_UNSIGNED);
	zassert_equal(llext_auth_info_get(ext, &info), -ENODATA);
	zassert_equal(call_int(ext, "answer"), 42);
	llext_unload(&ext);

	/* A pinned name is overridden like for a signed extension */
	ret = load(answer_elf, sizeof(answer_elf), "pinned", &ext, &outcome);
	zassert_equal(ret, 0);
	zassert_equal(outcome, LLEXT_AUTH_UNSIGNED);
	llext_unload(&ext);
}

ZTEST(llext_auth, test_floor)
{
	static const uint8_t ratchet_3[] = {
#include "ratchet_3.inc"
	};
	static const uint8_t ratchet_5[] = {
#include "ratchet_5.inc"
	};
	struct llext_auth_info info;
	struct llext *ext = expect_accept(ratchet_3, sizeof(ratchet_3), "ratchet");
	uint32_t counter;

	zassert_ok(llext_auth_info_get(ext, &info));
	zassert_ok(llext_auth_floor_get(&info.id, &counter));
	zassert_equal(counter, 2U);
	zassert_ok(llext_auth_commit(ext));
	zassert_equal(last.evt.outcome, LLEXT_AUTH_COMMITTED);
	zassert_ok(llext_auth_floor_get(&info.id, &counter));
	zassert_equal(counter, 3U);
	llext_unload(&ext);

	ext = expect_accept(ratchet_5, sizeof(ratchet_5), "ratchet");
	its_store_fail_writes(true);
	zassert_equal(llext_auth_commit(ext), -EIO);
	its_store_fail_writes(false);
	zassert_equal(last.evt.outcome, LLEXT_AUTH_STORAGE);
	zassert_ok(llext_auth_floor_get(&info.id, &counter));
	zassert_equal(counter, 3U);
	zassert_ok(llext_auth_commit(ext));
	zassert_ok(llext_auth_floor_get(&info.id, &counter));
	zassert_equal(counter, 5U);
	llext_unload(&ext);

	expect_trust_fail(ratchet_3, sizeof(ratchet_3), "ratchet", LLEXT_AUTH_BELOW_FLOOR);
}

/* Floor read from the slot that setup() stored before the first lookup */
ZTEST(llext_auth, test_floor_stored)
{
	static const uint8_t floored_3[] = {
#include "floored_3.inc"
	};
	uint32_t counter;

	zassert_ok(llext_auth_floor_get(&floored_id, &counter));
	zassert_equal(counter, 4U);
	expect_trust_fail(floored_3, sizeof(floored_3), "floored", LLEXT_AUTH_BELOW_FLOOR);
}

static void *setup(void)
{
	uint8_t slot[LLEXT_AUTH_SLOT_LEN];

	sys_put_le32(LLEXT_AUTH_SLOT_MAGIC, &slot[0]);
	memcpy(&slot[LLEXT_AUTH_SLOT_VID_OFF], floored_id.vid, sizeof(floored_id.vid));
	memcpy(&slot[LLEXT_AUTH_SLOT_CID_OFF], floored_id.cid, sizeof(floored_id.cid));
	sys_put_le32(4U, &slot[LLEXT_AUTH_SLOT_CNT_OFF]);
	zassert_equal(psa_crypto_init(), PSA_SUCCESS);
	zassert_equal(psa_its_set(ZEPHYR_PSA_LLEXT_AUTH_ITS_UID_RANGE_BEGIN, sizeof(slot), slot, 0),
		      PSA_SUCCESS);

	return NULL;
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	zassert_equal(loaded_count(), 0U, "extensions left loaded");
}

ZTEST_SUITE(llext_auth, NULL, setup, NULL, after, NULL);
