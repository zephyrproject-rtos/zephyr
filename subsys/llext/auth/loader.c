/*
 * Copyright (c) 2026 Dhruv Menon <dhruvmenon1104@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Two-pass checking loader. Pass 1 hashes the signed range and records the
 * hash of each payload chunk. Pass 2 serves the ELF to llext, re-reading and
 * re-checking every chunk against that table before any byte is copied out.
 */

#include <errno.h>
#include <string.h>
#include <psa/crypto.h>
#include <zephyr/llext/llext_internal.h>
#include <zephyr/sys/util.h>

#include "auth_priv.h"

#define CHUNK_SIZE  CONFIG_LLEXT_AUTH_CHUNK_SIZE
#define CHUNK_COUNT DIV_ROUND_UP(CONFIG_LLEXT_AUTH_MAX_PAYLOAD_SIZE, CHUNK_SIZE)
#define NO_CHUNK    UINT32_MAX

BUILD_ASSERT(IS_POWER_OF_TWO(CHUNK_SIZE), "CONFIG_LLEXT_AUTH_CHUNK_SIZE must be a power of two");

struct llext_auth_loader {
	struct llext_loader loader;
	struct llext_loader *inner;
	psa_algorithm_t hash_alg;
	size_t base;
	size_t size;
	size_t pos;
	uint32_t cached;
};

static struct llext_auth_loader auth_loader;
/* Also holds the protected TLV area from the end of pass 1 until pass 2 */
static uint8_t chunk_buf[MAX(CHUNK_SIZE, CONFIG_LLEXT_AUTH_MAX_TLV_SIZE)];
static uint8_t chunk_table[CHUNK_COUNT][LLEXT_AUTH_MAX_DIGEST_LEN];

enum llext_auth_outcome llext_auth_read_at(struct llext_loader *ldr, size_t pos, void *buf,
					   size_t len)
{
	if (llext_seek(ldr, pos) != 0 || llext_read(ldr, buf, len) != 0) {
		return LLEXT_AUTH_IO;
	}

	return LLEXT_AUTH_ACCEPTED;
}

static enum llext_auth_outcome chunk_hash(psa_algorithm_t alg, size_t len,
					  uint8_t digest[LLEXT_AUTH_MAX_DIGEST_LEN])
{
	size_t out_len;

	if (psa_hash_compute(alg, chunk_buf, len, digest, LLEXT_AUTH_MAX_DIGEST_LEN, &out_len) !=
	    PSA_SUCCESS) {
		return LLEXT_AUTH_CRYPTO;
	}

	return LLEXT_AUTH_ACCEPTED;
}

static enum llext_auth_outcome hash_range(struct llext_loader *inner, psa_hash_operation_t *op,
					  size_t pos, size_t len, bool table)
{
	enum llext_auth_outcome ret;

	for (size_t off = 0; off < len; off += CHUNK_SIZE) {
		size_t n = MIN(CHUNK_SIZE, len - off);

		ret = llext_auth_read_at(inner, pos + off, chunk_buf, n);
		if (ret != LLEXT_AUTH_ACCEPTED) {
			return ret;
		}

		if (psa_hash_update(op, chunk_buf, n) != PSA_SUCCESS) {
			return LLEXT_AUTH_CRYPTO;
		}

		if (table) {
			ret = chunk_hash(auth_loader.hash_alg, n, chunk_table[off / CHUNK_SIZE]);
			if (ret != LLEXT_AUTH_ACCEPTED) {
				return ret;
			}
		}
	}

	return LLEXT_AUTH_ACCEPTED;
}

enum llext_auth_outcome llext_auth_loader_pass1(struct llext_loader *inner,
						const uint8_t raw_hdr[LLEXT_AUTH_HDR_LEN],
						struct llext_auth_pass1 *p1)
{
	const struct llext_auth_hdr *hdr = p1->hdr;
	psa_hash_operation_t op = PSA_HASH_OPERATION_INIT;
	enum llext_auth_outcome ret;

	auth_loader.hash_alg = p1->hash_alg;

	if (psa_hash_setup(&op, p1->hash_alg) != PSA_SUCCESS) {
		return LLEXT_AUTH_CRYPTO;
	}

	if (psa_hash_update(&op, raw_hdr, LLEXT_AUTH_HDR_LEN) != PSA_SUCCESS) {
		ret = LLEXT_AUTH_CRYPTO;
		goto out;
	}

	ret = hash_range(inner, &op, LLEXT_AUTH_HDR_LEN, hdr->hdr_size - LLEXT_AUTH_HDR_LEN, false);
	if (ret != LLEXT_AUTH_ACCEPTED) {
		goto out;
	}

