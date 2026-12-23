/* main.c - Application main entry point */

/*
 * Copyright (c) 2015 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/types.h>
#include <stddef.h>
#include <string.h>
#include <zephyr/sys/printk.h>

#include <zephyr/net_buf.h>

#include <zephyr/ztest.h>

#define TEST_TIMEOUT K_SECONDS(1)

#define USER_DATA_HEAP	4
#define USER_DATA_FIXED	0
#define USER_DATA_VAR	63
#define FIXED_BUFFER_SIZE 128

struct bt_data {
	void *hci_sync;

	union {
		uint16_t hci_opcode;
		uint16_t acl_handle;
	};

	uint8_t type;
};

struct in6_addr {
	union {
		uint8_t u6_addr8[16];
		uint16_t u6_addr16[8];          /* In big endian */
		uint32_t u6_addr32[4];          /* In big endian */
	} in6_u;
#define s6_addr         in6_u.u6_addr8
#define s6_addr16       in6_u.u6_addr16
#define s6_addr32       in6_u.u6_addr32
};

struct ipv6_hdr {
	uint8_t vtc;
	uint8_t tcflow;
	uint16_t flow;
	uint8_t len[2];
	uint8_t nexthdr;
	uint8_t hop_limit;
	struct in6_addr src;
	struct in6_addr dst;
} __attribute__((__packed__));

struct udp_hdr {
	uint16_t src_port;
	uint16_t dst_port;
	uint16_t len;
	uint16_t chksum;
} __attribute__((__packed__));

static int destroy_called;

static void buf_destroy(struct net_buf *buf);
static void fixed_destroy(struct net_buf *buf);
static void var_destroy(struct net_buf *buf);
static void var_destroy_aligned(struct net_buf *buf);
static void var_destroy_aligned_small(struct net_buf *buf);
static void ref_destroy(struct net_buf *buf);

#define VAR_POOL_ALIGN 8
#define VAR_POOL_ALIGN_SMALL 4
#define VAR_POOL_DATA_COUNT 4
#define VAR_POOL_DATA_SIZE (VAR_POOL_DATA_COUNT * 64)

NET_BUF_POOL_HEAP_DEFINE(bufs_pool, 10, USER_DATA_HEAP, buf_destroy);
NET_BUF_POOL_FIXED_DEFINE(fixed_pool, 10, FIXED_BUFFER_SIZE, USER_DATA_FIXED, fixed_destroy);
NET_BUF_POOL_VAR_DEFINE(var_pool, 10, 1024, USER_DATA_VAR, var_destroy);

/* Two pools, one with aligned to 8 bytes and one with aligned to 4 bytes
 * buffers. The aligned pools are used to test that the alignment works
 * correctly.
 */
NET_BUF_POOL_VAR_ALIGN_DEFINE(var_pool_aligned, VAR_POOL_DATA_COUNT,
			      VAR_POOL_DATA_SIZE, USER_DATA_VAR,
			      var_destroy_aligned, VAR_POOL_ALIGN);
NET_BUF_POOL_VAR_ALIGN_DEFINE(var_pool_aligned_small, VAR_POOL_DATA_COUNT,
			      VAR_POOL_DATA_SIZE, USER_DATA_VAR,
			      var_destroy_aligned_small, VAR_POOL_ALIGN_SMALL);
/* For test_net_buf_ref_saturated(), whose buffer stays allocated if it fails */
NET_BUF_POOL_FIXED_DEFINE(ref_pool, 1, 16, 0, ref_destroy);

static void buf_destroy(struct net_buf *buf)
{
	struct net_buf_pool *pool = net_buf_pool_get(buf->pool_id);

	destroy_called++;
	zassert_equal(pool, &bufs_pool, "Invalid free pointer in buffer");
	net_buf_destroy(buf);
}

static void fixed_destroy(struct net_buf *buf)
{
	struct net_buf_pool *pool = net_buf_pool_get(buf->pool_id);

	destroy_called++;
	zassert_equal(pool, &fixed_pool, "Invalid free pointer in buffer");
	net_buf_destroy(buf);
}

static void var_destroy(struct net_buf *buf)
{
	struct net_buf_pool *pool = net_buf_pool_get(buf->pool_id);

	destroy_called++;
	zassert_equal(pool, &var_pool, "Invalid free pointer in buffer");
	net_buf_destroy(buf);
}

static void var_destroy_aligned(struct net_buf *buf)
{
	struct net_buf_pool *pool = net_buf_pool_get(buf->pool_id);

	destroy_called++;
	zassert_equal(pool, &var_pool_aligned, "Invalid free pointer in buffer");
	net_buf_destroy(buf);
}

static void var_destroy_aligned_small(struct net_buf *buf)
{
	struct net_buf_pool *pool = net_buf_pool_get(buf->pool_id);

	destroy_called++;
	zassert_equal(pool, &var_pool_aligned_small, "Invalid free pointer in buffer");
	net_buf_destroy(buf);
}

static void ref_destroy(struct net_buf *buf)
{
	struct net_buf_pool *pool = net_buf_pool_get(buf->pool_id);

	destroy_called++;
	zassert_equal(pool, &ref_pool, "Invalid free pointer in buffer");
	net_buf_destroy(buf);
}

static const char example_data[] = "0123456789"
				   "abcdefghijklmnopqrstuvxyz"
				   "!#¤%&/()=?";

ZTEST(net_buf_tests, test_net_buf_1)
{
	struct net_buf *bufs[bufs_pool.buf_count];
	struct net_buf *buf;
	int i;

	for (i = 0; i < bufs_pool.buf_count; i++) {
		zassert_equal(bufs_pool.buf_count - i, net_buf_get_available(&bufs_pool));
		/* Assertion requires that this test runs first */
		zassert_equal(i, net_buf_get_max_used(&bufs_pool));
		buf = net_buf_alloc_len(&bufs_pool, 74, K_NO_WAIT);
		zassert_not_null(buf, "Failed to get buffer");
		bufs[i] = buf;
	}

	for (i = 0; i < ARRAY_SIZE(bufs); i++) {
		zassert_equal(i, net_buf_get_available(&bufs_pool));
		zassert_equal(ARRAY_SIZE(bufs), net_buf_get_max_used(&bufs_pool));
		net_buf_unref(bufs[i]);
	}
	zassert_equal(bufs_pool.buf_count, net_buf_get_available(&bufs_pool));

	zassert_equal(destroy_called, ARRAY_SIZE(bufs),
		      "Incorrect destroy callback count");
}

ZTEST(net_buf_tests, test_net_buf_2)
{
	struct net_buf *frag, *head;
	static struct k_fifo fifo;
	int i;

	head = net_buf_alloc_len(&bufs_pool, 74, K_NO_WAIT);
	zassert_not_null(head, "Failed to get fragment list head");

	frag = head;
	for (i = 0; i < bufs_pool.buf_count - 1; i++) {
		frag->frags = net_buf_alloc_len(&bufs_pool, 74, K_NO_WAIT);
		zassert_not_null(frag->frags, "Failed to get fragment");
		frag = frag->frags;
	}

	k_fifo_init(&fifo);
	k_fifo_put(&fifo, head);
	head = k_fifo_get(&fifo, K_NO_WAIT);

	destroy_called = 0;
	net_buf_unref(head);
	zassert_equal(destroy_called, bufs_pool.buf_count,
		      "Incorrect fragment destroy callback count");
}

static void test_3_thread(void *arg1, void *arg2, void *arg3)
{
	ARG_UNUSED(arg3);

	struct k_fifo *fifo = (struct k_fifo *)arg1;
	struct k_sem *sema = (struct k_sem *)arg2;
	struct net_buf *buf;

	k_sem_give(sema);

	buf = k_fifo_get(fifo, TEST_TIMEOUT);
	zassert_not_null(buf, "Unable to get buffer");

	destroy_called = 0;
	net_buf_unref(buf);
	zassert_equal(destroy_called, bufs_pool.buf_count,
		      "Incorrect destroy callback count");

	k_sem_give(sema);
}

static K_THREAD_STACK_DEFINE(test_3_thread_stack, 1024 + CONFIG_TEST_EXTRA_STACK_SIZE);

ZTEST(net_buf_tests, test_net_buf_3)
{
	static struct k_thread test_3_thread_data;
	struct net_buf *frag, *head;
	static struct k_fifo fifo;
	static struct k_sem sema;
	int i;

	head = net_buf_alloc_len(&bufs_pool, 74, K_NO_WAIT);
	zassert_not_null(head, "Failed to get fragment list head");

	frag = head;
	for (i = 0; i < bufs_pool.buf_count - 1; i++) {
		frag->frags = net_buf_alloc_len(&bufs_pool, 74, K_NO_WAIT);
		zassert_not_null(frag->frags, "Failed to get fragment");
		frag = frag->frags;
	}

	k_fifo_init(&fifo);
	k_sem_init(&sema, 0, UINT_MAX);

	k_thread_create(&test_3_thread_data, test_3_thread_stack,
			K_THREAD_STACK_SIZEOF(test_3_thread_stack),
			test_3_thread, &fifo, &sema, NULL,
			K_PRIO_COOP(7), 0, K_NO_WAIT);

	zassert_true(k_sem_take(&sema, TEST_TIMEOUT) == 0,
		     "Timeout while waiting for semaphore");

	k_fifo_put(&fifo, head);

	zassert_true(k_sem_take(&sema, TEST_TIMEOUT) == 0,
		     "Timeout while waiting for semaphore");
}

ZTEST(net_buf_tests, test_net_buf_4)
{
	struct net_buf *frags[bufs_pool.buf_count - 1];
	struct net_buf *buf, *frag;
	int i, removed;

	destroy_called = 0;

	/* Create a buf that does not have any data to store, it just
	 * contains link to fragments.
	 */
	buf = net_buf_alloc_len(&bufs_pool, 0, K_FOREVER);

	zassert_equal(buf->size, 0, "Invalid buffer size");

	/* Test the fragments by appending after last fragment */
	for (i = 0; i < bufs_pool.buf_count - 2; i++) {
		frag = net_buf_alloc_len(&bufs_pool, 74, K_FOREVER);
		net_buf_frag_add(buf, frag);
		frags[i] = frag;
	}

	/* And one as a first fragment */
	frag = net_buf_alloc_len(&bufs_pool, 74, K_FOREVER);
	net_buf_frag_insert(buf, frag);
	frags[i] = frag;

	frag = buf->frags;

	i = 0;
	while (frag) {
		frag = frag->frags;
		i++;
	}

	zassert_equal(i, bufs_pool.buf_count - 1, "Incorrect fragment count");

	/* Remove about half of the fragments and verify count */
	i = removed = 0;
	frag = buf->frags;
	while (frag) {
		struct net_buf *next = frag->frags;

		if ((i % 2) && next) {
			net_buf_frag_del(frag, next);
			removed++;
		} else {
			frag = next;
		}
		i++;
	}

	i = 0;
	frag = buf->frags;
	while (frag) {
		frag = frag->frags;
		i++;
	}

	zassert_equal(1 + i + removed, bufs_pool.buf_count,
		      "Incorrect removed fragment count");

	removed = 0;

	while (buf->frags) {
		struct net_buf *frag2 = buf->frags;

		net_buf_frag_del(buf, frag2);
		removed++;
	}

	zassert_equal(removed, i, "Incorrect removed fragment count");
	zassert_equal(destroy_called, bufs_pool.buf_count - 1,
		      "Incorrect frag destroy callback count");

	/* Add the fragments back and verify that they are properly unref
	 * by freeing the top buf.
	 */
	for (i = 0; i < bufs_pool.buf_count - 4; i++) {
		net_buf_frag_add(buf,
				 net_buf_alloc_len(&bufs_pool, 74, K_FOREVER));
	}

	/* Create a fragment list and add it to frags list after first
	 * element
	 */
	frag = net_buf_alloc_len(&bufs_pool, 74, K_FOREVER);
	net_buf_frag_add(frag, net_buf_alloc_len(&bufs_pool, 74, K_FOREVER));
	net_buf_frag_insert(frag, net_buf_alloc_len(&bufs_pool, 74, K_FOREVER));
	net_buf_frag_insert(buf->frags->frags, frag);

	i = 0;
	frag = buf->frags;
	while (frag) {
		frag = frag->frags;
		i++;
	}

	zassert_equal(i, bufs_pool.buf_count - 1, "Incorrect fragment count");

	destroy_called = 0;

	net_buf_unref(buf);

	zassert_equal(destroy_called, bufs_pool.buf_count,
		      "Incorrect frag destroy callback count");
}

ZTEST(net_buf_tests, test_net_buf_big_buf)
{
	struct net_buf *big_frags[bufs_pool.buf_count];
	struct net_buf *buf, *frag;
	struct ipv6_hdr *ipv6;
	struct udp_hdr *udp;
	int i, len;

	destroy_called = 0;

	buf = net_buf_alloc_len(&bufs_pool, 0, K_FOREVER);

	/* We reserve some space in front of the buffer for protocol
	 * headers (IPv6 + UDP). Link layer headers are ignored in
	 * this example.
	 */
#define PROTO_HEADERS (sizeof(struct ipv6_hdr) + sizeof(struct udp_hdr))
	frag = net_buf_alloc_len(&bufs_pool, 1280, K_FOREVER);
	net_buf_reserve(frag, PROTO_HEADERS);
	big_frags[0] = frag;

	/* First add some application data */
	len = strlen(example_data);
	for (i = 0; i < 2; i++) {
		zassert_true(net_buf_tailroom(frag) >= len,
			     "Allocated buffer is too small");
		memcpy(net_buf_add(frag, len), example_data, len);
	}

	ipv6 = (struct ipv6_hdr *)(frag->data - net_buf_headroom(frag));
	udp = (struct udp_hdr *)((uint8_t *)ipv6 + sizeof(*ipv6));

	net_buf_frag_add(buf, frag);
	net_buf_unref(buf);

	zassert_equal(destroy_called, 2, "Incorrect destroy callback count");
}

ZTEST(net_buf_tests, test_net_buf_multi_frags)
{
	struct net_buf *frags[bufs_pool.buf_count];
	struct net_buf *buf;
	struct ipv6_hdr *ipv6;
	struct udp_hdr *udp;
	int i, len, avail = 0, occupied = 0;

	destroy_called = 0;

	/* Example of multi fragment scenario with IPv6 */
	buf = net_buf_alloc_len(&bufs_pool, 0, K_FOREVER);

	/* We reserve some space in front of the buffer for link layer headers.
	 * In this example, we use min MTU (81 bytes) defined in rfc 4944 ch. 4
	 *
	 * Note that with IEEE 802.15.4 we typically cannot have zero-copy
	 * in sending side because of the IPv6 header compression.
	 */

#define LL_HEADERS (127 - 81)
	for (i = 0; i < bufs_pool.buf_count - 2; i++) {
		frags[i] = net_buf_alloc_len(&bufs_pool, 128, K_FOREVER);
		net_buf_reserve(frags[i], LL_HEADERS);
		avail += net_buf_tailroom(frags[i]);
		net_buf_frag_add(buf, frags[i]);
	}

	/* Place the IP + UDP header in the first fragment */
	frags[i] = net_buf_alloc_len(&bufs_pool, 128, K_FOREVER);
	net_buf_reserve(frags[i], LL_HEADERS + (sizeof(struct ipv6_hdr) +
						sizeof(struct udp_hdr)));
	avail += net_buf_tailroom(frags[i]);
	net_buf_frag_insert(buf, frags[i]);

	/* First add some application data */
	len = strlen(example_data);
	for (i = 0; i < bufs_pool.buf_count - 2; i++) {
		zassert_true(net_buf_tailroom(frags[i]) >= len,
			     "Allocated buffer is too small");
		memcpy(net_buf_add(frags[i], len), example_data, len);
		occupied += frags[i]->len;
	}

	ipv6 = (struct ipv6_hdr *)(frags[i]->data - net_buf_headroom(frags[i]));
	udp = (struct udp_hdr *)((uint8_t *)ipv6 + sizeof(*ipv6));

	net_buf_unref(buf);

	zassert_equal(destroy_called, bufs_pool.buf_count,
		      "Incorrect frag destroy callback count");
}

ZTEST(net_buf_tests, test_net_buf_clone_ref_count)
{
	struct net_buf *buf, *clone;

	destroy_called = 0;

	/* Heap pool supports reference counting */
	buf = net_buf_alloc_len(&bufs_pool, 74, K_NO_WAIT);
	zassert_not_null(buf, "Failed to get buffer");

	clone = net_buf_clone(buf, K_NO_WAIT);
	zassert_not_null(clone, "Failed to get clone buffer");
	zassert_equal(buf->data, clone->data, "Incorrect clone data pointer");

	net_buf_unref(buf);
	net_buf_unref(clone);

	zassert_equal(destroy_called, 2, "Incorrect destroy callback count");
}

ZTEST(net_buf_tests, test_net_buf_clone_no_ref_count)
{
	struct net_buf *buf, *clone;
	const uint8_t data[3] = {0x11, 0x22, 0x33};

	destroy_called = 0;

	/* Fixed pool does not support reference counting */
	buf = net_buf_alloc_len(&fixed_pool, 3, K_NO_WAIT);
	zassert_not_null(buf, "Failed to get buffer");
	net_buf_add_mem(buf, data, sizeof(data));

	clone = net_buf_clone(buf, K_NO_WAIT);
	zassert_not_null(clone, "Failed to get clone buffer");
	zassert_not_equal(buf->data, clone->data,
			  "No reference counting support, different pointers expected");
	zassert_mem_equal(clone->data, data, sizeof(data));

	net_buf_unref(buf);
	net_buf_unref(clone);

	zassert_equal(destroy_called, 2, "Incorrect destroy callback count");
}

/* Regression test: Zero sized buffers must be copy-able, not trigger a NULL pointer dereference */
ZTEST(net_buf_tests, test_net_buf_clone_reference_counted_zero_sized_buffer)
{
	struct net_buf *buf, *clone;

	buf = net_buf_alloc_len(&var_pool, 0, K_NO_WAIT);
	zassert_not_null(buf, "Failed to get buffer");

	clone = net_buf_clone(buf, K_NO_WAIT);
	zassert_not_null(clone, "Failed to clone zero sized buffer");

	net_buf_unref(buf);
}

ZTEST(net_buf_tests, test_net_buf_clone_user_data)
{
	struct net_buf *original, *clone;
	uint32_t *buf_user_data, *clone_user_data;

	/* Requesting size 1 because all we are interested in are the user data */
	original = net_buf_alloc_len(&bufs_pool, 1, K_NO_WAIT);
	zassert_not_null(original, "Failed to get buffer");
	buf_user_data = net_buf_user_data(original);
	*buf_user_data = 0xAABBCCDD;

	clone = net_buf_clone(original, K_NO_WAIT);
	zassert_not_null(clone, "Failed to get clone buffer");
	clone_user_data = net_buf_user_data(clone);
	zexpect_equal(*clone_user_data, 0xAABBCCDD, "User data copy is invalid");

	net_buf_unref(original);
	net_buf_unref(clone);
}