	ret = hash_range(inner, &op, hdr->hdr_size, hdr->img_size, true);
	if (ret != LLEXT_AUTH_ACCEPTED) {
		goto out;
	}

	ret = llext_auth_read_at(inner, (size_t)hdr->hdr_size + hdr->img_size, chunk_buf,
				 hdr->prot_size);
	if (ret != LLEXT_AUTH_ACCEPTED) {
		goto out;
	}

	p1->prot = chunk_buf;
	if (psa_hash_update(&op, chunk_buf, hdr->prot_size) != PSA_SUCCESS ||
	    psa_hash_finish(&op, p1->digest, sizeof(p1->digest), &p1->digest_len) != PSA_SUCCESS) {
		ret = LLEXT_AUTH_CRYPTO;
	}

out:
	if (ret != LLEXT_AUTH_ACCEPTED) {
		psa_hash_abort(&op);
	}

	return ret;
}

static int auth_loader_fail(enum llext_auth_outcome outcome, int err)
{
	if (llext_auth_cur.loader_outcome == LLEXT_AUTH_ACCEPTED) {
		llext_auth_cur.loader_outcome = outcome;
	}

	return err;
}

/* Read chunk i into chunk_buf and check it against the pass 1 table */
static int load_chunk(struct llext_auth_loader *l, uint32_t i)
{
	uint8_t digest[LLEXT_AUTH_MAX_DIGEST_LEN];
	size_t off = (size_t)i * CHUNK_SIZE;
	size_t n = MIN(CHUNK_SIZE, l->size - off);
	enum llext_auth_outcome ret;

	if (l->cached == i) {
		return 0;
	}

	l->cached = NO_CHUNK;

	ret = llext_auth_read_at(l->inner, l->base + off, chunk_buf, n);
	if (ret != LLEXT_AUTH_ACCEPTED) {
		return auth_loader_fail(ret, -EIO);
	}

	ret = chunk_hash(l->hash_alg, n, digest);
	if (ret != LLEXT_AUTH_ACCEPTED) {
		return auth_loader_fail(ret, -EIO);
	}

	if (!llext_auth_ct_equal(digest, chunk_table[i], PSA_HASH_LENGTH(l->hash_alg))) {
		return auth_loader_fail(LLEXT_AUTH_CHUNK_MISMATCH, -EBADMSG);
	}

	l->cached = i;

	return 0;
}

static int auth_loader_read(struct llext_loader *ldr, void *out, size_t len)
{
	struct llext_auth_loader *l = CONTAINER_OF(ldr, struct llext_auth_loader, loader);
	uint8_t *dst = out;

	if (l->pos > l->size || len > l->size - l->pos) {
		return auth_loader_fail(LLEXT_AUTH_FORMAT, -EINVAL);
	}

	while (len > 0) {
		/* pos < size, which came from the 32-bit img_size */
		uint32_t i = (uint32_t)(l->pos / CHUNK_SIZE);
		size_t in_chunk = l->pos % CHUNK_SIZE;
		size_t n = MIN(len, CHUNK_SIZE - in_chunk);
		int ret = load_chunk(l, i);

		if (ret != 0) {
			return ret;
		}

		memcpy(dst, &chunk_buf[in_chunk], n);
		dst += n;
		len -= n;
		l->pos += n;
	}

	return 0;
}

static int auth_loader_seek(struct llext_loader *ldr, size_t pos)
{
	struct llext_auth_loader *l = CONTAINER_OF(ldr, struct llext_auth_loader, loader);

	l->pos = pos;

	return 0;
}

struct llext_loader *llext_auth_loader_pass2(struct llext_loader *inner,
					     const struct llext_auth_hdr *hdr)
{
	auth_loader.loader = (struct llext_loader){
		.read = auth_loader_read,
		.seek = auth_loader_seek,
		.storage = LLEXT_STORAGE_TEMPORARY,
	};
	auth_loader.inner = inner;
	auth_loader.base = hdr->hdr_size;
	auth_loader.size = hdr->img_size;
	auth_loader.pos = 0;
	auth_loader.cached = NO_CHUNK;

	return &auth_loader.loader;
}

void llext_auth_loader_export(struct llext_loader *dst)
{
	memcpy(dst->sects, auth_loader.loader.sects, sizeof(dst->sects));
	dst->sect_map = auth_loader.loader.sect_map;
	auth_loader.loader.sect_map = NULL;
	auth_loader.cached = NO_CHUNK;
}