ZTEST(net_buf_tests, test_net_buf_fixed_pool)
{
	struct net_buf *buf;

	destroy_called = 0;

	buf = net_buf_alloc_len(&fixed_pool, 20, K_NO_WAIT);
	zassert_not_null(buf, "Failed to get buffer");

	/* Verify buffer's size and len - even though we requested less bytes we
	 * should get a buffer with the fixed size.
	 */
	zassert_equal(buf->size, FIXED_BUFFER_SIZE, "Invalid fixed buffer size");
	zassert_equal(buf->len, 0, "Invalid fixed buffer length");

	net_buf_unref(buf);

	zassert_equal(destroy_called, 1, "Incorrect destroy callback count");
}

#define MAX_ALIGN __alignof__(z_max_align_t)

ZTEST(net_buf_tests, test_net_buf_heap_pool_aligned)
{
	static const size_t sizes[] = {1U, 3U, 20U, 21U};
	struct net_buf *bufs[ARRAY_SIZE(sizes)];

	for (size_t i = 0U; i < ARRAY_SIZE(sizes); i++) {
		bufs[i] = net_buf_alloc_len(&bufs_pool, sizes[i], K_NO_WAIT);
		zassert_not_null(bufs[i], "Failed to get buffer");
		zexpect_true(IS_ALIGNED(bufs[i]->data, MAX_ALIGN),
			     "Buffer %zu data %p not aligned to %zu", i, bufs[i]->data,
			     (size_t)MAX_ALIGN);
	}

	for (size_t i = 0U; i < ARRAY_SIZE(sizes); i++) {
		net_buf_unref(bufs[i]);
	}
}

#define FIXED_ALIGN_COUNT 2
#define FIXED_ALIGN_DATA_SIZE 20

NET_BUF_POOL_FIXED_ALIGN_DEFINE(fixed_pool_aligned, FIXED_ALIGN_COUNT, FIXED_ALIGN_DATA_SIZE,
				USER_DATA_FIXED, NULL, MAX_ALIGN);

ZTEST(net_buf_tests, test_net_buf_fixed_pool_aligned)
{
	struct net_buf *bufs[FIXED_ALIGN_COUNT];

	for (size_t i = 0U; i < ARRAY_SIZE(bufs); i++) {
		bufs[i] = net_buf_alloc(&fixed_pool_aligned, K_NO_WAIT);
		zassert_not_null(bufs[i], "Failed to get buffer");
		zexpect_equal(bufs[i]->size, ROUND_UP(FIXED_ALIGN_DATA_SIZE, MAX_ALIGN),
			      "Invalid fixed buffer size");
		zexpect_true(IS_ALIGNED(bufs[i]->data, MAX_ALIGN),
			     "Buffer %zu data %p not aligned to %zu", i, bufs[i]->data,
			     (size_t)MAX_ALIGN);
	}

	for (size_t i = 0U; i < ARRAY_SIZE(bufs); i++) {
		net_buf_unref(bufs[i]);
	}
}

ZTEST(net_buf_tests, test_net_buf_var_pool)
{
	struct net_buf *buf1, *buf2, *buf3;

	destroy_called = 0;

	buf1 = net_buf_alloc_len(&var_pool, 20, K_NO_WAIT);
	zassert_not_null(buf1, "Failed to get buffer");

	buf2 = net_buf_alloc_len(&var_pool, 200, K_NO_WAIT);
	zassert_not_null(buf2, "Failed to get buffer");

	buf3 = net_buf_clone(buf2, K_NO_WAIT);
	zassert_not_null(buf3, "Failed to clone buffer");
	zassert_equal(buf3->data, buf2->data, "Cloned data doesn't match");

	net_buf_unref(buf1);
	net_buf_unref(buf2);
	net_buf_unref(buf3);

	zassert_equal(destroy_called, 3, "Incorrect destroy callback count");
}

ZTEST(net_buf_tests, test_net_buf_byte_order)
{
	struct net_buf *buf;
	uint8_t le16[2] = { 0x02, 0x01 };
	uint8_t be16[2] = { 0x01, 0x02 };
	uint8_t le24[3] = { 0x03, 0x02, 0x01 };
	uint8_t be24[3] = { 0x01, 0x02, 0x03 };
	uint8_t le32[4] = { 0x04, 0x03, 0x02, 0x01 };
	uint8_t be32[4] = { 0x01, 0x02, 0x03, 0x04 };
	uint8_t le40[5] = { 0x05, 0x04, 0x03, 0x02, 0x01 };
	uint8_t be40[5] = { 0x01, 0x02, 0x03, 0x04, 0x05 };
	uint8_t le48[6] = { 0x06, 0x05, 0x04, 0x03, 0x02, 0x01 };
	uint8_t be48[6] = { 0x01, 0x02, 0x03, 0x04, 0x05, 0x06 };
	uint8_t le64[8] = { 0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01 };
	uint8_t be64[8] = { 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08 };
	uint16_t u16;
	uint32_t u32;
	uint64_t u64;

	buf = net_buf_alloc_len(&fixed_pool, 16, K_FOREVER);
	zassert_not_null(buf, "Failed to get buffer");

	/* add/pull byte order */
	net_buf_add_mem(buf, &le16, sizeof(le16));
	net_buf_add_mem(buf, &be16, sizeof(be16));

	u16 = net_buf_pull_le16(buf);
	zassert_equal(u16, net_buf_pull_be16(buf),
		      "Invalid 16 bits byte order");

	net_buf_reset(buf);

	net_buf_add_le16(buf, u16);
	net_buf_add_be16(buf, u16);

	zassert_mem_equal(le16, net_buf_pull_mem(buf, sizeof(le16)),
			  sizeof(le16), "Invalid 16 bits byte order");
	zassert_mem_equal(be16, net_buf_pull_mem(buf, sizeof(be16)),
			  sizeof(be16), "Invalid 16 bits byte order");

	net_buf_reset(buf);

	net_buf_add_mem(buf, &le24, sizeof(le24));
	net_buf_add_mem(buf, &be24, sizeof(be24));

	u32 = net_buf_pull_le24(buf);
	zassert_equal(u32, net_buf_pull_be24(buf),
		      "Invalid 24 bits byte order");

	net_buf_reset(buf);

	net_buf_add_le24(buf, u32);
	net_buf_add_be24(buf, u32);

	zassert_mem_equal(le24, net_buf_pull_mem(buf, sizeof(le24)),
			  sizeof(le24), "Invalid 24 bits byte order");
	zassert_mem_equal(be24, net_buf_pull_mem(buf, sizeof(be24)),
			  sizeof(be24), "Invalid 24 bits byte order");

	net_buf_reset(buf);

	net_buf_add_mem(buf, &le32, sizeof(le32));
	net_buf_add_mem(buf, &be32, sizeof(be32));

	u32 = net_buf_pull_le32(buf);
	zassert_equal(u32, net_buf_pull_be32(buf),
		      "Invalid 32 bits byte order");

	net_buf_reset(buf);

	net_buf_add_le32(buf, u32);
	net_buf_add_be32(buf, u32);

	zassert_mem_equal(le32, net_buf_pull_mem(buf, sizeof(le32)),
			  sizeof(le32), "Invalid 32 bits byte order");
	zassert_mem_equal(be32, net_buf_pull_mem(buf, sizeof(be32)),
			  sizeof(be32), "Invalid 32 bits byte order");

	net_buf_reset(buf);

	net_buf_add_mem(buf, &le40, sizeof(le40));
	net_buf_add_mem(buf, &be40, sizeof(be40));

	u64 = net_buf_pull_le40(buf);
	zassert_equal(u64, net_buf_pull_be40(buf), "Invalid 40 bits byte order");

	net_buf_reset(buf);

	net_buf_add_le40(buf, u64);
	net_buf_add_be40(buf, u64);

	zassert_mem_equal(le40, net_buf_pull_mem(buf, sizeof(le40)), sizeof(le40),
			  "Invalid 40 bits byte order");
	zassert_mem_equal(be40, net_buf_pull_mem(buf, sizeof(be40)), sizeof(be40),
			  "Invalid 40 bits byte order");

	net_buf_reset(buf);

	net_buf_add_mem(buf, &le48, sizeof(le48));
	net_buf_add_mem(buf, &be48, sizeof(be48));

	u64 = net_buf_pull_le48(buf);
	zassert_equal(u64, net_buf_pull_be48(buf),
		      "Invalid 48 bits byte order");

	net_buf_reset(buf);

	net_buf_add_le48(buf, u64);
	net_buf_add_be48(buf, u64);

	zassert_mem_equal(le48, net_buf_pull_mem(buf, sizeof(le48)),
			  sizeof(le48), "Invalid 48 bits byte order");
	zassert_mem_equal(be48, net_buf_pull_mem(buf, sizeof(be48)),
			  sizeof(be48), "Invalid 48 bits byte order");

	net_buf_reset(buf);

	net_buf_add_mem(buf, &le64, sizeof(le64));
	net_buf_add_mem(buf, &be64, sizeof(be64));

	u64 = net_buf_pull_le64(buf);
	zassert_equal(u64, net_buf_pull_be64(buf),
		      "Invalid 64 bits byte order");

	net_buf_reset(buf);

	net_buf_add_le64(buf, u64);
	net_buf_add_be64(buf, u64);

	zassert_mem_equal(le64, net_buf_pull_mem(buf, sizeof(le64)),
			  sizeof(le64), "Invalid 64 bits byte order");
	zassert_mem_equal(be64, net_buf_pull_mem(buf, sizeof(be64)),
			  sizeof(be64), "Invalid 64 bits byte order");

	/* push/remove byte order */
	net_buf_reset(buf);
	net_buf_reserve(buf, 16);

	net_buf_push_mem(buf, &le16, sizeof(le16));
	net_buf_push_mem(buf, &be16, sizeof(be16));

	u16 = net_buf_remove_le16(buf);
	zassert_equal(u16, net_buf_remove_be16(buf),
		      "Invalid 16 bits byte order");

	net_buf_reset(buf);
	net_buf_reserve(buf, 16);

	net_buf_push_le16(buf, u16);
	net_buf_push_be16(buf, u16);

	zassert_mem_equal(le16, net_buf_remove_mem(buf, sizeof(le16)),
			  sizeof(le16),  "Invalid 16 bits byte order");
	zassert_mem_equal(be16, net_buf_remove_mem(buf, sizeof(be16)),
			  sizeof(be16),  "Invalid 16 bits byte order");

	net_buf_reset(buf);
	net_buf_reserve(buf, 16);

	net_buf_push_mem(buf, &le24, sizeof(le24));
	net_buf_push_mem(buf, &be24, sizeof(be24));

	u32 = net_buf_remove_le24(buf);
	zassert_equal(u32, net_buf_remove_be24(buf),
		      "Invalid 24 bits byte order");

	net_buf_reset(buf);
	net_buf_reserve(buf, 16);

	net_buf_push_le24(buf, u32);
	net_buf_push_be24(buf, u32);

	zassert_mem_equal(le24, net_buf_remove_mem(buf, sizeof(le24)),
			  sizeof(le24),  "Invalid 24 bits byte order");
	zassert_mem_equal(be24, net_buf_remove_mem(buf, sizeof(be24)),
			  sizeof(be24),  "Invalid 24 bits byte order");

	net_buf_reset(buf);
	net_buf_reserve(buf, 16);

	net_buf_push_mem(buf, &le32, sizeof(le32));
	net_buf_push_mem(buf, &be32, sizeof(be32));

	u32 = net_buf_remove_le32(buf);
	zassert_equal(u32, net_buf_remove_be32(buf),
		      "Invalid 32 bits byte order");

	net_buf_reset(buf);
	net_buf_reserve(buf, 16);

	net_buf_push_le32(buf, u32);
	net_buf_push_be32(buf, u32);

	zassert_mem_equal(le32, net_buf_remove_mem(buf, sizeof(le32)),
			  sizeof(le32), "Invalid 32 bits byte order");
	zassert_mem_equal(be32, net_buf_remove_mem(buf, sizeof(be32)),
			  sizeof(be32), "Invalid 32 bits byte order");

	net_buf_reset(buf);
	net_buf_reserve(buf, 16);

	net_buf_push_mem(buf, &le40, sizeof(le40));
	net_buf_push_mem(buf, &be40, sizeof(be40));

	u64 = net_buf_remove_le40(buf);
	zassert_equal(u64, net_buf_remove_be40(buf), "Invalid 40 bits byte order");

	net_buf_reset(buf);
	net_buf_reserve(buf, 16);

	net_buf_push_le40(buf, u64);
	net_buf_push_be40(buf, u64);

	zassert_mem_equal(le40, net_buf_remove_mem(buf, sizeof(le40)), sizeof(le40),
			  "Invalid 40 bits byte order");
	zassert_mem_equal(be40, net_buf_remove_mem(buf, sizeof(be40)), sizeof(be40),
			  "Invalid 40 bits byte order");

	net_buf_reset(buf);
	net_buf_reserve(buf, 16);

	net_buf_push_mem(buf, &le48, sizeof(le48));
	net_buf_push_mem(buf, &be48, sizeof(be48));

	u64 = net_buf_remove_le48(buf);
	zassert_equal(u64, net_buf_remove_be48(buf),
		      "Invalid 48 bits byte order");

	net_buf_reset(buf);
	net_buf_reserve(buf, 16);

	net_buf_push_le48(buf, u64);
	net_buf_push_be48(buf, u64);

	zassert_mem_equal(le48, net_buf_remove_mem(buf, sizeof(le48)),
			  sizeof(le48),  "Invalid 48 bits byte order");
	zassert_mem_equal(be48, net_buf_remove_mem(buf, sizeof(be48)),
			  sizeof(be48),  "Invalid 48 bits byte order");

	net_buf_reset(buf);
	net_buf_reserve(buf, 16);

	net_buf_push_mem(buf, &le64, sizeof(le64));
	net_buf_push_mem(buf, &be64, sizeof(be64));

	u64 = net_buf_remove_le64(buf);
	zassert_equal(u64, net_buf_remove_be64(buf),
		      "Invalid 64 bits byte order");

	net_buf_reset(buf);
	net_buf_reserve(buf, 16);

	net_buf_push_le64(buf, u64);
	net_buf_push_be64(buf, u64);

	zassert_mem_equal(le64, net_buf_remove_mem(buf, sizeof(le64)),
			  sizeof(le64), "Invalid 64 bits byte order");
	zassert_mem_equal(be64, net_buf_remove_mem(buf, sizeof(be64)),
			  sizeof(be64), "Invalid 64 bits byte order");

	net_buf_unref(buf);
}

ZTEST(net_buf_tests, test_net_buf_user_data)
{
	struct net_buf *buf;

	/* Fixed Pool */
	buf = net_buf_alloc(&fixed_pool, K_NO_WAIT);
	zassert_not_null(buf, "Failed to get buffer");

	zassert_equal(USER_DATA_FIXED, fixed_pool.user_data_size,
		"Bad user_data_size");
	zassert_equal(USER_DATA_FIXED, buf->user_data_size,
		"Bad user_data_size");

	net_buf_unref(buf);

	/* Heap Pool */
	buf = net_buf_alloc_len(&bufs_pool, 20, K_NO_WAIT);
	zassert_not_null(buf, "Failed to get buffer");

	zassert_equal(USER_DATA_HEAP, bufs_pool.user_data_size,
		"Bad user_data_size");
	zassert_equal(USER_DATA_HEAP, buf->user_data_size,
		"Bad user_data_size");

	net_buf_unref(buf);

	/* Var Pool */
	buf = net_buf_alloc_len(&var_pool, 20, K_NO_WAIT);
	zassert_not_null(buf, "Failed to get buffer");

	zassert_equal(USER_DATA_VAR, var_pool.user_data_size,
		"Bad user_data_size");
	zassert_equal(USER_DATA_VAR, buf->user_data_size,
		"Bad user_data_size");

	net_buf_unref(buf);
}

ZTEST(net_buf_tests, test_net_buf_user_data_copy)
{
	struct net_buf *buf_user_data_small, *buf_user_data_big;
	uint32_t *src_user_data, *dst_user_data;

	buf_user_data_small = net_buf_alloc_len(&bufs_pool, 1, K_NO_WAIT);
	zassert_not_null(buf_user_data_small, "Failed to get buffer");
	src_user_data = net_buf_user_data(buf_user_data_small);
	*src_user_data = 0xAABBCCDD;

	/* Happy case: Size of user data in destination buf is bigger than the source buf one */
	buf_user_data_big = net_buf_alloc_len(&var_pool, 1, K_NO_WAIT);
	zassert_not_null(buf_user_data_big, "Failed to get buffer");
	dst_user_data = net_buf_user_data(buf_user_data_big);
	*dst_user_data = 0x11223344;

	zassert_ok(net_buf_user_data_copy(buf_user_data_big, buf_user_data_small));
	zassert_equal(*src_user_data, 0xAABBCCDD);

	/* Error case: User data size of destination buffer is too small */
	zassert_not_ok(net_buf_user_data_copy(buf_user_data_small, buf_user_data_big),
		       "User data size in destination buffer too small");

	net_buf_unref(buf_user_data_big);

	/* Corner case: Same buffer used as source and target */
	zassert_ok(net_buf_user_data_copy(buf_user_data_small, buf_user_data_small),
		   "No-op is tolerated");
	zassert_equal(*src_user_data, 0xAABBCCDD, "User data remains the same");

	net_buf_unref(buf_user_data_small);
}

ZTEST(net_buf_tests, test_net_buf_comparison)
{
	struct net_buf *buf;
	size_t written;
	size_t offset;
	size_t to_compare;
	size_t res;
	uint8_t data[FIXED_BUFFER_SIZE * 2];

	/* Fill data buffer */
	for (int i = 0; i < sizeof(data); ++i) {
		data[i] = (uint8_t)i;
	}

	/* Allocate a single net_buf  */
	buf = net_buf_alloc(&fixed_pool, K_NO_WAIT);
	zassert_not_null(buf, "Failed to get buffer");

	written = net_buf_append_bytes(buf, buf->size, data, K_NO_WAIT, NULL, NULL);
	zassert_equal(written, buf->size, "Failed to fill the buffer");
	zassert_equal(buf->frags, NULL, "Additional buffer allocated");

	/* Compare the whole buffer */
	res = net_buf_data_match(buf, 0, data, buf->size);
	zassert_equal(res, buf->size, "Whole net_buf comparison failed");

	/* Compare from the offset */
	offset = buf->size / 2;
	to_compare = written - offset;

	res = net_buf_data_match(buf, offset, &data[offset], to_compare);
	zassert_equal(res, to_compare, "Comparison with offset failed");

	/* Write more data (it allocates more buffers) */
	written = net_buf_append_bytes(buf, sizeof(data) - written, &data[buf->size], K_NO_WAIT,
				       NULL, NULL);
	zassert_true(buf->frags, "Failed to allocate an additional net_buf");

	/* Compare whole data with buffers' content */
	res = net_buf_data_match(buf, 0, data, sizeof(data));
	zassert_equal(res, sizeof(data), "Failed to compare data with multiple buffers");

	/* Compare data with offset at the edge between two fragments */
	offset = buf->size - (buf->size / 2);
	res = net_buf_data_match(buf, offset, &data[offset], buf->size);
	zassert_equal(res, buf->size, "Failed to compare bytes within two buffers with offset");

	/* Compare data with partial matching - change the data in the middle */
	data[sizeof(data) / 2] += 1;
	res = net_buf_data_match(buf, 0, data, sizeof(data));
	zassert_equal(res, sizeof(data) / 2, "Partial matching failed");

	/* No buffer - expect 0 matching bytes */
	res = net_buf_data_match(NULL, 0, data, sizeof(data));
	zassert_equal(res, 0, "Matching without a buffer must fail");

	/* No data - expect 0 matching bytes */
	res = net_buf_data_match(buf, 0, NULL, sizeof(data));
	zassert_equal(res, 0, "Matching without data must fail");

	/* Too high offset - expect 0 matching bytes */
	res = net_buf_data_match(buf, FIXED_BUFFER_SIZE * 2, data, sizeof(data));
	zassert_equal(res, 0, "Matching with too high offset must fail");

	/* Try to match more bytes than are in buffers - expect only partial match */
	offset = (FIXED_BUFFER_SIZE * 2) - 8;
	res = net_buf_data_match(buf, offset, &data[offset], 16);
	zassert_equal(res, 8, "Reaching out of bounds must return a partial match");

	net_buf_unref(buf);
}

ZTEST(net_buf_tests, test_net_buf_fixed_append)
{
	struct net_buf *buf;
	uint8_t data[FIXED_BUFFER_SIZE * 2];

	/* Fill data buffer */
	for (int i = 0; i < sizeof(data); ++i) {
		data[i] = (uint8_t)i;
	}

	/* Fixed Pool */
	buf = net_buf_alloc(&fixed_pool, K_NO_WAIT);
	zassert_not_null(buf, "Failed to get fixed buffer");
	zassert_equal(buf->size, FIXED_BUFFER_SIZE, "Invalid fixed buffer size");

	/* For fixed pool appending less bytes than buffer's free space must
	 * not add a new fragment
	 */
	net_buf_append_bytes(buf, buf->size - 8, data, K_NO_WAIT, NULL, NULL);
	zassert_equal(buf->len, buf->size - 8, "Invalid buffer len");
	zassert_is_null(buf->frags, "Unexpected buffer fragment");

	/* Filling rest of the space should not add an additional buffer */
	net_buf_append_bytes(buf, 8, data, K_NO_WAIT, NULL, NULL);
	zassert_equal(buf->len, buf->size, "Invalid buffer len");
	zassert_is_null(buf->frags, "Unexpected buffer fragment");

	/* Appending any number of bytes allocates an additional fragment */
	net_buf_append_bytes(buf, 1, data, K_NO_WAIT, NULL, NULL);
	zassert_not_null(buf->frags, "Lack of expected buffer fragment");
	zassert_equal(buf->frags->len, 1, "Expected single byte in the new fragment");
	zassert_equal(buf->frags->size, buf->size, "Different size of the fragment");

	/* Remove 1-byte buffer */
	net_buf_frag_del(buf, buf->frags);

	/* Appending size bigger than single buffer's size will allocate multiple fragments */
	net_buf_append_bytes(buf, sizeof(data), data, K_NO_WAIT, NULL, NULL);
	zassert_not_null(buf->frags, "Missing first buffer fragment");
	zassert_not_null(buf->frags->frags, "Missing second buffer fragment");
	zassert_is_null(buf->frags->frags->frags, "Unexpected buffer fragment");

	net_buf_unref(buf);
}

/* Half of the fixed pool per append, so that a single call spans several
 * fragments and the second call starts from a chain that already has some.
 */
#define APPEND_CHUNK (FIXED_BUFFER_SIZE * 5)

/* Fragment allocator used to build a long chain, counting the allocations. */
static struct net_buf *fixed_pool_allocator(k_timeout_t timeout, void *user_data)
{
	unsigned int *allocations = user_data;

	(*allocations)++;

	return net_buf_alloc(&fixed_pool, timeout);
}

ZTEST(net_buf_tests, test_net_buf_append_long_chain)
{
	static uint8_t data[APPEND_CHUNK];
	unsigned int allocations = 0;
	struct net_buf *buf, *frag;
	size_t frags = 0;
	size_t written;

	destroy_called = 0;

	/* Vary the pattern per fragment so that a reordered chain cannot
	 * still match the source payload.
	 */
	for (size_t i = 0; i < sizeof(data); i++) {
		data[i] = (uint8_t)(i + (i / FIXED_BUFFER_SIZE));
	}

	buf = net_buf_alloc(&fixed_pool, K_NO_WAIT);
	zassert_not_null(buf, "Failed to get fixed buffer");

	written = net_buf_append_bytes(buf, sizeof(data), data, K_NO_WAIT, fixed_pool_allocator,
				       &allocations);
	zassert_equal(written, sizeof(data), "Incomplete first append");
	zassert_equal(allocations, 4, "Unexpected fragment allocation count");

	written = net_buf_append_bytes(buf, sizeof(data), data, K_NO_WAIT, fixed_pool_allocator,
				       &allocations);
	zassert_equal(written, sizeof(data), "Incomplete second append");
	zassert_equal(allocations, 9, "Unexpected fragment allocation count");

	/* Every fragment must be filled and linked exactly once. */
	for (frag = buf; frag != NULL; frag = frag->frags) {
		zassert_equal(frag->len, FIXED_BUFFER_SIZE, "Fragment not filled");
		frags++;
	}
	zassert_equal(frags, 10, "Unexpected fragment count");
	zassert_equal(net_buf_frags_len(buf), APPEND_CHUNK * 2, "Unexpected chain length");

	/* Both appends must be readable back in order, including across the
	 * fragment that joins them.
	 */
	zassert_equal(net_buf_data_match(buf, 0, data, sizeof(data)), sizeof(data),
		      "First append is out of order");
	zassert_equal(net_buf_data_match(buf, sizeof(data), data, sizeof(data)), sizeof(data),
		      "Second append is out of order");

	/* The pool is now empty: a failed allocation must leave the chain as
	 * it is.
	 */
	written = net_buf_append_bytes(buf, 1, data, K_NO_WAIT, fixed_pool_allocator, &allocations);
	zassert_equal(written, 0, "Appended to an exhausted pool");
	zassert_equal(net_buf_frags_len(buf), APPEND_CHUNK * 2, "Chain changed on failed append");

	net_buf_unref(buf);
	zassert_equal(destroy_called, 10, "Incorrect destroy callback count");
}

ZTEST(net_buf_tests, test_net_buf_linearize)
{
	struct net_buf *buf, *frag;
	uint8_t linear_buffer[256];
	uint8_t expected_data[256];
	size_t copied;

	static const char fragment1_data[] = "Hello World! This is fragment 1";
	static const char fragment2_data[] = "Fragment 2 data here";
	static const char fragment3_data[] = "Final fragment data";
	const size_t fragment1_len = sizeof(fragment1_data) - 1;
	const size_t fragment2_len = sizeof(fragment2_data) - 1;
	const size_t fragment3_len = sizeof(fragment3_data) - 1;
	const size_t total_len = fragment1_len + fragment2_len + fragment3_len;

	destroy_called = 0;

	/* Create a buf that does not have any data to store, it just
	 * contains link to fragments.
	 */
	buf = net_buf_alloc_len(&bufs_pool, 0, K_FOREVER);
	zassert_not_null(buf, "Failed to get buffer");

	/* Add first fragment with some data */
	frag = net_buf_alloc_len(&bufs_pool, 50, K_FOREVER);
	zassert_not_null(frag, "Failed to get fragment");
	net_buf_add_mem(frag, fragment1_data, fragment1_len);
	net_buf_frag_add(buf, frag);

	/* Add second fragment with more data */
	frag = net_buf_alloc_len(&bufs_pool, 50, K_FOREVER);
	zassert_not_null(frag, "Failed to get fragment");
	net_buf_add_mem(frag, fragment2_data, fragment2_len);
	net_buf_frag_add(buf, frag);

	/* Add third fragment */
	frag = net_buf_alloc_len(&bufs_pool, 50, K_FOREVER);
	zassert_not_null(frag, "Failed to get fragment");
	net_buf_add_mem(frag, fragment3_data, fragment3_len);
	net_buf_frag_add(buf, frag);

	/* Prepare expected data (all fragments concatenated) */
	memset(expected_data, 0, sizeof(expected_data));
	memcpy(expected_data, fragment1_data, fragment1_len);
	memcpy(expected_data + fragment1_len, fragment2_data, fragment2_len);
	memcpy(expected_data + fragment1_len + fragment2_len, fragment3_data, fragment3_len);

	/* Test 1: Linearize entire buffer */
	memset(linear_buffer, 0, sizeof(linear_buffer));
	copied = net_buf_linearize(linear_buffer, sizeof(linear_buffer), buf->frags, 0, total_len);
	zassert_equal(copied, total_len, "Incorrect number of bytes copied");
	zassert_mem_equal(linear_buffer, expected_data, total_len, "Linearized data doesn't match");

	/* Test 2: Linearize with offset */
	memset(linear_buffer, 0, sizeof(linear_buffer));
	copied = net_buf_linearize(linear_buffer, sizeof(linear_buffer), buf->frags, 10, 10);
	zassert_equal(copied, 10, "Incorrect number of bytes copied with offset");
	zassert_mem_equal(linear_buffer, expected_data + 10, 10,
			  "Linearized data with offset doesn't match");

	/* Test 3: Linearize across fragment boundary */
	memset(linear_buffer, 0, sizeof(linear_buffer));
	copied = net_buf_linearize(linear_buffer, sizeof(linear_buffer), buf->frags,
				   fragment1_len - 5, 20);
	zassert_equal(copied, 20, "Incorrect number of bytes copied across boundary");
	zassert_mem_equal(linear_buffer, expected_data + fragment1_len - 5, 20,
			  "Linearized data across boundary doesn't match");

	/* Test 4: Linearize with destination buffer too small */
	memset(linear_buffer, 0, sizeof(linear_buffer));
	copied = net_buf_linearize(linear_buffer, 10, buf->frags, 0, total_len);
	zassert_equal(copied, 10, "Should copy only up to destination buffer size");
	zassert_mem_equal(linear_buffer, expected_data, 10,
			  "Partial linearized data doesn't match");

	/* Test 5: Linearize with offset beyond available data */
	memset(linear_buffer, 0, sizeof(linear_buffer));
	copied = net_buf_linearize(linear_buffer, sizeof(linear_buffer), buf->frags, total_len + 10,
				   20);
	zassert_equal(copied, 0, "Should copy 0 bytes when offset is beyond data");

	/* Test 6: Linearize with len beyond available data */
	memset(linear_buffer, 0, sizeof(linear_buffer));
	copied = net_buf_linearize(linear_buffer, sizeof(linear_buffer), buf->frags, 0,
				   total_len + 10);
	zassert_equal(copied, total_len, "Should copy only available data when len exceeds data");

	/* Test 7: Linearize with NULL source */
	copied = net_buf_linearize(linear_buffer, sizeof(linear_buffer), NULL, 0, 20);
	zassert_equal(copied, 0, "Should return 0 for NULL source");

	/* Test 8: Linearize with zero length */
	memset(linear_buffer, 0, sizeof(linear_buffer));
	copied = net_buf_linearize(linear_buffer, sizeof(linear_buffer), buf->frags, 0, 0);
	zassert_equal(copied, 0, "Should copy 0 bytes when len is 0");

	/* Test 9: Linearize with zero destination length */
	copied = net_buf_linearize(linear_buffer, 0, buf->frags, 0, 20);
	zassert_equal(copied, 0, "Should copy 0 bytes when destination length is 0");

	net_buf_unref(buf);
	zassert_equal(destroy_called, 4, "Incorrect destroy callback count");
}

static struct net_buf *skip_frag_alloc(size_t len, uint8_t first)
{
	struct net_buf *frag;

	frag = net_buf_alloc_len(&bufs_pool, 10, K_NO_WAIT);
	zassert_not_null(frag, "Failed to get fragment");

	for (size_t i = 0U; i < len; i++) {
		net_buf_add_u8(frag, (uint8_t)(first + i));
	}

	return frag;
}

ZTEST(net_buf_tests, test_net_buf_skip)
{
	struct net_buf *buf, *a, *b, *c;

	destroy_called = 0;

	/* Zero-capacity head, a: 0..9, empty fragment, b: 10..19, c: 20..29 */
	buf = net_buf_alloc_len(&bufs_pool, 0, K_NO_WAIT);
	zassert_not_null(buf, "Failed to get buffer");
	a = skip_frag_alloc(10, 0);
	net_buf_frag_add(buf, a);
	net_buf_frag_add(buf, skip_frag_alloc(0, 0));
	b = skip_frag_alloc(10, 10);
	net_buf_frag_add(buf, b);
	c = skip_frag_alloc(10, 20);
	net_buf_frag_add(buf, c);

	/* Skipping nothing leaves even an empty head in place */
	zassert_equal(net_buf_skip(buf, 0), buf, "Zero-length skip changed the chain");
	zassert_equal(destroy_called, 0, "Incorrect destroy callback count");

	/* Crosses the zero-capacity head */
	buf = net_buf_skip(buf, 3);
	zassert_equal(buf, a, "Skip did not end in the first data fragment");
	zassert_equal(buf->len, 7U, "Incorrect remaining length");
	zassert_equal(buf->data[0], 3U, "Incorrect data after skip");
	zassert_equal(destroy_called, 1, "Incorrect destroy callback count");

	/* Crosses the end of a and the empty fragment after it */
	buf = net_buf_skip(buf, 11);
	zassert_equal(buf, b, "Skip did not end in the second data fragment");
	zassert_equal(buf->len, 6U, "Incorrect remaining length");
	zassert_equal(buf->data[0], 14U, "Incorrect data after skip");
	zassert_equal(net_buf_frags_len(buf), 16U, "Incorrect remaining chain length");
	zassert_equal(destroy_called, 3, "Incorrect destroy callback count");

	/* Ends exactly on a fragment boundary */
	buf = net_buf_skip(buf, 6);
	zassert_equal(buf, c, "Skip did not move to the next fragment");
	zassert_equal(buf->len, 10U, "Incorrect remaining length");
	zassert_equal(buf->data[0], 20U, "Incorrect data after skip");
	zassert_equal(destroy_called, 4, "Incorrect destroy callback count");

	/* Skipping past the end releases the rest of the chain */
	buf = net_buf_skip(buf, 20);
	zassert_is_null(buf, "Chain not fully skipped");
	zassert_equal(destroy_called, 5, "Incorrect destroy callback count");
}

ZTEST(net_buf_tests, test_net_buf_var_pool_aligned)
{
	struct net_buf *buf1, *buf2, *buf3;

	destroy_called = 0;

	zassert_equal(var_pool_aligned.alloc->alignment, VAR_POOL_ALIGN,
		      "Expected %d-byte alignment for variable pool",
		      VAR_POOL_ALIGN);

	buf1 = net_buf_alloc_len(&var_pool_aligned, 20, K_NO_WAIT);
	zassert_not_null(buf1, "Failed to get buffer");

	zassert_true(IS_ALIGNED((uintptr_t)buf1->data, VAR_POOL_ALIGN),
		     "Buffer data pointer is not aligned to %d bytes",
		     VAR_POOL_ALIGN);

	buf2 = net_buf_alloc_len(&var_pool_aligned_small, 29, K_NO_WAIT);
	zassert_not_null(buf2, "Failed to get buffer");

	zassert_true(IS_ALIGNED((uintptr_t)buf2->data, VAR_POOL_ALIGN_SMALL),
		     "Buffer data pointer is not aligned to %d bytes",
		     VAR_POOL_ALIGN_SMALL);

	buf3 = net_buf_alloc_len(&var_pool_aligned, VAR_POOL_ALIGN_SMALL, K_NO_WAIT);
	zassert_is_null(buf3,
			"Managed to get buffer even if alignment %d is larger than size %d",
			VAR_POOL_ALIGN, VAR_POOL_ALIGN_SMALL);

	buf3 = net_buf_alloc_len(&var_pool_aligned, VAR_POOL_ALIGN, K_NO_WAIT);
	zassert_not_null(buf3, "Failed to get buffer");

	net_buf_unref(buf1);
	net_buf_unref(buf2);
	net_buf_unref(buf3);

	zassert_equal(destroy_called, 3, "Incorrect destroy callback count");
}

ZTEST(net_buf_tests, test_net_buf_take)
{
	struct net_buf *buf, *moved;

	destroy_called = 0;

	buf = net_buf_alloc_len(&bufs_pool, 74, K_NO_WAIT);
	zassert_not_null(buf, "Failed to get buffer");
	zassert_equal(buf->ref, 1, "Unexpected ref count");

	/* Buf should become NULL, moved should hold the buffer */
	moved = net_buf_take(&buf);
	zassert_is_null(buf, "Original pointer not NULLed after move");
	zassert_not_null(moved, "Moved pointer should not be NULL");
	zassert_equal(moved->ref, 1, "Ref count should remain 1 after move");

	net_buf_unref(moved);

	zassert_equal(destroy_called, 1, "Incorrect destroy callback count");

	/* Move a buffer that has multiple references (ref > 1) */
	destroy_called = 0;
	buf = net_buf_alloc_len(&bufs_pool, 74, K_NO_WAIT);
	zassert_not_null(buf, "Failed to get buffer");
	zassert_not_null(net_buf_ref(buf), "Failed to reference buffer");
	zassert_equal(buf->ref, 2, "Unexpected ref count");

	moved = net_buf_take(&buf);
	zassert_is_null(buf, "Original pointer not NULLed after move");
	zassert_not_null(moved, "Moved pointer should not be NULL");
	zassert_equal(moved->ref, 2, "Ref count should remain 2 after move");

	net_buf_unref(moved);
	zassert_equal(destroy_called, 0, "Buffer should not be destroyed yet");
	net_buf_unref(moved);
	zassert_equal(destroy_called, 1, "Buffer should be destroyed now");
}

static ZTEST(net_buf_tests, test_net_buf_take_plain)
{
	struct net_buf *buf;
	struct net_buf *moved;

	destroy_called = 0;

	buf = net_buf_alloc_len(&bufs_pool, 74, K_NO_WAIT);
	zassert_not_null(buf, "Failed to get buffer");

	moved = net_buf_take_plain(&buf);
	zassert_is_null(buf, "Original pointer not NULLed after move");
	zassert_not_null(moved, "Moved pointer should not be NULL");
	zassert_equal(moved->ref, 1U, "Ref count should remain 1 after move");

	zassert_is_null(net_buf_take_plain(&buf), "Moving a NULL pointer should give NULL");
	zassert_is_null(buf, "Original pointer should stay NULL");

	net_buf_unref(moved);
	zassert_equal(destroy_called, 1, "Incorrect destroy callback count");
}

static ZTEST(net_buf_tests, test_net_buf_to_simple)
{
	static const uint8_t data[] = {0x01, 0x02, 0x03};
	struct net_buf_simple *simple;
	struct net_buf *buf;

	buf = net_buf_alloc_len(&bufs_pool, sizeof(data), K_NO_WAIT);
	zassert_not_null(buf, "Failed to get buffer");

	(void)net_buf_add_mem(buf, data, sizeof(data));
	simple = net_buf_to_simple(buf);

	zexpect_equal(net_buf_simple_pull_u8(simple), data[0], "Wrong first byte");
	zexpect_equal(net_buf_pull_u8(buf), data[1], "Pull through the simple buffer not seen");
	zexpect_equal(simple->len, 1U, "Pull through the buffer not seen");

	net_buf_unref(buf);
}

ZTEST(net_buf_tests, test_net_buf_drop)
{
	struct net_buf *buf, *new_ref;

	destroy_called = 0;

	buf = net_buf_alloc_len(&bufs_pool, 74, K_NO_WAIT);
	zassert_not_null(buf, "Failed to get buffer");
	zassert_equal(buf->ref, 1, "Unexpected ref count");

	net_buf_drop(&buf);
	zassert_is_null(buf, "Pointer not NULLed after drop");
	zassert_equal(destroy_called, 1, "Incorrect destroy callback count");

	destroy_called = 0;
	buf = net_buf_alloc_len(&bufs_pool, 74, K_NO_WAIT);
	zassert_not_null(buf, "Failed to get buffer");
	zassert_equal(buf->ref, 1, "Unexpected ref count");

	new_ref = net_buf_ref(buf);
	zassert_equal(new_ref->ref, 2, "Unexpected ref count");
	net_buf_drop(&new_ref);
	zassert_is_null(new_ref, "Pointer not NULLed after drop");
	zassert_equal(destroy_called, 0, "Incorrect destroy callback count");
	zassert_equal(buf->ref, 1, "Unexpected ref count");

	net_buf_drop(&buf);
	zassert_is_null(buf, "Original pointer not NULLed after drop");
	zassert_equal(destroy_called, 1, "Incorrect destroy callback count");
}

static struct net_buf *requeue_buf;
static struct k_fifo *requeue_fifo;
static sys_slist_t *requeue_list;

/* Puts requeue_buf into the list or FIFO that is being purged. Holding a spinlock
 * would lock interrupts, so they must be unlocked here.
 */
static void requeue_destroy(struct net_buf *buf)
{
	unsigned int key = irq_lock();
	bool unlocked = arch_irq_unlocked(key);

	irq_unlock(key);
	zassert_true(unlocked, "Destroy callback called under a spinlock");

	destroy_called++;

	if (requeue_list != NULL) {
		net_buf_slist_put(requeue_list, net_buf_take(&requeue_buf));
	}

	if (requeue_fifo != NULL) {
		k_fifo_put(requeue_fifo, net_buf_take(&requeue_buf));
	}

	net_buf_destroy(buf);
}

NET_BUF_POOL_FIXED_DEFINE(requeue_pool, 1, 4, 0, requeue_destroy);

static ZTEST(net_buf_tests, test_net_buf_slist_purge)
{
	struct net_buf *bufs[3], *ref;
	sys_slist_t list;

	destroy_called = 0;
	sys_slist_init(&list);

	net_buf_slist_purge(&list);
	zassert_true(sys_slist_is_empty(&list), "Empty list changed by purge");

	ARRAY_FOR_EACH(bufs, i) {
		bufs[i] = net_buf_alloc_len(&bufs_pool, 74, K_NO_WAIT);
		zassert_not_null(bufs[i], "Failed to get buffer");
	}

	/* A buffer with another reference outlives the purge */
	ref = net_buf_ref(bufs[1]);

	ARRAY_FOR_EACH(bufs, i) {
		net_buf_slist_put(&list, net_buf_take(&bufs[i]));
	}

	net_buf_slist_purge(&list);
	zassert_true(sys_slist_is_empty(&list), "List not empty after purge");
	zassert_equal(destroy_called, 2, "Incorrect destroy callback count");
	zassert_equal(ref->ref, 1, "Unexpected ref count");

	/* A buffer put into the list by a destroy callback stays in it */
	bufs[0] = net_buf_alloc_fixed(&requeue_pool, K_NO_WAIT);
	zassert_not_null(bufs[0], "Failed to get buffer");
	net_buf_slist_put(&list, net_buf_take(&bufs[0]));
	requeue_buf = net_buf_take(&ref);
	requeue_list = &list;

	net_buf_slist_purge(&list);
	requeue_list = NULL;
	zassert_is_null(requeue_buf, "Destroy callback did not put the buffer");
	ref = net_buf_slist_get(&list);
	zassert_not_null(ref, "Buffer put by the destroy callback was purged");
	zassert_true(sys_slist_is_empty(&list), "List not empty");

	net_buf_unref(ref);
	zassert_equal(destroy_called, 4, "Incorrect destroy callback count");
}

static ZTEST(net_buf_tests, test_net_buf_fifo_purge)
{
	struct net_buf *bufs[3], *ref;
	struct k_fifo fifo;

	destroy_called = 0;
	k_fifo_init(&fifo);

	net_buf_fifo_purge(&fifo);
	zassert_true(k_fifo_is_empty(&fifo), "Empty FIFO changed by purge");

	ARRAY_FOR_EACH(bufs, i) {
		bufs[i] = net_buf_alloc_len(&bufs_pool, 74, K_NO_WAIT);
		zassert_not_null(bufs[i], "Failed to get buffer");
	}

	/* A buffer with another reference outlives the purge */
	ref = net_buf_ref(bufs[1]);

	ARRAY_FOR_EACH(bufs, i) {
		k_fifo_put(&fifo, net_buf_take(&bufs[i]));
	}

	net_buf_fifo_purge(&fifo);
	zassert_true(k_fifo_is_empty(&fifo), "FIFO not empty after purge");
	zassert_equal(destroy_called, 2, "Incorrect destroy callback count");
	zassert_equal(ref->ref, 1, "Unexpected ref count");

	/* A buffer put into the FIFO by a destroy callback is purged as well */
	bufs[0] = net_buf_alloc_fixed(&requeue_pool, K_NO_WAIT);
	zassert_not_null(bufs[0], "Failed to get buffer");
	k_fifo_put(&fifo, net_buf_take(&bufs[0]));
	requeue_buf = net_buf_take(&ref);
	requeue_fifo = &fifo;

	net_buf_fifo_purge(&fifo);
	requeue_fifo = NULL;
	zassert_is_null(requeue_buf, "Destroy callback did not put the buffer");
	zassert_true(k_fifo_is_empty(&fifo), "FIFO not empty after purge");
	zassert_equal(destroy_called, 4, "Incorrect destroy callback count");
}

ZTEST(net_buf_tests, test_net_buf_is_valid)
{
	struct net_buf *buf;

	destroy_called = 0;

	zassert_false(net_buf_is_valid(NULL), "NULL buffer reported valid");

	buf = net_buf_alloc_len(&bufs_pool, 74, K_NO_WAIT);
	zassert_not_null(buf, "Failed to get buffer");
	zassert_true(net_buf_is_valid(buf), "Freshly allocated buffer not valid");

	/* A zero reference count means the buffer has been handed back to
	 * its pool and must no longer be considered valid.
	 */
	buf->ref = 0U;
	zassert_false(net_buf_is_valid(buf), "Unreferenced buffer reported valid");
	buf->ref = 1U;

	/* Metadata corruption is caught via net_buf_simple_is_valid() */
	buf->len = buf->size + 1U;
	zassert_false(net_buf_is_valid(buf), "Corrupted buffer reported valid");
	buf->len = 0U;
	zassert_true(net_buf_is_valid(buf), "Restored buffer not valid");

	net_buf_unref(buf);
	zassert_equal(destroy_called, 1, "Incorrect destroy callback count");
}

ZTEST(net_buf_tests, test_net_buf_double_free)
{
	struct net_buf *buf;
	uint8_t pool_id;
	uint8_t user_data_size;

	if (IS_ENABLED(CONFIG_ASSERT)) {
		/* An assertion catches the double free before it returns */
		ztest_test_skip();
	}

	destroy_called = 0;

	buf = net_buf_alloc_len(&fixed_pool, 16, K_NO_WAIT);
	zassert_not_null(buf, "Failed to get buffer");

	pool_id = buf->pool_id;
	user_data_size = buf->user_data_size;

	net_buf_unref(buf);
	zassert_equal(destroy_called, 1, "Incorrect destroy callback count");
	zassert_equal(buf->ref, 0U, "Freed buffer has a reference");

	/* A second unref has to leave the freed buffer as it is */
	net_buf_unref(buf);
	zexpect_equal(destroy_called, 1, "Buffer destroyed twice");
	zexpect_equal(buf->ref, 0U, "Reference count changed to %u", buf->ref);
	zexpect_equal(buf->flags, 0U, "Flags changed to 0x%02x", buf->flags);
	zexpect_equal(buf->pool_id, pool_id, "Pool id changed from %u to %u", pool_id,
		      buf->pool_id);
	zexpect_equal(buf->user_data_size, user_data_size, "User data size changed from %u to %u",
		      user_data_size, buf->user_data_size);
}

ZTEST(net_buf_tests, test_net_buf_ref_saturated)
{
	struct net_buf *buf;
	uint8_t pool_id;
	uint8_t user_data_size;

	if (IS_ENABLED(CONFIG_ASSERT)) {
		/* An assertion catches the overflow before it returns */
		ztest_test_skip();
	}

	destroy_called = 0;

	buf = net_buf_alloc_len(&ref_pool, 16, K_NO_WAIT);
	zassert_not_null(buf, "Failed to get buffer");

	pool_id = buf->pool_id;
	user_data_size = buf->user_data_size;

	/* One reference more than the count can hold */
	for (size_t i = 0; i < UINT8_MAX; i++) {
		zassert_equal_ptr(net_buf_ref(buf), buf);
	}

	zexpect_equal(buf->ref, UINT8_MAX, "Reference count %u", buf->ref);
	zexpect_equal(buf->flags, 0U, "Flags changed to 0x%02x", buf->flags);
	zexpect_equal(buf->pool_id, pool_id, "Pool id changed from %u to %u", pool_id,
		      buf->pool_id);
	zexpect_equal(buf->user_data_size, user_data_size, "User data size changed from %u to %u",
		      user_data_size, buf->user_data_size);

	/* A reference taken and dropped again must not free the buffer */
	zassert_equal_ptr(net_buf_ref(buf), buf);
	net_buf_unref(buf);
	zexpect_equal(destroy_called, 0, "Buffer freed while referenced");

	/* The count no longer tells when the last reference is dropped, so the
	 * buffer is never freed.
	 */
	for (size_t i = 0; i <= UINT8_MAX; i++) {
		net_buf_unref(buf);
	}

	zassert_equal(destroy_called, 0, "Buffer freed with a saturated reference count");
	zassert_equal(buf->ref, UINT8_MAX, "Reference count changed to %u", buf->ref);

	/* All references have been dropped: give the buffer back to its pool */
	buf->ref = 1U;
	net_buf_unref(buf);
	zassert_equal(destroy_called, 1, "Buffer not freed");
}

/* Whether the destroy callback of reuse_pool keeps the buffer instead of
 * freeing it, and the buffer that it kept
 */
static bool is_reuse_enabled;
static struct net_buf *reuse_kept;
/* Whether net_buf_reuse() left the callback without its pointer */
static bool is_reuse_orig_cleared;

static void reuse_destroy(struct net_buf *buf)
{
	destroy_called++;

	if (is_reuse_enabled) {
		reuse_kept = net_buf_reuse(&buf);
		is_reuse_orig_cleared = (buf == NULL);
	} else {
		net_buf_destroy(buf);
	}
}

#define REUSE_DATA_SIZE      16U
#define REUSE_USER_DATA_SIZE 4U
#define REUSE_HEADROOM       2U

/* A single buffer: an allocation shows whether it has gone back to the pool */
NET_BUF_POOL_FIXED_DEFINE(reuse_pool, 1, REUSE_DATA_SIZE, REUSE_USER_DATA_SIZE, reuse_destroy);

static ZTEST(net_buf_tests, test_net_buf_reuse)
{
	static const uint8_t data[] = {0x01U, 0x02U, 0x03U};
	static const uint8_t no_user_data[REUSE_USER_DATA_SIZE];
	struct net_buf *buf, *frag;
	uint16_t size;

	destroy_called = 0;

	buf = net_buf_alloc(&reuse_pool, K_NO_WAIT);
	zassert_not_null(buf, "Failed to get buffer");
	zassert_is_null(reuse_kept, "Buffer kept before the test");
	size = buf->size;

	/* What a newly allocated buffer does not have */
	net_buf_reserve(buf, REUSE_HEADROOM);
	(void)net_buf_add_mem(buf, data, sizeof(data));
	(void)memset(net_buf_user_data(buf), 0xa5, REUSE_USER_DATA_SIZE);
	frag = net_buf_alloc(&fixed_pool, K_NO_WAIT);
	zassert_not_null(frag, "Failed to get fragment");
	net_buf_frag_add(buf, net_buf_take(&frag));

	/* The destroy callback gets the only buffer of the pool, and keeps it */
	is_reuse_enabled = true;
	net_buf_drop(&buf);

	zassert_equal(destroy_called, 2, "Incorrect destroy callback count");
	zassert_not_null(reuse_kept, "Buffer not kept by its destroy callback");
	zassert_true(is_reuse_orig_cleared, "The callback still has its pointer");
	zassert_equal(reuse_kept->ref, 1U, "Reference count %u", reuse_kept->ref);
	zassert_equal(reuse_kept->len, 0U, "%u bytes of data left", reuse_kept->len);
	zassert_equal(net_buf_headroom(reuse_kept), 0U, "Headroom left");
	zassert_equal(reuse_kept->size, size, "Size changed from %u to %u", size, reuse_kept->size);
	zassert_is_null(reuse_kept->frags, "Fragment left");
	zassert_mem_equal(net_buf_user_data(reuse_kept), no_user_data, REUSE_USER_DATA_SIZE,
			  "User data left");
	zassert_equal(atomic_get(&reuse_pool.avail_count), 0, "Buffer counted as available");
	zassert_is_null(net_buf_alloc(&reuse_pool, K_NO_WAIT), "Buffer went back to its pool");

	(void)net_buf_add_mem(reuse_kept, data, sizeof(data));
	zassert_mem_equal(reuse_kept->data, data, sizeof(data), "Data area not usable");

	/* The reference belongs to who called net_buf_reuse(): dropping it frees the buffer */
	is_reuse_enabled = false;
	net_buf_drop(&reuse_kept);

	zassert_equal(destroy_called, 3, "Incorrect destroy callback count");
	zassert_equal(atomic_get(&reuse_pool.avail_count), 1, "Buffer not counted as available");
	buf = net_buf_alloc(&reuse_pool, K_NO_WAIT);
	zassert_not_null(buf, "Buffer did not go back to its pool");
	net_buf_unref(buf);
}

/* Whether the destroy callback of reuse_later_pool puts the buffer aside
 * instead of freeing it, as a callback does that defers its work, and the
 * buffer that it put aside
 */
static bool is_reuse_deferred;
static struct net_buf *reuse_deferred;

static void reuse_later_destroy(struct net_buf *buf)
{
	if (is_reuse_deferred) {
		reuse_deferred = buf;
	} else {
		net_buf_destroy(buf);
	}
}

/* Two buffers: one is allocated while the other waits to be used again */
NET_BUF_POOL_FIXED_DEFINE(reuse_later_pool, 2, REUSE_DATA_SIZE, REUSE_USER_DATA_SIZE,
			  reuse_later_destroy);

static ZTEST(net_buf_tests, test_net_buf_reuse_max_used)
{
	struct net_buf *first, *second;

	first = net_buf_alloc(&reuse_later_pool, K_NO_WAIT);
	zassert_not_null(first, "Failed to get buffer");

	/* The destroy callback puts the buffer aside: it counts as available */
	is_reuse_deferred = true;
	net_buf_drop(&first);
	zassert_not_null(reuse_deferred, "Buffer not put aside by its destroy callback");

	second = net_buf_alloc(&reuse_later_pool, K_NO_WAIT);
	zassert_not_null(second, "Failed to get the other buffer");
	zassert_equal(net_buf_get_max_used(&reuse_later_pool), 1U,
		      "Maximum of %zu with one buffer in use at a time",
		      net_buf_get_max_used(&reuse_later_pool));

	/* Both buffers are in use from here on */
	first = net_buf_reuse(&reuse_deferred);
	zassert_equal(net_buf_get_max_used(&reuse_later_pool), 2U,
		      "Maximum of %zu with two buffers in use",
		      net_buf_get_max_used(&reuse_later_pool));

	is_reuse_deferred = false;
	net_buf_drop(&first);
	net_buf_drop(&second);
}

static void net_buf_tests_after(void *fixture)
{
	ARG_UNUSED(fixture);

	/* What a failed test_net_buf_reuse() leaves behind */
	is_reuse_enabled = false;
	is_reuse_orig_cleared = false;
	net_buf_drop(&reuse_kept);

	/* What a failed test_net_buf_reuse_max_used() leaves behind */
	is_reuse_deferred = false;
	if (reuse_deferred != NULL) {
		net_buf_destroy(reuse_deferred);
		reuse_deferred = NULL;
	}
}

ZTEST_SUITE(net_buf_tests, NULL, NULL, NULL, net_buf_tests_after, NULL);
